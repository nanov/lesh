// `typeset`, `declare`, `local` and `integer` (#285), and `setopt` and
// `unsetopt` over the one option table (#262). zsh's, measured against `zsh -f`
// 5.9; tests/spec_zsh_native/typeset.spec holds the cases.
//
// SCOPE is shell_state's (`make_local`, `leave_function_scope`): inside a
// function `typeset` and `local` make a binding that hides the caller's until
// the call returns, and `-g` uses whatever binding is visible instead. At the
// top level there is nothing to hide, and both declare globals, as in zsh.
//
// THE OPTIONS ARE ZSH'S GRAMMAR, as `print`'s are: a cluster may turn letters
// on (`-`) or off (`+`), `-L`, `-R`, `-Z` take a width written straight after
// the letter or as the next word, and `-p` takes an optional digit.
//
// THE LETTERS LESH HAS NO MODEL FOR ARE REFUSED, NOT HALF-DONE: -A (Maps are
// not built), -E and -F (no floating point), -T (tied parameters), -h, -H, -t
// and -f each say they are not supported, status 2, and nothing changes. So is
// a base after -i other than 10, since lesh's arithmetic reads no `base#n`.
//
// THE LISTINGS ARE zsh's. `-p` prints a declaration that reads back (`typeset
// -g -a a=( x y )`, `export e=v`, `typeset -R10 r=v`), `-m` prints `name=value`
// for each name a pattern matches, and `+m` prints the attribute words zsh
// does (`array local unique a`). A value is printed as assigned: `typeset -u
// u=abc` lists `u=abc` and expands to `ABC`.

#include "runtime/builtins.h"

#include "runtime/diagnostic.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "substrate/numeric.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lesh::runtime {

