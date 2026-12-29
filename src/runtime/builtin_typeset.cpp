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
// not built), -h, -H, -t and -f each say they are not supported, status 2,
// and nothing changes. -E and -F are floating point.
//
// -T TIES A SCALAR TO AN ARRAY (#367): `typeset -T VAR var [sep]`, see
// shell_state::tie. `+T` is refused as zsh refuses it: unset either side.
//
// THE LISTINGS ARE zsh's. `-p` prints a declaration that reads back (`typeset
// -g -a a=( x y )`, `export e=v`, `typeset -R10 r=v`), `-m` prints `name=value`
// for each name a pattern matches, and `+m` prints the attribute words zsh
// does (`array local unique a`). A value is printed as assigned: `typeset -u
// u=abc` lists `u=abc` and expands to `ABC`.

#include "runtime/builtins.h"

#include "runtime/diagnostic.h"
#include "runtime/executor.h"
#include "runtime/modifiers.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/shell_state.h"
#include "runtime/shopt.h"
#include "substrate/numeric.h"
#include "substrate/shell_name.h"
#include "leshtl/decimal.h"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>

namespace lesh::runtime {

namespace {

using attr = shell_state::attribute;

// One of these builtins' diagnostics: `who: message` positioned as every
// diagnostic is, or under zshdiagnostics as zsh positions a builtin's,
// `(eval):local:1: message` (#285 follow-up).
__attribute__((format(printf, 3, 4)))
void complain(const shell_state& state, std::string_view who, const char* fmt, ...) {
	std::va_list args;
	va_start(args, fmt);
	if (state.opts().on(zsh_opt::opt::zshdiagnostics)) {
		write_zsh_prefix(stderr, who);
		write_visible(stderr, fmt, args);
	} else {
		write_diagnostic_prefix(stderr);
		std::fprintf(stderr, "%.*s: ", static_cast<int>(who.size()), who.data());
		std::vfprintf(stderr, fmt, args);
		write_alias_chain(stderr);
	}
	va_end(args);
	std::fputc('\n', stderr);
}

struct typeset_opts {
	uint8_t on = 0;
	uint8_t off = 0;
	uint32_t width = 0;
	bool array = false;        // -a
	bool assoc = false;        // -A (#365)
	bool global = false;       // -g
	bool export_on = false;    // -x
	bool not_global = false;   // +g
	bool export_off = false;   // +x
	bool readonly_on = false;  // -r
	bool readonly_off = false; // +r
	bool print = false;        // -p
	int print_style = 0;       // -p1: an Array one element per line
	bool match = false;        // -m
	bool match_names = false;  // +m
	bool lists = false;        // zsh's `typeset + name`
	bool is_private = false;   // `private`, and `local -P`
	bool tie = false;          // -T
	bool untie = false;        // +T
	bool reference = false;    // -n: bash's nameref (#469)
	bool unreference = false;  // +n
	bool inherit = false;      // -I: bash's, a local that begins as the caller's
	// -E, -F and -i: the numeric form attr_integer is given, with -E's or
	// -F's precision. `numeric` says one of them was written.
	bool numeric = false;
	char numeric_kind = 0;
	uint8_t precision = 0;
	int8_t base = 0;  // -i N, 0 when no N was given
	uint8_t show = 0;  // -H, -t, -h: display_flags to set, and to clear
	uint8_t show_off = 0;
	// Any letter that changes a variable, as opposed to one that lists.
	[[nodiscard]] bool changes() const noexcept {
		return on != 0 || off != 0 || array || assoc || export_on || export_off || readonly_on ||
		       readonly_off || reference || unreference || (show | show_off) != 0;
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
char** parse_options(const shell_state& state, std::string_view who, char** argv,
                     typeset_opts& o, int& status) {
	char** word = argv + 1;
	// `export` and bash's `readonly` have fewer letters than typeset.
	std::string_view letters;
	if (state.current_emulation().shell == emulation::bash) {
		if (who == "export" || who == "readonly")
			letters = "aAfnp";
		else if (who == "declare" || who == "typeset" || who == "local")
			letters = "aAfFgiIlnprtux";
	} else if (who == "export") {
		letters = "aEFhHiLlpRrTtUuZ";
	} else if (who == "private") {
		letters = "AEFHLRUZahilmprtux";
	}
	for (; *word != nullptr; ++word) {
		const char* w = *word;
		const bool minus = w[0] == '-';
		if (ends_options(state, w)) {
			++word;
			break;
		}
		if ((!minus && w[0] != '+') || w[1] == '\0') {
			// zsh's `typeset +`: the names and what they are, without values.
			if (w[0] == '+' && state.like_zsh())
				o.lists = (o.match_names = *++word == nullptr) == false;
			break;
		}
		for (const char* letter = w + 1; *letter != '\0'; ++letter) {
			if (!letters.empty() && letters.find(*letter) == std::string_view::npos &&
			    (*letter < '0' || *letter > '9')) [[unlikely]] {
				if (state.like_zsh())
					complain(state, who, "bad option: %c%c", minus ? '-' : '+', *letter);
				else
					std::ignore = report_option_error(
						who, args::error{args::error_kind::unknown_option, *letter});
				status = state.like_zsh() ? 1 : 2;
				return nullptr;
			}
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
					o.numeric = minus;
					o.numeric_kind = 0;
					const char* const at = letter;
					char** const in = word;
					const uint32_t base = letter_number(letter, word);
					if ((base < 2 || base > 36) && (letter != at || word != in)) {
						complain(state, who, "invalid base (must be 2 to 36 inclusive): %u", base);
						status = 1;
						return nullptr;
					}
					o.base = static_cast<int8_t>(minus ? base : 0);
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
						complain(state, who, "-g: bad option");
						status = 2;
						return nullptr;
					}
					o.global = minus;
					o.not_global = !minus;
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
				case 'T':
					o.tie = minus;
					o.untie = !minus;
					break;
				case 'E':
				case 'F': {
					// Floating point, attr_integer with a float form.
					flip(attr::attr_integer);
					if (minus) {
						o.numeric = true;
						o.numeric_kind = *letter == 'E' ? 'e' : 'f';
						const char* const at = letter;
						char** const in = word;
						const uint32_t precision = letter_number(letter, word);
						o.precision = static_cast<uint8_t>(precision > 99 ? 99 : precision);
						// A written 0 is ten digits, where none keeps what the variable has.
						if (precision == 0 && (letter != at || word != in))
							o.precision = 10;
					}
					break;
				}
				case 'A':
					if (minus) {
						o.assoc = true;
						break;
					}
					[[fallthrough]];
				case 'f':
				case 'I':
					if (*letter == 'I' && state.current_emulation().shell == emulation::bash) {
						o.inherit = minus;
						break;
					}
					complain(state, who, "%c%c: option not supported", minus ? '-' : '+',
					         *letter);
					status = 2;
					return nullptr;
				case 'h': case 'H': case 't': {
					const uint8_t bit = *letter == 'h'   ? shell_state::hidden
					                    : *letter == 'H' ? shell_state::hide_value
					                                     : shell_state::tagged;
					(minus ? o.show : o.show_off) |= bit;
					(minus ? o.show_off : o.show) &= static_cast<uint8_t>(~bit);
					break;
				}
				case 'P': {
					static constexpr std::size_t private_module = find_zsh_module("zsh/param/private");
					if (who != "local" || !state.module_loaded(private_module)) {
						complain(state, who, "bad option: %c%c", minus ? '-' : '+', *letter);
						status = 1;
						return nullptr;
					}
					o.is_private = minus;
					break;
				}
				case 'n':
					if (state.current_emulation().shell == emulation::bash) {
						o.reference = minus;
						o.unreference = !minus;
						break;
					}
					[[fallthrough]];
				default:
					status = report_option_error(
						who, args::error{args::error_kind::unknown_option, *letter});
					return nullptr;
			}
		}
	}
	return word;
}

// What the quotings below ask of a byte, answered for a whole value in one read:
// the bits of all its bytes together.
enum byte_class : uint8_t {
	odd = 1,             // not a printing ASCII character
	zsh_special = 2,     // quoted by zsh
	bang = 4,            // and `!`, when it is special
	bash_special = 8,    // quoted by bash's `set`, and in a hash's key
	bash_escaped = 16,   // escaped inside bash's double quotes
};
constexpr auto kByteClasses = [] {
	std::array<uint8_t, 256> t{};
	const auto mark = [&](std::string_view bytes, byte_class with) {
		for (const char c : bytes)
			t[static_cast<unsigned char>(c)] |= with;
	};
	for (size_t u = 0; u < t.size(); ++u)
		if (u < 0x20 || u >= 0x7f)
			t[u] = odd;
	mark("#$^*()=|{}[]`<>?~;& \\'\"", zsh_special);
	mark("!", bang);
	mark(" '\"\\|&;()<>!{}*[]?^$`", bash_special);
	mark("\"$`\\", bash_escaped);
	return t;
}();

uint8_t classes_of(std::string_view text) noexcept {
	uint8_t all = 0;
	for (const char c : text)
		all |= kByteClasses[static_cast<unsigned char>(c)];
	return all;
}

// Single quotes, each quote inside as `'\\''` - and, as zsh writes it, no
// empty `''` left at either end by a quote there: `'a'` is `\''a'\'`.
void put_zsh_single_quoted(output_sink& out, std::string_view text) {
	const bool rc = zsh_opt::rc_quotes();
	if (rc)
		out.put('\'');
	for (size_t from = 0;;) {
		const size_t at = text.find('\'', from);
		const std::string_view run = text.substr(from, at - from);
		const bool last = at == std::string_view::npos;
		if (rc) {
			out.put(run);
		} else if (!run.empty() || (from != 0 && !last)) {
			out.put('\'');
			out.put(run);
			out.put('\'');
		}
		if (last)
			break;
		out.put(rc ? "''" : "\\'");
		from = at + 1;
	}
	if (rc)
		out.put('\'');
}

// zsh's quoting for a listed value (quotedzputs): bare when nothing in it is
// special to the shell, `''` when empty, single quotes otherwise.
void put_quoted(output_sink& out, std::string_view text) {
	if (text.empty()) {
		out.put("''");
		return;
	}
	const uint8_t classes = classes_of(text);
	if ((classes & odd) != 0) [[unlikely]] {
		// A byte that does not print makes it `$'...'`; put_trace_word tells one
		// from a character that does.
		tl::string whole;
		put_trace_word(whole, text, emulation::zsh);
		if (whole.view().starts_with("$'")) {
			out.put(whole.view());
			return;
		}
	}
	if ((classes & zsh_special) != 0 || ((classes & bang) != 0 && zsh_opt::bang_is_special()))
		put_zsh_single_quoted(out, text);
	else
		out.put(text);
}

// What the listings need to know about one variable.
struct described {
	std::string_view name;
	bool assigned = false;
	bool is_array = false;
	bool is_hash = false;        // `elements` are the values, `keys` beside them (#365)
	bool declared_only = false;  // bash's `declare -A h`, nothing assigned
	array_view keys;
	bool exported = false;
	bool readonly = false;
	uint8_t attrs = 0;
	uint32_t width = 0;
	char numeric_kind = 0;  // -E or -F
	int8_t base = 0;        // an integer's (shell_state::numeric_base)
	uint32_t level = 0;
	std::string_view value;     // as assigned, for a scalar
	tl::string float_text;      // a float's value in its form, which value views
	array_view elements;
	array_indices indices;  // of `elements`, when there are gaps (#349)
	// A side of a tie (#367): the other side's name, the separator, and the
	// array's elements, which a declaration of either side prints.
	bool tied = false;
	std::string_view partner;
	char separator = ':';
	array_view tie_elements;
	bool reference = false;  // a nameref, `value` its target
	uint8_t display = 0;     // shell_state::display_flags
};

described describe(const shell_state& state, const shell_state::variable_row& row) {
	described d;
	d.name = row.name;
	if (row.is_reference) [[unlikely]] {
		// The questions below would answer for its target.
		d.reference = true;
		d.exported = row.exported;
		d.readonly = row.readonly;
		d.value = row.value;
		return d;
	}
	d.assigned = row.assigned;
	d.is_array = row.is_array;
	d.is_hash = row.is_hash;
	if (!row.assigned && (state.display_flags(row.name) & shell_state::hide_value) != 0) {
		// A loaded module's parameter ($epochtime): a row says it is there,
		// and what it holds is computed.
		d.is_hash = state.is_hash(row.name);
		d.is_array = d.is_hash || state.is_array(row.name);
	}
	d.keys = row.keys;
	d.declared_only = row.is_hash && state.hash_declared_only(row.name);
	d.exported = row.exported;
	d.readonly = row.readonly;
	d.elements = row.elements;
	d.indices = row.indices;
	d.attrs = state.attributes(row.name);
	d.width = state.attribute_width(row.name);
	d.numeric_kind = state.numeric_kind(row.name);
	d.base = state.numeric_base(row.name);
	d.level = state.binding_level(row.name);
	d.display = state.display_flags(row.name);
	// bash's -u and -l change what is stored, zsh's what is shown.
	if ((state.current_emulation().shell == emulation::bash && d.numeric_kind == 0) ||
	    !state.assigned_text(row.name, d.value)) {
		d.value = row.value;
	} else if (d.numeric_kind != 0) [[unlikely]] {
		// A float lists the value in its form, not every digit it keeps.
		// Without the width: `typeset -FL1 f=3.70`.
		if (double real = 0; state.float_value(row.name, real)) {
			char text[shell_state::kFloatTextMax];
			const uint8_t precision = state.numeric_precision(row.name);
			const size_t n = format_float(real, d.numeric_kind, precision != 0 ? precision : 10, text,
			                              sizeof text);
			d.float_text.assign(std::string_view{text, n});
			d.value = d.float_text.view();
		}
	}
	if (shell_state::tie_view t; state.tie_of(row.name, t)) [[unlikely]] {
		d.tied = true;
		d.partner = row.name == t.scalar ? t.array : t.scalar;
		d.separator = t.separator;
		if (parameter_value v; state.lookup_value(t.array, v) && v.is_array)
			d.tie_elements = v.elements;
	}
	return d;
}

// zsh shows `exported` everywhere but on a global scalar, which `export`
// already says.
bool shows_exported(const described& d) noexcept {
	return d.exported && (d.level != 0 || d.is_array) && !(d.tied && d.is_array);
}

void put_value(listing_sink& out, const described& d, int style) {
	if (!d.assigned || (d.display & shell_state::hide_value) != 0)
		return;
	out.put('=');
	if (!d.is_array) {
		put_quoted(out, d.value);
		return;
	}
	if (d.is_hash) {
		// zsh's `( [k]=v [k2]=v2 )`, and `( )` for none - with -p1 `()`, and
		// a pair per line. zsh lists the keys sorted, whatever order its
		// table keeps them in.
		tl::vector<uint32_t> order;
		order.reserve(d.elements.count);
		for (uint32_t i = 0; i < d.elements.count; ++i)
			order.push_back(i);
		std::sort(order.begin(), order.end(),
		          [&](uint32_t a, uint32_t b) { return d.keys[a] < d.keys[b]; });
		if (style == 1 && d.elements.count == 0) {
			out.put("()");
			return;
		}
		out.put(style == 1 ? "(\n" : "( ");
		for (const uint32_t i : order) {
			out.put(style == 1 ? "  [" : "[");
			put_quoted(out, d.keys[i]);
			out.put("]=");
			put_quoted(out, d.elements[i]);
			out.put(style == 1 ? '\n' : ' ');
			out.flush_if_long();
		}
		out.put(')');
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
			out.flush_if_long();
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
		out.flush_if_long();
	}
	out.put(" )");
}

} // namespace

// bash's double quotes for a `declare -p` value: `"`, `$`, a backquote and a
// backslash escaped; or `$'...'` when a byte does not print.
void put_bash_quoted(output_sink& out, std::string_view text) {
	const uint8_t classes = classes_of(text);
	if ((classes & odd) != 0)
		if (tl::string quoted; modifier::append_ansi_c_quoted(text, quoted)) {
			out.put(quoted.view());
			return;
		}
	out.put('"');
	size_t from = 0;
	if ((classes & bash_escaped) != 0)
		for (size_t i = 0; i < text.size(); ++i)
			if ((kByteClasses[static_cast<unsigned char>(text[i])] & bash_escaped) != 0) {
				out.put(text.substr(from, i - from));
				out.put('\\');
				from = i;
			}
	out.put(text.substr(from));
	out.put('"');
}

// A hash key in bash's listing: bare unless a byte in it is special to the
// shell, and `@` and `*`, which would read back as the whole array.
void put_bash_key(output_sink& out, std::string_view key) {
	const auto control = [&] {
		for (const char c : key)
			if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f)
				return true;
		return false;
	};
	const uint8_t classes = classes_of(key);
	if (!key.empty() && key != "@" && key[0] != '~' && key[0] != '#' &&
	    (classes & bash_special) == 0 && ((classes & odd) == 0 || !control()))
		out.put(key);
	else
		put_bash_quoted(out, key);
}

