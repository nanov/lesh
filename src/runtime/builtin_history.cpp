// bash's `history` and `fc`, and the list they read (#469).
//
// THE LIST IS THIS SHELL'S, in memory, as bash's is. At a prompt it begins as a
// copy of what the editor recalls, made the first time something asks for it,
// and what `history -c` or `-d` takes out of it stays in lesh's own store: that
// one is shared between sessions, and no command clears it.
//
// A script that never says `set -o history` or `history` has no list.

#include "runtime/bash_tables.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "runtime/shopt.h"
#include "substrate/numeric.h"
#include "syntax/ast.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <string_view>
#include <unistd.h>

namespace lesh::runtime {

namespace {

constexpr char kUsage[] =
	"history: usage: history [-c] [-d offset] [n] or history -anrw [filename] or history -ps arg "
	"[arg...]\n";
constexpr builtin_result kDiscards{2, control_flow::exit_shell, 1, failure_kind::discards};

builtin_result failed() { return {1, control_flow::normal, 1, failure_kind::operational}; }

// A whole number, with a sign or not. False for anything else.
bool read_number(std::string_view text, int64_t& out) {
	const numeric_result parsed = parse_integer(text, numeric_site::fc_event);
	if (parsed.status != numeric_parse::ok)
		return false;
	out = parsed.value;
	return true;
}

// $HISTFILE; the first element of an Array, as bash has it. Empty when unset.
std::string_view history_file(const shell_state& state) {
	parameter_value made;
	if (!state.lookup_value("HISTFILE", made))
		return {};
	if (made.is_array)
		return made.elements.count != 0 ? made.elements[0] : std::string_view{};
	return made.scalar;
}

[[nodiscard]] bool at_a_prompt(const shell_state& state) noexcept {
	return state.interactive() && !state.history_from_pipe();
}

void limit_to(bash_history& h, std::string_view text) {
	int64_t limit = -1;
	if (!read_number(text, limit) || limit < 0 || h.lines.size() <= static_cast<size_t>(limit))
		return;
	const size_t extra = h.lines.size() - static_cast<size_t>(limit);
	h.lines.erase(h.lines.begin(), h.lines.begin() + static_cast<ptrdiff_t>(extra));
	if (limit == 0)
		h.current = false;
	else
		h.first += extra;
}

void apply_limit(const shell_state& state, bash_history& h) {
	std::string_view text;
	if (state.lookup("HISTTIMEFORMAT", text))
		h.multi_line_file = true;
	if (state.lookup("HISTSIZE", text))
		limit_to(h, text);
}

void add_line(bash_history& h, std::string_view text, bool unsaved) {
	bash_history::line one;
	one.text.assign(text);
	one.when = std::time(nullptr);
	one.stamped = true;
	one.unsaved = unsaved;
	h.lines.push_back(std::move(one));
	h.added += unsaved;
}

bash_history& list_of(shell_state& state) {
	bash_history& h = state.writable_bash_tables().history;
	if (!h.seeded) {
		h.seeded = true;
		if (const history_console* const console = state.history()) {
			console->for_each_event_newest_first([&](std::string_view entry) {
				bash_history::line one;
				one.text.assign(entry);
				h.lines.push_back(std::move(one));
				return true;
			});
			std::reverse(h.lines.begin(), h.lines.end());
		}
		if (!h.running.empty()) {
			add_line(h, h.running.view(), true);
			h.current = true;
		}
	}
	apply_limit(state, h);
	return h;
}

// The lines before the command that runs now.
[[nodiscard]] size_t earlier(const bash_history& h) noexcept {
	return h.lines.size() - (h.current ? 1 : 0);
}

// --- what is recorded ----------------------------------------------------------------

struct controls {
	bool space = false, duplicates = false, erase = false;
};

controls controls_of(const shell_state& state) {
	controls on;
	std::string_view rest;
	if (!state.lookup("HISTCONTROL", rest))
		return on;
	for (bool more = true; more;) {
		const size_t colon = rest.find(':');
		more = colon != std::string_view::npos;
		const std::string_view one = rest.substr(0, colon);
		on.space = on.space || one == "ignorespace" || one == "ignoreboth";
		on.duplicates = on.duplicates || one == "ignoredups" || one == "ignoreboth";
		on.erase = on.erase || one == "erasedups";
		rest.remove_prefix(more ? colon + 1 : rest.size());
	}
	return on;
}

// $HISTIGNORE: patterns between colons, each for the whole line; `&` is the
// line before.
bool ignored(const shell_state& state, std::string_view line, std::string_view before) {
	std::string_view text;
	if (!state.lookup("HISTIGNORE", text) || text.empty())
		return false;
	const uint8_t dialect = zsh_opt::pattern_dialect(state.opts().flags);
	tl::string pattern;
	for (size_t i = 0; i <= text.size(); ++i) {
		if (i == text.size() || text[i] == ':') {
			if (!pattern.empty() && pattern_match(pattern.view(), line, false, dialect))
				return true;
			pattern.clear();
		} else if (text[i] == '\\' && i + 1 < text.size()) {
			if (text[i + 1] != '&' && text[i + 1] != ':')
				pattern.push_back('\\');
			pattern.push_back(text[++i]);
		} else if (text[i] == '&') {
			for (const char c : before) {
				if (std::strchr("*?[]\\", c) != nullptr)
					pattern.push_back('\\');
				pattern.push_back(c);
			}
		} else {
			pattern.push_back(text[i]);
		}
	}
	return false;
}

// Whether `line` went into the list.
bool remember(const shell_state& state, bash_history& h, std::string_view line) {
	const controls on = controls_of(state);
	const std::string_view before = h.lines.empty() ? std::string_view{} : h.lines.back().text.view();
	if ((on.space && (line.front() == ' ' || line.front() == '\t')) ||
	    (on.duplicates && !h.lines.empty() && before == line) || ignored(state, line, before))
		return false;
	if (on.erase)
		tl::erase_if(h.lines, [&](const bash_history::line& one) { return one.text.view() == line; });
	add_line(h, line, true);
	return true;
}

// A command of several lines as one, as bash's cmdhist writes it: `; ` or a
// blank for each newline the grammar does not need. A here-document keeps its
// lines, and a comment the one after it.
void join_lines(tl::string& out, const syntax::tree& t, std::string_view text) {
	using syntax::token_kind;
	const std::string_view source = t.source();
	const auto base = static_cast<uint32_t>(text.data() - source.data());
	const uint32_t end = base + static_cast<uint32_t>(text.size());
	for (uint32_t i = 0; i < t.token_count(); ++i)
		if (t.token_at(i).kind == token_kind::dless || t.token_at(i).kind == token_kind::dless_dash) {
			out.assign(text);
			out.push_back('\n');
			return;
		}
	// The blanks between two tokens, without a comment or a line's continuation.
	const auto put_gap = [&](uint32_t from, uint32_t to) {
		for (uint32_t at = from; at < to; ++at) {
			if (source[at] == '\\' && at + 1 < to && source[at + 1] == '\n') {
				++at;
				continue;
			}
			if (source[at] == '#')
				while (at + 1 < to && source[at + 1] != '\n')
					++at;
			else if (source[at] != '\n')
				out.push_back(source[at]);
		}
	};
	uint32_t at = base;
	bool needs_none = true;  // nothing to end before a newline
	for (uint32_t i = 0; i < t.token_count(); ++i) {
		const syntax::token& tok = t.token_at(i);
		if (tok.offset < at)
			continue;
		if (tok.offset >= end || tok.kind == token_kind::end)
			break;
		const std::string_view gap = source.substr(at, tok.offset - at);
		const bool comment = gap.find('#') != std::string_view::npos;
		if (tok.kind == token_kind::newline) {
			const uint32_t next = i + 1 < t.token_count() ? t.token_at(i + 1).offset : end;
			if (!needs_none && !comment)
				out.append("; ");
			else if (!out.empty() && out.back() != ' ' && out.back() != '\n')
				out.push_back(source.substr(tok.end_offset(), next - tok.end_offset()).find('#') !=
				                      std::string_view::npos
				                  ? '\n'
				                  : ' ');
			at = tok.end_offset();
			needs_none = true;
			continue;
		}
		put_gap(at, tok.offset);
		const std::string_view word = source.substr(tok.offset, tok.length);
		out.append(word);
		at = tok.end_offset();
		needs_none = tok.is_operator()
			? tok.kind != token_kind::rparen && tok.kind < token_kind::less
			: word == "{" || word == "then" || word == "do" || word == "else" || word == "in";
		// `f()` waits for its body.
		if (tok.kind == token_kind::rparen && i != 0 && t.token_at(i - 1).kind == token_kind::lparen)
			needs_none = true;
	}
	if (at < end)
		put_gap(at, end);
	while (!out.empty() && (out.back() == ' ' || out.back() == '\n'))
		out.resize(out.size() - 1);
}

} // namespace

void limit_bash_history(shell_state& state, std::string_view limit) {
	limit_to(state.writable_bash_tables().history, limit);
}

bool bash_history_refuses(const shell_state& state, std::string_view line) {
	if (state.current_emulation().shell != emulation::bash || line.empty())
		return false;
	return !state.history_recorded() || ignored(state, line, {});
}

void record_bash_line(shell_state& state, const syntax::tree& read, std::string_view text) {
	while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\t'))
		text.remove_suffix(1);
	const auto store = [&](std::string_view line) {
		if (line.find_first_not_of(" \t\n") == std::string_view::npos)
			return;
		if (at_a_prompt(state)) {
			bash_history& h = state.writable_bash_tables().history;
			if (!h.seeded) {
				// Asked for by nobody yet: kept as it is for whoever comes first.
				h.running.assign(line);
				return;
			}
		}
		bash_history& h = list_of(state);
		h.current = remember(state, h, line);
		apply_limit(state, h);
	};
	// Lines with nothing but a comment are lines of their own.
	while (!text.empty()) {
		const size_t start = text.find_first_not_of(" \t\n");
		const size_t end = text.find('\n');
		if (start != std::string_view::npos && start < end && text[start] != '#')
			break;
		if (start < end)
			store(text.substr(0, end));
		if (end == std::string_view::npos)
			return;
		text.remove_prefix(end + 1);
	}
	// As are the ones the parser read on to behind the command.
	uint32_t end = 0;
	for (uint32_t i = 0; i < read.token_count(); ++i) {
		const syntax::token& tok = read.token_at(i);
		if (tok.kind == syntax::token_kind::dless || tok.kind == syntax::token_kind::dless_dash) {
			end = static_cast<uint32_t>(read.source().size());
			break;
		}
		if (tok.kind != syntax::token_kind::newline && tok.kind != syntax::token_kind::end)
			end = tok.end_offset();
	}
	const auto base = static_cast<size_t>(text.data() - read.source().data());
	const size_t behind = end < base ? std::string_view::npos : text.find('\n', end - base);
	tl::string comments;
	if (behind != std::string_view::npos) {
		comments.assign(text.substr(behind + 1));
		text = text.substr(0, behind);
	}
	if ((state.opts().shopts & shopt::kNoCmdHist) != 0) {
		for (std::string_view rest = text; !rest.empty();) {
			const size_t stop = rest.find('\n');
			store(rest.substr(0, stop));
			rest.remove_prefix(stop == std::string_view::npos ? rest.size() : stop + 1);
		}
	} else if (text.find('\n') == std::string_view::npos ||
	           (state.opts().shopts & shopt::kLitHist) != 0) {
		store(text);
	} else {
		tl::string joined;
		join_lines(joined, read, text);
		store(joined.view());
	}
	if (!comments.empty())
		state.writable_bash_tables().history.comments = std::move(comments);
}

void finish_bash_line(shell_state& state) {
	if (bash_tables* const tables = state.bash_tables_or_null()) {
		bash_history& h = tables->history;
		h.current = false;
		h.running.clear();
		for (std::string_view rest = h.comments.view(); h.seeded && !rest.empty();) {
			const size_t end = rest.find('\n');
			if (const std::string_view line = rest.substr(0, end);
			    line.find_first_not_of(" \t") != std::string_view::npos)
				(void)remember(state, h, line);
			rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
		}
		h.comments.clear();
	}
}

uint64_t bash_history_number(const shell_state& state) {
	const bash_tables* const tables = state.bash_tables_or_null();
	if (!state.history_recorded())
		return 0;
	if (tables == nullptr || !tables->history.seeded)
		return at_a_prompt(state) ? state.history_event() : 1;
	const bash_history& h = tables->history;
	return h.first + earlier(h);
}

// --- files -----------------------------------------------------------------------------

namespace {

bool read_whole(const char* path, tl::string& out) {
	std::FILE* const in = std::fopen(path, "r");
	if (in == nullptr)
		return false;
	char chunk[4096];
	for (size_t got; !tl::memory_limit::passed() && (got = std::fread(chunk, 1, sizeof chunk, in)) > 0;)
		out.append(chunk, got);
	const bool good = std::ferror(in) == 0 && !tl::memory_limit::passed();
	std::fclose(in);
	return good;
}

[[nodiscard]] bool is_stamp(std::string_view line) noexcept {
	return line.size() > 1 && line[0] == '#' && line[1] >= '0' && line[1] <= '9';
}

// The lines of `path` from the `skip`th on, added to the list. False when it
// cannot be read. `unsaved`: `history -a` is to write them again.
bool read_file(bash_history& h, const char* path, uint64_t skip, bool unsaved = false) {
	tl::string bytes;
	if (!read_whole(path, bytes)) {
		h.file_lines = 0;
		return false;
	}
	const int64_t now = std::time(nullptr);
	uint64_t seen = 0;
	int64_t when = 0;
	bool stamped = false, begun = false;
	for (std::string_view rest = bytes.view(); !rest.empty();) {
		const size_t end = rest.find('\n');
		const std::string_view line = rest.substr(0, end);
		rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
		if (seen++ < skip || line.empty())
			continue;
		if (is_stamp(line)) {
			(void)read_number(line.substr(1), when);
			stamped = true;
			begun = false;
			continue;
		}
		if (h.multi_line_file && begun && stamped) {
			h.lines.back().text.push_back('\n');
			h.lines.back().text.append(line);
			continue;
		}
		bash_history::line one;
		one.text.assign(line);
		one.when = stamped ? when : now;
		one.stamped = stamped;
		one.unsaved = unsaved;
		h.lines.push_back(std::move(one));
		begun = true;
		if (!h.multi_line_file)
			stamped = false;
	}
	h.file_lines = seen;
	return true;
}

// Every line, or those `-a` has not written. The status bash answers with.
int write_file(shell_state& state, bash_history& h, const char* path, bool append) {
	tl::string out;
	std::string_view format;
	const bool stamps = state.lookup("HISTTIMEFORMAT", format);
	uint64_t count = 0;
	for (const bash_history::line& one : h.lines) {
		if (append && !one.unsaved)
			continue;
		if (stamps && one.stamped) {
			char stamp[32];
			std::snprintf(stamp, sizeof stamp, "#%lld\n", static_cast<long long>(one.when));
			out.append(std::string_view{stamp});
			++count;
		}
		out.append(one.text.view());
		out.push_back('\n');
		count += 1 + static_cast<uint64_t>(std::count(one.text.begin(), one.text.end(), '\n'));
	}
	if (append && out.empty())
		return 0;
	const int fd = ::open(path, O_WRONLY | O_CREAT | O_CLOEXEC | (append ? O_APPEND : O_TRUNC), 0600);
	if (fd < 0) {
		report("history: %s: cannot create: %s", path, std::strerror(errno));
		return 1;
	}
	bool good = true;
	for (std::string_view rest = out.view(); good && !rest.empty();) {
		const ssize_t wrote = ::write(fd, rest.data(), rest.size());
		good = wrote > 0 || (wrote < 0 && errno == EINTR);
		if (wrote > 0)
			rest.remove_prefix(static_cast<size_t>(wrote));
	}
	if (!good)
		report("history: %s: %s", path, std::strerror(errno));
	::close(fd);
	if (append)
		for (bash_history::line& one : h.lines)
			one.unsaved = false;
	if (append)
		h.added = 0;
	h.file_lines = append ? h.file_lines + count : count;
	return good ? 0 : 1;
}

} // namespace

void cut_bash_history_file(const shell_state& state, std::string_view limit) {
	int64_t keep = -1;
	const tl::small_string path{history_file(state)};
	if (path.empty() || !read_number(limit, keep) || keep < 0)
		return;
	tl::string bytes;
	if (!read_whole(path.c_str(), bytes))
		return;
	// Back from the end, a time not counted and kept with its line.
	const std::string_view all = bytes.view();
	size_t from = all.size();
	for (int64_t kept = 0; from > 0;) {
		const size_t newline = from >= 2 ? all.rfind('\n', from - 2) : std::string_view::npos;
		const size_t start = newline == std::string_view::npos ? 0 : newline + 1;
		if (!is_stamp(all.substr(start, from - start)) && ++kept > keep)
			break;
		from = start;
	}
	if (from == 0)
		return;
	const int fd = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
	if (fd < 0)
		return;
	(void)!::write(fd, all.data() + from, all.size() - from);
	::close(fd);
}

void load_bash_history(shell_state& state) {
	const tl::small_string path{history_file(state)};
	if (!path.empty())
		(void)read_file(list_of(state), path.c_str(), 0);
}

void save_bash_history(shell_state& state) {
	const tl::small_string path{history_file(state)};
	if (path.empty())
		return;
	bash_history& h = list_of(state);
	// Without histappend bash writes the file anew once $HISTSIZE has taken away
	// some of what was to be added to it.
	const bool append = h.added <= h.lines.size() ||
	                    state.zsh_option_on(static_cast<size_t>(zsh_opt::row("appendhistory")));
	(void)write_file(state, h, path.c_str(), append);
	if (std::string_view limit; state.lookup("HISTFILESIZE", limit))
		cut_bash_history_file(state, limit);
}

// --- `!`: what `history -p` expands ------------------------------------------------------

namespace {

// The words of a line as the shell would split them, near enough: quotes hold
// their blanks, and operators stand alone.
void split_words(std::string_view line, tl::vector<std::string_view>& out) {
	const auto operators = [](char c) { return std::strchr("<>;&|()", c) != nullptr && c != '\0'; };
	for (size_t i = 0; i < line.size();) {
		if (line[i] == ' ' || line[i] == '\t' || line[i] == '\n') {
			++i;
			continue;
		}
		const size_t begin = i;
		if (operators(line[i])) {
			const char first = line[i++];
			while (i < line.size() && operators(line[i]) && first != '(' && first != ')' &&
			       line[i] != '(' && line[i] != ')')
				++i;
		} else {
			char quote = '\0';
			for (; i < line.size(); ++i) {
				const char c = line[i];
				if (c == '\\' && quote != '\'' && i + 1 < line.size())
					++i;
				else if (quote != '\0')
					quote = c == quote ? '\0' : quote;
				else if (c == '\'' || c == '"' || c == '`')
					quote = c;
				else if (c == ' ' || c == '\t' || c == '\n' || operators(c))
					break;
			}
		}
		out.push_back(line.substr(begin, i - begin));
	}
}

void put_single_quoted(tl::string& out, std::string_view text) {
	out.push_back('\'');
	for (const char c : text) {
		if (c == '\'')
			out.append("'\\''");
		else
			out.push_back(c);
	}
	out.push_back('\'');
}

class expansion {
public:
	explicit expansion(const bash_history& h) : _h(h), _count(earlier(h)) {}