namespace {

// A POSIX name, as `export` and `getopts` test it.
bool is_name(std::string_view text) noexcept {
	if (text.empty() || (text[0] >= '0' && text[0] <= '9'))
		return false;
	for (const char c : text)
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	return true;
}

using attr = shell_state::attribute;

struct typeset_opts {
	uint8_t on = 0;
	uint8_t off = 0;
	uint32_t width = 0;
	bool array = false;        // -a
	bool global = false;       // -g
	bool export_on = false;    // -x
	bool export_off = false;   // +x
	bool readonly_on = false;  // -r
	bool readonly_off = false; // +r
	bool print = false;        // -p
	int print_style = 0;       // -p1: an Array one element per line
	bool match = false;        // -m
	bool match_names = false;  // +m
	// Any letter that changes a variable, as opposed to one that lists.
	[[nodiscard]] bool changes() const noexcept {
		return on != 0 || off != 0 || array || export_on || export_off || readonly_on ||
		       readonly_off;
	}
};

bool all_digits(const char* text) noexcept {
	if (*text == '\0')
		return false;
	for (; *text != '\0'; ++text)
		if (*text < '0' || *text > '9')
			return false;
	return true;
}

// A number straight after a letter in a cluster, or the next word when the
// letter ends its cluster and that word is all digits. Advances `letter` past
// the digits, or `word` past the word it took. 0 when there is none.
// A width past this is clamped to it: no terminal or value needs more.
constexpr uint64_t kMaxNumber = 1'000'000;

uint32_t letter_number(const char*& letter, char**& word) {
	const auto read = [](std::string_view digits) {
		const lesh::digit_run run = lesh::scan_digits(digits, 10, kMaxNumber);
		return std::pair{static_cast<uint32_t>(run.overflowed ? kMaxNumber : run.value),
		                 run.consumed};
	};
	if (letter[1] >= '0' && letter[1] <= '9') {
		const auto [n, consumed] = read(letter + 1);
		letter += consumed;
		return n;
	}
	if (letter[1] == '\0' && word[1] != nullptr && all_digits(word[1])) {
		++word;
		return read(*word).first;
	}
	return 0;
}

// Parses the option words. Returns the first operand, or nullptr having
// reported, with `status` set.
char** parse_options(std::string_view who, char** argv, typeset_opts& o, int& status) {
	char** word = argv + 1;
	for (; *word != nullptr; ++word) {
		const char* w = *word;
		const bool minus = w[0] == '-';
		if ((!minus && w[0] != '+') || w[1] == '\0')
			break;
		if (minus && w[1] == '-' && w[2] == '\0') {
			++word;
			break;
		}
		for (const char* letter = w + 1; *letter != '\0'; ++letter) {
			const auto flip = [&](uint8_t bit) {
				if (minus) {
					o.on |= bit;
					o.off &= static_cast<uint8_t>(~bit);
				} else {
					o.off |= bit;
					o.on &= static_cast<uint8_t>(~bit);
				}
			};
			switch (*letter) {
				case 'a':
					o.array = minus;
					break;
				case 'i': {
					flip(attr::attr_integer);
					const uint32_t base = minus ? letter_number(letter, word) : 0;
					if (base != 0 && base != 10) {
						report("%.*s: -i %u: an integer base other than 10 is not supported",
						       static_cast<int>(who.size()), who.data(), base);
						status = 2;
						return nullptr;
					}
					break;
				}
				case 'l':
					flip(attr::attr_lower);
					if (minus)
						o.on &= static_cast<uint8_t>(~attr::attr_upper);
					break;
				case 'u':
					flip(attr::attr_upper);
					if (minus)
						o.on &= static_cast<uint8_t>(~attr::attr_lower);
					break;
				case 'L':
				case 'R':
				case 'Z': {
					const uint8_t bit = *letter == 'L'   ? attr::attr_left
					                    : *letter == 'R' ? attr::attr_right
					                                     : attr::attr_zero;
					flip(bit);
					if (minus) {
						// -L and -R exclude each other; -Z goes with either.
						if (bit == attr::attr_left)
							o.on &= static_cast<uint8_t>(~attr::attr_right);
						else if (bit == attr::attr_right)
							o.on &= static_cast<uint8_t>(~attr::attr_left);
						const uint32_t width = letter_number(letter, word);
						if (width != 0)
							o.width = width;
					}
					break;
				}
				case 'U':
					flip(attr::attr_unique);
					break;
				case 'x':
					o.export_on = minus;
					o.export_off = !minus;
					break;
				case 'r':
					o.readonly_on = minus;
					o.readonly_off = !minus;
					break;
				case 'g':
					if (who == "local") {
						report("local: -g: bad option");
						status = 2;
						return nullptr;
					}
					o.global = minus;
					break;
				case 'p':
					o.print = minus;
					if (minus && letter[1] >= '0' && letter[1] <= '9')
						o.print_style = *++letter - '0';
					break;
				case 'm':
					o.match = minus;
					o.match_names = !minus;
					break;
				case 'A': case 'E': case 'F': case 'T': case 'h': case 'H': case 't': case 'f':
					report("%.*s: %c%c: option not supported", static_cast<int>(who.size()),
					       who.data(), minus ? '-' : '+', *letter);
					status = 2;
					return nullptr;
				default:
					status = report_option_error(
						who, args::error{args::error_kind::unknown_option, *letter});
					return nullptr;
			}
		}
	}
	return word;
}

// zsh's quoting for a listed value (quotedzputs): bare when nothing in it is
// special to the shell, `''` when empty, single quotes otherwise.
void put_quoted(output_sink& out, std::string_view text) {
	if (text.empty()) {
		out.put("''");
		return;
	}
	bool plain = true;
	for (const char c : text) {
		const auto u = static_cast<unsigned char>(c);
		if (u < 0x20 || u == 0x7f || std::strchr("#$^*()=|{}[]`<>?~;&!\t \\'\"", c) != nullptr) {
			plain = false;
			break;
		}
	}
	if (plain) {
		out.put(text);
		return;
	}
	out.put('\'');
	for (const char c : text) {
		if (c == '\'')
			out.put("'\\''");
		else
			out.put(c);
	}
	out.put('\'');
}

// What the listings need to know about one variable.
struct described {
	std::string_view name;
	bool assigned = false;
	bool is_array = false;
	bool exported = false;
	bool readonly = false;
	uint8_t attrs = 0;
	uint32_t width = 0;
	uint32_t level = 0;
	std::string_view value;     // as assigned, for a scalar
	array_view elements;
};

described describe(const shell_state& state, const shell_state::variable_row& row) {
	described d;
	d.name = row.name;
	d.assigned = row.assigned;
	d.is_array = row.is_array;
	d.exported = row.exported;
	d.readonly = row.readonly;
	d.elements = row.elements;
	d.attrs = state.attributes(row.name);
	d.width = state.attribute_width(row.name);
	d.level = state.binding_level(row.name);
	if (!state.assigned_text(row.name, d.value))
		d.value = row.value;
	return d;
}

// zsh shows `exported` everywhere but on a global scalar, which `export`
// already says.
bool shows_exported(const described& d) noexcept {
	return d.exported && (d.level != 0 || d.is_array);
}

void put_value(output_sink& out, const described& d, int style) {
	if (!d.assigned)
		return;
	out.put('=');
	if (!d.is_array) {
		put_quoted(out, d.value);
		return;
	}
	if (style == 1) {
		if (d.elements.count == 0) {
			out.put("()");
			return;
		}
		out.put("(\n");
		for (uint32_t i = 0; i < d.elements.count; ++i) {
			out.put("  ");
			put_quoted(out, d.elements[i]);
			out.put('\n');
		}
		out.put(')');
		return;
	}
	// `( a b )`, and `(  )` for none: zsh writes the spaces either way.
	out.put("( ");
	for (uint32_t i = 0; i < d.elements.count; ++i) {
		if (i > 0)
			out.put(' ');
		put_quoted(out, d.elements[i]);
	}
	out.put(" )");
}

// `typeset -p`: a declaration that reads back.
void put_declaration(output_sink& out, const shell_state& state, const described& d, int style) {
	const uint32_t current = state.scope_level();
	if (current > 0 && d.level >= current)
		out.put("typeset");
	else if (d.exported && !d.is_array)
		out.put("export");
	else if (current > 0)
		out.put("typeset -g");
	else
		out.put("typeset");
	// The letters in zsh's order (params.c, pmtypes); a width closes its group.
	bool open = false;
	const auto letter = [&](char c, uint32_t number) {
		if (!open) {
			out.put(" -");
			open = true;
		}
		out.put(c);
		if (number != 0) {
			out.put(std::to_string(number));
			open = false;
		}
	};
	if ((d.attrs & attr::attr_integer) != 0)
		letter('i', 0);
	if (d.is_array)
		letter('a', 0);
	if ((d.attrs & attr::attr_left) != 0)
		letter('L', d.width);
	if ((d.attrs & attr::attr_right) != 0)
		letter('R', d.width);
	if ((d.attrs & attr::attr_zero) != 0)
		letter('Z', d.width);
	if ((d.attrs & attr::attr_lower) != 0)
		letter('l', 0);
	if ((d.attrs & attr::attr_upper) != 0)
		letter('u', 0);
	if (d.readonly)
		letter('r', 0);
	if (shows_exported(d))
		letter('x', 0);
	if ((d.attrs & attr::attr_unique) != 0)
		letter('U', 0);
	out.put(' ');
	out.put(d.name);
	put_value(out, d, style);
	out.put('\n');
}

// `typeset +m`: the attribute words, then the name.
void put_attribute_words(output_sink& out, const described& d) {
	const auto word = [&](std::string_view w) {
		out.put(w);
		out.put(' ');
	};
	const auto sized = [&](std::string_view w) {
		word(w);
		if (d.width != 0)
			word(std::to_string(d.width));
	};
	if ((d.attrs & attr::attr_integer) != 0)
		word("integer");
	if (d.is_array)
		word("array");
	if (d.level != 0)
		word("local");
	if ((d.attrs & attr::attr_left) != 0)
		sized("left justified");
	if ((d.attrs & attr::attr_right) != 0)
		sized("right justified");
	if ((d.attrs & attr::attr_zero) != 0)
		sized("zero filled");
	if ((d.attrs & attr::attr_lower) != 0)
		word("lowercase");
	if ((d.attrs & attr::attr_upper) != 0)
		word("uppercase");
	if (d.readonly)
		word("readonly");
	if (shows_exported(d))
		word("exported");
	if ((d.attrs & attr::attr_unique) != 0)
		word("unique");
}

enum class listing : uint8_t { declaration, value, names, full };

void put_listing(output_sink& out, const shell_state& state, const described& d, listing how,
                 int style) {
	switch (how) {
		case listing::declaration:
			put_declaration(out, state, d, style);
			return;
		case listing::value:
			out.put(d.name);
			put_value(out, d, 0);
			out.put('\n');
			return;
		case listing::names:
			put_attribute_words(out, d);
			out.put(d.name);
			out.put('\n');
			return;
		case listing::full:
			put_attribute_words(out, d);
			out.put(d.name);
			put_value(out, d, 0);
			out.put('\n');
			return;
	}
}

const shell_state::variable_row* find_row(const std::vector<shell_state::variable_row>& rows,
                                          std::string_view name) {
	for (const auto& row : rows)
		if (row.name == name)
			return &row;
	return nullptr;
}

} // namespace