namespace {

// The letters of a declaration in bash's order; false for none.
bool put_bash_letters(output_sink& out, const described& d) {
	bool any = false;
	const auto letter = [&](char c) {
		out.put(c);
		any = true;
	};
	if (d.reference)
		letter('n');
	if (d.is_hash)
		letter('A');
	else if (d.is_array)
		letter('a');
	if ((d.attrs & attr::attr_integer) != 0)
		letter('i');
	if (d.readonly)
		letter('r');
	if (d.exported)
		letter('x');
	if ((d.attrs & attr::attr_lower) != 0)
		letter('l');
	if ((d.attrs & attr::attr_upper) != 0)
		letter('u');
	return any;
}

// `declare -p` under basharrays (#365): bash's form, `declare -Ar h=([k]="v" )`.
void put_bash_elements(listing_sink& out, const described& d) {
	out.put('(');
	for (uint32_t i = 0; i < d.elements.count; ++i) {
		if (i != 0 && !d.is_hash)
			out.put(' ');
		out.put('[');
		if (d.is_hash)
			put_bash_key(out, d.keys[i]);
		else
			out.put(tl::decimal{d.indices.count != 0 ? d.indices.at[i] : int64_t{i}});
		out.put("]=");
		put_bash_quoted(out, d.elements[i]);
		if (d.is_hash)
			out.put(' ');
		out.flush_if_long();
	}
	out.put(')');
}

void put_bash_declaration(listing_sink& out, const described& d) {
	out.put("declare -");
	if (!put_bash_letters(out, d))
		out.put('-');
	out.put(' ');
	out.put(d.name);
	if ((!d.assigned && !(d.reference && !d.value.empty())) || d.declared_only) {
		out.put('\n');
		out.flush();
		return;
	}
	out.put('=');
	if (d.is_hash || d.is_array)
		put_bash_elements(out, d);
	else
		put_bash_quoted(out, d.value);
	out.put('\n');
	out.flush();
}

// A value in bash's `set`: bare unless a byte in it is special to the shell.
void put_bash_listed(output_sink& out, std::string_view text) {
	const uint8_t classes = classes_of(text);
	if ((classes & odd) != 0)
		if (tl::string quoted; modifier::append_ansi_c_quoted(text, quoted)) {
			out.put(quoted.view());
			return;
		}
	bool plain = (classes & bash_special) == 0 && !text.starts_with('#');
	for (size_t i = text.find('~'); plain && i != std::string_view::npos; i = text.find('~', i + 1))
		plain = i != 0 && text[i - 1] != '=' && text[i - 1] != ':';
	if (plain)
		out.put(text);
	else
		put_quoted(out, text);
}

// `typeset -p`: a declaration that reads back.
// `posix_readonly` is `readonly -p`'s, which names itself under posixbuiltins.
void put_declaration(listing_sink& out, const shell_state& state, const described& d, int style,
                     bool posix_readonly = false) {
	if (state.opts().on(zsh_opt::opt::basharrays)) [[unlikely]] {
		put_bash_declaration(out, d);
		return;
	}
	const uint32_t current = state.scope_level();
	posix_readonly = posix_readonly && !(d.exported && !d.is_array) && state.like_zsh() &&
	                 state.opts().on(zsh_opt::opt::posixbuiltins);
	if (posix_readonly)
		out.put("readonly");
	else if (current > 0 && d.level >= current)
		out.put("typeset");
	else if (d.exported && !d.is_array)
		out.put("export");
	else if (current > 0)
		out.put("typeset -g");
	else
		out.put("typeset");
	// The letters in zsh's order (params.c, pmtypes); a width closes its group.
	bool open = false;
	const auto letter = [&](char c, int64_t number) {
		if (!open) {
			out.put(" -");
			open = true;
		}
		out.put(c);
		if (number != 0) {
			out.put(tl::decimal{number});
			open = false;
		}
	};
	if ((d.attrs & attr::attr_integer) != 0)
		letter(d.numeric_kind == 'e' ? 'E' : d.numeric_kind == 'f' ? 'F' : 'i',
		       d.numeric_kind == 0 ? d.base : 0);
	if (d.is_hash)
		letter('A', 0);
	else if (d.is_array)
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
	if (d.readonly && !posix_readonly)
		letter('r', 0);
	if ((d.display & shell_state::tagged) != 0)
		letter('t', 0);
	if (shows_exported(d))
		letter('x', 0);
	if ((d.attrs & attr::attr_unique) != 0)
		letter('U', 0);
	if (d.tied) [[unlikely]] {
		// zsh's `typeset -T PATH path=( /bin )`, `typeset -aT PATH path=( ... )`
		// for the array side, the separator after when it is not a colon.
		letter('T', 0);
		const std::string_view scalar = d.is_array ? d.partner : d.name;
		const std::string_view array = d.is_array ? d.name : d.partner;
		out.put(' ');
		out.put(scalar);
		out.put(' ');
		out.put(array);
		described list = d;
		list.assigned = true;
		list.is_array = true;
		list.elements = d.tie_elements;
		put_value(out, list, style);
		if (d.separator != ':') {
			out.put(' ');
			// A NUL is an empty separator, as zsh writes it and as `typeset -T` reads it.
			put_quoted(out, std::string_view{&d.separator, d.separator == 0 ? size_t{0} : size_t{1}});
		}
		out.put('\n');
		out.flush();
		return;
	}
	out.put(' ');
	out.put(d.name);
	put_value(out, d, style);
	out.put('\n');
	out.flush();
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
			word(tl::decimal{d.width});
	};
	if ((d.attrs & attr::attr_integer) != 0) {
		word(d.numeric_kind != 0 ? "float" : "integer");
		if (d.numeric_kind == 0 && d.base != 0)
			word(tl::decimal{d.base});
	}
	if (d.is_hash)
		word("association");
	else if (d.is_array)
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
	if ((d.display & shell_state::tagged) != 0)
		word("tagged");
	if (shows_exported(d))
		word("exported");
	if ((d.attrs & attr::attr_unique) != 0)
		word("unique");
	if (d.tied) {
		word("tied");
		word(d.partner);
	}
}

// zsh's typesettounset: a name declared without a value has none.
bool declares_unset(const shell_state& state) noexcept {
	static constexpr auto row = static_cast<size_t>(zsh_opt::row("typesettounset"));
	return state.zsh_option_on(row) && state.like_zsh();
}

enum class listing : uint8_t { declaration, value, names, full };

void put_listing(listing_sink& out, const shell_state& state, const described& d, listing how,
                 int style, bool posix_readonly = false) {
	switch (how) {
		case listing::declaration:
			put_declaration(out, state, d, style, posix_readonly);
			return;
		case listing::value:
			out.put(d.name);
			put_value(out, d, 0);
			out.put('\n');
			out.flush();
			return;
		case listing::names:
			put_attribute_words(out, d);
			out.put(d.name);
			out.put('\n');
			out.flush();
			return;
		case listing::full:
			put_attribute_words(out, d);
			out.put(d.name);
			put_value(out, d, 0);
			out.put('\n');
			out.flush();
			return;
	}
}

