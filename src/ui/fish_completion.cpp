#include "ui/fish_completion.h"

#include "substrate/read_file.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstdlib>
#include <span>
#include <string_view>
#include <type_traits>

namespace lesh::ui {
namespace {

// --- fish's word grammar, as much of it as a `complete` line uses -----------
//
// One pass over the source, words appended to `arena` as (at, length) pairs in
// `bounds`, and a callback at the end of every command (a newline or a `;`
// outside quotes). Quotes are removed; outside quotes a backslash escapes the
// next byte, and `\n`, `\t` and friends decode as fish decodes them. A `#` that
// begins a word runs to the end of the line. Nothing is expanded.

[[nodiscard]] char decode_escape(char c) noexcept {
	switch (c) {
		case 'n': return '\n';
		case 't': return '\t';
		case 'r': return '\r';
		case 'a': return '\a';
		case 'b': return '\b';
		case 'f': return '\f';
		case 'v': return '\v';
		case 'e': return '\x1b';
		default: return c;
	}
}

template <typename EachCommand>
void tokenize(std::string_view source, tl::small_string& arena, tl::vector<std::uint32_t>& bounds,
              bool split_commands, EachCommand&& each_command) {
	enum class quoting : std::uint8_t { none, single, dbl };
	quoting q = quoting::none;
	bool in_word = false;
	std::uint32_t word_at = 0;
	const auto end_word = [&] {
		if (!in_word)
			return;
		bounds.push_back(word_at);
		bounds.push_back(static_cast<std::uint32_t>(arena.size()) - word_at);
		in_word = false;
	};
	const auto begin_word = [&] {
		if (in_word)
			return;
		in_word = true;
		word_at = static_cast<std::uint32_t>(arena.size());
	};
	// Where the command being read began, for a caller that wants its text.
	std::size_t command_at = 0;
	const auto end_command_at = [&](std::size_t end) {
		end_word();
		if (!bounds.empty()) {
			if constexpr (std::is_invocable_v<EachCommand, std::size_t, std::size_t>)
				each_command(command_at, end);
			else
				each_command();
		}
		arena.clear();
		bounds.clear();
		command_at = end + 1;
	};
	std::size_t i = 0;
	const auto end_command = [&] { end_command_at(i); };
	for (; i < source.size(); ++i) {
		const char c = source[i];
		const bool more = i + 1 < source.size();
		if (q == quoting::single) {
			if (c == '\\' && more && (source[i + 1] == '\\' || source[i + 1] == '\''))
				arena.push_back(source[++i]);
			else if (c == '\'')
				q = quoting::none;
			else
				arena.push_back(c);
			continue;
		}
		if (q == quoting::dbl) {
			if (c == '\\' && more) {
				const char next = source[i + 1];
				if (next == '\n') {
					++i;
					continue;
				}
				if (next == '"' || next == '\\' || next == '$') {
					arena.push_back(next);
					++i;
					continue;
				}
				arena.push_back(c);
			} else if (c == '"') {
				q = quoting::none;
			} else {
				arena.push_back(c);
			}
			continue;
		}
		switch (c) {
			case '\\':
				if (!more)
					break;
				if (source[i + 1] == '\n') {  // a continuation
					++i;
					break;
				}
				begin_word();
				arena.push_back(decode_escape(source[++i]));
				break;
			case '\'':
				begin_word();
				q = quoting::single;
				break;
			case '"':
				begin_word();
				q = quoting::dbl;
				break;
			case ' ':
			case '\t':
			case '\r':
				end_word();
				break;
			case '\n':
			case ';':
				if (split_commands)
					end_command();
				else
					end_word();
				break;
			case '#':
				if (!in_word) {
					while (i + 1 < source.size() && source[i + 1] != '\n')
						++i;
					break;
				}
				arena.push_back(c);
				break;
			default:
				begin_word();
				arena.push_back(c);
				break;
		}
	}
	end_command_at(source.size());
}

// The flags of `complete` that take a value, short and long.
[[nodiscard]] bool short_takes_value(char c) noexcept {
	switch (c) {
		case 'c': case 's': case 'l': case 'o': case 'a': case 'd': case 'n': case 'w': case 'p':
			return true;
		default:
			return false;
	}
}

[[nodiscard]] char long_flag(std::string_view name) noexcept {
	if (name == "command") return 'c';
	if (name == "short-option") return 's';
	if (name == "long-option") return 'l';
	if (name == "old-option") return 'o';
	if (name == "arguments") return 'a';
	if (name == "description") return 'd';
	if (name == "condition") return 'n';
	if (name == "wraps") return 'w';
	if (name == "path") return 'p';
	if (name == "no-files") return 'f';
	if (name == "force-files") return 'F';
	if (name == "require-parameter") return 'r';
	if (name == "exclusive") return 'x';
	if (name == "keep-order") return 'k';
	if (name == "erase") return 'e';
	return '\0';
}

// One `complete` invocation, its flags gathered.
struct invocation {
	tl::vector<std::string_view> commands;
	tl::vector<std::string_view> conditions;
	std::string_view short_name, long_name, old_name, description, arguments;
	bool has_arguments = false;
	bool erase = false;
	bool path = false;
	bool no_files = false;
	bool require = false;
	bool exclusive = false;