	// False when an event, a word or a modifier is not there.
	bool run(std::string_view line, tl::string& out) {
		tl::string rewritten;
		if (line.starts_with('^')) {
			// `^old^new^` is `!!:s^old^new^`.
			rewritten.append("!!:s");
			rewritten.append(line);
			line = rewritten.view();
		}
		char quote = '\0';
		for (size_t i = 0; i < line.size();) {
			const char c = line[i];
			if (c == '\\' && quote != '\'' && i + 1 < line.size()) {
				out.append(line.substr(i, 2));
				i += 2;
				continue;
			}
			if (c == '\'' && quote != '"')
				quote = quote == '\'' ? '\0' : '\'';
			else if (c == '"' && quote != '\'')
				quote = quote == '"' ? '\0' : '"';
			if (c != '!' || quote == '\'' || !begins_event(line, i, quote)) {
				out.push_back(c);
				++i;
				continue;
			}
			++i;
			if (!one_event(line, i, quote, out))
				return false;
		}
		return true;
	}

private:
	static bool begins_event(std::string_view line, size_t i, char quote) noexcept {
		if (i + 1 >= line.size() || std::strchr(" \t\n\r=(", line[i + 1]) != nullptr ||
		    (quote == '"' && line[i + 1] == '"'))
			return false;
		// `$!`, `${!name}` and `[!a]` are the shell's.
		return i == 0 || (line[i - 1] != '$' && line[i - 1] != '[' &&
		                  !(line[i - 1] == '{' && i >= 2 && line[i - 2] == '$'));
	}