const shell_state::variable_row* find_row(const tl::vector<shell_state::variable_row>& rows,
                                          std::string_view name) {
	for (const auto& row : rows)
		if (row.name == name)
			return &row;
	return nullptr;
}

// An operand's values as views, for the array writers' spans.
tl::vector<std::string_view> views_of(const tl::vector<tl::string>& values) {
	tl::vector<std::string_view> out;
	out.reserve(values.size());
	for (const tl::string& one : values)
		out.push_back(one.view());
	return out;
}

// `typeset -T SCALAR[=value] array[=(list)] [sep]` (#367), zsh's wording for
// each refusal. Inside a function both names are made local first, and the
// local pair is the one tied.
int declare_tie(shell_state& state, std::string_view who, char** argv, char** first,
                const typeset_opts& o) {
	size_t count = 0;
	for (char** p = first; *p != nullptr; ++p)
		++count;
	if (count < 2) {
		complain(state, who, "-T requires names of scalar and array");
		return 1;
	}
	if (count > 3) {
		complain(state, who, "too many arguments for -T");
		return 1;
	}
	const auto operand_for = [&](char** p) -> const shell_state::declaration_operand* {
		const auto index = static_cast<size_t>(p - argv);
		for (const auto& op : state.declaration_operands())
			if (op.index == index && op.text == argv[index])
				return &op;
		return nullptr;
	};
	struct side {
		std::string_view name;
		const shell_state::declaration_operand* op = nullptr;
		std::string_view value;
		bool has_value = false;
	};
	side sides[2];
	for (int i = 0; i < 2; ++i) {
		side& one = sides[i];
		const std::string_view arg = state.argument(first[i]);
		one.name = arg;
		one.op = operand_for(first + i);
		one.has_value = one.op != nullptr;
		if (one.op == nullptr) {
			if (const size_t eq = arg.find('='); eq != std::string_view::npos) {
				one.name = arg.substr(0, eq);
				one.value = arg.substr(eq + 1);
				one.has_value = true;
			}
		}
		if (!shell_name::is(one.name) || (one.op != nullptr && one.op->subscripted)) {
			complain(state, who, "%.*s: bad variable name", static_cast<int>(arg.size()), arg.data());
			return 1;
		}
	}
	const side& scalar = sides[0];
	const side& array = sides[1];
	if (scalar.has_value && array.has_value) {
		complain(state, who, "only one tied parameter can have value: %.*s",
		         static_cast<int>(scalar.name.size()), scalar.name.data());
		return 1;
	}
	if (scalar.op != nullptr && scalar.op->list) {
		complain(state, who, "%.*s: attempt to assign array value to non-array",
		         static_cast<int>(scalar.name.size()), scalar.name.data());
		return 1;
	}
	// zsh joins with the separator's first byte, and with NUL for an empty one.
	const char separator = count == 3 ? first[2][0] : ':';

	if (!o.global && state.scope_level() > 0) {
		state.make_local(scalar.name);
		state.make_local(array.name);
	}
	switch (state.tie(scalar.name, array.name, separator)) {
		case shell_state::tie_refusal::none:
			break;
		case shell_state::tie_refusal::special: {
			shell_state::tie_view t;
			const bool scalar_special = state.tie_of(scalar.name, t);
			if (!scalar_special)
				(void)state.tie_of(array.name, t);
			const std::string_view named = scalar_special ? scalar.name : array.name;
			const std::string_view partner = named == t.scalar ? t.array : t.scalar;
			complain(state, who, "%.*s special parameter can only be tied to special parameter %.*s",
			         static_cast<int>(named.size()), named.data(),
			         static_cast<int>(partner.size()), partner.data());
			return 1;
		}
		case shell_state::tie_refusal::itself:
			complain(state, who, "can't tie a variable to itself: %.*s",
			         static_cast<int>(scalar.name.size()), scalar.name.data());
			return 1;
		case shell_state::tie_refusal::array_tied:
			complain(state, who, "already tied as non-scalar: %.*s",
			         static_cast<int>(scalar.name.size()), scalar.name.data());
			return 1;
		case shell_state::tie_refusal::separator:
			complain(state, who, "cannot change the join character of special tied parameters");
			return 1;
		case shell_state::tie_refusal::readonly:
			shell_state::report_readonly({}, array.name);
			return 1;
		case shell_state::tie_refusal::scalar_tied:
			complain(state, who, "can't tie already tied scalar: %.*s",
			         static_cast<int>(scalar.name.size()), scalar.name.data());
			return 1;
	}
	int status = 0;
	const auto refused = [&](std::string_view name) {
		shell_state::report_readonly(who, name);
		status = 1;
	};
	// The attributes go on both sides; -U then uniquifies each side's writes.
	if (o.on != 0 || o.off != 0) {
		if (!state.change_attributes(scalar.name, o.on, o.off, o.width))
			refused(scalar.name);
		if (!state.change_attributes(array.name, o.on, o.off, o.width))
			refused(array.name);
	}
	if (o.export_on)
		state.mark_exported(scalar.name);
	else if (o.export_off)
		state.unmark_exported(scalar.name);
	state.change_display_flags(scalar.name, o.show, o.show_off);
	state.change_display_flags(array.name, o.show, o.show_off);
	if (scalar.has_value &&
	    !state.set(scalar.name, scalar.op != nullptr ? std::string_view{scalar.op->values[0]}
	                                                 : scalar.value))
		refused(scalar.name);
	if (array.has_value) {
		bool ok = false;
		if (array.op != nullptr) {
			const tl::vector<std::string_view> with = views_of(array.op->values);
			ok = state.set_array(array.name, {with.data(), with.size()});
		} else {
			const std::string_view one[] = {array.value};
			ok = state.set_array(array.name, one);
		}
		if (!ok)
			refused(array.name);
	}
	if (o.readonly_on) {
		state.mark_readonly(scalar.name);
		state.mark_readonly(array.name);
	}
	return status;
}

// dash's `local x` keeps the outer value, and bash's leaves x unset, but for
// the value and the export of a prefix, `x=1 f`. False when x is an Array or
// cannot be local.
[[gnu::cold, gnu::noinline]] bool bare_local(shell_state& state, std::string_view name) {
	tl::small_string outer;
	std::string_view now;
	const bool temporary = state.is_temporary(name);
	const bool set = (temporary || state.current_emulation().shell == emulation::sh) &&
	                 state.lookup(name, now);
	if (set)
		outer.assign(now);
	const bool exported =
		state.current_emulation().shell == emulation::bash && state.is_exported(name);
	if (state.is_array(name) || !state.make_local(name))
		return false;
	if (set)
		(void)state.set(name, outer.view());
	if (temporary)
		state.mark_exported(name);
	else if (!set)
		(void)state.unset(name);
	if (exported)
		state.mark_exported(name);
	return true;
}

// bash's `declare -n name[=target]` and `+n` (#469). False when refused, with
// the reason reported. `list`: the operand was `name=(...)` or `name[i]=`.
[[gnu::cold, gnu::noinline]] bool declare_reference(shell_state& state, std::string_view who,
                                                    std::string_view name, bool list,
                                                    bool has_value, std::string_view value,
                                                    bool make_local, const typeset_opts& o) {
	if (state.reference_is_readonly(name)) {
		report("%.*s: readonly variable", static_cast<int>(name.size()), name.data());
		return false;
	}
	if (make_local)
		(void)state.make_local(name);
	const bool was = state.is_reference(name);
	if (o.unreference) {
		state.clear_reference(name);
		return !has_value || state.set(name, value);
	}
	if (list || (!was && state.is_array(name))) {
		complain(state, who, "%.*s: reference variable cannot be an array",
		         static_cast<int>(name.size()), name.data());
		return false;
	}
	// Without a target the text it has is one: `r=x; declare -n r`.
	tl::string target{value};
	if (!has_value) {
		if (std::string_view now; !was && state.lookup(name, now))
			target.assign(now);
		else if (state.reference_target(name, now))
			target.assign(now);
	}
	if (target.view() == name && state.scope_level() > 0)
		complain(state, who, "warning: %.*s: circular name reference",
		         static_cast<int>(name.size()), name.data());
	if (!state.set_reference(name, target.view()))
		return false;
	state.mark_reference(name, o.readonly_on, o.export_on);
	return true;
}

// An operand's subscript as it was written: `[2]`, `[1,3]`, a hash's `[key]`.
[[gnu::cold]] void put_subscript(tl::string& element, const shell_state::declaration_operand& op) {
	element += '[';
	if (op.hash_key) {
		element += op.key.view();
	} else {
		element += tl::decimal{op.first};
		if (op.range) {
			element += ',';
			element += tl::decimal{op.last};
		}
	}
	element += ']';
}

// zsh's error abort; in bash, where an array assignment is refused before the
// builtin runs, the rest of the line.
constexpr builtin_result kAborts{1, control_flow::exit_shell, 1, failure_kind::aborts};

// What `name` holds, for a `+=( ... )` to go on from: a scalar is element 0.
[[gnu::cold, gnu::noinline]] void append_elements(const shell_state& state, std::string_view name,
                                                  tl::vector<tl::string>& out) {
	parameter_value now;
	if (!state.lookup_value(name, now))
		return;
	if (!now.is_array) {
		out.emplace_back(now.scalar);
		return;
	}
	for (uint32_t i = 0; i < now.elements.count; ++i)
		out.emplace_back(now.elements[i]);
}

// bash's `declare a=(x [3]=y z)` (#349), as the executor's apply_indexed_list
// does it: each subscript is evaluated and its element written in turn, up to
// one that is refused.
[[gnu::cold, gnu::noinline]] builtin_result put_indexed_list(
	shell_state& state, std::string_view name, const shell_state::declaration_operand& op) {
	uint64_t next = static_cast<uint64_t>(state.element_index(name, -1)) + 1;
	for (size_t i = 0; i + 1 < op.values.size(); i += 2) {
		const uint8_t kind = op.mixed ? op.plain[i / 2] : 0;
		const std::string_view key = op.values[i];
		int64_t written = 0;
		if (kind != 1) {
			const arithmetic_result r = evaluate(key, state);
			if (!r.ok) {
				report("%.*s: %s", static_cast<int>(key.size()), key.data(),
				       r.error != nullptr ? r.error : "bad array subscript");
				return kAborts;
			}
			written = r.value;
		}
		if (state.put_listed(name, kind == 1 ? nullptr : &written, op.values[i + 1], kind == 2, next))
			continue;
		tl::string element;
		if (kind == 1) {
			element.append(name);
		} else {
			element += '[';
			element.append(key);
			element.append(kind == 2 ? "]+=" : "]=");
			element.append(op.values[i + 1]);
		}
		shell_state::report_readonly({}, element);
		return kAborts;
	}
	return {0};
}

// bash's `declare a[3]=x`, `local a[3]=x` and, with no value, `declare a[3]`,
// which declares the array alone (#349). `element` is how it was written.
[[gnu::cold, gnu::noinline]] int declare_element(shell_state& state, std::string_view who,
                                                 std::string_view name, std::string_view element,
                                                 int64_t written,
                                                 std::optional<std::string_view> value, bool append,
                                                 bool make_local, const typeset_opts& o) {
	if (who == "export" || who == "readonly") {
		complain(state, who, "`%.*s': not a valid identifier", static_cast<int>(element.size()),
		         element.data());
		return 1;
	}
	if (make_local && state.make_local(name))
		(void)state.set_array(name, {});
	const int64_t at = zsh_opt::subscript_index(written, true);
	const bool ok = !value ? state.is_array(name) || state.append_array(name, {})
	                : append ? state.append_element(name, at, *value)
	                         : state.set_element(name, at, *value);
	if (!ok) {
		shell_state::report_readonly(who, state.is_readonly(name) ? name : element);
		return 1;
	}
	if (o.export_on)
		state.mark_exported(name);
	if (o.readonly_on)
		state.mark_readonly(name);
	return 0;
}

