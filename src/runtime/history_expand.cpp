// zsh's history expansion (hist.c 5.9): histsubchar, getargspec, getargs and
// getsubsargs, over a whole line instead of character by character.
//
// One reading is not zsh's: a `!` right before a closing `"` is itself, as in
// bash, where zsh takes `"hi!"` for the `!"` that ends expansion and waits for
// another quote.

#include "runtime/history_expand.h"

#include "leshtl/arena_array.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/expander.h"
#include "runtime/modifiers.h"
#include "runtime/shell_state.h"
#include "substrate/numeric.h"

#include <climits>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace lesh::runtime {

namespace {

void shell_words(std::string_view text, tl::vector<std::string_view>& out) {
	each_line_word(text, [&out](std::string_view word) { out.push_back(word); });
}

// What one line leaves for the next: `:&`'s two texts, and the word `!?x?`
// found, for `!%`.
struct remembered {
	tl::string left;
	tl::string right;
	bool has_left = false;
	bool has_right = false;
	tl::string event;
	int word = -1;
	LESH_TL_CLASS_HEAP
};
remembered& memory() {
	static remembered* const kept = tl::make<remembered>();
	return *kept;
}

bool is_blank(char c) noexcept { return c == ' ' || c == '\t'; }
bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool has_directory(std::string_view path) noexcept {
	while (path.ends_with('/'))
		path.remove_suffix(1);
	return path.find('/') != std::string_view::npos;
}
bool has_extension(std::string_view path) noexcept {
	const size_t dot = path.rfind('.');
	return dot != std::string_view::npos && path.find('/', dot) == std::string_view::npos;
}

class history_line {
public:
	history_line(shell_state& state, command_runner& runner, tl::buffer_pool& pool, std::string_view line, bool trial)
		: _state(state), _runner(runner), _pool(pool), _marks(state.history_marks()), _trial(trial), _in(line) {}

	history_answer read(tl::string& run, tl::string& shown);

private:
	// Past the end it is '\0', and `_past` says so.
	char next() noexcept {
		if (_at >= _in.size()) {
			_past = true;
			return '\0';
		}
		return _in.view()[_at++];
	}
	void back() noexcept {
		if (!_past)
			--_at;
		_past = false;
	}
	[[nodiscard]] char peek(size_t ahead = 0) const noexcept {
		return _at + ahead < _in.size() ? _in.view()[_at + ahead] : '\0';
	}

	bool refuse(const char* what, std::string_view subject = {}) const {
		if (_trial)
			return false;
		report_zsh({}, "%s%.*s", what, static_cast<int>(subject.size()), subject.data());
		return false;
	}
	bool no_event(std::string_view name) const {
		return refuse("event not found: ", name);
	}
	bool no_such_event(std::string_view name) const {
		return refuse("no such event: ", name);
	}

	// The `count`th event back from the newest; false for none.
	bool event_back(int64_t count, tl::string& text) const;
	// The newest that `holds`.
	bool newest(tl::function_ref<bool(std::string_view)> holds, tl::string& text) const;
	[[nodiscard]] int64_t events() const;

	// After the `!`. False when it failed; `taken` false when the `!` is itself.
	bool expand(tl::string& text, bool& taken);
	bool quick_substitution(tl::string& text);
	bool find_event(char c, tl::string& event, char& after, bool& taken);
	bool word_number(int argc, int& out);
	// `x=!#:1`: the word the `!` is in is none of the line's yet.
	void split(std::string_view event, tl::vector<std::string_view>& all) const {
		shell_words(event, all);
		if (_unfinished && !all.empty() &&
		    all.back().data() + all.back().size() == event.data() + event.size())
			all.pop_back();
	}
	bool words(std::string_view event, int first, int last, tl::string& out);
	bool modify(tl::string& text, bool colon, bool braced);
	bool read_sides(bool& all, bool& colon);
	bool read_side(char stop, tl::string& out);
	bool substitute(tl::string& text, bool all);
	void quote(tl::string& text, bool every_word);
	bool path(tl::string& text, char letter);