	static size_t digits(std::string_view line, size_t i, size_t& value) noexcept {
		const lesh::digit_run run = lesh::scan_digits(line.substr(std::min(i, line.size())), 10, 1u << 30);
		value = static_cast<size_t>(run.value);
		return run.consumed;
	}

	bool find_event(std::string_view line, size_t& i, char quote, const tl::string& so_far,
	                std::string_view& event) {
		const auto at = [&](size_t index) {
			if (index >= _count)
				return false;
			event = _h.lines[index].text.view();
			return true;
		};
		if (line[i] == '!')
			return ++i, _count != 0 && at(_count - 1);
		if (line[i] == '#')
			return ++i, event = so_far.view(), true;
		if (std::strchr(":^$*%", line[i]) != nullptr)
			return _count != 0 && at(_count - 1);
		size_t number = 0;
		const bool back = line[i] == '-';
		if (const size_t length = digits(line, i + (back ? 1 : 0), number); length != 0) {
			i += length + (back ? 1 : 0);
			if (back)
				return number != 0 && number <= _count && at(_count - number);
			return number >= _h.first && at(number - _h.first);
		}
		const bool within = line[i] == '?';
		if (within)
			++i;
		const size_t begin = i;
		while (i < line.size() && line[i] != '\n' &&
		       (within ? line[i] != '?'
		               : std::strchr(" \t:^$*%;&()|<>", line[i]) == nullptr &&
		                     !(quote == '"' && line[i] == '"')))
			++i;
		const std::string_view text = line.substr(begin, i - begin);
		if (within && i < line.size())
			++i;
		if (text.empty())
			return false;
		for (size_t k = _count; k-- > 0;) {
			const std::string_view one = _h.lines[k].text.view();
			if (within ? one.find(text) != std::string_view::npos : one.starts_with(text)) {
				if (within)
					_sought = text;
				return at(k);
			}
		}
		return false;
	}