[[gnu::cold, gnu::noinline]] bool live_seconds(shell_state& state, const typeset_opts& o,
                                              std::string_view name) {
	if (name != "SECONDS" || !state.is_computed(name))
		return false;
	state.set_seconds_digits(o.numeric_kind != 0 ? (o.precision != 0 ? o.precision : 10) : -1);
	return true;
}

} // namespace

void list_bash_variables(const shell_state& state, listing_sink& out) {
	for (const auto& row : state.variables()) {
		if (!row.assigned && !row.is_reference)
			continue;
		const described d = describe(state, row);
		out.put(d.name);
		out.put('=');
		if (d.is_hash || d.is_array)
			put_bash_elements(out, d);
		else
			put_bash_listed(out, d.value);
		out.put('\n');
		out.flush();
	}
	// `(set -o posix; set)` is how a bash script lists its variables alone.
	if ((state.opts().shopts & shopt::kPosix) != 0)
		return;
	for (const std::string_view name : state.function_names()) {
		tl::string text;
		write_function_text(text, state, name);
		out.put(text.view());
	}
}

// An operand that is no name: bash's `local -` keeps the `set` options and is
// true, the rest is reported.
[[gnu::cold, gnu::noinline]] static bool takes_or_refuses_word(
	shell_state& state, std::string_view who, std::string_view name, std::string_view arg) {
	const bool in_bash = state.current_emulation().shell == emulation::bash;
	if (in_bash && who == "local" && arg == "-") {
		state.localize_set_options();
		return true;
	}
	const char* format = in_bash ? "`%.*s': not a valid identifier" : "%.*s: bad variable name";
	// zsh's `{X}` is a redirection's fd variable, which a declaration cannot hold.
	if (name.size() > 2 && name.front() == '{' && name.back() == '}' &&
	    shell_name::is(name.substr(1, name.size() - 2)))
		format = "not valid in this context: %.*s";
	complain(state, who, format, static_cast<int>(arg.size()), arg.data());
	return false;
}

namespace {

// What dash does after a word `local` cannot take: a script ends.
[[gnu::cold]] builtin_result ends_script(const shell_state& state) {
	return {2, state.interactive() ? control_flow::normal : control_flow::exit_shell};
}

[[gnu::cold, gnu::noinline]] builtin_result refuse_scalar(const shell_state& state, std::string_view who,
                                                          std::string_view name) {
	complain(state, who, "%.*s: inconsistent type for assignment", static_cast<int>(name.size()),
	         name.data());
	return kAborts;
}

// `local path=` is an empty array, where `path=` has one empty element.
[[gnu::cold, gnu::noinline]] bool made_empty_list(shell_state& state, std::string_view name) {
	shell_state::tie_view t;
	return state.tie_of(name, t) && name == t.array && state.set_array(name, {});
}

} // namespace

