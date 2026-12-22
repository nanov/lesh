#include "ui/fish_completion.h"

#include "substrate/read_file.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstdlib>
#include <span>
#include <string_view>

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
	const auto end_command = [&] {
		end_word();
		if (!bounds.empty())
			each_command();
		arena.clear();
		bounds.clear();
	};
	for (std::size_t i = 0; i < source.size(); ++i) {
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
	end_command();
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

// ---------------------------------------------------------------------------
// A file into the spec
// ---------------------------------------------------------------------------

using node_id = spec::builder::node_id;

class fish_compiler {
public:
	fish_compiler(std::string_view command, bool extended, fish_coverage& coverage)
		: _command(command), _conditions(extended), _coverage(coverage), _b(command) {
		_nodes.push_back(node{});
	}

	// One command of the file, its words unquoted: a `complete` is read, a
	// `set` of literal words at the top level remembered, a block counted.
	void statement(std::span<const std::string_view> words) {
		const std::string_view head = words[0];
		if (head == "function" || head == "for" || head == "while" || head == "if" || head == "switch"
		    || head == "begin") {
			++_depth;
			return;
		}
		if (head == "end") {
			if (_depth != 0)
				--_depth;
			return;
		}
		if (head == "set") {
			if (_depth == 0 && _conditions)
				set(words);
			return;
		}
		if (head != "complete")
			return;
		++_coverage.lines;
		line(words);
	}

	// One `complete` invocation, its words unquoted.
	void line(std::span<const std::string_view> words) {
		_line.clear();
		_items.clear();
		read_invocation(words, _line);
		if (_line.erase || _line.path) {
			++_coverage.other;
			return;
		}
		bool ours = false;
		for (const std::string_view one : _line.commands)
			ours = ours || one == _command || names_command(one);
		if (!ours) {
			++_coverage.other;
			return;
		}
		// WHERE THE LINE HOLDS: the nodes its condition names, or the command.
		_targets.clear();
		_before = false;
		if (_line.conditions.empty()) {
			_targets.push_back(spec::builder::root);
		} else if (!_conditions || !same_condition()) {
			++_coverage.condition;
			return;
		}
		const bool is_option =
			!_line.short_name.empty() || !_line.long_name.empty() || !_line.old_name.empty();
		const bool no_files = _line.no_files || _line.exclusive;
		bool whole = true;
		if (is_option) {
			whole = option(no_files);
		} else {
			if (_line.has_arguments && !arguments(_line.arguments, _line.description)) {
				++_coverage.expansion;
				return;
			}
			for (const node_id at : _targets) {
				if (_before) {
					for (const item& one : _items)
						declare(at, view(one.label), view(one.description));
					_nodes[at].before_no_files = _nodes[at].before_no_files || no_files;
				} else {
					for (const item& one : _items)
						_operands.push_back(operand{at, one});
					_nodes[at].no_files = _nodes[at].no_files || no_files;
				}
			}
		}
		if (!whole) {
			++_coverage.partial;
			return;
		}
		++_coverage.mapped;
		if (!_line.conditions.empty())
			++_coverage.with_condition;
	}

	tl::unique<spec::command_spec> finish() {
		_coverage.nodes = static_cast<std::uint32_t>(_nodes.size() - 1);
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
			for (node_id m = n; m != spec::kNone; m = _nodes[m].parent)
				no_files = no_files || _nodes[m].no_files;
			const auto fill_value = [&](spec::index v) {
				for (node_id m = n; m != spec::kNone; m = _nodes[m].parent)
					for (std::uint32_t i = first[m]; i < first[m + 1]; ++i)
						_b.choice(v, view(sorted[i].label), view(sorted[i].description));
			};
			const spec::index rest = _b.value(no_files ? 0 : spec::file);
			fill_value(rest);
			_b.rest(n, rest);
			// Where a subcommand may be named, the operands are offered beside
			// the subcommands - without files when the line naming them said so.
			if (here.children != 0 || here.before_no_files) {
				spec::index at_first = rest;
				if (here.before_no_files && !no_files) {
					at_first = _b.value(0);
					fill_value(at_first);
				}
				_b.positional(n, at_first);
			}
			if (n != spec::builder::root && !here.declared)
				_b.set_node_flags(n, spec::node_hidden);
		}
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
		if (!kept)
			_items.clear();
		return kept;
	}

	// An option line, at every target. False when its `-a` needs fish: the
	// option is kept, without the values, as #308 phase 1 kept it.
	bool option(bool no_files) {
		_items.clear();
		const bool listed = !_line.has_arguments || arguments(_line.arguments, {});
		spec::index takes = spec::kNone;
		if (_line.require || _line.exclusive) {
			takes = _b.value(_items.empty() && !no_files ? spec::file : 0);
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
		for (const node_id at : _targets)
			_b.option(at, std::span<const std::string_view>{names, count}, _line.description, takes,
			          flags);
		++_options;
		return listed;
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
		if (_memo_valid && std::string_view{_key} == std::string_view{_memo_key}) {
			_targets.assign(_memo_targets.begin(), _memo_targets.end());
			_before = _memo_before;
			return _memo_ok;
		}
		_memo_key.assign(std::string_view{_key});
		_memo_ok = condition();
		_memo_before = _before;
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

	bool term(std::span<const std::string_view> words) {
		bool negated = false;
		if (!words.empty() && words[0] == "not") {
			negated = true;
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

	static constexpr std::size_t kMostTargets = 256;
	static constexpr std::size_t kDeepest = 8;

	std::string_view _command;
	bool _conditions;
	fish_coverage& _coverage;
	spec::builder _b;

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
                                                        fish_coverage* coverage, bool extended) {
	fish_coverage counted;
	fish_coverage& into = coverage != nullptr ? *coverage : counted;
	into = fish_coverage{};
	fish_compiler compiler{command, extended, into};
	tl::small_string arena;
	tl::vector<std::uint32_t> bounds;
	tl::vector<std::string_view> words;
	tokenize(source, arena, bounds, true, [&] {
		words.clear();
		for (std::size_t i = 0; i + 1 < bounds.size(); i += 2)
			words.push_back(std::string_view{arena.data() + bounds[i], bounds[i + 1]});
		if (!words.empty())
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
	watch_directories();
}

void fish_completions::watch_directories() noexcept {
	// Every directory that exists. One that does not is not watched, so a fish
	// installed mid-session is seen by the next session.
	if (_watch.open())
		for (const tl::small_string& one : _directories)
			(void)_watch.add_directory(one.c_str());
}

void fish_completions::resolve(const shell_knowledge* knowledge) {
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
	watch_directories();
}

const spec::command_spec* fish_completions::spec(std::string_view command,
                                                 const shell_knowledge* knowledge) {
	if (command.empty() || command.find('/') != std::string_view::npos)
		return nullptr;
	if (const slot* known = _specs.find(command); known != nullptr)
		return known->spec.get();
	if (!_resolved)
		resolve(knowledge);
	slot& fresh = *_specs.try_emplace(command).first;
	for (const tl::small_string& directory : _directories) {
		_path.assign(directory);
		_path.push_back('/');
		_path.append(command);
		_path.append(".fish");
		source_stamp stamp;
		if (!stamp_file(_path.c_str(), stamp))
			continue;
		fresh.found = true;
		const std::span<std::byte> coverage{reinterpret_cast<std::byte*>(&fresh.coverage),
		                                    sizeof fresh.coverage};
		if (_cache.enabled()) {
			fresh.spec = _cache.load("fish", command, kFishCompilerVersion, _path, stamp, coverage);
			if (fresh.spec != nullptr)
				break;
		}
		_source.clear();
		if (!read_file(_path, _source))
			break;
		fresh.spec = compile_fish_completions(command, _source, &fresh.coverage);
		++_parses;
		if (fresh.spec == nullptr || !_cache.enabled())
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
	return fresh.spec.get();
}

void fish_completions::store(std::string_view command, const slot& from) {
	const std::span<const std::byte> coverage{reinterpret_cast<const std::byte*>(&from.coverage),
	                                          sizeof from.coverage};
	_cache.store("fish", command, kFishCompilerVersion, from.path, from.stamp, *from.spec, coverage);
}

bool fish_completions::store_step() {
	if (_owed.empty())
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