	bool one_event(std::string_view line, size_t& i, char quote, tl::string& out) {
		std::string_view event;
		const tl::string so_far{out.view()};
		if (!find_event(line, i, quote, so_far, event))
			return false;
		tl::vector<std::string_view> words;
		split_words(event, words);
		tl::string text{event};
		bool chosen = false;
		// Which words: after a colon, or at once for `^ $ * % -`.
		const auto designates = [](char c) {
			return (c >= '0' && c <= '9') || std::strchr("^$*%-", c) != nullptr;
		};
		if (i < line.size() &&
		    ((line[i] == ':' && i + 1 < line.size() && designates(line[i + 1])) ||
		     std::strchr("^$*%", line[i]) != nullptr)) {
			if (line[i] == ':')
				++i;
			if (!choose_words(line, i, words, text))
				return false;
			chosen = true;
		}
		while (i + 1 < line.size() && line[i] == ':')
			if (!modify(line, ++i, chosen, text))
				return false;
		out.append(text.view());
		return true;
	}

	bool choose_words(std::string_view line, size_t& i, const tl::vector<std::string_view>& words,
	                  tl::string& text) const {
		const size_t last = words.empty() ? 0 : words.size() - 1;
		size_t from = 0, to = 0;
		const auto one = [&](size_t& value) {
			if (i < line.size() && line[i] == '^')
				return ++i, value = 1, true;
			if (i < line.size() && line[i] == '$')
				return ++i, value = last, true;
			const size_t length = digits(line, i, value);
			i += length;
			return length != 0;
		};
		text.clear();
		if (line[i] == '%') {
			++i;
			for (const std::string_view word : words)
				if (!_sought.empty() && word.find(_sought) != std::string_view::npos) {
					text.assign(word);
					break;
				}
			return true;
		}
		if (line[i] == '*') {
			++i;
			from = 1;
			to = last;
			if (last == 0)
				return true;
		} else {
			if (line[i] != '-' && !one(from))
				return false;
			to = from;
			if (i < line.size() && line[i] == '*') {
				++i;
				to = last;
				if (from == last + 1)
					return true;
			} else if (i < line.size() && line[i] == '-') {
				++i;
				if (!one(to))
					to = last == 0 ? 0 : last - 1;
			}
		}
		if (words.empty() || from > to || to > last)
			return false;
		for (size_t k = from; k <= to; ++k) {
			if (k != from)
				text.push_back(' ');
			text.append(words[k]);
		}
		return true;
	}