builtin_result builtin_typeset(shell_state& state, char** argv) {
	const std::string_view who{argv[0]};
	// This command's array operands: the ones whose name is a string of this
	// very argv (see shell_state::declaration_operand).
	const auto operand_for = [&](size_t index) -> const shell_state::declaration_operand* {
		for (const auto& op : state.declaration_operands())
			if (op.index == index && op.text == argv[index])
				return &op;
		return nullptr;
	};

	typeset_opts o;
	if (who == "integer")
		o.on |= attr::attr_integer;
	int status = 0;
	char** first = parse_options(who, argv, o, status);
	if (first == nullptr)
		return {status};

	output_sink out{state.captured_output()};
	const bool any_operand = *first != nullptr;

	// THE LISTINGS: -p, -m, +m, and no operand at all.
	if (o.match || o.match_names || (!any_operand && !o.changes())) {
		const listing how = o.print         ? listing::declaration
		                    : o.match_names ? listing::names
		                    : any_operand   ? listing::value
		                                    : listing::full;
		const auto rows = state.variables();
		if (!any_operand) {
			for (const auto& row : rows)
				if (row.assigned || o.print)
					put_listing(out, state, describe(state, row), how, o.print_style);
			return {0};
		}
		for (char** p = first; *p != nullptr; ++p) {
			const std::string_view pattern{*p};
			for (const auto& row : rows) {
				if (!row.assigned || !pattern_match(pattern, row.name))
					continue;
				if (o.changes()) {
					if (!state.change_attributes(row.name, o.on, o.off, o.width))
						status = 1;
					continue;
				}
				put_listing(out, state, describe(state, row), how, o.print_style);
			}
		}
		return {status};
	}
	if (o.print) {
		const auto rows = state.variables();
		if (!any_operand) {
			for (const auto& row : rows)
				put_declaration(out, state, describe(state, row), o.print_style);
			return {0};
		}
		for (char** p = first; *p != nullptr; ++p) {
			const std::string_view arg{*p};
			const std::string_view name = arg.substr(0, arg.find('='));
			const shell_state::variable_row* row = find_row(rows, name);
			if (row != nullptr && (row->assigned || row->readonly || row->exported)) {
				put_declaration(out, state, describe(state, *row), o.print_style);
				continue;
			}
			// An unset local is still declared, and lists as nothing.
			if (state.is_local(name))
				continue;
			report("%.*s: no such variable: %.*s", static_cast<int>(who.size()), who.data(),
			       static_cast<int>(name.size()), name.data());
			status = 1;
		}
		return {status};
	}

	// THE DECLARATIONS, one operand at a time and in order.
	const bool make_local = !o.global && state.scope_level() > 0;
	for (char** p = first; *p != nullptr; ++p) {
		const auto index = static_cast<size_t>(p - argv);
		const shell_state::declaration_operand* op = operand_for(index);
		const std::string_view arg{*p};
		std::string_view name = arg;
		std::string_view value;
		bool has_value = op != nullptr;
		if (op == nullptr) {
			const size_t eq = arg.find('=');
			if (eq != std::string_view::npos) {
				name = arg.substr(0, eq);
				value = arg.substr(eq + 1);
				has_value = true;
			}
		}
		if (!is_name(name)) {
			report("%.*s: %.*s: bad variable name", static_cast<int>(who.size()), who.data(),
			       static_cast<int>(arg.size()), arg.data());
			status = 1;
			continue;
		}

		if (op != nullptr && op->subscripted) {
			// zsh: an element can only be written to a binding this call
			// already has, never made local by its own assignment.
			if (make_local && !state.is_local(name)) {
				report("%.*s: %.*s: can't create local array elements",
				       static_cast<int>(who.size()), who.data(),
				       static_cast<int>(name.size()), name.data());
				status = 1;
				continue;
			}
			std::vector<std::string_view> with(op->values.begin(), op->values.end());
			const bool ok = op->list || op->range
				? state.splice(name, op->first, op->range ? op->last : op->first, with)
				: state.set_element(name, op->first, with[0]);
			if (!ok) {
				shell_state::report_readonly(who, name);
				status = 1;
			}
			continue;
		}

		bool created = false;
		if (make_local) {
			created = state.make_local(name);
		} else if (state.attributes(name) == 0 && !state.is_array(name)) {
			std::string_view ignored;
			if (!state.lookup(name, ignored) && !state.is_readonly(name)) {
				if (!state.set(name, std::string_view{})) {
					shell_state::report_readonly(who, name);
					status = 1;
					continue;
				}
				created = true;
			}
		}

		// A declaration that names an existing binding and changes nothing
		// lists it, as zsh does without TYPESET_SILENT - but never with -g.
		if (!created && !has_value && !o.changes() && !o.global) {
			const auto rows = state.variables();
			if (const auto* row = find_row(rows, name); row != nullptr && row->assigned)
				put_listing(out, state, describe(state, *row), listing::value, 0);
			continue;
		}

		const bool list = op != nullptr && op->list;
		if (o.array && !state.is_array(name)) {
			std::string_view previous;
			const bool had = !created && state.lookup(name, previous) && !previous.empty();
			const std::string kept{previous};
			const std::string_view one[] = {kept};
			if (!state.set_array(name, std::span<const std::string_view>(one, had ? 1 : 0))) {
				shell_state::report_readonly(who, name);
				status = 1;
				continue;
			}
		}
		if (o.readonly_off && state.is_readonly(name)) {
			shell_state::report_readonly(who, name);
			status = 1;
			continue;
		}
		if ((o.on != 0 || o.off != 0) && !state.change_attributes(name, o.on, o.off, o.width)) {
			shell_state::report_readonly(who, name);
			status = 1;
			continue;
		}
		if (o.export_on)
			state.mark_exported(name);
		else if (o.export_off)
			state.unmark_exported(name);
		if (has_value) {
			bool ok = false;
			if (list) {
				std::vector<std::string_view> with(op->values.begin(), op->values.end());
				ok = state.set_array(name, with);
			} else if (o.array) {
				const std::string_view one[] = {op != nullptr ? std::string_view{op->values[0]}
				                                              : value};
				ok = state.set_array(name, one);
			} else {
				ok = state.set(name, op != nullptr ? std::string_view{op->values[0]} : value);
			}
			if (!ok) {
				shell_state::report_readonly(who, name);
				status = 1;
				continue;
			}
		}
		if (o.readonly_on)
			state.mark_readonly(name);
	}
	return {status};
}