	void clear() noexcept {
		commands.clear();
		conditions.clear();
		short_name = long_name = old_name = description = arguments = {};
		has_arguments = erase = path = no_files = require = exclusive = false;
	}
};

void read_invocation(std::span<const std::string_view> words, invocation& out) {
	const auto take = [&](char flag, std::string_view value) {
		switch (flag) {
			case 'c': out.commands.push_back(value); break;
			case 's': if (out.short_name.empty()) out.short_name = value; break;
			case 'l': if (out.long_name.empty()) out.long_name = value; break;
			case 'o': if (out.old_name.empty()) out.old_name = value; break;
			case 'a': out.arguments = value; out.has_arguments = true; break;
			case 'd': out.description = value; break;
			case 'n': out.conditions.push_back(value); break;
			case 'p': out.path = true; break;
			default: break;
		}
	};
	const auto set = [&](char flag) {
		switch (flag) {
			case 'f': out.no_files = true; break;
			case 'r': out.require = true; break;
			case 'x': out.exclusive = true; break;
			case 'e': out.erase = true; break;
			default: break;
		}
	};
	for (std::size_t i = 1; i < words.size(); ++i) {
		const std::string_view w = words[i];
		const bool next = i + 1 < words.size();
		if (w.size() > 2 && w[0] == '-' && w[1] == '-') {
			std::string_view name = w.substr(2);
			std::string_view value;
			bool inline_value = false;
			if (const std::size_t eq = name.find('='); eq != std::string_view::npos) {
				value = name.substr(eq + 1);
				name = name.substr(0, eq);
				inline_value = true;
			}
			const char flag = long_flag(name);
			if (short_takes_value(flag)) {
				if (!inline_value && next)
					value = words[++i];
				take(flag, value);
			} else {
				set(flag);
			}
			continue;
		}
		if (w.size() > 1 && w[0] == '-') {
			for (std::size_t j = 1; j < w.size(); ++j) {
				const char flag = w[j];
				if (short_takes_value(flag)) {
					if (j + 1 < w.size())
						take(flag, w.substr(j + 1));
					else if (next)
						take(flag, words[++i]);
					break;
				}
				set(flag);
			}
			continue;
		}
		// fish's positional form: `complete CMD ...`.
		out.commands.push_back(w);
	}
}

[[nodiscard]] bool starts_with(std::string_view text, std::string_view head) noexcept {
	return text.size() >= head.size() && text.substr(0, head.size()) == head;
}
[[nodiscard]] bool ends_with(std::string_view text, std::string_view tail) noexcept {
	return text.size() >= tail.size() && text.substr(text.size() - tail.size()) == tail;
}

// `__fish_<x><tail>`, `<x>` being the file's own prefix: clap's and most
// hand-written files' helpers are named so.
[[nodiscard]] bool fish_helper(std::string_view name, std::string_view tail) noexcept {
	return name.size() > 7 + tail.size() && starts_with(name, "__fish_") && ends_with(name, tail);
}

// A word that needs fish to mean anything: a command substitution, a variable.
[[nodiscard]] bool needs_fish(std::string_view word) noexcept {
	return word.find_first_of("($") != std::string_view::npos;
}

// fish's helpers an `-a` list calls, and the named sources that list the same
// things without running anything (#407 phase 5). `first`: the first operand
// only - `(__fish_complete_subcommand)` is the command a wrapper runs, and
// the words after it are that command's.
//
// NOT HERE, for want of a source that needs nothing new: users, groups and
// pids (`__fish_complete_users`, `_groups`, `_pids`, `__fish_print_users`:
// listing them takes imports lesh does not link), tags
// (`__fish_git_tags`: no source lists them), remote branches without their
// remote (`__fish_git_unique_remote_branches`), `user@host`, interfaces, and
// every helper a file defines for itself.
struct fish_helper_row {
	std::string_view name;
	spec::sources from = 0;
	bool first = false;
};
constexpr fish_helper_row kFishHelpers[] = {
	{"__fish_complete_directories", spec::directory},
	{"__fish_complete_path", spec::file},
	{"__fish_complete_suffix", spec::file},
	{"__fish_complete_command", spec::command},
	{"__fish_complete_subcommand", spec::command, true},
	{"__fish_print_hostnames", spec::host},
	{"__fish_complete_signals", spec::signal},
	{"__fish_git_branches", spec::branch | spec::remote_branch},
	{"__fish_git_local_branches", spec::branch},
	{"__fish_git_remote_branches", spec::remote_branch},
	{"__fish_git_remotes", spec::remote},
};

[[nodiscard]] bool is_blank(char c) noexcept { return c == ' ' || c == '\t' || c == '\n'; }

[[nodiscard]] bool is_name_byte(char c) noexcept {
	return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

[[nodiscard]] bool block_opener(std::string_view head) noexcept {
	return head == "function" || head == "for" || head == "while" || head == "if" || head == "switch"
	       || head == "begin";
}

// ---------------------------------------------------------------------------
// A file into the spec
// ---------------------------------------------------------------------------

using node_id = spec::builder::node_id;

class fish_compiler {
public:
	fish_compiler(std::string_view command, std::string_view source, fish_features features,
	              fish_coverage& coverage)
		: _command(command), _source(source), _features(features),
		  _conditions((features & fish_conditions) != 0),
		  _coverage(&coverage), _b(command) {
		_nodes.push_back(node{});
	}

	// One command of the file, its words unquoted: a `complete` is read, a
	// `set` of literal words at the top level remembered, a block counted. A
	// top-level `for` over literal words is kept whole and read at its `end`,
	// once per word; a top-level function's body is kept as it is read, for a
	// condition that calls it.
	void statement(std::span<const std::string_view> words) {
		if (_looping) {
			capture(words);
			return;
		}
		const std::string_view head = words[0];
		if (_depth == 0 && head == "for" && (_features & fish_loops) != 0 && _conditions
		    && loop_header(words)) {
			_looping = true;
			_loop_depth = 0;
			return;
		}
		if (_function_open && _depth == 1 && head != "end")
			keep_function_statement(words);
		if (block_opener(head)) {
			if (_depth == 0 && head == "function"
			    && (_features & (fish_functions | fish_option_presence)) != 0 && _conditions)
				open_function(words);
			++_depth;
			return;
		}
		if (head == "end") {
			if (_depth != 0)
				--_depth;
			if (_depth == 0 && _function_open)
				close_function();
			return;
		}
		if (head == "set") {
			// A loop's own body is the top level once per word.
			if ((_depth == 0 || (_depth == 1 && _expanding)) && _conditions)
				set(words);
			return;
		}
		if (head != "complete")
			return;
		++_coverage->lines;
		if (_expanding)
			++_coverage->looped;
		line(words);
	}

	// A `for` the file never closed: its body read as it was before - the
	// statements of a block that never ends.
	void flush() {
		if (!_looping)
			return;
		_looping = false;
		_depth = 1;
		for (std::size_t i = 0; i + 1 < _loop_body.size(); i += 2)
			reread(std::string_view{_source.data() + _loop_body[i], _loop_body[i + 1]});
	}

	// Where the statement being read is in the file, for a loop that keeps it.
	void at_source(std::size_t begin, std::size_t end) noexcept {
		_statement_begin = static_cast<std::uint32_t>(begin);
		_statement_end = static_cast<std::uint32_t>(end);
	}

	// --- loops --------------------------------------------------------------

	// `for NAME in WORDS`: true when every word is literal or a remembered
	// `$NAME` of literal words, and there is at least one; the words kept.
	bool loop_header(std::span<const std::string_view> words) {
		if (words.size() < 4 || words[2] != "in" || words[1].empty())
			return false;
		for (const char c : words[1])
			if (!is_name_byte(c))
				return false;
		_loop_values.clear();
		for (std::size_t i = 3; i < words.size(); ++i) {
			const int spliced = each_value(words[i], [&](spec::text value) {
				// Split at its spaces, as a variable's value is everywhere here.
				const std::string_view text = view(value);
				std::uint32_t at = 0;
				while (at < value.length) {
					const std::size_t space = text.find(' ', at);
					const auto end = static_cast<std::uint32_t>(
						space == std::string_view::npos ? text.size() : space);
					if (end > at)
						_loop_values.push_back(spec::text{value.at + at, end - at});
					at = end + 1;
				}
				return false;
			});
			if (spliced < 0)
				return false;
			if (spliced == 0)
				_loop_values.push_back(keep(words[i]));
		}
		if (_loop_values.empty() || _loop_values.size() > kMostLoopWords)
			return false;
		_loop_variable = keep(words[1]);
		_loop_body.clear();
		return true;
	}

	// A statement of the loop's body: where it is in the file. The body is
	// read again from there, once per word.
	void capture(std::span<const std::string_view> words) {
		const std::string_view head = words[0];
		if (head == "end") {
			if (_loop_depth == 0) {
				expand_loop();
				return;
			}
			--_loop_depth;
		} else if (block_opener(head)) {
			++_loop_depth;
		}
		_loop_body.push_back(_statement_begin);
		_loop_body.push_back(_statement_end - _statement_begin);
	}

	// The body once per word, `$NAME` written in. The first time counts in
	// the coverage, the others in a scratch one: a line of the file is one
	// line however many words it is read for.
	void expand_loop() {
		_looping = false;
		fish_coverage* const real = _coverage;
		fish_coverage scratch;
		_expanding = true;
		// Copies: the body keeps text of its own, which may move `_strings`.
		_loop_name.assign(view(_loop_variable));
		for (std::size_t k = 0; k < _loop_values.size(); ++k) {
			_coverage = k == 0 ? real : &scratch;
			_memo_valid = false;
			_loop_word.assign(view(_loop_values[k]));
			_depth = 1;
			for (std::size_t i = 0; i + 1 < _loop_body.size(); i += 2) {
				substitute(std::string_view{_source.data() + _loop_body[i], _loop_body[i + 1]});
				reread(_substituted);
			}
			_depth = 0;
		}
		_expanding = false;
		_coverage = real;
		_memo_valid = false;
	}

	// `text` - one statement of the file - with every `$NAME` of the loop
	// that fish would expand written as the word: outside single quotes, not
	// escaped, not `$NAME[...]` nor a longer name. Into `_substituted`.
	void substitute(std::string_view text) {
		_substituted.clear();
		const std::string_view name = _loop_name;
		char quote = 0;
		for (std::size_t c = 0; c < text.size(); ++c) {
			const char one = text[c];
			// A pair as it is: `\$` is no expansion, and `\'` ends no quote.
			if (one == '\\' && c + 1 < text.size()) {
				_substituted.push_back(one);
				_substituted.push_back(text[++c]);
				continue;
			}
			if (quote == 0 && (one == '\'' || one == '"'))
				quote = one;
			else if (quote != 0 && one == quote)
				quote = 0;
			const std::size_t after = c + 1 + name.size();
			if (one == '$' && quote != '\'' && text.substr(c + 1, name.size()) == name
			    && (after >= text.size() || (!is_name_byte(text[after]) && text[after] != '['))) {
				// The word as one word, whatever it holds.
				for (const char w : std::string_view{_loop_word}) {
					if ((quote == '"' && (w == '"' || w == '\\' || w == '$'))
					    || (quote == 0 && !is_name_byte(w) && w != '-' && w != '.' && w != '/'
					        && w != ':' && w != ',' && w != '+' && w != '=' && w != '@'))
						_substituted.push_back('\\');
					_substituted.push_back(w);
				}
				c = after - 1;
				continue;
			}
			_substituted.push_back(one);
		}
	}

	// One statement's text, tokenized again and read at the current depth.
	void reread(std::string_view text) {
		_loop_arena.clear();
		_loop_bounds.clear();
		tokenize(text, _loop_arena, _loop_bounds, true, [&] {
			_loop_words.clear();
			for (std::size_t i = 0; i + 1 < _loop_bounds.size(); i += 2)
				_loop_words.push_back(
					std::string_view{_loop_arena.data() + _loop_bounds[i], _loop_bounds[i + 1]});
			if (!_loop_words.empty())
				statement(std::span<const std::string_view>{_loop_words.data(), _loop_words.size()});
		});
	}

	// --- statements kept: a function's ----------------------------------------

	// Copies `words`, as the tokenizer's arena is reused; returns its index.
	std::uint32_t keep_statement(std::span<const std::string_view> words) {
		const auto id = static_cast<std::uint32_t>(_statements.size());
		_statements.push_back(statement_run{static_cast<std::uint32_t>(_captured_words.size()),
		                                    static_cast<std::uint32_t>(words.size())});
		for (const std::string_view w : words) {
			_captured_words.push_back(spec::text{static_cast<std::uint32_t>(_captured_text.size()),
			                                     static_cast<std::uint32_t>(w.size())});
			_captured_text.append(w);
		}
		return id;
	}

	// Statement `i` as views, built in `into`.
	std::span<const std::string_view> captured(std::uint32_t i, tl::vector<std::string_view>& into) const {
		into.clear();
		const statement_run run = _statements[i];
		for (std::uint32_t w = run.first; w < run.first + run.count; ++w)
			into.push_back(std::string_view{_captured_text.data() + _captured_words[w].at,
			                                _captured_words[w].length});
		return {into.data(), into.size()};
	}

	// --- functions ------------------------------------------------------------

	void open_function(std::span<const std::string_view> words) {
		_function_open = false;
		if (words.size() < 2 || words[1].empty() || words[1][0] == '-' || needs_fish(words[1]))
			return;
		_function_open = true;
		_function_name.assign(words[1]);
		_function = function_body{static_cast<std::uint32_t>(_statements.size()), 0, true};
	}

	// A statement directly in the body. One that opens a block, or more than
	// a few, and the body is no condition to inline: it is still a function
	// of the file (a `_contains_opt`'s may be anything).
	void keep_function_statement(std::span<const std::string_view> words) {
		if (!_function.inlinable)
			return;
		if (block_opener(words[0]) || _function.count == kMostInlined) {
			_function.inlinable = false;
			return;
		}
		(void)keep_statement(words);
		++_function.count;
	}

	void close_function() {
		_function_open = false;
		if (_function.count == 0)
			_function.inlinable = false;
		_functions.insert_or_assign(std::string_view{_function_name}, _function);
		_memo_valid = false;  // a condition that called it may mean something now
	}

	// One `complete` invocation, its words unquoted.
	void line(std::span<const std::string_view> words) {
		_line.clear();
		_items.clear();
		_sources = 0;
		_first_sources = 0;
		_helped = false;
		_suits.clear();
		_inlined = false;
		read_invocation(words, _line);
		if (_line.erase || _line.path) {
			++_coverage->other;
			return;
		}
		bool ours = false;
		for (const std::string_view one : _line.commands)
			ours = ours || one == _command || names_command(one);
		if (!ours) {
			++_coverage->other;
			return;
		}
		// WHERE THE LINE HOLDS: the nodes its condition names, or the command.
		_targets.clear();
		_before = false;
		bool presence = false;
		if (_line.conditions.empty()) {
			_targets.push_back(spec::builder::root);
		} else if (!_conditions || !same_condition()) {
			++_coverage->condition;
			return;
		} else {
			presence = !_presence.empty();
		}
		const bool is_option =
			!_line.short_name.empty() || !_line.long_name.empty() || !_line.old_name.empty();
		// An operand that depends on an option: the model has none.
		if (presence && !is_option) {
			++_coverage->condition;
			return;
		}
		const bool no_files = _line.no_files || _line.exclusive;
		bool whole = true;
		if (is_option) {
			whole = option(no_files, presence);
		} else {
			if (_line.has_arguments && !arguments(_line.arguments, _line.description)) {
				++_coverage->expansion;
				return;
			}
			for (const node_id at : _targets) {
				if (_before) {
					for (const item& one : _items)
						declare(at, view(one.label), view(one.description));
					_nodes[at].before_no_files = _nodes[at].before_no_files || no_files;
					_nodes[at].before_sources |= _sources | _first_sources;
					suit(_nodes[at].before_suits);
				} else {
					for (const item& one : _items)
						_operands.push_back(operand{at, one});
					node& here = _nodes[at];
					// A line that names only the command a wrapper runs: its
					// `-f` is that word's, and the wrapped command's words
					// after it are what they were.
					if (_first_sources != 0 && _sources == 0 && _items.empty())
						here.first_no_files = here.first_no_files || no_files;
					else
						here.no_files = here.no_files || no_files;
					here.sources |= _sources;
					here.first_sources |= _first_sources;
					suit(here.suits);
				}
			}
		}
		if (!whole) {
			++_coverage->partial;
			return;
		}
		++_coverage->mapped;
		if (!_line.conditions.empty())
			++_coverage->with_condition;
		if (_helped)
			++_coverage->helpers;
		if (presence)
			++_coverage->presence;
		if (_inlined)
			++_coverage->inlined;
	}

	tl::unique<spec::command_spec> finish() {
		flush();
		_coverage->nodes = static_cast<std::uint32_t>(_nodes.size() - 1);
		bool usable = _options != 0 || !_operands.empty();
		for (std::size_t n = 1; n < _nodes.size() && !usable; ++n)
			usable = _nodes[n].declared;
		if (!usable)
			return nullptr;

		// Every node's operands, as a run each: a counting sort on the node.
		tl::vector<std::uint32_t> first(_nodes.size() + 1, 0);
		for (const operand& one : _operands)
			++first[one.at + 1];
		for (std::size_t n = 1; n < first.size(); ++n)
			first[n] += first[n - 1];
		tl::vector<item> sorted(_operands.size(), item{});
		tl::vector<std::uint32_t> fill{first};
		for (const operand& one : _operands)
			sorted[fill[one.at]++] = one.what;

		// A NODE'S OPERANDS ARE ITS OWN AND EVERY ANCESTOR'S, as a fish line for
		// a subcommand holds below it; files unless a line on the way said `-f`.
		for (node_id n = 0; n < _nodes.size(); ++n) {
			const node& here = _nodes[n];
			bool no_files = false;
			// A helper's sources hold below, as the line's words do.
			spec::sources helped = 0;
			tl::small_string suits;
			for (node_id m = n; m != spec::kNone; m = _nodes[m].parent) {
				no_files = no_files || _nodes[m].no_files;
				helped |= _nodes[m].sources;
				append_suits(suits, view(_nodes[m].suits));
			}
			const auto fill_value = [&](spec::index v) {
				for (node_id m = n; m != spec::kNone; m = _nodes[m].parent)
					for (std::uint32_t i = first[m]; i < first[m + 1]; ++i)
						_b.choice(v, view(sorted[i].label), view(sorted[i].description));
			};
			const spec::sources rest_from = (no_files ? 0 : spec::file) | helped;
			const spec::index rest = _b.value(rest_from);
			_b.suits(rest, suits);
			fill_value(rest);
			_b.rest(n, rest);
			// Where a subcommand may be named, the operands are offered beside
			// the subcommands - without files when the line naming them said so;
			// and the first operand is what a line said of it alone.
			const spec::sources first_extra = here.before_sources | here.first_sources;
			const bool first_no_files = here.before_no_files || here.first_no_files;
			if (here.children != 0 || first_no_files || first_extra != 0) {
				spec::index at_first = rest;
				spec::sources first_from = rest_from;
				if (first_no_files)
					first_from &= ~spec::sources{spec::file};
				first_from |= first_extra;
				if (first_from != rest_from || here.before_suits.length != 0) {
					at_first = _b.value(first_from);
					append_suits(suits, view(here.before_suits));
					_b.suits(at_first, suits);
					fill_value(at_first);
				}
				_b.positional(n, at_first);
			}
			if (n != spec::builder::root && !here.declared)
				_b.set_node_flags(n, spec::node_hidden);
		}
		constrain();
		return _b.finish();
	}

private:
	struct item {
		spec::text label;
		spec::text description;
	};
	struct operand {
		node_id at = 0;
		item what;
	};
	struct node {
		node_id parent = spec::kNone;
		std::uint32_t children = 0;
		bool declared = false;
		bool no_files = false;
		bool before_no_files = false;
		// Named sources: of every operand here and below, of the place a
		// subcommand is named, of the first operand.
		spec::sources sources = 0;
		spec::sources before_sources = 0;
		spec::sources first_sources = 0;
		// The files that suit (`__fish_complete_suffix`), as `spec::value::suits`.
		spec::text suits;
		spec::text before_suits;
		bool first_no_files = false;
	};
	struct level {
		std::uint32_t first = 0;
		std::uint32_t count = 0;
	};

	[[nodiscard]] std::string_view view(spec::text t) const noexcept {
		return std::string_view{_strings.data() + t.at, t.length};
	}
	spec::text keep(std::string_view s) {
		const spec::text t{static_cast<std::uint32_t>(_strings.size()),
		                   static_cast<std::uint32_t>(s.size())};
		_strings.append(s);
		return t;
	}

	static void append_suits(tl::small_string& into, std::string_view more) {
		if (more.empty())
			return;
		if (!into.empty())
			into.push_back(' ');
		into.append(more);
	}
	// The line's, behind what `into` has.
	void suit(spec::text& into) {
		if (_suits.empty())
			return;
		tl::small_string all{view(into)};
		append_suits(all, _suits);
		into = keep(all);
	}

	// The child of `parent` named `name`, made hidden if there is none.
	node_id child(node_id parent, std::string_view name) {
		_key.clear();
		_key.append(std::string_view{reinterpret_cast<const char*>(&parent), sizeof parent});
		_key.append(name);
		const auto [found, made] = _children.try_emplace(_key, spec::kNone);
		if (!made)
			return *found;
		const node_id id = _b.subcommand(parent, name);
		*found = id;
		node fresh;
		fresh.parent = parent;
		_nodes.push_back(fresh);
		++_nodes[parent].children;
		return id;
	}

	// `name` as a subcommand of `parent` that is offered.
	void declare(node_id parent, std::string_view name, std::string_view description) {
		const node_id id = child(parent, name);
		if (!_nodes[id].declared && !description.empty())
			_b.describe(id, description);
		_nodes[id].declared = true;
	}

	// An `-a` list's items, by fish's word rules a second time: `-a 'start
	// stop'` is two, `-a "foo\tA foo"` one with its own description. False -
	// and nothing kept - when any item needs fish to evaluate it.
	bool arguments(std::string_view list, std::string_view description) {
		_items.clear();
		_arena.clear();
		_bounds.clear();
		if ((_features & fish_helpers) != 0 && _conditions && list.find('(') != std::string_view::npos) {
			if (!helpers(list)) {
				forget_helpers();
				return false;
			}
			list = _unhelped;
		}
		bool kept = true;
		// One "command": no `;` or newline splits an `-a` list.
		tokenize(list, _arena, _bounds, false, [&] {
			const spec::text shared = keep(description);
			// A label kept already: its tab, if any, starts its own description.
			const auto add = [&](spec::text label) {
				spec::text own = shared;
				if (const std::size_t tab = view(label).find('\t'); tab != std::string_view::npos) {
					own = spec::text{label.at + static_cast<std::uint32_t>(tab) + 1,
					                 label.length - static_cast<std::uint32_t>(tab) - 1};
					label.length = static_cast<std::uint32_t>(tab);
				}
				if (label.length != 0)
					_items.push_back(item{label, own});
				return false;
			};
			for (std::size_t i = 0; i + 1 < _bounds.size() && kept; i += 2) {
				const std::string_view word{_arena.data() + _bounds[i], _bounds[i + 1]};
				// `$name`, a variable the file set to literal words: its words,
				// each split at its spaces as the quoted list is.
				const int spliced = each_value(word, [&](spec::text value) {
					std::uint32_t at = 0;
					const std::string_view text = view(value);
					while (at < value.length) {
						const std::size_t space = text.find(' ', at);
						const auto end = static_cast<std::uint32_t>(
							space == std::string_view::npos ? text.size() : space);
						if (end > at)
							(void)add(spec::text{value.at + at, end - at});
						at = end + 1;
					}
					return false;
				});
				if (spliced < 0)
					kept = false;
				else if (spliced == 0)
					(void)add(keep(word));
			}
		});
		if (!kept) {
			_items.clear();
			forget_helpers();
		}
		return kept;
	}

	void forget_helpers() noexcept {
		_sources = 0;
		_first_sources = 0;
		_suits.clear();
		_helped = false;
	}

	// Takes the command substitutions out of an `-a` list into `_unhelped`,
	// each a whole word calling one of `kFishHelpers`, its sources into
	// `_sources` (or `_first_sources`). False when one calls anything else,
	// or is part of a longer word: the list needs fish.
	bool helpers(std::string_view list) {
		_unhelped.clear();
		char quote = 0;
		for (std::size_t i = 0; i < list.size(); ++i) {
			const char c = list[i];
			if (c == '\\' && i + 1 < list.size()) {
				_unhelped.push_back(c);
				_unhelped.push_back(list[++i]);
				continue;
			}
			if (quote != 0) {
				if (c == quote)
					quote = 0;
				_unhelped.push_back(c);
				continue;
			}
			if (c == '\'' || c == '"') {
				quote = c;
				_unhelped.push_back(c);
				continue;
			}
			// A comment, which the list's tokenizer skips: no substitution.
			if (c == '#' && (i == 0 || is_blank(list[i - 1]))) {
				while (i < list.size() && list[i] != '\n')
					_unhelped.push_back(list[i++]);
				if (i < list.size())
					_unhelped.push_back(list[i]);
				continue;
			}
			if (c != '(') {
				_unhelped.push_back(c);
				continue;
			}
			if (i != 0 && !is_blank(list[i - 1]))
				return false;
			// Its `)`, past any nested one and anything quoted.
			std::size_t close = i + 1;
			int depth = 1;
			char inner_quote = 0;
			for (; close < list.size(); ++close) {
				const char d = list[close];
				if (d == '\\') {
					++close;
				} else if (inner_quote != 0) {
					if (d == inner_quote)
						inner_quote = 0;
				} else if (d == '\'' || d == '"') {
					inner_quote = d;
				} else if (d == '(') {
					++depth;
				} else if (d == ')' && --depth == 0) {
					break;
				}
			}
			if (close >= list.size() || (close + 1 < list.size() && !is_blank(list[close + 1])))
				return false;
			std::string_view inner = list.substr(i + 1, close - i - 1);
			while (!inner.empty() && is_blank(inner.front()))
				inner.remove_prefix(1);
			std::size_t end = 0;
			while (end < inner.size() && !is_blank(inner[end]) && inner[end] != ';')
				++end;
			const std::string_view head = inner.substr(0, end);
			const fish_helper_row* row = nullptr;
			for (const fish_helper_row& one : kFishHelpers)
				if (one.name == head)
					row = &one;
			if (row == nullptr)
				return false;
			// Only the helper itself: `(__fish_complete_path | grep x)` is fish's.
			if (inner.substr(end).find_first_of(";|&") != std::string_view::npos)
				return false;
			(row->first ? _first_sources : _sources) |= row->from;
			// `.ts`, `{.ts,.tsx}`; the word being typed may stand before it.
			if (head == "__fish_complete_suffix")
				for (std::string_view left = inner.substr(end); !left.empty();) {
					const std::string_view one = left.substr(0, left.find_first_of(" \t{},'\""));
					left.remove_prefix(std::min(one.size() + 1, left.size()));
					if (one.size() > 1 && one.front() == '.' && one.find_first_of("$*?(\\/") == std::string_view::npos)
						append_suits(_suits, one);
				}
			_helped = true;
			_unhelped.push_back(' ');
			i = close;
		}
		return true;
	}

	// An option line, at every target. False when its `-a` needs fish: the
	// option is kept, without the values, as #308 phase 1 kept it. `presence`:
	// the condition named options, which the option is constrained by.
	bool option(bool no_files, bool presence) {
		_items.clear();
		const bool listed = !_line.has_arguments || arguments(_line.arguments, {});
		spec::index takes = spec::kNone;
		if (_line.require || _line.exclusive) {
			// A helper's sources are the list, as its words are: no files
			// besides them.
			const spec::sources helped = _sources | _first_sources;
			takes = _b.value((_items.empty() && helped == 0 && !no_files ? spec::file : 0) | helped);
			_b.suits(takes, _suits);
			for (const item& one : _items)
				_b.choice(takes, view(one.label), view(one.description));
		}
		_spelled[0].assign("--");
		_spelled[0].append(_line.long_name);
		_spelled[1].assign("-");
		_spelled[1].append(_line.short_name.substr(0, 1));
		_spelled[2].assign("-");
		_spelled[2].append(_line.old_name);
		std::string_view names[3];
		std::size_t count = 0;
		if (!_line.long_name.empty())
			names[count++] = _spelled[0];
		if (!_line.short_name.empty())
			names[count++] = _spelled[1];
		if (!_line.old_name.empty())
			names[count++] = _spelled[2];
		// fish offers an option however often it was given, and a line for a
		// subcommand holds below it.
		const std::uint8_t flags =
			spec::option_repeatable | (_before ? 0 : spec::option_persistent);
		for (const node_id at : _targets) {
			const spec::builder::option_id made = _b.option(
				at, std::span<const std::string_view>{names, count}, _line.description, takes, flags);
			_option_nodes.push_back(at);
			if (presence)
				constrain_later(made, at);
		}
		++_options;
		return listed;
	}

	// --- option presence ----------------------------------------------------

	// The condition's named options, kept for `constrain` - which runs once
	// every option of the file is declared, as a condition may name one
	// declared further down.
	void constrain_later(spec::builder::option_id made, node_id at) {
		constraint one{made, at, static_cast<std::uint32_t>(_constraint_names.size()), 0};
		for (const presence_name& named : _presence) {
			_constraint_names.push_back(
				presence_name{keep(std::string_view{_presence_text.data() + named.spelled.at,
				                                    named.spelled.length}),
				              named.required});
			++one.count;
		}
		_constraints.push_back(one);
	}

	// The option spelled `name` valid at `at`: its own, or the nearest
	// ancestor's. Remembered: a file names the same few options line after
	// line (bat's twelve, on thirty-six lines).
	[[nodiscard]] spec::index option_named(node_id at, std::string_view name) {
		_key.clear();
		_key.append(std::string_view{reinterpret_cast<const char*>(&at), sizeof at});
		_key.append(name);
		const auto [found, made] = _named.try_emplace(_key, spec::kNone);
		if (!made)
			return *found;
		spec::index named = spec::kNone;
		for (node_id n = at; n != spec::kNone && named == spec::kNone; n = _nodes[n].parent)
			for (spec::index o = 0; o < _option_nodes.size() && named == spec::kNone; ++o)
				if (_option_nodes[o] == n && _b.spelled(o, name))
					named = o;
		*found = named;
		return named;
	}

	// Every option-presence condition as the spec's exclusions and
	// requirements. A requirement no option of the file meets is one nothing
	// can meet: the option is never offered - it stays declared, so a word
	// that names it is still read as it.
	void constrain() {
		for (const constraint& one : _constraints) {
			bool wanted = false;
			bool met = false;
			for (std::uint32_t i = one.first; i < one.first + one.count; ++i) {
				const presence_name& named = _constraint_names[i];
				const spec::index other = option_named(one.at, view(named.spelled));
				if (named.required) {
					wanted = true;
					if (other != spec::kNone) {
						_b.needs(one.option, other);
						met = true;
					}
				} else if (other != spec::kNone) {
					_b.excluded_by(one.option, other);
				}
			}
			if (wanted && !met) {
				_b.needs(one.option, one.option);
				_b.set_option_flags(one.option, _b.option_flags(one.option)
				                                    & static_cast<std::uint8_t>(~spec::option_repeatable));
			}
		}
	}

	// `__fish_contains_opt [-s X] NAME...`, `__fish_seen_argument -s X -l NAME
	// -o NAME` (`fish_form`), or a file's own `__<x>_contains_opt LONG
	// [SHORT]`: the options it names, into `_presence`. False for a form it
	// cannot read.
	bool presence(std::span<const std::string_view> args, bool negated, bool fish_form,
	              bool bare_is_long) {
		// Two plain ones are both required: one run of requirements says "any".
		if (!negated) {
			for (const presence_name& one : _presence)
				if (one.required)
					return false;
		}
		const auto add = [&](std::string_view dashes, std::string_view name) {
			if (name.empty() || needs_fish(name) || name.find('=') != std::string_view::npos
			    || name.find_first_of(" \t") != std::string_view::npos)
				return false;
			const spec::text spelled{static_cast<std::uint32_t>(_presence_text.size()),
			                         static_cast<std::uint32_t>(dashes.size() + name.size())};
			_presence_text.append(dashes);
			_presence_text.append(name);
			_presence.push_back(presence_name{spelled, !negated});
			return true;
		};
		if (args.empty())
			return false;
		if (!fish_form) {
			if (args.size() > 2 || !add("--", args[0]))
				return false;
			return args.size() < 2 || add("-", args[1]);
		}
		for (std::size_t i = 0; i < args.size(); ++i) {
			const std::string_view one = args[i];
			const bool next = i + 1 < args.size();
			if ((one == "-s" || one == "--short") && next) {
				if (args[i + 1].size() != 1 || !add("-", args[++i]))
					return false;
			} else if ((one == "-l" || one == "--long") && next) {
				if (!add("--", args[++i]))
					return false;
			} else if ((one == "-o" || one == "--old") && next) {
				if (!add("-", args[++i]))
					return false;
			} else if (bare_is_long && !one.empty() && one[0] != '-') {
				if (!add("--", one))
					return false;
			} else {
				return false;
			}
		}
		return true;
	}

	// --- variables ----------------------------------------------------------

	// `set [-l|-g|-x|...] NAME WORDS...`: remembered when every word is
	// literal; a NAME set to anything else is forgotten, so a later `$NAME`
	// needs fish again.
	void set(std::span<const std::string_view> words) {
		std::size_t at = 1;
		for (; at < words.size() && words[at].size() > 1 && words[at][0] == '-'; ++at) {
			const std::string_view flag = words[at];
			// Erase, query, append, prepend, show, list: not a plain assignment.
			if (flag.find_first_of("eqapSn") != std::string_view::npos && flag[1] != '-')
				return;
			if (flag == "--erase" || flag == "--query" || flag == "--append" || flag == "--prepend"
			    || flag == "--show" || flag == "--names")
				return;
		}
		if (at >= words.size())
			return;
		const std::string_view name = words[at];
		_memo_valid = false;  // a `$NAME` in a condition may mean other words now
		variable made;
		made.first = static_cast<std::uint32_t>(_values.size());
		for (std::size_t i = at + 1; i < words.size(); ++i) {
			if (needs_fish(words[i])) {
				made.literal = false;
				break;
			}
			_values.push_back(keep(words[i]));
		}
		made.count = made.literal ? static_cast<std::uint32_t>(_values.size()) - made.first : 0;
		_variables.insert_or_assign(name, made);
	}

	// Whether `word` is `$NAME` of a variable whose one value is the command:
	// `set bat bat` ... `complete -c $bat`.
	[[nodiscard]] bool names_command(std::string_view word) {
		bool named = false;
		const int values = each_value(word, [&](spec::text value) {
			named = view(value) == _command;
			return false;
		});
		return values == 1 && named;
	}

	// Calls `each` with every value of `word` when it is `$NAME` of a
	// remembered variable, stopping at the first `each` that returns true;
	// returns how many it was called with, 0 when `word` is no variable
	// reference, -1 when it needs fish (a substitution, an unknown or
	// unliteral variable, `$a[1]`, `$a$b`).
	template <typename Each>
	int each_value(std::string_view word, Each&& each) {
		if (!needs_fish(word))
			return 0;
		if (!_conditions || word.size() < 2 || word[0] != '$')
			return -1;
		const std::string_view name = word.substr(1);
		for (const char c : name)
			if (!(c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
				return -1;
		const variable* known = _variables.find(name);
		if (known == nullptr || !known->literal)
			return -1;
		int called = 0;
		for (std::uint32_t i = known->first; i < known->first + known->count; ++i) {
			++called;
			if (each(_values[i]))
				break;
		}
		return called;
	}

	// --- conditions ---------------------------------------------------------

	// `condition()`, remembered for the next line: a file says the same `-n`
	// for a run of lines (clap's, line after line), and its nodes stand.
	bool same_condition() {
		_key.clear();
		for (const std::string_view one : _line.conditions) {
			_key.append(one);
			_key.push_back('\0');
		}
		// A hit keeps `_presence` too: only `condition` changes it.
		if (_memo_valid && std::string_view{_key} == std::string_view{_memo_key}) {
			_targets.assign(_memo_targets.begin(), _memo_targets.end());
			_before = _memo_before;
			_inlined = _memo_inlined;
			return _memo_ok;
		}
		_memo_key.assign(std::string_view{_key});
		_memo_ok = condition();
		_memo_before = _before;
		_memo_inlined = _inlined;
		_memo_targets.assign(_targets.begin(), _targets.end());
		_memo_valid = true;
		return _memo_ok;
	}

	// Maps every `-n` of the line onto `_targets` and `_before`; false for one
	// outside the forms this understands.
	bool condition() {
		_levels.clear();
		_level_names.clear();
		_level_text.clear();
		_presence.clear();
		_presence_text.clear();
		_inlined = false;
		for (const std::string_view one : _line.conditions) {
			bool ok = true;
			_arena.clear();
			_bounds.clear();
			tokenize(one, _arena, _bounds, true, [&] {
				if (!ok)
					return;
				_words.clear();
				for (std::size_t i = 0; i + 1 < _bounds.size(); i += 2)
					_words.push_back(std::string_view{_arena.data() + _bounds[i], _bounds[i + 1]});
				ok = command(std::span<const std::string_view>{_words.data(), _words.size()});
			});
			if (!ok)
				return false;
		}
		// The nodes: every path through the levels' alternatives.
		_targets.push_back(spec::builder::root);
		for (const level& one : _levels) {
			if (_targets.size() * one.count > kMostTargets)
				return false;
			_next.clear();
			for (const node_id from : _targets)
				for (std::uint32_t i = one.first; i < one.first + one.count; ++i) {
					const spec::text name = _level_names[i];
					_next.push_back(child(from, std::string_view{_level_text.data() + name.at, name.length}));
				}
			_targets.swap(_next);
		}
		return true;
	}

	// One command of a condition: `and`/`&&`-joined terms, each maybe `not`.
	bool command(std::span<const std::string_view> words) {
		std::size_t at = 0;
		if (at < words.size() && words[at] == "and")
			++at;
		while (at < words.size()) {
			std::size_t end = at;
			while (end < words.size() && words[end] != "&&")
				++end;
			if (!term(words.subspan(at, end - at)))
				return false;
			at = end + 1;
		}
		return true;
	}

	bool term(std::span<const std::string_view> words, bool negated = false) {
		if (!words.empty() && words[0] == "not") {
			negated = !negated;
			words = words.subspan(1);
		}
		if (words.empty())
			return false;
		const std::string_view name = words[0];
		_args.clear();
		for (const std::string_view one : words.subspan(1)) {
			if (one == "||" || one == "or")
				return false;
			const int spliced = each_value(one, [&](spec::text kept) {
				// A variable's value is split as the file's author meant it:
				// `set -l commands "a b c"` is three subcommands.
				const std::string_view value = view(kept);
				std::size_t at = 0;
				while (at < value.size()) {
					const std::size_t stop = value.find_first_of(" \t", at);
					const std::size_t end = stop == std::string_view::npos ? value.size() : stop;
					if (end > at)
						_args.push_back(value.substr(at, end - at));
					at = end + 1;
				}
				return false;
			});
			if (spliced < 0)
				return false;
			if (spliced == 0)
				_args.push_back(one);
		}
		const std::span<const std::string_view> args{_args.data(), _args.size()};
		// BEFORE A SUBCOMMAND, of the command: no level may come first.
		if (name == "__fish_use_subcommand" || name == "__fish_is_first_arg"
		    || name == "__fish_is_first_token" || fish_helper(name, "_needs_command")
		    || fish_helper(name, "_needs_subcommand") || fish_helper(name, "_no_subcommand")) {
			if (negated || !args.empty() || !_levels.empty())
				return false;
			_before = true;
			return true;
		}
		// A SUBCOMMAND OF THE COMMAND: the first level.
		if (fish_helper(name, "_using_subcommand") || fish_helper(name, "_using_command")) {
			if (negated || args.empty() || !_levels.empty() || _before)
				return false;
			return add_level(args);
		}
		if (name == "__fish_seen_subcommand_from") {
			if (args.empty())
				return false;
			// Before any of them, at the level reached: the place they are named.
			if (negated) {
				_before = true;
				return true;
			}
			if (_before)
				return false;
			return add_level(args);
		}
		// AN OPTION ALREADY GIVEN, OR NOT: the line's option is constrained.
		if ((_features & fish_option_presence) != 0) {
			if (name == "__fish_contains_opt")
				return presence(args, negated, true, true);
			if (name == "__fish_seen_argument")
				return presence(args, negated, true, false);
			if (ends_with(name, "_contains_opt") && _functions.find(name) != nullptr)
				return presence(args, negated, false, false);
		}
		// A FUNCTION OF THE FILE'S OWN, called with nothing: its body, read
		// as this condition's - `not` of it only when that is one term.
		if ((_features & fish_functions) != 0 && args.empty() && _inlining < kDeepestInline) {
			const function_body* body = _functions.find(name);
			if (body == nullptr || !body->inlinable)
				return false;
			++_inlining;
			bool ok = true;
			if (negated) {
				ok = body->count == 1;
				if (ok) {
					const std::span<const std::string_view> one = captured(body->first, _inline_words[_inlining - 1]);
					for (const std::string_view word : one)
						ok = ok && word != "&&" && word != "and" && word != "or" && word != "||";
					ok = ok && term(one, true);
				}
			} else {
				// Each statement as a condition's command; the views are into
				// one buffer per nesting level, so an inner call does not
				// overwrite the statement an outer one is reading.
				for (std::uint32_t i = 0; i < body->count && ok; ++i)
					ok = command(captured(body->first + i, _inline_words[_inlining - 1]));
			}
			--_inlining;
			_inlined = _inlined || ok;
			return ok;
		}
		return false;
	}

	bool add_level(std::span<const std::string_view> names) {
		if (_levels.size() == kDeepest)
			return false;
		level made{static_cast<std::uint32_t>(_level_names.size()),
		           static_cast<std::uint32_t>(names.size())};
		for (const std::string_view one : names) {
			_level_names.push_back(spec::text{static_cast<std::uint32_t>(_level_text.size()),
			                                  static_cast<std::uint32_t>(one.size())});
			_level_text.append(one);
		}
		_levels.push_back(made);
		return true;
	}

	struct variable {
		std::uint32_t first = 0;
		std::uint32_t count = 0;
		bool literal = true;
	};
	struct statement_run {
		std::uint32_t first = 0;  // into `_captured_words`
		std::uint32_t count = 0;
	};
	struct function_body {
		std::uint32_t first = 0;  // into `_statements`
		std::uint32_t count = 0;
		bool inlinable = true;
	};
	// An option a condition names: `spelled` whole (`--long`, `-s`), into
	// `_presence_text` while the condition is read, into `_strings` once kept.
	struct presence_name {
		spec::text spelled;
		bool required = false;  // a plain condition; `not` of it excludes
	};
	struct constraint {
		spec::builder::option_id option = 0;
		node_id at = 0;
		std::uint32_t first = 0;  // into `_constraint_names`
		std::uint32_t count = 0;
	};

	static constexpr std::size_t kMostTargets = 256;
	static constexpr std::size_t kDeepest = 8;
	static constexpr std::size_t kMostLoopWords = 256;
	static constexpr std::uint32_t kMostInlined = 4;
	static constexpr std::uint32_t kDeepestInline = 4;

	std::string_view _command;
	std::string_view _source;
	fish_features _features;
	bool _conditions;
	fish_coverage* _coverage;
	spec::builder _b;

	// Phase 5: helpers, loops, functions, option presence.
	spec::sources _sources = 0;        // the `-a` list's helpers, every operand
	spec::sources _first_sources = 0;  // ... the first operand only
	tl::small_string _suits;           // `__fish_complete_suffix`'s names
	bool _helped = false;
	tl::small_string _unhelped;
	bool _looping = false;    // a loop's body is being kept
	bool _expanding = false;  // ... and is being read, once per word
	std::uint32_t _loop_depth = 0;
	spec::text _loop_variable;
	tl::vector<spec::text> _loop_values;
	tl::small_string _loop_name;
	tl::small_string _loop_word;
	std::uint32_t _statement_begin = 0;
	std::uint32_t _statement_end = 0;
	tl::vector<std::uint32_t> _loop_body;  // (at, length) of each statement in `_source`
	tl::small_string _substituted;
	tl::small_string _loop_arena;
	tl::vector<std::uint32_t> _loop_bounds;
	tl::vector<std::string_view> _loop_words;
	tl::small_string _captured_text;
	tl::vector<spec::text> _captured_words;
	tl::vector<statement_run> _statements;
	tl::vector<std::string_view> _inline_words[kDeepestInline];
	bool _function_open = false;
	tl::small_string _function_name;
	function_body _function;
	tl::name_table<function_body> _functions;
	std::uint32_t _inlining = 0;
	bool _inlined = false;
	bool _memo_inlined = false;
	tl::vector<presence_name> _presence;
	tl::small_string _presence_text;
	tl::vector<presence_name> _constraint_names;
	tl::vector<constraint> _constraints;
	tl::vector<node_id> _option_nodes;  // every option's node, by builder id
	tl::name_table<spec::index> _named;  // `option_named`'s answers

	invocation _line;
	tl::vector<node_id> _targets;
	tl::vector<node_id> _next;
	bool _before = false;
	tl::vector<level> _levels;
	tl::vector<std::string_view> _args;
	tl::small_string _memo_key;
	tl::vector<node_id> _memo_targets;
	bool _memo_before = false;
	bool _memo_ok = false;
	bool _memo_valid = false;
	std::uint32_t _depth = 0;
	tl::name_table<variable> _variables;
	tl::vector<spec::text> _values;
	tl::vector<spec::text> _level_names;
	tl::small_string _level_text;

	tl::vector<node> _nodes;
	tl::name_table<node_id> _children;
	tl::small_string _key;
	tl::vector<operand> _operands;
	std::size_t _options = 0;
	// Every label and description kept, until `finish` gives them to the builder.
	tl::small_string _strings;
	tl::vector<item> _items;
	tl::small_string _spelled[3];

	// The second tokenizer's scratch, for an `-a` list and a condition.
	tl::small_string _arena;
	tl::vector<std::uint32_t> _bounds;
	tl::vector<std::string_view> _words;
};

} // namespace

tl::unique<spec::command_spec> compile_fish_completions(std::string_view command,
                                                        std::string_view source,
                                                        fish_coverage* coverage,
                                                        fish_features features) {
	fish_coverage counted;
	fish_coverage& into = coverage != nullptr ? *coverage : counted;
	into = fish_coverage{};
	fish_compiler compiler{command, source, features, into};
	tl::small_string arena;
	tl::vector<std::uint32_t> bounds;
	tl::vector<std::string_view> words;
	tokenize(source, arena, bounds, true, [&](std::size_t begin, std::size_t end) {
		words.clear();
		for (std::size_t i = 0; i + 1 < bounds.size(); i += 2)
			words.push_back(std::string_view{arena.data() + bounds[i], bounds[i + 1]});
		if (words.empty())
			return;
		compiler.at_source(begin, end);
		compiler.statement(std::span<const std::string_view>{words.data(), words.size()});
	});
	return compiler.finish();
}

// ---------------------------------------------------------------------------
// The cache
// ---------------------------------------------------------------------------

fish_completions::fish_completions(tl::vector<tl::small_string> directories,
                                   tl::small_string cache_directory)
	: _directories(std::move(directories)), _resolved(true), _cache(std::move(cache_directory)) {
	watch_directories(nullptr);
}

void fish_completions::watch_directories(slow_paths* slow) noexcept {
	// Every directory that exists. One that does not is not watched, so a fish
	// installed mid-session is seen by the next session.
	if (_watch.open())
		for (const tl::small_string& one : _directories)
			// A watch is refused on a network, but only after the open.
			if (slow == nullptr || slow->table().spelled_on(one) == nullptr)
				(void)_watch.add_directory(one.c_str());
}

void fish_completions::resolve(const shell_knowledge* knowledge, slow_paths* slow) {
	_resolved = true;
	const auto variable = [&](std::string_view name) -> std::string_view {
		std::string_view value;
		if (knowledge != nullptr && knowledge->variable(name, value))
			return value;
		tl::small_string key{name};
		const char* from = std::getenv(key.c_str());
		return from == nullptr ? std::string_view{} : std::string_view{from};
	};
	const auto under = [&](std::string_view root, std::string_view rest) {
		if (root.empty())
			return;
		tl::small_string one{root};
		one.append(rest);
		_directories.push_back(std::move(one));
	};
	// fish's `$fish_complete_path`, in its order: the user's own, the system
	// configuration, the vendors', fish's shipped set.
	const std::string_view home = variable("HOME");
	const std::string_view config = variable("XDG_CONFIG_HOME");
	if (!config.empty())
		under(config, "/fish/completions");
	else
		under(home, "/.config/fish/completions");
	under("/etc", "/fish/completions");
	under(home, "/.local/share/fish/vendor_completions.d");
	under("/opt/homebrew", "/share/fish/vendor_completions.d");
	under("/usr/local", "/share/fish/vendor_completions.d");
	under("/usr", "/share/fish/vendor_completions.d");
	under(variable("__fish_data_dir"), "/completions");
	under("/opt/homebrew", "/share/fish/completions");
	under("/usr/local", "/share/fish/completions");
	under("/usr", "/share/fish/completions");
	_cache = spec_cache{spec_cache::directory_for(variable("XDG_CACHE_HOME"), home)};
	if (slow != nullptr && slow->table().spelled_on(_cache.directory()) != nullptr)
		_slow = slow;
	watch_directories(slow);
}

const spec::command_spec* fish_completions::spec(std::string_view command,
                                                 const shell_knowledge* knowledge,
                                                 slow_paths* slow) {
	if (command.empty() || command.find('/') != std::string_view::npos)
		return nullptr;
	if (const slot* known = _specs.find(command); known != nullptr)
		return known->spec.get();
	if (!_resolved)
		resolve(knowledge, slow);
	slot& fresh = *_specs.try_emplace(command).first;
	bool passed_over = false;
	for (const tl::small_string& directory : _directories) {
		_path.assign(directory);
		_path.push_back('/');
		_path.append(command);
		_path.append(".fish");
		if (slow != nullptr && !slow->may_read_own(_path)) {
			// The user's own file comes first, so one that waits is waited for.
			passed_over = true;
			if (slow->pending())
				break;
			continue;
		}
		source_stamp stamp;
		if (!stamp_file(_path.c_str(), stamp))
			continue;
		fresh.found = true;
		const std::span<std::byte> coverage{reinterpret_cast<std::byte*>(&fresh.coverage),
		                                    sizeof fresh.coverage};
		const bool cached = _cache.enabled() && (slow == nullptr || slow->may_read_own(_cache.directory()));
		if (cached) {
			fresh.spec = _cache.load("fish", command, kFishCompilerVersion, _path, stamp, coverage);
			if (fresh.spec != nullptr)
				break;
		}
		_source.clear();
		if (!read_file(_path, _source))
			break;
		fresh.spec = compile_fish_completions(command, _source, &fresh.coverage);
		++_parses;
		if (fresh.spec == nullptr || !cached)
			break;
		// The stamp from before the read: a file changed since is a miss next
		// time, never a stale hit.
		fresh.path.assign(_path);
		fresh.stamp = stamp;
		if (_owe == nullptr) {
			store(command, fresh);
		} else {
			_owed.emplace_back(command);
			_owe(_owe_userdata);
		}
		break;
	}
	// Asked again by the next Tab, which may find the user's own.
	if (passed_over && fresh.spec == nullptr) {
		_specs.erase(command);
		return nullptr;
	}
	return fresh.spec.get();
}

void fish_completions::store(std::string_view command, const slot& from) {
	const std::span<const std::byte> coverage{reinterpret_cast<const std::byte*>(&from.coverage),
	                                          sizeof from.coverage};
	_cache.store("fish", command, kFishCompilerVersion, from.path, from.stamp, *from.spec, coverage);
}

bool fish_completions::store_step() {
	if (_owed.empty() || (_slow != nullptr && !_slow->settled(_cache.directory())))
		return false;
	const tl::small_string command = std::move(_owed.back());
	_owed.pop_back();
	// Forgotten since - the directories changed - or read back from the cache
	// after that: nothing is owed for it.
	if (const slot* known = _specs.find(command);
	    known != nullptr && known->spec != nullptr && !known->path.empty())
		store(command, *known);
	return true;
}

const fish_coverage* fish_completions::coverage(std::string_view command) const noexcept {
	const slot* known = _specs.find(command);
	return known != nullptr && known->found ? &known->coverage : nullptr;
}

void fish_completions::command_boundary() noexcept {
	if (_watch.is_open() && _watch.drain() != 0)
		_specs.clear();
}

} // namespace lesh::ui