	bool modify(std::string_view line, size_t& i, bool, tl::string& text) {
		bool everywhere = false, each_word = false;
		while (i < line.size() && (line[i] == 'g' || line[i] == 'a' || line[i] == 'G')) {
			(line[i] == 'G' ? each_word : everywhere) = true;
			++i;
		}
		if (i >= line.size())
			return false;
		const char letter = line[i++];
		const std::string_view had = text.view();
		tl::string made;
		switch (letter) {
			case 'h':
			case 't': {
				const size_t slash = had.rfind('/');
				if (slash == std::string_view::npos)
					return true;
				made.assign(letter == 'h' ? had.substr(0, slash) : had.substr(slash + 1));
				break;
			}
			case 'r':
			case 'e': {
				const size_t dot = had.rfind('.');
				if (dot == std::string_view::npos)
					return true;
				made.assign(letter == 'r' ? had.substr(0, dot) : had.substr(dot));
				break;
			}
			case 'p': return true;
			case 'q': put_single_quoted(made, had); break;
			case 'x': {
				for (size_t at = 0; at < had.size();) {
					const size_t end = std::min(had.find_first_of(" \t\n", at), had.size());
					if (end != at)
						put_single_quoted(made, had.substr(at, end - at));
					if (end < had.size())
						made.push_back(had[end]);
					at = end + 1;
				}
				break;
			}
			case 's':
			case '&':
				if (letter == 's' && !read_substitution(line, i))
					return false;
				if (_from.empty())
					return false;
				return substitute(text, everywhere, each_word);
			default: return false;
		}
		text = std::move(made);
		return true;
	}