// --- setopt and unsetopt ------------------------------------------------------

namespace {

// zsh's spelling of an option name: case and underscores do not count.
std::string option_spelling(std::string_view word) {
	std::string name;
	name.reserve(word.size());
	for (const char c : word) {
		if (c == '_')
			continue;
		name.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
	}
	return name;
}

// One zsh option word, on or off. lesh's table spells some options negated
// (`noglob`, `noclobber`, `noexec`), so zsh's `glob` is `noglob` turned the
// other way, and a `no` prefix in front of a name lesh spells plainly turns
// it off.
bool apply_zsh_option(shell_state& state, std::string_view word, bool enable) {
	const std::string name = option_spelling(word);
	if (name.empty())
		return false;
	auto& opts = state.opts();
	if (shell_state::apply_option_name(opts, name, enable))
		return true;
	if (shell_state::apply_option_name(opts, "no" + name, !enable))
		return true;
	return name.size() > 2 && name.starts_with("no") &&
	       shell_state::apply_option_name(opts, std::string_view{name}.substr(2), !enable);
}

builtin_result run_setopt(shell_state& state, char** argv, bool enable) {
	const std::string_view who{argv[0]};
	char** word = argv + 1;
	if (*word != nullptr && std::strcmp(*word, "--") == 0)
		++word;
	if (*word == nullptr) {
		// zsh lists the options that differ from its defaults; lesh's table
		// has its own defaults, so this lists the options that are on.
		if (!enable)
			return {0};
		output_sink out{state.captured_output()};
		for (const auto& row : shell_state::option_table()) {
			if (row.name.empty() || !(state.opts().*row.field))
				continue;
			out.put(row.name);
			out.put('\n');
		}
		return {0};
	}
	int status = 0;
	for (; *word != nullptr; ++word) {
		if (!apply_zsh_option(state, *word, enable)) {
			report("%.*s: no such option: %s", static_cast<int>(who.size()), who.data(), *word);
			status = 1;
		}
	}
	return {status};
}

} // namespace

builtin_result builtin_setopt(shell_state& state, char** argv) {
	return run_setopt(state, argv, true);
}

builtin_result builtin_unsetopt(shell_state& state, char** argv) {
	return run_setopt(state, argv, false);
}

} // namespace lesh::runtime