	// The quoting `_in[_at]` is in, and the text it passes over unread.
	void step(char c, tl::string& run, tl::string& shown);
	void copy(size_t count, tl::string& run, tl::string& shown);
	void note_here_document();
	void copy_here_documents(tl::string& run, tl::string& shown);

	shell_state& _state;
	command_runner& _runner;
	tl::buffer_pool& _pool;
	const shell_state::history_characters _marks;
	const bool _trial;
	tl::string _in;
	size_t _at = 0;
	size_t _frozen = 0;  // before it, `_in` is history's and is not expanded
	bool _past = false;
	bool _print_only = false;
	bool _unfinished = false;  // the event is `!#`, whose last word may go on
	bool _named = false;  // the event of this `!` has a name: no `%` for it
	tl::string _default;  // the event a bare `!$` names: the last one named
	bool _has_default = false;
	bool _default_is_line = false;  // that was `!#`, and it is longer by now
	tl::string _nesting;  // `"`, a `(` of `$( )` or a backquote, from the outside
	tl::vector<tl::small_string> _here;  // the here-documents whose bodies are to come
	const tl::string* _so_far = nullptr;
};

bool history_line::event_back(int64_t count, tl::string& text) const {
	const history_console* const from = _state.history();
	bool found = false;
	if (from != nullptr && count > 0)
		from->for_each_record_newest_first([&](const history_console::record& one) {
			if (--count != 0)
				return true;
			text.assign(one.text);
			found = true;
			return false;
		});
	return found;
}

bool history_line::newest(tl::function_ref<bool(std::string_view)> holds, tl::string& text) const {
	const history_console* const from = _state.history();
	bool found = false;
	if (from != nullptr)
		from->for_each_record_newest_first([&](const history_console::record& one) {
			if (!holds(one.text))
				return true;
			text.assign(one.text);
			found = true;
			return false;
		});
	return found;
}

int64_t history_line::events() const {
	int64_t count = 0;
	if (const history_console* const from = _state.history(); from != nullptr)
		from->for_each_record_newest_first([&](const history_console::record&) {
			++count;
			return true;
		});
	return count;
}

// Its words are what `!!:2` counts: the shell's, operators too.
bool history_line::words(std::string_view event, int first, int last, tl::string& out) {
	tl::vector<std::string_view> all;
	split(event, all);
	const int count = static_cast<int>(all.size());
	if (last < first || first >= count || last >= count)
		return refuse("no such word in event");
	// Blanks before the first word included, as in zsh: a line kept out of the
	// history by its space stays out of it.
	if (first == 0 && last == count - 1) {
		out.assign(event);
		return true;
	}
	// A newline's word is a `;` of the shell's own.
	const auto inside = [event](std::string_view w) {
		return w.data() >= event.data() && w.data() + w.size() <= event.data() + event.size();
	};
	while (first < last && !inside(all[static_cast<size_t>(first)]))
		++first;
	while (last > first && !inside(all[static_cast<size_t>(last)]))
		--last;
	const std::string_view from = all[static_cast<size_t>(first)];
	const std::string_view to = all[static_cast<size_t>(last)];
	if (!inside(from))
		out.assign(from);
	else
		out.assign(std::string_view{from.data(), static_cast<size_t>(to.data() + to.size() - from.data())});
	return true;
}

// The event of `!!`, `!-2`, `!12`, `!str`, `!?str?`, `!#` and of none.
bool history_line::find_event(char c, tl::string& event, char& after, bool& taken) {
	remembered& kept = memory();
	_named = _unfinished = false;
	tl::string name;
	if (c == '?') {
		for (c = next(); c != '?' && c != '\n' && !_past; c = next())
			name.push_back(c);
		if (c != '\n' && !_past)
			c = next();
		size_t found = 0;
		if (!newest([&](std::string_view text) { return (found = text.find(name.view())) != std::string_view::npos; },
		            event))
			return no_such_event(name.view());
		tl::vector<std::string_view> all;
		shell_words(event.view(), all);
		kept.event = event;
		kept.word = -1;
		for (const std::string_view w : all) {
			if (w.data() > event.data() + found)
				break;
			++kept.word;
		}
		after = c;
		return true;
	}
	while (!_past && std::strchr(" \t\n;:^$*%}'\"`", c) == nullptr) {
		if (!name.empty() && (name.view()[0] == '-' || is_digit(name.view()[0])) && !is_digit(c))
			break;
		name.push_back(c);
		const bool whole = c == '#' || c == _marks.bang;
		c = next();
		if (whole)
			break;
	}
	after = c;
	if (name.empty()) {
		if (_past || c == '}' || c == ';' || c == '\'' || c == '"' || c == '`') {
			taken = false;
			return true;
		}
		if (c == '%') {
			event = kept.event;
			return true;
		}
		if (!_has_default)
			return no_such_event("0");
		_unfinished = _default_is_line;
		event = _unfinished ? *_so_far : _default;
		return true;
	}
	_named = true;
	const std::string_view as = name.view();
	if (as.size() == 1 && as[0] == _marks.bang) {
		if (!event_back(1, event))
			return no_such_event("0");
	} else if (as[0] == '#') {
		event = *_so_far;
		_unfinished = true;
	} else if (const numeric_result n = parse_integer(as, numeric_site::fc_event);
	           n.status == numeric_parse::ok && n.value != 0) {
		const int64_t count = events() + 1;
		if (!event_back(n.value < 0 ? -n.value : count - n.value, event))
			return no_such_event(n.value < 0 ? "0" : as);
	} else if (!newest([as](std::string_view text) { return text.starts_with(as); }, event)) {
		return no_event(as);
	}
	return true;
}

// `0`, a number, `^`, `$` or `%`; -1 for none of them.
bool history_line::word_number(int argc, int& out) {
	const char c = next();
	if (is_digit(c)) {
		uint64_t number = 0;
		for (char d = c; is_digit(d); d = next())
			(void)accumulate_digit(number, static_cast<uint64_t>(d - '0'), 10, INT_MAX / 20);
		back();
		out = static_cast<int>(number);
		return true;
	}
	if (c == '^') {
		out = 1;
	} else if (c == '$') {
		out = argc;
	} else if (c == '%') {
		if (_named)
			return refuse("Ambiguous history reference");
		if (memory().word < 0)
			return refuse("% with no previous word matched");
		out = memory().word;
	} else {
		back();
		out = -1;
	}
	return true;
}

bool history_line::expand(tl::string& text, bool& taken) {
	bool braced = false;
	char c = next();
	if (c == '{') {
		braced = true;
		c = next();
	}
	if (_past || (!braced && (is_blank(c) || c == '\n')) || c == '=' || c == '(') {
		taken = false;
		return true;
	}
	tl::string event;
	if (!find_event(c, event, c, taken))
		return false;
	if (!taken)
		return true;
	_default = event;
	_has_default = true;
	_default_is_line = _unfinished;
	tl::vector<std::string_view> all;
	split(event.view(), all);
	const int argc = static_cast<int>(all.size()) - 1;
	bool colon = false;
	if (c == ':') {
		colon = true;
		c = next();
		if (c == '%' && memory().word >= 0) {
			if (_named)
				return refuse("ambiguous history reference");  // zsh's other spelling
			event = memory().event;
		}
	}
	int first = -1;
	int last = -1;
	if (c == '*' && !_past) {
		first = 1;
		last = argc;
		colon = false;
	} else {
		back();
		if (!word_number(argc, first))
			return false;
		last = first;
		colon = colon && first == -1;
		c = next();
		if (c == '*' && !_past) {
			colon = false;
			last = argc;
		} else if (c == '-') {
			colon = false;
			if (!word_number(argc, last))
				return false;
			if (last == -1)
				last = argc - 1;
		} else {
			back();
		}
	}
	return words(event.view(), std::max(first, 0), last == -1 ? argc : last, text) &&
	       modify(text, colon, braced);
}

// `^left^right^`, and what may follow it.
bool history_line::quick_substitution(tl::string& text) {
	bool all = false;
	bool colon = false;
	if (!event_back(1, text))
		return no_event({&_marks.bang, 1});
	return read_sides(all, colon) && substitute(text, all) && modify(text, colon, false);
}

bool history_line::read_side(char stop, tl::string& out) {
	char c = next();
	for (; !_past && c != stop && c != '\n'; c = next()) {
		if (c == '\\')
			c = next();
		if (!_past)
			out.push_back(c);
	}
	if (c == '\n')
		back();
	return true;
}

bool history_line::read_sides(bool& all, bool& colon) {
	remembered& kept = memory();
	const char stop = next();
	tl::string left;
	tl::string right;
	read_side(stop, left);
	read_side(stop, right);
	if (!left.empty()) {
		kept.left = std::move(left);
		kept.has_left = true;
	} else if (!kept.has_left) {
		return refuse("no previous substitution");
	}
	kept.right = std::move(right);
	kept.has_right = true;
	if (next() != ':') {
		back();
		return true;
	}
	if (next() == 'G') {
		all = true;
	} else {
		back();
		colon = true;
	}
	return true;
}

bool history_line::substitute(tl::string& text, bool all) {
	const remembered& kept = memory();
	if (!kept.has_left || !kept.has_right)
		return refuse("no previous substitution");
	tl::arena_array<char> out{_pool, text.size() + 16};
	if (!modifier::substitute(text.view(), kept.left.view(), kept.right.view(), all, out))
		return refuse("substitution failed");
	text.assign(std::string_view{out.data(), out.size()});
	return true;
}

// `:q`: each word between single quotes, but not one a quote or a backslash
// holds together; `:x` splits at every blank.
void history_line::quote(tl::string& text, bool every_word) {
	tl::string out;
	out.push_back('\'');
	bool quoted = false;
	const std::string_view w = text.view();
	for (size_t i = 0; i < w.size(); ++i) {
		const char c = w[i];
		if (c == '\'') {
			quoted = !quoted;
			out.append("'\\''");
		} else if ((is_blank(c) || c == '\n') && (every_word || (!quoted && (i == 0 || w[i - 1] != '\\')))) {
			out.push_back('\'');
			out.push_back(c);
			out.push_back('\'');
		} else {
			out.push_back(c);
		}
	}
	out.push_back('\'');
	text = std::move(out);
}

bool history_line::path(tl::string& text, char letter) {
	tl::string pwd{_state.working_directory()};
	tl::arena_array<char> out{_pool, pwd.size() + text.size() + 2};
	if (letter == 'P') {
		tl::string whole;
		if (!text.view().starts_with('/'))
			whole.append(pwd.view()).push_back('/');
		whole.append(text.view());
		modifier::resolve_links(whole.view(), out);
	} else {
		modifier::absolute(text.view(), pwd.view(), out);
		if (letter == 'A') {
			tl::arena_array<char> links{_pool, out.size() + 1};
			modifier::resolve_links({out.data(), out.size()}, links);
			text.assign(std::string_view{links.data(), links.size()});
			return true;
		}
	}
	text.assign(std::string_view{out.data(), out.size()});
	return true;
}

bool history_line::modify(tl::string& text, bool colon, bool braced) {
	const auto count = [this] {
		uint64_t n = 0;
		while (is_digit(peek()))
			(void)accumulate_digit(n, static_cast<uint64_t>(next() - '0'), 10, INT_MAX);
		return static_cast<int64_t>(n);
	};
	const auto keep = [&text](std::string_view part) { text = tl::string{part}; };
	for (;;) {
		char c = colon ? ':' : next();
		colon = false;
		if (c != ':') {
			if (braced && c == '}')
				return true;
			back();
			return braced ? refuse("'}' expected") : true;
		}
		bool all = false;
		c = next();
		if (c == 'g') {
			all = true;
			c = next();
			if (c != 's' && c != '&')
				return refuse("'s' or '&' modifier expected after 'g'");
		}
		switch (c) {
			case 'p': _print_only = true; break;
			// Unlike `${x:t}`, one that finds nothing to take off is an error.
			case 'h': {
				const int64_t parts = count();
				if (parts == 0 && !has_directory(text.view()))
					return refuse("modifier failed: h");
				keep(modifier::head(text.view(), parts));
				break;
			}
			case 't':
				if (!has_directory(text.view()))
					return refuse("modifier failed: t");
				keep(modifier::tail(text.view(), count()));
				break;
			case 'r':
			case 'e':
				if (!has_extension(text.view()))
					return refuse(c == 'r' ? "modifier failed: r" : "modifier failed: e");
				keep(c == 'r' ? modifier::root(text.view()) : modifier::extension(text.view()));
				break;
			case 'a': case 'A': case 'P': path(text, c); break;
			case 'l': case 'u': {
				tl::arena_array<char> out{_pool, text.size() + 1};
				modifier::change_case(text.view(), c == 'u', out);
				text.assign(std::string_view{out.data(), out.size()});
				break;
			}
			case 'c': {
				if (_trial)
					break;
				tl::string found;
				if (text.view().find('/') != std::string_view::npos || !_runner.command_path(text.view(), found))
					return refuse("modifier failed: c");
				text = std::move(found);
				break;
			}
			case 'q': quote(text, false); break;
			case 'x': quote(text, true); break;
			case 'Q': {
				tl::arena_array<char> out{_pool, text.size() + 1};
				modifier::unquote(text.view(), out);
				text.assign(std::string_view{out.data(), out.size()});
				break;
			}
			case 's':
				if (!read_sides(all, colon))
					return false;
				[[fallthrough]];
			case '&':
				if (!substitute(text, all))
					return false;
				break;
			default:
				if (_past)
					c = ' ';
				return refuse("illegal modifier: ", {&c, 1});
		}
	}
}

void history_line::copy(size_t count, tl::string& run, tl::string& shown) {
	const std::string_view text = _in.view().substr(_at, count);
	run.append(text);
	shown.append(text);
	_at += text.size();
}

// After `<<`: the word that ends the body, without its quotes.
void history_line::note_here_document() {
	size_t at = _at;
	const std::string_view in = _in.view();
	if (at < in.size() && in[at] == '-')
		++at;
	while (at < in.size() && is_blank(in[at]))
		++at;
	tl::small_string word;
	char quote = '\0';
	for (; at < in.size(); ++at) {
		const char c = in[at];
		if (quote != '\0' && c == quote)
			quote = '\0';
		else if (quote == '\0' && (c == '\'' || c == '"'))
			quote = c;
		else if (quote == '\0' && std::strchr(" \t\n;&|()<>", c) != nullptr)
			break;
		else if (c != '\\' || quote == '\'')
			word.push_back(c);
	}
	_here.push_back(std::move(word));
}

// The bodies hold no expansion.
void history_line::copy_here_documents(tl::string& run, tl::string& shown) {
	for (const tl::small_string& word : _here) {
		while (_at < _in.size()) {
			std::string_view line = _in.view().substr(_at);
			const size_t end = line.find('\n');
			line = line.substr(0, end);
			copy(line.size() + (end == std::string_view::npos ? 0 : 1), run, shown);
			while (line.starts_with('\t'))
				line.remove_prefix(1);
			if (line == word.view())
				break;
		}
	}
	_here.clear();
}

// One character that is no expansion, and what it says of the quoting.
void history_line::step(char c, tl::string& run, tl::string& shown) {
	const char in = _nesting.empty() ? '\0' : _nesting.view().back();
	const auto leave = [this] { _nesting.pop_back(); };
	size_t length = 1;
	if (c == '\\') {
		length = 2;
	} else if (c == '"') {
		if (in == '"')
			leave();
		else
			_nesting.push_back('"');
	} else if (c == '`') {
		if (in == '`')
			leave();
		else
			_nesting.push_back('`');
	} else if (c == '$' && peek(1) == '(') {
		_nesting.push_back('(');
		length = 2;
	} else if (in == '(' && (c == '(' || c == ')')) {
		if (c == ')')
			leave();
		else
			_nesting.push_back('(');
	} else if (in != '"' && (c == '\'' || (c == '$' && peek(1) == '\''))) {
		// To the closing quote, unread.
		const bool escapes = c == '$';
		size_t at = _at + (escapes ? 2 : 1);
		const std::string_view text = _in.view();
		while (at < text.size() && text[at] != '\'')
			at += escapes && text[at] == '\\' ? 2 : 1;
		length = std::min(at + 1, text.size()) - _at;
	} else if (in != '"' && c == '<' && peek(1) == '<') {
		length = peek(2) == '<' ? 3 : 2;
		copy(length, run, shown);
		if (length == 2)
			note_here_document();
		return;
	} else if (c == '\n' && !_here.empty() && in == '\0') {
		copy(1, run, shown);
		copy_here_documents(run, shown);
		return;
	}
	copy(length, run, shown);
}

history_answer history_line::read(tl::string& run, tl::string& shown) {
	bool changed = false;
	bool bare = false;  // a `\!` between double quotes
	_so_far = &shown;
	if (event_back(1, _default))
		_has_default = true;
	const auto insert = [&](tl::string& text) {
		text.append(_in.view().substr(_at));
		const size_t rest = _in.size() - _at;
		_in = std::move(text);
		_at = 0;
		_frozen = _in.size() - rest;
		changed = true;
	};
	while (_at < _in.size() && is_blank(peek()))
		copy(1, run, shown);
	if (_marks.hat != '\0' && peek() == _marks.hat) {
		tl::string text;
		if (!quick_substitution(text))
			return history_answer::failed;
		insert(text);
	}
	bool stopped = false;
	while (_at < _in.size()) {
		const char c = peek();
		const bool quoted = !_nesting.empty() && _nesting.view().back() == '"';
		if (stopped) {
			step(c, run, shown);
			continue;
		}
		if (c == '\\' && quoted && peek(1) == _marks.bang) {
			shown.push_back('\\');
			shown.push_back(_marks.bang);
			run.push_back(_marks.bang);
			_at += 2;
			bare = true;
			continue;
		}
		if (_at < _frozen) {
			step(c, run, shown);
			continue;
		}
		// A comment, which this shell has at a prompt with and without
		// interactivecomments.
		if (c == '#' && _nesting.empty() &&
		    (shown.empty() || is_blank(shown.view().back()) || shown.view().back() == '\n')) {
			copy(std::min(_in.view().find('\n', _at), _in.size()) - _at, run, shown);
			continue;
		}
		if (c == '$' && peek(1) == _marks.bang && ends_parameter(_in.view().substr(_at + 2), _marks.bang)) {
			copy(2, run, shown);
			continue;
		}
		if (c != _marks.bang) {
			step(c, run, shown);
			continue;
		}
		if (peek(1) == '"' && !quoted) {
			_at += 2;
			stopped = changed = true;
			continue;
		}
		const size_t bang = _at++;
		tl::string text;
		bool taken = true;
		_past = false;
		if (!expand(text, taken))
			return history_answer::failed;
		_past = false;
		if (!taken) {
			_at = bang;
			copy(1, run, shown);
			continue;
		}
		insert(text);
	}
	return _print_only ? history_answer::print_only
	       : changed   ? history_answer::expanded
	       : bare      ? history_answer::quiet
	                   : history_answer::unchanged;
}

} // namespace

bool holds_history_mark(std::string_view line, char bang) noexcept {
	for (size_t at = 0; (at = line.find(bang, at)) != std::string_view::npos; ++at) {
		// Behind a backslash it is `read` that knows whose the `$` is.
		if (at == 0 || line[at - 1] != '$' || (at > 1 && line[at - 2] == '\\') ||
		    !ends_parameter(line.substr(at + 1), bang))
			return true;
	}
	return false;
}

history_answer expand_history(shell_state& state, command_runner& runner, tl::buffer_pool& pool,
                              std::string_view line, tl::string& run, tl::string& shown,
                              bool trial) {
	if (!trial)
		return history_line{state, runner, pool, line, false}.read(run, shown);
	const remembered before = memory();
	const history_answer answer = history_line{state, runner, pool, line, true}.read(run, shown);
	memory() = before;
	return answer;
}

} // namespace lesh::runtime