	// `s/old/new/`, with any byte for `/` and the last one left out at will.
	bool read_substitution(std::string_view line, size_t& i) {
		if (i >= line.size())
			return false;
		const char mark = line[i++];
		tl::string from, to;
		for (tl::string* const part : {&from, &to}) {
			for (; i < line.size() && line[i] != mark; ++i) {
				if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == mark)
					++i;
				else if (part == &to && line[i] == '&') {
					part->append(from.view());
					continue;
				} else if (part == &to && line[i] == '\\' && i + 1 < line.size() && line[i + 1] == '&') {
					++i;
				}
				part->push_back(line[i]);
			}
			if (i < line.size())
				++i;
		}
		if (!from.empty())
			_from = std::move(from);
		else if (_from.empty())
			_from.assign(_sought);
		_to = std::move(to);
		return true;
	}

	bool substitute(tl::string& text, bool everywhere, bool each_word) const {
		const std::string_view had = text.view();
		tl::string made;
		bool found = false;
		size_t at = 0;
		while (at < had.size()) {
			const size_t hit = had.find(_from.view(), at);
			if (hit == std::string_view::npos)
				break;
			found = true;
			made.append(had.substr(at, hit - at));
			made.append(_to.view());
			at = hit + _from.size();
			if (each_word) {
				const size_t end = std::min(had.find_first_of(" \t\n", at), had.size());
				made.append(had.substr(at, end - at));
				at = end;
			} else if (!everywhere) {
				break;
			}
		}
		if (!found)
			return false;
		made.append(had.substr(std::min(at, had.size())));
		text = std::move(made);
		return true;
	}

	const bash_history& _h;
	size_t _count;
	std::string_view _sought{};
	tl::string _from, _to;
};

// --- history --------------------------------------------------------------------------------

void list_lines(shell_state& state, const bash_history& h, size_t from) {
	std::string_view format;
	const bool times = state.lookup("HISTTIMEFORMAT", format) && !format.empty();
	output_sink out{state.captured_output()};
	tl::string when;
	for (size_t i = from; i < h.lines.size(); ++i) {
		char number[32];
		std::snprintf(number, sizeof number, "%5llu  ", static_cast<unsigned long long>(h.first + i));
		out.put(std::string_view{number});
		if (times) {
			if (h.lines[i].when != 0)
				put_strftime(state, format, static_cast<std::time_t>(h.lines[i].when), when);
			else
				when.assign("??");
			out.put(when.view());
		}
		out.put(h.lines[i].text.view());
		out.put('\n');
	}
}

// `history -d`: one position or a range, negative ones from the end.
int remove_lines(bash_history& h, const char* text) {
	const std::string_view all{text};
	const auto position = [&](std::string_view one, size_t& index) {
		int64_t number = 0;
		if (!read_number(one, number)) {
			report("history: %.*s: invalid number", static_cast<int>(all.size()), all.data());
			return false;
		}
		const auto count = static_cast<int64_t>(h.lines.size());
		const int64_t at = number < 0 ? count + number : number - static_cast<int64_t>(h.first);
		if (number == 0 || at < 0 || at >= count) {
			report("history: %.*s: history position out of range", static_cast<int>(one.size()),
			       one.data());
			return false;
		}
		index = static_cast<size_t>(at);
		return true;
	};
	const size_t dash = all.size() > 1 ? all.find('-', 1) : std::string_view::npos;
	size_t from = 0, to = 0;
	if (dash == std::string_view::npos) {
		if (!position(all, from))
			return 1;
		to = from;
	} else if (!position(all.substr(0, dash), from) || !position(all.substr(dash + 1), to) || from > to) {
		return 1;
	}
	if (to + 1 == h.lines.size())
		h.current = false;
	h.lines.erase(h.lines.begin() + static_cast<ptrdiff_t>(from),
	              h.lines.begin() + static_cast<ptrdiff_t>(to + 1));
	return 0;
}

} // namespace