builtin_result builtin_typeset(shell_state& state, char** argv) {
	const std::string_view who{argv[0]};
	// `-f` and `+f` are about functions, not variables, and so is bash's
	// `declare -F` - which in zsh is a floating-point attribute.
	const bool in_bash = state.current_emulation().shell == emulation::bash;
	const bool bash_f = in_bash && (who == "declare" || who == "typeset");
	if (in_bash && who == "local" && state.scope_level() == 0) [[unlikely]] {
		report("local: can only be used in a function");
		return {1};
	}
	if (state.current_emulation().shell == emulation::sh && who == "local" &&
	    state.scope_level() == 0) [[unlikely]] {
		report("local: not in a function");
		// The end of a script, dot script or not, and of the line at a prompt.
		return {2, control_flow::exit_shell, 1,
		        state.interactive() ? failure_kind::aborts : failure_kind::usage};
	}
	for (size_t i = 1; argv[i] != nullptr && (argv[i][0] == '-' || argv[i][0] == '+') &&
	                   argv[i][1] != '\0' && std::strcmp(argv[i], "--") != 0;
	     ++i)
		for (const char* c = argv[i] + 1; *c != '\0'; ++c)
			if (*c == 'f' || (bash_f && *c == 'F'))
				return typeset_functions(state, argv);
	// This command's array operands: the ones whose name is a string of this
	// very argv (see shell_state::declaration_operand).
	const auto operand_for = [&](size_t index) -> const shell_state::declaration_operand* {
		for (const auto& op : state.declaration_operands())
			if (op.index == index && op.text == argv[index])
				return &op;
		return nullptr;
	};

	typeset_opts o;
	if (who == "integer" || who == "float") {
		o.on |= attr::attr_integer;
		o.numeric = true;
		o.numeric_kind = who == "float" ? 'e' : 0;
	}
	o.is_private = who == "private";
	if (o.is_private) [[unlikely]]
		state.note_module_used('b', "private");
	int status = 0;
	char** first = parse_options(state, who, argv, o, status);
	if (first == nullptr)
		return state.like_zsh() ? kZshRefused : builtin_result{status};
	// zsh's `readonly` is `typeset -r` (#285 follow-up; run_declaration sends it
	// here without posixbuiltins), and its listings list only the readonly names,
	// `name=value` bare and `typeset -r ...` with -p. The -r is taken AFTER the
	// listing tests below, which ask whether anything else would change.
	const bool readonly_builtin = who == "readonly";
	// `export` is `typeset -gx`, and bash's `readonly` a `declare -gr`, once
	// run_declaration sends them here.
	const bool export_builtin = who == "export";
	const bool bash_shell = state.current_emulation().shell == emulation::bash;
	const bool unexport = export_builtin && bash_shell && o.reference;
	if (unexport)
		o.reference = false;
	// zsh's globalexport, on by default: `typeset -x` in a function is
	// `typeset -gx`, and `local -x` and `typeset +g -x` are not.
	static constexpr auto kGlobalExport = static_cast<size_t>(zsh_opt::row("globalexport"));
	if (o.export_on && !o.global && !o.not_global && who != "local" && !o.is_private && state.scope_level() > 0 &&
	    state.like_zsh() && state.zsh_option_on(kGlobalExport)) [[unlikely]]
		o.global = true;
	if (export_builtin || (readonly_builtin && bash_shell)) {
		o.global = true;
		// bash's -p with operands declares them.
		o.print = o.print && !(bash_shell && *first != nullptr);
	}
	// bash's `declare -px`: the letters say which to list, all of them asked.
	const bool any_operand = *first != nullptr;
	const bool filters = bash_shell && (o.print || !any_operand) &&
	                     (o.changes() || o.array || o.assoc || o.reference);
	const auto listed = [&](const shell_state::variable_row& row) {
		if (filters) [[unlikely]]
			return (!o.reference || row.is_reference) && (!o.readonly_on || row.readonly) &&
			       (!o.export_on || row.exported) && (!o.array || (row.is_array && !row.is_hash)) &&
			       (!o.assoc || row.is_hash) &&
			       (o.on == 0 || (!row.is_reference && (state.attributes(row.name) & o.on) == o.on));
		// zsh's `readonly -p` leaves out what the shell itself keeps read-only.
		return (!readonly_builtin || (row.readonly && (row.name != "PPID" || !state.like_zsh()))) &&
		       (!export_builtin || row.exported);
	};

	listing_sink out{state.captured_output()};

	// +T: alone it lists the tied names, and with a name it is refused.
	if (o.untie) {
		if (any_operand) {
			complain(state, who, "use unset to remove tied variables");
			return {1};
		}
		for (const auto& row : state.variables()) {
			if (shell_state::tie_view t; row.assigned && state.tie_of(row.name, t)) {
				out.put(row.name);
				out.put('\n');
			}
		}
		return {0};
	}
	if (o.tie && !o.print && !o.match && !o.match_names) {
		o.export_on = o.export_on || export_builtin;
		o.readonly_on = o.readonly_on || readonly_builtin;
		return {declare_tie(state, who, argv, first, o)};
	}

	// bash's listings: `set`'s for a bare `declare`, and `declare -p`'s for the
	// rest, a `local` listing the call's own.
	if (bash_shell && !any_operand && !o.match && !o.match_names) [[unlikely]] {
		if (!o.print && !filters && (who == "declare" || who == "typeset")) {
			list_bash_variables(state, out);
			return {0};
		}
		const auto rows = state.variables();
		if (who == "local") {
			for (const std::string_view name : state.local_names()) {
				const shell_state::variable_row* const row = find_row(rows, name);
				const shell_state::variable_row unset{.name = name};
				if (row == nullptr ? !filters : listed(*row))
					put_bash_declaration(out, describe(state, row != nullptr ? *row : unset));
			}
			return {0};
		}
		for (const auto& row : rows)
			if (listed(row))
				put_bash_declaration(out, describe(state, row));
		return {0};
	}

	if (o.reference && !o.print && !any_operand) [[unlikely]] {
		for (const auto& row : state.variables())
			if (row.is_reference)
				put_declaration(out, state, describe(state, row), o.print_style);
		return {0};
	}

	// THE LISTINGS: -p, -m, +m, and no operand at all.
	if (o.match || o.match_names || (!any_operand && !o.changes())) {
		const listing how = o.print         ? listing::declaration
		                    : o.match_names ? listing::names
		                    : any_operand || readonly_builtin || export_builtin || who == "set"
		                        ? listing::value
		                                                      : listing::full;
		const auto rows = state.variables();
		if (!any_operand) {
			for (const auto& row : rows)
				if ((row.assigned || o.print) && listed(row))
					put_listing(out, state, describe(state, row), how, o.print_style,
					            readonly_builtin);
			return {0};
		}
		for (char** p = first; *p != nullptr; ++p) {
			const std::string_view pattern{*p};
			for (const auto& row : rows) {
				if (!row.assigned || !listed(row) || !state.name_matches(pattern, row.name))
					continue;
				if (o.changes() || o.not_global) {
					// zsh's `typeset +g -m`: each of them becomes a local without a value.
					if (o.not_global && state.like_zsh() && state.scope_level() > 0)
						(void)state.make_local(row.name, (o.show & shell_state::hidden) != 0);
					if ((o.show | o.show_off) != 0)
						state.change_display_flags(row.name, o.show, o.show_off);
					if (o.numeric && (o.on & attr::attr_integer) != 0)
						state.set_numeric_format(row.name, o.numeric_kind, o.precision, o.base);
					if (!state.change_attributes(row.name, o.on, o.off, o.width))
						status = 1;
					continue;
				}
				described d = describe(state, row);
				if (how == listing::value)
					d.display = 0;  // asked for by name, -H shows it
				put_listing(out, state, d, how, o.print_style);
			}
		}
		return {status};
	}
	// zsh's `typeset -x`, and -p with it: the variables that have what the
	// letters say.
	if (!any_operand && state.like_zsh() && !o.reference) {
		for (const auto& row : state.variables()) {
			if (!row.assigned || !listed(row))
				continue;
			const described d = describe(state, row);
			if ((o.export_on && d.exported) || (o.readonly_on && d.readonly) ||
			    (o.array && d.is_array && !d.is_hash) || (o.assoc && d.is_hash) ||
			    ((d.attrs & o.on) != 0 && (d.numeric_kind == 0 || o.numeric_kind != 0) &&
			     (o.numeric_kind == 0 || d.numeric_kind != 0)) || (d.display & o.show) != 0)
				put_listing(out, state, d, o.print ? listing::declaration : listing::value,
				            o.print_style);
		}
		return {0};
	}
	if (o.print) {
		const auto rows = state.variables();
		if (!any_operand) {
			for (const auto& row : rows)
				if (listed(row))
					put_declaration(out, state, describe(state, row), o.print_style);
			return {0};
		}
		for (char** p = first; *p != nullptr; ++p) {
			const std::string_view arg{*p};
			const std::string_view name = arg.substr(0, arg.find('='));
			const shell_state::variable_row* row = find_row(rows, name);
			if (state.call_list_named(name) != shell_state::call_list::none) [[unlikely]] {
				parameter_value calls;
				const bool any = state.lookup_value(name, calls);
				put_bash_declaration(out, describe(state, {.name = name, .assigned = any,
				                                           .readonly = name == "BASH_VERSINFO",
				                                           .is_array = true,
				                                           .elements = calls.elements}));
				continue;
			}
			// bash declares what nothing has assigned too: $SECONDS, $SHELLOPTS.
			if (std::string_view value; (row == nullptr || !row->assigned) &&
			                            (bash_shell || state.like_zsh()) &&
			                            state.computed_value(name, value)) {
				const shell_state::variable_row computed{
					.name = name, .value = value, .assigned = true,
					.exported = row != nullptr && row->exported,
					.readonly = state.is_bash_option_list(name)};
				described d = describe(state, computed);
				if (name == "RANDOM" || name == "SECONDS" || name == "SRANDOM" || name == "BASHPID" ||
				    name == "COLUMNS" || name == "LINES")
					d.attrs |= attr::attr_integer;
				put_declaration(out, state, d, o.print_style);
				continue;
			}
			if (row != nullptr && (state.display_flags(name) & shell_state::is_private) != 0) [[unlikely]]
				continue;  // zsh's -p has no way to write one
			if (row != nullptr && (row->assigned || row->readonly || row->exported ||
			                       state.current_emulation().shell == emulation::bash ||
			                       declares_unset(state))) {
				put_declaration(out, state, describe(state, *row), o.print_style);
				continue;
			}
			if (parameter_value live; state.zsh_array_named(name) != shell_state::zsh_array::none &&
			                          state.lookup_value(name, live)) {
				put_declaration(out, state,
				                describe(state, {.name = name, .assigned = true, .is_array = true,
				                                 .elements = live.elements}),
				                o.print_style);
				continue;
			}
			// An unset local is still declared, and lists as nothing.
			if (state.is_local(name)) {
				if (bash_shell)
					put_bash_declaration(out, describe(state, {.name = name}));
				continue;
			}
			complain(state, who, bash_shell ? "%.*s: not found" : "no such variable: %.*s",
			         static_cast<int>(name.size()), name.data());
			status = 1;
		}
		return {status};
	}
	if (readonly_builtin) {
		o.readonly_on = true;
		o.readonly_off = false;
	}
	if (export_builtin) {
		o.export_on = !unexport;
		o.export_off = unexport;
	}

	// THE DECLARATIONS, one operand at a time and in order.
	const bool make_local = !o.global && state.scope_level() > 0;
	const shell_state::creation_hold declares{state, shell_state::creation::quiet};
	// sh and bash have their own answer to a bare `local x`.
	const emulation shell = state.current_emulation().shell;
	const bool bare_differs =
		(shell == emulation::sh || shell == emulation::bash) && make_local && !o.changes();
	for (char** p = first; *p != nullptr; ++p) {
		const auto index = static_cast<size_t>(p - argv);
		const shell_state::declaration_operand* op = operand_for(index);
		// With `op` the value is not read from the word, so a NUL is not asked for.
		const std::string_view arg = op != nullptr ? std::string_view{*p} : state.argument(*p);
		std::string_view name = arg;
		std::string_view value;
		bool has_value = op != nullptr;
		bool append = op != nullptr && op->append;
		if (op == nullptr) {
			const size_t eq = arg.find('=');
			if (eq != std::string_view::npos) {
				name = arg.substr(0, eq);
				value = arg.substr(eq + 1);
				has_value = true;
				// bash's `declare a+=x`.
				if (bash_shell && name.ends_with('+')) {
					name.remove_suffix(1);
					append = true;
				}
			}
		}
		if (append && !bash_shell) [[unlikely]] {
			complain(state, who, "not valid in this context: %.*s+", static_cast<int>(name.size()),
			         name.data());
			return kAborts;
		}
		if (!shell_name::is(name) && op == nullptr && name.size() > 2 && name.back() == ']')
			[[unlikely]] {
			// `typeset "h[key]=v"`, quoted so no assignment was parsed: the
			// text between the brackets is the key as it stands (#394), or a
			// plain index of an Array.
			const size_t bracket = name.find('[');
			const std::string_view base = name.substr(0, bracket);
			const std::string_view sub =
				bracket == std::string_view::npos
					? std::string_view{}
					: name.substr(bracket + 1, name.size() - bracket - 2);
			if (bracket != std::string_view::npos && shell_name::is(base) && !state.is_hash(base) &&
			    state.opts().on(zsh_opt::opt::basharrays)) {
				// bash: arithmetic, and without a value the array alone.
				const tl::string text = has_value ? state.subscript_text(sub) : tl::string{};
				const bool blank = text.view().empty() && !sub.empty();  // `a[$i]` with no `i` is 0
				const arithmetic_result r = blank ? arithmetic_result{} : evaluate(text.view(), state);
				if (has_value && !blank && !r.ok) {
					report("%.*s: %s", static_cast<int>(sub.size()), sub.data(),
					       r.error != nullptr ? r.error : "bad array subscript");
					return kAborts;
				}
				status = std::max(
					status, declare_element(state, who, base, name, r.value,
				                            has_value ? std::optional{value} : std::nullopt, append,
				                            make_local, o));
				continue;
			}
			if (bracket != std::string_view::npos && shell_name::is(base)) {
				int64_t index = 0;
				const auto parsed = std::from_chars(sub.data(), sub.data() + sub.size(), index);
				bool numeric = parsed.ec == std::errc{} && parsed.ptr == sub.data() + sub.size();
				if (!numeric && !in_bash && !state.is_hash(base) &&
				    sub.find_first_of(",@*") == std::string_view::npos && !sub.starts_with('(')) {
					// `typeset 'a[i+1]=v'`, quoted: arithmetic.
					const tl::string text = state.subscript_text(sub);
					const arithmetic_result r = evaluate(text.view(), state);
					numeric = !text.view().empty() && r.ok;
					index = r.value;
				}
				if (o.is_private && make_local) {
					complain(state, who, "%.*s: can't create local array elements",
					         static_cast<int>(name.size()), name.data());
					return kAborts;
				}
				if (make_local && !state.is_local(base)) {
					complain(state, who, "%.*s: can't create local array elements",
					         static_cast<int>(name.size()), name.data());
					if (!in_bash)
						return kAborts;
					status = 1;
					continue;
				}
				if (state.is_hash(base) || numeric) {
					const bool ok = state.is_hash(base)
						? state.set_key(base,
						                in_bash ? state.subscript_text(sub).view() : sub, value,
						                false)
						: state.set_element(
							  base,
							  zsh_opt::subscript_index(index,
							                           state.opts().on(zsh_opt::opt::ksharrays)),
							  value);
					if (!ok) {
						shell_state::report_readonly(who, base);
						status = 1;
					}
					continue;
				}
			}
		}
		if (!shell_name::is(name)) {
			if (state.like_zsh() && !(name.size() > 2 && name.front() == '{' &&
			                          name.back() == '}' &&
			                          shell_name::is(name.substr(1, name.size() - 2))))
				return refuse_name(state, who, name);
			if (takes_or_refuses_word(state, who, name, arg))
				continue;
			if (shell == emulation::sh && make_local)
				return ends_script(state);
			status = 1;
			continue;
		}

		// dash minds a readonly name wherever it is from, once a value is given.
		if (make_local && has_value && shell == emulation::sh && state.is_readonly(name)) [[unlikely]] {
			shell_state::report_readonly(who, name);
			return ends_script(state);
		}
		// bash makes no local over a readonly of the global scope.
		if (make_local && in_bash && state.is_readonly(name) && !state.is_local(name)) [[unlikely]] {
			shell_state::report_readonly(who, name);
			status = 1;
			continue;
		}

		if (in_bash) [[unlikely]] {
			if (make_local && state.call_list_named(name) != shell_state::call_list::none) {
				complain(state, who, "%.*s: variable may not be assigned value",
				         static_cast<int>(name.size()), name.data());
				status = 1;
				continue;
			}
			if (!make_local && (o.export_on || o.readonly_on))
				state.keep_temporary(name);
		}

		if (state.shows_privates() && (state.display_flags(name) & shell_state::is_private) != 0)
			[[unlikely]] {
			if (o.lists) {
				const auto rows = state.variables();
				if (const auto* row = find_row(rows, name); row != nullptr && row->assigned)
					put_listing(out, state, describe(state, *row), listing::value, 0);
				continue;
			}
			if (has_value && op == nullptr && !o.changes() && state.is_array(name)) {
				return refuse_scalar(state, who, name);
			}
		}
		// `typeset -g BUFFER`: the editor's own name, declared and not written (#486).
		if (!has_value && op == nullptr && !make_local && state.answered_by_editor(name)) [[unlikely]]
			continue;
		const bool hides = o.is_private && make_local;
		if (hides && (op == nullptr || !op->subscripted) &&
		    (state.binding_level(name) == state.scope_level() ||
		     ((o.show & shell_state::hidden) == 0 && state.special_parameter(name)))) [[unlikely]] {
			complain(state, who, "can't change scope of existing param: %.*s",
			         static_cast<int>(name.size()), name.data());
			status = 1;
			continue;
		}

		if (o.reference || o.unreference) [[unlikely]] {
			if (!declare_reference(state, who, name, op != nullptr, has_value, value, make_local, o))
				status = 1;
			continue;
		}

		if (op != nullptr && op->subscripted && !op->hash_key &&
		    state.opts().on(zsh_opt::opt::basharrays)) {
			tl::string element{name};
			put_subscript(element, *op);
			if (op->list) {
				report("%s: cannot assign list to array member", element.c_str());
				return kAborts;
			}
			status = std::max(status, declare_element(state, who, name, element, op->first,
			                                          op->values[0], op->append, make_local, o));
			continue;
		}
		if (op != nullptr && op->subscripted) {
			if (o.readonly_on && state.like_zsh()) {
				tl::string element{name};
				put_subscript(element, *op);
				complain(state, who, "%s: can't create readonly array elements", element.c_str());
				return kAborts;
			}
			// zsh: an element can only be written to a binding this call
			// already has, never made local by its own assignment.
			if (make_local && !state.is_local(name)) {
				// Named with its subscript, as zsh names it: `a[2]`, `a[1,3]`.
				tl::string element{name};
				put_subscript(element, *op);
				complain(state, who, "%s: can't create local array elements", element.c_str());
				if (!in_bash)
					return kAborts;
				status = 1;
				continue;
			}
			if (op->hash_key) {
				// `typeset h[key]=v` on a hash (#365).
				if (op->list) {
					complain(state, who, "%.*s: attempt to set slice of associative array",
					         static_cast<int>(name.size()), name.data());
					status = 1;
				} else if (!state.set_key(name, op->key, op->values[0])) {
					shell_state::report_readonly(who, name);
					status = 1;
				}
				continue;
			}
			const tl::vector<std::string_view> with = views_of(op->values);
			// Named above as written; written here 0-based under ksharrays (#345).
			const bool ksh = state.opts().on(zsh_opt::opt::ksharrays);
			const int64_t from = zsh_opt::subscript_index(op->first, ksh);
			const int64_t to = zsh_opt::subscript_index(op->range ? op->last : op->first, ksh);
			const bool ok = op->list || op->range ? state.splice(name, from, to, {with.data(), with.size()})
			                                      : state.set_element(name, from, with[0]);
			if (!ok) {
				shell_state::report_readonly(who, name);
				status = 1;
			}
			continue;
		}

		// `typeset -F SECONDS`: the live one, with decimals.
		if (o.numeric && live_seconds(state, o, name)) [[unlikely]] {
			if (has_value)
				std::ignore = state.set(name, op != nullptr ? op->values[0].view() : value);
			continue;
		}

		bool created = false;
		if (make_local) {
			if (bare_differs && !has_value && !o.inherit &&
			    (state.opts().shopts & shopt::kInheritLocal) == 0 && bare_local(state, name)) [[unlikely]]
				continue;
			const bool inherits =
				(o.inherit || (state.opts().shopts & shopt::kInheritLocal) != 0) && in_bash &&
				state.binding_level(name) != state.scope_level();
			created = state.make_local(name, (o.show & shell_state::hidden) != 0);
			if (inherits && state.inherit_hidden(name)) [[unlikely]]
				created = false;
			else if (created && in_bash && state.hid_exported(name)) [[unlikely]]
				state.mark_exported(name);  // bash's local of an exported name is too
		} else if (state.attributes(name) == 0 && !state.is_array(name)) {
			std::string_view ignored;
			if (!state.lookup(name, ignored) && !state.is_readonly(name)) {
				// A tie's array side is made an empty array, not `('')` (#367).
				shell_state::tie_view t;
				const bool array_side = state.tie_of(name, t) && name == t.array;
				if (!(array_side ? state.set_array(name, {}) : state.set(name, std::string_view{}))) {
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
			static constexpr auto kSilent = static_cast<size_t>(zsh_opt::row("typesetsilent"));
			if (state.zsh_option_on(kSilent))
				continue;
			const auto rows = state.variables();
			if (const auto* row = find_row(rows, name); row != nullptr && row->assigned)
				put_listing(out, state, describe(state, *row), listing::value, 0);
			continue;
		}

		const bool list = op != nullptr && op->list;
		const bool bash = state.opts().on(zsh_opt::opt::basharrays);
		// zsh takes no scalar for a name that holds an Array or a hash, or, here
		// and below, for one it is told to make: the error abort.
		const auto refused = [&] { return has_value && !list && !bash; };
		if (!created) {
			if (refused() && state.is_array(name)) [[unlikely]]
				return refuse_scalar(state, who, arg.substr(0, arg.find('=')));
		}
		bool unassigned = false;  // bash's `declare -a a`, which has no value
		// -A (#365): zsh makes whatever the name held an empty hash; bash
		// keeps a scalar's value as key 0 and refuses an indexed Array.
		if (o.assoc && refused()) [[unlikely]]
			return refuse_scalar(state, who, arg.substr(0, arg.find('=')));
		if (o.assoc && !state.is_hash(name)) {
			if (bash && state.is_array(name)) {
				complain(state, who, "%.*s: cannot convert indexed to associative array",
				         static_cast<int>(name.size()), name.data());
				status = 1;
				continue;
			}
			std::string_view previous;
			const bool had = bash && !created && state.lookup(name, previous);
			const tl::string kept{previous};
			if (!state.make_hash(name, !has_value && !had) ||
			    (had && !state.set_key(name, "0", kept))) {
				shell_state::report_readonly(who, name);
				status = 1;
				continue;
			}
		}
		// -a on a hash: zsh's empty indexed Array, bash's refusal.
		if (o.array && refused()) [[unlikely]]
			return refuse_scalar(state, who, arg.substr(0, arg.find('=')));
		if (o.array && state.is_hash(name)) {
			if (bash) {
				complain(state, who, "%.*s: cannot convert associative to indexed array",
				         static_cast<int>(name.size()), name.data());
				status = 1;
				continue;
			}
			if (!state.unset(name) || !state.set_array(name, {})) {
				shell_state::report_readonly(who, name);
				status = 1;
				continue;
			}
		}
		// -a on a scalar: bash keeps the value as element 0, and zsh drops it.
		if (o.array && !state.is_array(name)) {
			std::string_view previous;
			const bool there = !created && state.lookup(name, previous);
			const bool had = bash && there;
			const tl::string kept{previous};
			const std::string_view one[] = {kept};
			unassigned = bash && !there && !has_value;
			if (!state.set_array(name, std::span<const std::string_view>(one, had ? 1 : 0))) {
				shell_state::report_readonly(who, name);
				status = 1;
				continue;
			}
		}
		// zsh 5.9 without POSIX_BUILTINS takes the attribute away, silently,
		// status 0, and the name is writable again (#285, verified on `zsh -f`).
		// Under posixbuiltins (the sh and ksh presets) and in bash it is still the
		// refusal.
		if (o.readonly_off && state.is_readonly(name)) {
			if (state.opts().on(zsh_opt::opt::posixbuiltins) ||
			    state.current_emulation().shell == emulation::bash) {
				shell_state::report_readonly(who, name);
				status = 1;
				continue;
			}
			state.unmark_readonly(name);
		}
		if (o.numeric && (o.on & attr::attr_integer) != 0)
			state.set_numeric_format(name, o.numeric_kind, o.precision, o.base);
		if ((o.on != 0 || o.off != 0) &&
		    !state.change_attributes(name, o.on, o.off, o.width, has_value && !append)) {
			shell_state::report_readonly(who, name);
			status = 1;
			continue;
		}
		if (o.export_on)
			state.mark_exported(name);
		else if (o.export_off)
			state.unmark_exported(name);
		if ((o.show | o.show_off) != 0) [[unlikely]]
			state.change_display_flags(name, o.show, o.show_off);
		if (has_value) {
			bool ok = false;
			const bool hash = state.is_hash(name);
			// bash's `declare -a 'x=(5 6)'`: the text is read as a list.
			if (bash && !list && state.is_array(name)) [[unlikely]] {
				const std::string_view text = op != nullptr ? op->values[0].view() : value;
				const auto read = text.starts_with('(') && text.ends_with(')')
					? state.assign_list_text(name, text, append)
					: shell_state::list_text::no_list;
				if (read == shell_state::list_text::failed)
					return kAborts;
				if (read == shell_state::list_text::assigned) {
					if (o.readonly_on)
						state.mark_readonly(name);
					continue;
				}
			}
			if (op != nullptr && op->mixed && hash) {
				// zsh names no builtin here: `(eval):1: bad [key]=value ...`.
				if (state.opts().on(zsh_opt::opt::zshdiagnostics))
					report_zsh({}, "bad [key]=value syntax for associative array");
				else
					complain(state, who, "bad [key]=value syntax for associative array");
				status = 1;
				continue;
			}
			if (op != nullptr && (op->keyed || op->mixed) && !hash &&
			    state.opts().on(zsh_opt::opt::basharrays)) {
				ok = append && !created ? state.append_array(name, {}) : state.set_array(name, {});
				if (!ok) {
					shell_state::report_readonly({}, name);
					return kAborts;
				}
				if (const builtin_result r = put_indexed_list(state, name, *op); r.status != 0)
					return r;
				if (o.readonly_on)
					state.mark_readonly(name);
				continue;
			}
			if (op != nullptr && (op->keyed || op->mixed) && !hash) {
				if (append && !state.close_gaps(name)) {
					shell_state::report_readonly(who, name);  // too large to fill (#349)
					status = 1;
					continue;
				}
				// zsh 5.9's `local a=([1]=x [3]=z)` and `(a [3]=c d)`: `[i]=v`
				// sets element i, a plain word the element after the last
				// one set.
				tl::vector<tl::string> built;
				if (append && !created)
					append_elements(state, name, built);
				size_t next = built.size();
				bool bad = false;
				const bool ksh = state.opts().on(zsh_opt::opt::ksharrays);
				for (size_t i = 0; i + 1 < op->values.size(); i += 2) {
					size_t at = next;
					if (!op->mixed || op->plain[i / 2] == 0) {
						const std::string_view key = op->values[i].view();
						int64_t index = 0;
						const auto parsed =
							std::from_chars(key.data(), key.data() + key.size(), index);
						index = zsh_opt::subscript_index(index, ksh);
						if (parsed.ec != std::errc{} || parsed.ptr != key.data() + key.size() ||
						    index < 1 || index > (int64_t{1} << 24)) {
							complain(state, who, "bad subscript for direct array assignment: %.*s",
							         static_cast<int>(key.size()), key.data());
							bad = true;
							break;
						}
						at = static_cast<size_t>(index - 1);
					}
					while (built.size() <= at)
						built.emplace_back();
					built[at] = op->values[i + 1];
					next = at + 1;
				}
				if (bad) {
					status = 1;
					continue;
				}
				const tl::vector<std::string_view> with = views_of(built);
				if (!state.set_array(name, {with.data(), with.size()})) {
					shell_state::report_readonly(bash_shell ? std::string_view{} : who, name);
					if (bash_shell)
						return kAborts;
					status = 1;
				}
				if (o.readonly_on)
					state.mark_readonly(name);
				continue;
			}
			if (hash && !list) {
				// bash's `declare -A h=v` is `h[0]=v`; zsh refused it above.
				ok = state.set_key(name, "0", op != nullptr ? std::string_view{op->values[0]} : value);
			} else if (list && append && hash) {
				ok = true;
				for (size_t i = 0; ok && i < op->values.size(); i += 2)
					ok = state.set_key(name, op->values[i],
					                   i + 1 < op->values.size() ? op->values[i + 1].view()
					                                             : std::string_view{});
			} else if (list) {
				const tl::vector<std::string_view> with = views_of(op->values);
				ok = append && !created ? state.append_array(name, {with.data(), with.size()})
				                        : state.set_array(name, {with.data(), with.size()});
			} else if (append) {
				ok = state.append_scalar(name, value);
			} else if (o.array && bash) {
				ok = state.set_element(name, 1, value);
			} else if (o.array) {
				const std::string_view one[] = {op != nullptr ? std::string_view{op->values[0]}
				                                              : value};
				ok = state.set_array(name, one);
			} else {
				if (op != nullptr)
					value = op->values[0].view();
				if (value.empty()) [[unlikely]]
					ok = created && make_local && !bash && made_empty_list(state, name);
				ok = ok || state.set(name, value);
			}
			if (!ok) {
				const bool aborts = list && (bash_shell || state.like_zsh());
				shell_state::report_readonly(aborts && bash_shell ? std::string_view{} : who, name);
				if (aborts)
					return kAborts;
				status = 1;
				continue;
			}
		} else if (unassigned || (created && (bash ? !o.array && !o.assoc : declares_unset(state)))) {
			state.leave_unassigned(name);
		}
		if (o.readonly_on)
			state.mark_readonly(name);
		if (hides) [[unlikely]]
			state.mark_private(name);
	}
	return {status};
}

// --- setopt and unsetopt ------------------------------------------------------

namespace {

// zsh's spelling of an option name: case and underscores do not count.
tl::small_string option_spelling(std::string_view word) {
	tl::small_string name;
	for (const char c : word) {
		if (c == '_')
			continue;
		name.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
	}
	return name;
}

// EVERY OPTION ZSH 5.9 HAS is zsh_opt::kTable (runtime/zsh_options.h), with
// the emulations each defaults on in (#286). A name lesh's own table
// implements is reached there first and keeps its real behaviour; every
// other one is RECORDED AND INERT (owner, 2026-12-18): `setopt` accepts it,
// remembers it and lists it, `set -o` does not show it, and nothing in the
// shell reads it yet. zsh's alternative spellings (`dotglob`, `braceexpand`,
// ...) are kZshOptionAliases, below.
using zsh_opt::kTable;
static_assert(zsh_opt::kRowCount <= shell_state::kRecordedOptionWords * 64);

int zsh_option_row(std::string_view name) noexcept { return zsh_opt::row(name); }

// One zsh option word, on or off, through lesh's own table. That table spells
// some options negated (`noglob`, `noclobber`, `noexec`), so zsh's `glob` is
// `noglob` turned the other way, and a `no` prefix in front of a name lesh
// spells plainly turns it off.
bool apply_lesh_option(shell_state::options& opts, std::string_view name, bool enable) {
	if (shell_state::apply_option_name(opts, name, enable))
		return true;
	// `no` and the name on the stack: lesh.opt's write lands here for every
	// name (#415), and a crossing allocates nothing. Every option name is
	// short; a longer word is no option.
	char negated[64];
	if (name.size() + 2 <= sizeof negated) {
		negated[0] = 'n';
		negated[1] = 'o';
		std::memcpy(negated + 2, name.data(), name.size());
		if (shell_state::apply_option_name(opts, {negated, name.size() + 2}, !enable))
			return true;
	}
	return name.size() > 2 && name.starts_with("no") &&
	       shell_state::apply_option_name(opts, name.substr(2), !enable);
}

// ZSH'S ALTERNATIVE NAMES, as zshoptions(1)'s OPTION ALIASES lists them for
// 5.9: each is another name for the option it names, `negated` when it is
// that option's `no` form (`braceexpand` is `noignorebraces`). zsh never
// prints one, and neither does lesh: they resolve before anything else asks.
struct zsh_option_alias {
	std::string_view name;
	std::string_view option;
	bool negated;
};

constexpr std::array<zsh_option_alias, 12> kZshOptionAliases = {{
	{"braceexpand", "ignorebraces", true}, {"dotglob", "globdots", false},
	{"hashall", "hashcmds", false},        {"histappend", "appendhistory", false},
	{"histexpand", "banghist", false},     {"log", "histnofunctions", true},
	{"mailwarn", "mailwarning", false},    {"onecmd", "singlecommand", false},
	{"physical", "chaselinks", false},     {"promptvars", "promptsubst", false},
	{"stdin", "shinstdin", false},         {"trackall", "hashcmds", false},
}};

const zsh_option_alias* find_option_alias(std::string_view name) noexcept {
	for (const auto& a : kZshOptionAliases)
		if (a.name == name)
			return &a;
	return nullptr;
}

// An alias, or `no` and an alias, rewritten to the option it names, as zsh's
// optlookup finds them: the whole word first, then the word without its `no`.
// Anything else is left as it is.
void resolve_option_alias(tl::small_string& name, bool& enable) {
	const zsh_option_alias* alias = find_option_alias(name);
	bool inverted = false;
	if (alias == nullptr && name.size() > 2 && name.view().starts_with("no") &&
	    zsh_option_row(name) < 0) {
		alias = find_option_alias(name.view().substr(2));
		inverted = alias != nullptr;
	}
	if (alias == nullptr)
		return;
	name.assign(alias->option);
	enable = (enable != inverted) != alias->negated;
}

// THE OPTIONS THAT STATE A FACT ABOUT THE SHELL (#285, owner 2026-12-19). zsh
// refuses to change them, `can't change option: X`, status 1, and so does
// lesh; a listing shows what is TRUE of lesh, never a recorded bit: whether
// it is interactive, reads its commands from standard input, runs the line
// editor, does job control. singlecommand (`zsh -t`) is never true, as lesh
// has no `-t`.
enum class state_option { none, interactive, shinstdin, singlecommand, zle, monitor };

state_option state_option_named(std::string_view name) noexcept {
	if (name == "interactive")
		return state_option::interactive;
	if (name == "shinstdin")
		return state_option::shinstdin;
	if (name == "singlecommand")
		return state_option::singlecommand;
	if (name == "zle")
		return state_option::zle;
	if (name == "monitor")
		return state_option::monitor;
	return state_option::none;
}

bool state_option_on(const shell_state& state, state_option which) noexcept {
	switch (which) {
	case state_option::interactive:
		return state.interactive();
	case state_option::shinstdin:
		return state.reads_commands_from_stdin();
	case state_option::singlecommand:
	case state_option::none:
		return false;
	// The editor runs where the session took a terminal, and job control is
	// the session's too.
	case state_option::zle:
		return state.interactive() && state.tty_fd() >= 0;
	case state_option::monitor:
		return state.forms_process_groups();
	}
	return false;
}

// zsh 5.9's dosetopt, measured: interactive, shinstdin and singlecommand
// cannot change at all; zle and monitor cannot be turned ON without a
// terminal or job control, and turning them off is accepted; `exec` cannot be
// turned off in an interactive shell. Setting one to what it already is is
// fine. A script cannot really turn lesh's editor or job control off, so an
// accepted change to either changes nothing, and the listing says so.
bool refuses_change(const shell_state& state, std::string_view name, bool enable) noexcept {
	if (name == "exec")
		return !enable && state.interactive();
	// #416: on where the platform has no audio device stays off.
	if (name == "sound")
		return state.sound_refused(enable);
	const state_option which = state_option_named(name);
	if (which == state_option::none)
		return false;
	const bool on = state_option_on(state, which);
	if (which == state_option::zle || which == state_option::monitor)
		return enable && !on;
	return enable != on;
}

} // namespace

// `[[ -o NAME ]]` (#320): the option as `setopt` would find it - an alias
// resolved, a state option from the state, lesh's own option where lesh has
// one and the recorded bit otherwise, `no` turning any of them around.
option_query query_option(const shell_state& state, std::string_view word) {
	tl::small_string name = option_spelling(word);
	if (name.empty())
		return option_query::unknown;
	bool want = true;  // false when the word asks about the option's `no` form
	resolve_option_alias(name, want);
	const auto answer = [](bool value, bool wanted) {
		return value == wanted ? option_query::on : option_query::off;
	};
	// The word as lesh spells it first, so `noglob` is lesh's own option.
	for (int pass = 0; pass < 2; ++pass) {
		if (pass == 1) {
			if (zsh_option_row(name) >= 0 || name.size() <= 2 || !name.view().starts_with("no"))
				break;
			name.assign(name.view().substr(2));
			want = !want;
		}
		if (const state_option which = state_option_named(name); which != state_option::none)
			return answer(state_option_on(state, which), want);
		for (const auto& row : shell_state::option_table())
			if (!row.name.empty() && row.name == name.view())
				return answer(row.field == &shell_state::options::sound ? state.sound_on()
				                                                        : state.opts().*row.field,
				              want);
		if (const int row = zsh_option_row(name); row >= 0)
			return answer(state.zsh_option_on(static_cast<size_t>(row)), want);
	}
	return option_query::unknown;
}

namespace {

// One zsh option word: an alias resolved and a state option judged first,
// then lesh's own option when it has one and a recorded one otherwise, the
// name before the name without its `no`, as zsh looks them up.
option_change apply_zsh_option(shell_state& state, std::string_view word, bool enable) {
	tl::small_string name = option_spelling(word);
	if (name.empty())
		return option_change::unknown;
	resolve_option_alias(name, enable);
	std::string_view plain = name;
	bool plain_enable = enable;
	if (zsh_option_row(plain) < 0 && plain.size() > 2 && plain.starts_with("no")) {
		plain.remove_prefix(2);
		plain_enable = !plain_enable;
	}
	if (refuses_change(state, plain, plain_enable))
		return option_change::refused;
	if (const state_option which = state_option_named(plain); which != state_option::none) {
		if (which == state_option::monitor && state.interactive())
			state.mutable_opts().job_notices = plain_enable;
		return option_change::applied;
	}
	if (apply_lesh_option(state.mutable_opts(), name, enable))
		return option_change::applied;
	int row = zsh_option_row(name);
	if (row < 0 && name.size() > 2 && name.view().starts_with("no")) {
		row = zsh_option_row(name.view().substr(2));
		enable = !enable;
	}
	if (row < 0)
		return option_change::unknown;
	const auto index = static_cast<size_t>(row);
	state.set_zsh_option(index, enable);
	state.note_base_options();
	return option_change::applied;
}

} // namespace

size_t apply_letter_word(shell_state& state, std::string_view who, char** words, bool on) {
	const char* const word = *words;
	for (const char* c = word + 1; *c != '\0'; ++c) {
		const char* name = nullptr;
		option_change made = option_change::unknown;
		if (*c == 'o') {
			name = c[1] != '\0' ? c + 1 : words[1];
			if (name == nullptr) {
				report_zsh(who, "string expected after -o");
				return 0;
			}
			made = apply_zsh_option(state, name, on);
		} else {
			bool enable = on;
			std::string_view option = zsh_opt::option_of_letter(*c, enable);
			if (option.empty())
				for (const auto& row : shell_state::option_table())
					if (row.letter == *c)
						option = row.name;
			if (*c == 'i' || *c == 's' || *c == 't')
				option = *c == 'i' ? "interactive" : *c == 's' ? "shinstdin" : "singlecommand";
			if (!option.empty())
				made = apply_zsh_option(state, option, enable);
		}
		if (made != option_change::applied) {
			const char* const why = made == option_change::refused ? "can't change option" : name != nullptr ? "no such option" : "bad option";
			if (name != nullptr)
				report_zsh(who, "%s: %s", why, name);
			else
				report_zsh(who, "%s: -%c", why, *c);
			return 0;
		}
		if (name != nullptr)
			return c[1] != '\0' ? 1 : 2;
	}
	return 1;
}

bool set_option_word(shell_state& state, std::string_view word, bool enable) {
	return apply_zsh_option(state, word, enable) == option_change::applied;
}

option_change change_option_word(shell_state& state, std::string_view word, bool enable) {
	return apply_zsh_option(state, word, enable);
}

namespace {

// `setopt` with no operand. zsh lists the options that differ from the
// defaults of the emulation in force, sorted by name, a default-on one as
// `noNAME`; every row is listed exactly so, lesh's own table's included
// (#329: `noclobber` is the `clobber` row turned off). An option of lesh's
// own table that no row names (`leshnici`, `autosuggest`, ...) has only
// lesh's defaults, so it is listed when it is on.
void list_set_options(const shell_state& state, output_sink& out) {
	// A line is its option's name, `no` in front when `negated`; sorted by the
	// name and then by the text, as the pairs of name and text this was sorted.
	struct line {
		std::string_view key;
		bool negated;
		[[nodiscard]] bool operator<(const line& other) const noexcept {
			if (key != other.key)
				return key < other.key;
			if (negated == other.negated)
				return false;
			// "noX" against "X": the texts compare as their first bytes do.
			const tl::string mine = negated ? tl::concat("no", key) : tl::string{key};
			const tl::string theirs = other.negated ? tl::concat("no", other.key)
			                                        : tl::string{other.key};
			return mine.view() < theirs.view();
		}
	};
	tl::vector<line> lines;
	for (const auto& row : shell_state::option_table()) {
		if (row.name.empty() || !(state.opts().*row.field) || zsh_option_row(row.name) >= 0 ||
		    (row.name.starts_with("no") && zsh_option_row(row.name.substr(2)) >= 0))
			continue;
		lines.push_back({row.name, false});
	}
	const emulation current = state.current_emulation().shell;
	for (size_t i = 0; i < zsh_opt::kRowCount; ++i) {
		const zsh_option& o = zsh_opt::at(i);
		// A state option is listed when it is TRUE of this shell. All five are
		// off in zsh's table, so the plain name is all a listing ever shows.
		if (const state_option which = state_option_named(o.name);
		    which != state_option::none) {
			if (state_option_on(state, which))
				lines.push_back({o.name, false});
			continue;
		}
		// Measured from the default of the emulation in force, as zsh's
		// listing is: after `emulate sh`, a zsh-on `banghist` is listed.
		const bool on = state.zsh_option_on(i);
		if (on == o.on_in(current))
			continue;
		lines.push_back({o.name, !on});
	}
	std::sort(lines.begin(), lines.end());
	for (const line& one : lines) {
		if (one.negated)
			out.put("no");
		out.put(one.key);
		out.put('\n');
	}
}

// The listing under kshoptionprint, for `setopt` and `unsetopt` alike: every
// option, sorted by name, `noNAME` where the emulation in force has it on,
// then `on` where it differs from that default - `noaliases             off`.
// `commands` is `set +o`'s form, `set +o noaliases`.
void list_options_ksh(const shell_state& state, output_sink& out, bool commands = false) {
	struct line {
		std::string_view key;
		bool negated;
		bool set;
		[[nodiscard]] bool operator<(const line& other) const noexcept { return key < other.key; }
	};
	tl::vector<line> lines;
	for (const auto& row : shell_state::option_table()) {
		if (row.name.empty() || zsh_option_row(row.name) >= 0 ||
		    (row.name.starts_with("no") && zsh_option_row(row.name.substr(2)) >= 0))
			continue;
		lines.push_back({row.name, false, state.opts().*row.field});
	}
	const emulation current = state.current_emulation().shell;
	for (size_t i = 0; i < zsh_opt::kRowCount; ++i) {
		const zsh_option& o = zsh_opt::at(i);
		if (const state_option which = state_option_named(o.name); which != state_option::none) {
			lines.push_back({o.name, false, state_option_on(state, which)});
			continue;
		}
		const bool by_default = o.on_in(current);
		lines.push_back({o.name, by_default, state.zsh_option_on(i) != by_default});
	}
	std::sort(lines.begin(), lines.end());
	for (const line& one : lines) {
		if (commands) {
			out.put(one.set ? "set -o " : "set +o ");
			out.put(one.negated ? "no" : "");
			out.put(one.key);
			out.put('\n');
			continue;
		}
		const size_t width = one.key.size() + (one.negated ? 2 : 0);
		if (one.negated)
			out.put("no");
		out.put(one.key);
		for (size_t pad = width; pad < 22; ++pad)
			out.put(' ');
		out.put(one.set ? "on\n" : "off\n");
	}
}

// `setopt -m pattern...`: every option a pattern names.
int set_matching_options(shell_state& state, std::string_view who, char** patterns, bool enable) {
	int status = 0;
	for (; *patterns != nullptr; ++patterns) {
		const tl::small_string pattern = option_spelling(*patterns);
		for (size_t row = 0; row < zsh_opt::kRowCount; ++row) {
			const std::string_view name = zsh_opt::at(row).name;
			if (!pattern_match(pattern.view(), name))
				continue;
			if (apply_zsh_option(state, name, enable) != option_change::applied) {
				complain(state, who, "can't change option: %s", tl::string{name}.c_str());
				status = 1;
			}
		}
	}
	return status;
}

builtin_result run_setopt(shell_state& state, char** argv, bool enable) {
	const std::string_view who{argv[0]};
	char** word = argv + 1;
	if (*word == nullptr) {
		static constexpr auto kKshOptionPrint = static_cast<size_t>(zsh_opt::row("kshoptionprint"));
		const bool ksh = state.zsh_option_on(kKshOptionPrint);
		if (!enable && !ksh)
			return {0};
		output_sink out{state.captured_output()};
		if (ksh)
			list_options_ksh(state, out);
		else
			list_set_options(state, out);
		return {0};
	}
	int status = 0;
	while (*word != nullptr && ((*word)[0] == '-' || (*word)[0] == '+')) {
		if ((*word)[1] == '\0' || std::strcmp(*word, "--") == 0) {
			++word;
			break;
		}
		if (std::strcmp(*word, "-m") == 0)
			return {set_matching_options(state, who, word + 1, enable)};
		const size_t taken = apply_letter_word(state, who, word, ((*word)[0] == '-') == enable);
		if (taken == 0)
			return {1};
		word += taken;
	}
	for (; *word != nullptr; ++word) {
		switch (apply_zsh_option(state, *word, enable)) {
		case option_change::applied:
			break;
		case option_change::unknown:
			complain(state, who, "no such option: %s", *word);
			status = 1;
			break;
		case option_change::refused:
			if (option_spelling(*word).view() == "sound")
				complain(state, who, "sound: no audio device");
			else
				complain(state, who, "can't change option: %s", *word);
			status = 1;
			break;
		}
	}
	return {status};
}

} // namespace

void list_every_option(const shell_state& state, bool commands) {
	output_sink out{state.captured_output()};
	list_options_ksh(state, out, commands);
}

namespace {

// --- emulate (#286) -----------------------------------------------------------

// An option word for `emulate`'s flags, as a row of the zsh table and the
// value it asks for: an alias resolved, then the name, then the name without
// its `no`. -1 for a name zsh has no option of.
int emulate_option_row(std::string_view word, bool& enable) {
	tl::small_string name = option_spelling(word);
	resolve_option_alias(name, enable);
	int row = zsh_option_row(name);
	if (row < 0 && name.size() > 2 && name.view().starts_with("no")) {
		row = zsh_option_row(name.view().substr(2));
		enable = !enable;
	}
	return row;
}

// `emulate -l`: every option the emulation would set, by name, `no` in front
// of the ones it turns off. zsh's list_emulate_options: the list does not
// depend on what is set now.
void list_emulation(const shell_state& state, emulation e, bool fully, bool local) {
	output_sink out{state.captured_output()};
	for (size_t row = 0; row < zsh_opt::kRowCount; ++row) {
		const zsh_option& o = zsh_opt::at(row);
		if (!o.emulated(fully))
			continue;
		bool on = o.on_in(e);
		if (local && (static_cast<int>(row) == zsh_opt::kLocalOptions ||
		              static_cast<int>(row) == zsh_opt::kLocalTraps ||
		              static_cast<int>(row) == zsh_opt::kLocalPatterns))
			on = true;
		if (!on)
			out.put("no");
		out.put(o.name);
		out.put('\n');
	}
}

void set_local_options(shell_state& state) {
	state.set_zsh_option(static_cast<size_t>(zsh_opt::kLocalOptions), true);
	state.set_zsh_option(static_cast<size_t>(zsh_opt::kLocalTraps), true);
	state.set_zsh_option(static_cast<size_t>(zsh_opt::kLocalPatterns), true);
}

} // namespace

int option_row_named(std::string_view word, bool& enable) {
	return emulate_option_row(word, enable);
}

// zsh's bin_emulate, measured against zsh -f 5.9:
//
//   emulate                      prints the emulation in force
//   emulate [-LR] NAME           installs it; -R resets every settable option,
//                                not only the ones likely to break a script,
//                                and -L makes it and what follows local to the
//                                function (LOCAL_OPTIONS, LOCAL_TRAPS and
//                                LOCAL_PATTERNS on)
//   emulate -l[LR] NAME          lists what that would set
//   emulate [-R] NAME FLAGS      installs it and then the flags: `-o NAME`
//                                and `+o NAME`, and `-c ARG`, which runs ARG
//                                as `eval` would under the emulation, puts
//                                every option back afterwards, and makes every
//                                function defined meanwhile STICKY.
//
// NAME is read by zsh_opt::emulation_named (#329, D3): lesh, zsh, bash, sh,
// ksh and csh by name, `dash` as sh, then zsh's first letter, and anything
// else is lesh, for which `emulate` alone prints zsh. The single-letter invocation flags zsh also takes
// here (`-x`, `-e`, ...) are refused: zsh's letters are not sh's, and lesh's
// command line reads sh's.
int run_emulate(shell_state& state, char** argv, source_runner run, void* self) {
	constexpr std::string_view who = "emulate";
	bool list = false, local = false, fully = false;
	char** word = argv + 1;
	// A lone `-` ends the options whichever shell is emulated: only zsh has this.
	const auto lone_dash = [](const char* w) { return w != nullptr && w[0] == '-' && w[1] == '\0'; };
	for (; is_option_word(state, *word) || lone_dash(*word); ++word) {
		if (lone_dash(*word) || ends_options(state, *word)) {
			++word;
			break;
		}
		for (const char* c = *word + 1; *c != '\0'; ++c) {
			if (*c == 'l')
				list = true;
			else if (*c == 'L')
				local = true;
			else if (*c == 'R')
				fully = true;
			else {
				complain(state, who, "bad option: -%c", *c);
				return 1;
			}
		}
	}
	if (*word == nullptr) {
		output_sink out{state.captured_output()};
		// The lesh preset runs scripts as zsh does, and says so (#486): plugins go
		// on only for zsh. $LESH_VERSION tells the two apart.
		const emulation shell = state.current_emulation().shell;
		out.put(zsh_opt::emulation_name(shell == emulation::lesh ? emulation::zsh : shell));
		out.put('\n');
		return 0;
	}
	const shell_state::emulation_mode mode{zsh_opt::emulation_named(*word), fully};
	++word;
	if (*word == nullptr) {
		if (list) {
			list_emulation(state, mode.shell, fully, local);
			return 0;
		}
		state.install_emulation(mode);
		if (local)
			set_local_options(state);
		return 0;
	}
	if (list) {
		complain(state, who, "too many arguments for -l");
		return 1;
	}

	// The flags. Read in full before anything changes, so a bad one changes
	// nothing.
	tl::vector<std::pair<uint16_t, bool>> flags;
	const char* command = nullptr;
	for (; *word != nullptr; ++word) {
		const std::string_view w{*word};
		if (w == "--" || w == "-") {
			++word;
			break;
		}
		if (w.size() < 2 || (w[0] != '-' && w[0] != '+'))
			break;
		const bool minus = w[0] == '-';
		for (size_t i = 1; i < w.size(); ++i) {
			const char letter = w[i];
			if (letter == 'o' || (letter == 'c' && minus)) {
				const char* arg = nullptr;
				if (i + 1 < w.size())
					arg = *word + i + 1;
				else if (word[1] != nullptr)
					arg = *++word;
				if (arg == nullptr) {
					complain(state, who, "string expected after %c%c", minus ? '-' : '+', letter);
					return 1;
				}
				if (letter == 'c') {
					command = arg;
				} else {
					bool enable = minus;
					const int row = emulate_option_row(arg, enable);
					if (row < 0) {
						complain(state, who, "no such option: %s", arg);
						return 1;
					}
					const zsh_option& o = zsh_opt::at(static_cast<size_t>(row));
					if ((o.mask & zsh_opt::X) != 0) {
						if (refuses_change(state, o.name, enable)) {
							complain(state, who, "can't change option: %s", arg);
							return 1;
						}
					} else {
						for (size_t k = flags.size(); k-- > 0;)
							if (flags[k].first == row)
								flags.erase(flags.begin() + k);
						flags.emplace_back(static_cast<uint16_t>(row), enable);
					}
				}
				break;
			}
			bool enable = minus;
			if (const std::string_view named = zsh_opt::option_of_letter(letter, enable); !named.empty()) {
				flags.emplace_back(static_cast<uint16_t>(zsh_opt::row(named)), enable);
				continue;
			}
			complain(state, who, "bad option: %c%c", minus ? '-' : '+', letter);
			return 1;
		}
		if (*word == nullptr)
			break;
	}
	if (*word != nullptr) {
		complain(state, who, "unknown argument %s", *word);
		return 1;
	}
	if (command != nullptr && local) {
		complain(state, who, "option -L incompatible with -c");
		return 1;
	}

	if (command == nullptr) {
		state.install_emulation(mode);
		for (const auto& [row, on] : flags)
			state.set_zsh_option(row, on);
		if (local)
			set_local_options(state);
		return 0;
	}

	// `-c`: the command runs under the emulation and its flags as a STICKY
	// emulation, and then every option, the emulation and the sticky one
	// in force come back.
	std::sort(flags.begin(), flags.end());
	const shell_state::option_state saved = state.option_state_now();
	const uint32_t caller_sticky = state.current_sticky();
	state.install_sticky(state.intern_sticky({mode, std::move(flags)}));
	const int status = run(self, command);
	state.set_current_sticky(caller_sticky);
	state.restore_option_state(saved);
	return status;
}

builtin_result builtin_setopt(shell_state& state, char** argv) {
	return run_setopt(state, argv, true);
}

builtin_result builtin_unsetopt(shell_state& state, char** argv) {
	return run_setopt(state, argv, false);
}

void put_zsh_quoted(output_sink& out, std::string_view text) { put_quoted(out, text); }

// What bash's `${x@a}` and `${a[@]@A}` read (#469); see parameter_source.
bool shell_state::attribute_letters(std::string_view name, tl::string& out) const {
	const auto rows = variables();
	const variable_row* const row = find_row(rows, read_name(name));
	if (row == nullptr)
		return false;
	output_sink sink{&out};
	put_bash_letters(sink, describe(*this, *row));
	return true;
}

void shell_state::declaration_of(std::string_view name, tl::string& out) const {
	const auto rows = variables();
	const variable_row* const row = find_row(rows, read_name(name));
	if (row == nullptr)
		return;
	listing_sink sink{&out};
	put_bash_declaration(sink, describe(*this, *row));
	out.pop_back();  // its newline
}

} // namespace lesh::runtime