builtin_result builtin_history(shell_state& state, char** argv) {
	if (state.current_emulation().shell != emulation::bash) {
		// zsh's is `fc -l`, which runs nothing.
		const int status = run_zsh_fc(state, argv, nullptr, nullptr);
		return {status, control_flow::normal, status, failure_kind::operational};
	}
	bool clears = false, stores = false, expands = false;
	const char* position = nullptr;
	char file = '\0';
	bool files_mixed = false;
	char** at = argv + 1;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		if (std::strcmp(*at, "--") == 0) {
			++at;
			break;
		}
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			switch (*c) {
				case 'c': clears = true; continue;
				case 's': stores = true; continue;
				case 'p': expands = true; continue;
				case 'a':
				case 'n':
				case 'r':
				case 'w':
					files_mixed = files_mixed || (file != '\0' && file != *c);
					file = *c;
					continue;
				case 'd':
					position = c[1] != '\0' ? c + 1 : *++at;
					if (position == nullptr) {
						report("history: -d: option requires an argument");
						std::fputs(kUsage, stderr);
						return {2};
					}
					break;
				default:
					report("history: -%c: invalid option", *c);
					std::fputs(kUsage, stderr);
					return {2};
			}
			break;
		}
	}
	if (files_mixed) {
		report("history: cannot use more than one of -anrw");
		return failed();
	}
	if (file != '\0' && !clears && !stores && !expands && position == nullptr) {
		const tl::small_string path{*at != nullptr ? std::string_view{*at} : history_file(state)};
		if (path.empty()) {
			// lesh's own history is shared between sessions already, which is what
			// `history -a; history -n` before every prompt asks for.
			if (at_a_prompt(state))
				return {0};
			report("history: HISTFILE: parameter null or not set");
			return state.interactive() ? builtin_result{0} : failed();
		}
		bash_history& h = list_of(state);
		if (file == 'a' || file == 'w')
			return write_file(state, h, path.c_str(), file == 'a') == 0 ? builtin_result{0} : failed();
		// Without histappend bash counts what `-n` read among its own lines.
		const bool own = file == 'n' && !state.zsh_option_on(static_cast<size_t>(
											zsh_opt::row("appendhistory")));
		const bool good = read_file(h, path.c_str(), file == 'n' ? h.file_lines : 0, own);
		h.current = false;  // what it read comes behind the line that asked
		apply_limit(state, h);
		return good ? builtin_result{0} : failed();
	}
	bash_history& h = list_of(state);
	if (clears) {
		h.lines.clear();
		h.first = 1;
		h.current = false;
	}
	if (stores || expands) {
		// The line that asks is not one of the history it asks for.
		if (*at != nullptr && std::exchange(h.current, false))
			h.lines.pop_back();
		if (stores && *at != nullptr) {
			tl::string joined;
			for (char** word = at; *word != nullptr; ++word) {
				if (word != at)
					joined.push_back(' ');
				joined.append(std::string_view{*word});
			}
			if (history_console* const console = state.history(); console != nullptr && at_a_prompt(state))
				console->replace_current(joined.view());
			add_line(h, joined.view(), true);
			apply_limit(state, h);
			return {0};
		}
		int status = 0;
		output_sink out{state.captured_output()};
		for (; expands && *at != nullptr; ++at) {
			tl::string text;
			if (expansion{h}.run(*at, text)) {
				out.put(text.view());
				out.put('\n');
			} else {
				report("history: %s: history expansion failed", *at);
				status = 1;
			}
		}
		return {status, control_flow::normal, 1, failure_kind::operational};
	}
	if (position != nullptr && !clears)
		return remove_lines(h, position) == 0 ? builtin_result{0} : failed();
	if (clears)
		return {0};
	size_t from = 0;
	if (*at != nullptr) {
		int64_t count = 0;
		if (!read_number(*at, count)) {
			report("history: %s: numeric argument required", *at);
			return {2};
		}
		if (at[1] != nullptr) {
			report("history: too many arguments");
			return kDiscards;
		}
		const auto shown = static_cast<size_t>(count < 0 ? -count : count);
		from = shown < h.lines.size() ? h.lines.size() - shown : 0;
	}
	list_lines(state, h, from);
	return {0};
}

// --- fc ---------------------------------------------------------------------------------------

namespace {

// `text` with every `old` a `new`.
tl::string replaced(std::string_view text, std::string_view old_new) {
	const size_t equals = old_new.find('=');
	const std::string_view from = old_new.substr(0, equals), to = old_new.substr(equals + 1);
	tl::string out;
	size_t at = 0;
	for (size_t hit; !from.empty() && (hit = text.find(from, at)) != std::string_view::npos;
	     at = hit + from.size()) {
		out.append(text.substr(at, hit - at));
		out.append(to);
	}
	out.append(text.substr(at));
	return out;
}

// The line an operand of `fc` names, or npos. `count` lines are there for it.
size_t find_line(const bash_history& h, std::string_view text, size_t count, bool first) {
	constexpr size_t none = static_cast<size_t>(-1);
	int64_t number = 0;
	if (count == 0)
		return none;
	if (!read_number(text, number)) {
		for (size_t i = count; i-- > 0;)
			if (h.lines[i].text.view().starts_with(text))
				return i;
		return none;
	}
	if (number == 0)
		return count - 1;
	if (number < 0)
		return static_cast<uint64_t>(-number) > count ? 0 : count - static_cast<size_t>(-number);
	if (static_cast<uint64_t>(number) < h.first)
		return 0;
	const auto at = static_cast<size_t>(static_cast<uint64_t>(number) - h.first);
	// Past the end a range begins at the start and ends at the end.
	return at < count ? at : first ? 0 : count - 1;
}

// Says what is about to run, and runs it as the command that was typed.
int run_again(std::string_view command, source_runner run, void* self) {
	std::fwrite(command.data(), 1, command.size(), stderr);
	if (!command.ends_with('\n'))
		std::fputc('\n', stderr);
	std::fflush(stderr);
	return run(self, command);
}

} // namespace

int run_bash_fc(shell_state& state, char** argv, source_runner run, void* self) {
	bool lists = false, numbers = true, backwards = false, repeats = false;
	std::string_view editor;
	static constexpr char usage[] =
		"fc: usage: fc [-e ename] [-lnr] [first] [last] or fc -s [pat=rep] [command]\n";
	char** at = argv + 1;
	for (; *at != nullptr && (*at)[0] == '-' && (*at)[1] != '\0'; ++at) {
		if (std::strcmp(*at, "--") == 0) {
			++at;
			break;
		}
		if ((*at)[1] >= '0' && (*at)[1] <= '9')
			break;
		for (const char* c = *at + 1; *c != '\0'; ++c) {
			if (*c == 'l') {
				lists = true;
			} else if (*c == 'n') {
				numbers = false;
			} else if (*c == 'r') {
				backwards = true;
			} else if (*c == 's') {
				repeats = true;
			} else if (*c == 'e') {
				const char* const name = c[1] != '\0' ? c + 1 : *++at;
				if (name == nullptr) {
					report("fc: -e: option requires an argument");
					std::fputs(usage, stderr);
					return 2;
				}
				editor = name;
				break;
			} else {
				report("fc: -%c: invalid option", *c);
				std::fputs(usage, stderr);
				return 2;
			}
		}
	}
	bash_history& h = list_of(state);
	constexpr size_t none = static_cast<size_t>(-1);
	const bool typed = at_a_prompt(state);

	if (repeats || editor == "-") {
		std::string_view old_new;
		if (*at != nullptr && std::strchr(*at, '=') != nullptr)
			old_new = *at++;
		const size_t count = earlier(h);
		const size_t line = *at == nullptr ? (count == 0 ? none : count - 1)
		                                   : find_line(h, *at, count, false);
		if (line == none) {
			report("fc: no command found");
			return 1;
		}
		const tl::string command = old_new.empty() ? tl::string{h.lines[line].text.view()}
		                                           : replaced(h.lines[line].text.view(), old_new);
		// It takes the place of the `fc` in the history: of the last line.
		h.lines.pop_back();
		h.current = false;
		add_line(h, command.view(), true);
		if (history_console* const console = state.history(); console != nullptr && typed)
			console->replace_current(command.view());
		return run_again(command.view(), run, self);
	}

	// Without recording, bash takes the last line for the `fc` that edits.
	if (!lists && !h.lines.empty()) {
		h.lines.pop_back();
		h.current = false;
	}
	const size_t count = earlier(h);
	if (count == 0)
		return 0;
	size_t first = 0, last = 0;
	if (*at == nullptr) {
		last = count - 1;
		first = !lists ? last : count > 16 ? count - 16 : 0;
	} else {
		first = find_line(h, at[0], count, true);
		last = at[1] != nullptr ? find_line(h, at[1], count, false)
		       : lists          ? count - 1
		                        : first;
	}
	if (first == none || last == none) {
		report("fc: no command found");
		return 1;
	}
	if (first > last) {
		std::swap(first, last);
		backwards = true;
	}

	if (lists) {
		output_sink out{state.captured_output()};
		for (size_t k = 0; k <= last - first; ++k) {
			const size_t line = backwards ? last - k : first + k;
			if (numbers) {
				char number[32];
				std::snprintf(number, sizeof number, "%llu",
				              static_cast<unsigned long long>(h.first + line));
				out.put(std::string_view{number});
			}
			out.put("\t ");
			out.put(h.lines[line].text.view());
			out.put('\n');
		}
		return 0;
	}

	tl::string text;
	for (size_t k = 0; k <= last - first; ++k) {
		text.append(h.lines[backwards ? last - k : first + k].text.view());
		text.push_back('\n');
	}
	tl::string edited;
	if (const int status = edit_for_fc(state, editor, text, edited, run, self); status != 0)
		return status;
	const std::string_view result = edited.view();
	if (result.find_first_not_of(" \t\n") == std::string_view::npos)
		return 0;
	for (std::string_view rest = result; !rest.empty();) {
		const size_t end = rest.find('\n');
		if (end != 0)
			add_line(h, rest.substr(0, end), true);
		rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
	}
	if (history_console* const console = state.history(); console != nullptr && typed)
		console->replace_current(result.ends_with('\n') ? result.substr(0, result.size() - 1) : result);
	return run_again(result, run, self);
}

} // namespace lesh::runtime
