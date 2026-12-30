#include "runtime/expander.h"

#include "substrate/numeric.h"
#include "substrate/stack_room.h"

#include "runtime/diagnostic.h"
#include "runtime/modifiers.h"
#include "runtime/arithmetic.h"
#include "runtime/glob.h"
#include "runtime/nul_values.h"
#include "runtime/output_sink.h"
#include "runtime/pattern.h"
#include "runtime/unique.h"
#include "runtime/zpattern.h"

#include "substrate/assert.h"
#include "substrate/collate.h"
#include "substrate/grapheme.h"
#include "substrate/shell_name.h"
#include "substrate/unicode_ctype.h"

#include "leshtl/decimal.h"
#include "leshtl/find_byte.h"
#include "leshtl/merge_sort.h"
#include "syntax/lexer.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <tuple>

#include <sys/random.h>
#include <unistd.h>

namespace lesh::runtime {

// `${x?}`'s default message, and `${x:?}`'s where a shell has another for it.
static std::string_view unset_words(const zsh_opt::option_flags& options, bool colon) noexcept {
	return !colon || options.on(zsh_opt::opt::zshdiagnostics) ? "parameter not set"
	       : options.on(zsh_opt::opt::basharrays)             ? "parameter null or not set"
	                                                          : "parameter not set or null";
}

void publish_captures(parameter_assigner& to, std::string_view text,
                      const pattern_captures& caps, int64_t base,
                      character_count* known) {
	// Characters before `at`, counting UTF-8 lead bytes.
	const auto count_on = [&](character_count from, size_t at) {
		for (; from.at < at && from.at < text.size(); ++from.at)
			from.characters += (static_cast<unsigned char>(text[from.at]) & 0xC0) != 0x80;
		return from;
	};
	character_count start;
	if (known != nullptr && known->at <= caps.match_begin)
		start = *known;
	start = count_on(start, caps.match_begin);
	if (known != nullptr)
		*known = start;
	const auto characters = [&](size_t at) {
		return count_on(at < start.at ? character_count{} : start, at).characters;
	};
	const auto number = [](int64_t value, char* buffer) {
		const auto r = std::to_chars(buffer, buffer + 24, value);
		return std::string_view(buffer, static_cast<size_t>(r.ptr - buffer));
	};
	if (caps.backrefs) {
		std::string_view parts[pattern_captures::kMax];
		std::string_view begins[pattern_captures::kMax];
		std::string_view ends[pattern_captures::kMax];
		char numbers[2][pattern_captures::kMax][24];
		for (unsigned g = 0; g < caps.count; ++g) {
			const bool took_part = caps.begin[g] != static_cast<size_t>(-1);
			parts[g] = took_part ? text.substr(caps.begin[g], caps.end[g] - caps.begin[g])
			                     : std::string_view{};
			begins[g] = number(took_part ? characters(caps.begin[g]) + base : -1, numbers[0][g]);
			ends[g] = number(took_part ? characters(caps.end[g]) - 1 + base : -1, numbers[1][g]);
		}
		(void)to.assign_array("match", std::span<const std::string_view>{parts, caps.count});
		(void)to.assign_array("mbegin", std::span<const std::string_view>{begins, caps.count});
		(void)to.assign_array("mend", std::span<const std::string_view>{ends, caps.count});
	}
	if (caps.whole) {
		(void)to.assign_parameter("MATCH", text.substr(caps.match_begin,
		                                               caps.match_end - caps.match_begin));
		to.assign_integer("MBEGIN", characters(caps.match_begin) + base);
		to.assign_integer("MEND", characters(caps.match_end) - 1 + base);
	}
}

using syntax::lex_mode;
using syntax::lexer;
using syntax::token;
using syntax::token_error;
using syntax::token_kind;

namespace {

bool is_ifs(char c, std::string_view ifs) noexcept {
	return ifs.find(c) != std::string_view::npos;
}

// "IFS white space" is the subset of IFS that is space, tab or newline. POSIX
// treats it differently from the rest of IFS at both ends of the input and around
// a non-white-space separator, which is the whole reason field splitting is a
// state machine rather than a scan for separators. `read` already had to make this
// distinction (builtins.cpp split_line); this is the same rule for expansions.
bool is_ifs_whitespace(char c, std::string_view ifs) noexcept {
	return (c == ' ' || c == '\t' || c == '\n') && is_ifs(c, ifs);
}

// The length of the character `text` starts with, a byte of which is in `ifs`:
// zero when the character itself is not, or when `text` starts inside one.
size_t ifs_character(std::string_view text, std::string_view ifs) noexcept {
	const auto lead = static_cast<unsigned char>(text[0]);
	const size_t length = lead < 0xc0 ? 0 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : lead < 0xf8 ? 4 : 1;
	return ifs.find(text.substr(0, length)) != std::string_view::npos ? std::min(length, text.size())
	                                                                 : 0;
}

// True for an unterminated construct whose DELIMITERS this file strips off the
// segment before working on what is left. An unterminated one means the bytes it
// would strip are not there, and the arithmetic case then re-expands the segment
// unchanged - which is how `${x-$((1}` came to recurse until the stack ran out.
//
// The two QUOTE errors are deliberately absent. Whether a quote inside `${x-...}`
// is a quote at all depends on the double-quote context POSIX 2.6.2 gives it -
// `dash -c 'echo "${x-'"'"'}"'` prints one single quote at status zero - and
// the expander re-lexes its text without that context yet (#42). So
// refusing there would trade a crash for a diagnostic on input dash accepts.
// Every case is listed and there is no default, so a new token_error cannot be
// left out of this decision silently - the release build takes -Wswitch as an
// error.
constexpr bool is_unterminated_substitution(token_error error) noexcept {
	switch (error) {
		case token_error::unterminated_command_sub:
		case token_error::unterminated_backquote:
		case token_error::unterminated_arithmetic:
		case token_error::unterminated_parameter_expansion:
		case token_error::unterminated_group:
		case token_error::nested_too_deeply:
			return true;
		case token_error::unterminated_single_quote:
		case token_error::unterminated_double_quote:
		case token_error::unexpected_byte:
		case token_error::none:
			return false;
	}
	return false;
}

// True for a name `${x=...}` may assign to: a variable, and nothing else. A
// positional or special parameter is not assignable, which is a diagnostic rather
// than a silent substitution. Inlined by force: a call in expand_text costs every
// word about ten instructions.
[[gnu::always_inline]] inline bool is_assignable_name(std::string_view name) noexcept {
	return shell_name::is(name);
}

// True for a name the LENGTH form can be taken of: a variable name, `*`, `@`, or
// a positional number. What decides whether `${#...}` is a length at all.
//
// POSIX 2.6.2 disambiguates `${#-word}` this way and dash agrees: `#` followed by
// something that cannot be a name is the parameter `#` with an operator, not the
// length of a parameter with a peculiar name. Read as a length, `${#+y}` gave the
// length of an unset parameter called `+y` - zero - where dash prints `y`.
bool is_length_target(std::string_view name) noexcept {
	if (name.empty())
		return false;
	// A SPECIAL parameter, but only when it is the whole rest of the body. `${#?}`
	// is the length of `$?` and `${#?X}` is the count with an error-if-unset
	// message, which is the distinction param-p.tst asserts in two directions at
	// once - :236 wants the first and :268 the second.
	if (name.size() == 1) {
		switch (name[0]) {
			case '*': case '@': case '?': case '$': case '!': case '-': case '#':
				return true;
			default:
				break;
		}
	}
	bool all_digits = true;
	for (const char c : name)
		all_digits = all_digits && c >= '0' && c <= '9';
	if (all_digits)
		return true;
	return is_assignable_name(name);
}

// The body of a parameter segment: what sits between `${` and `}`, or after `$`.
std::string_view parameter_body(std::string_view segment) noexcept {
	// Past the line continuations after the `$`, which POSIX removed before the
	// input was tokenised: `$\<newline>{f}` is `${f}`.
	const size_t at = syntax::past_continuations(segment, 1);
	if (at < segment.size() && segment[at] == '{') {
		const size_t close = segment.rfind('}');
		if (close == std::string_view::npos || close < at + 1)
			return segment.substr(at + 1);
		return segment.substr(at + 1, close - at - 1);
	}
	return segment.substr(at);
}

} // namespace

// How a ${...} form modifies the value. POSIX's set, with the colon variants
// distinguishing "unset" from "unset or empty" - a real difference: `${x:-d}`
// substitutes for an empty x while `${x-d}` does not.
//
// Outside the anonymous namespace only because the header declares it, opaque,
// for expand_array_parameter's signature.
enum class param_op {
	none,
	length,        // ${#x}
	use_default,   // ${x-d}  ${x:-d}
	assign_default,// ${x=d}  ${x:=d}
	error_if_unset,// ${x?m}  ${x:?m}
	use_alternate, // ${x+d}  ${x:+d}
	trim_prefix_short,  // ${x#pat}
	trim_prefix_long,   // ${x##pat}
	trim_suffix_short,  // ${x%pat}
	trim_suffix_long,   // ${x%%pat}
	substring,          // ${x:offset}  ${x:offset:length}  (#239)
	replace,            // ${x/pat/rep} and its forms, see replace_kind  (#240)
	filter,             // ${x:#pat}: the value, or each element, unless it matches (#368)
	modify,             // ${x:h}, ${x:gs/l/r/}: zsh's modifiers, `argument` the chain (#372)
	change_case,        // ${x^pat} ${x^^pat} ${x,pat} ${x,,pat} ${x~pat} ${x~~pat}: bash's (#429)
	// Anything else. A "bad substitution", never a value: before #239 an operator
	// lesh did not know was read as part of the NAME or dropped, so `${x:1:1}`
	// substituted all of x and `${x/a/b}` nothing, both at status zero.
	invalid,
};

namespace {

struct parsed_parameter {
	std::string_view name;
	param_op op = param_op::none;
	std::string_view argument;   // for `substring`, the offset; for `replace`, the pattern
	std::string_view length;     // `substring` only, when has_length
	// `replace`: the replacement. `substring`: the modifier chain after the
	// offset or the length, zsh's `${x:1:2:h}` (#372), or empty. `change_case`:
	// the operator as written, `^^` or `,` (#429). One field for the three
	// rather than a member every `$x` parse would have to clear.
	std::string_view replacement;
	bool colon = false;  // the colon variants also treat empty as unset
	bool has_length = false;
	replace_kind kind = replace_kind::first;
	std::string_view subscripts;  // `[...]` groups after the name (#283), or empty
};

// One past a run of `[...]` groups starting at `at`, or npos when a bracket
// there does not close. `at` itself when there is no group (#283).
size_t subscript_run(std::string_view text, size_t at, bool inside_double_quotes) noexcept {
	while (at < text.size() && text[at] == '[') {
		const uint32_t close =
			syntax::subscript_end(text, static_cast<uint32_t>(at), inside_double_quotes);
		if (close == at)
			return std::string_view::npos;
		at = close;
	}
	return at;
}

// How many bytes of `body` are the parameter's NAME: a variable name, a run of
// digits, or one special parameter. Zero when it starts with none of them.
size_t parameter_name_length(std::string_view body) noexcept {
	const unsigned char first = static_cast<unsigned char>(body[0]);
	size_t n = 1;
	if (first >= '0' && first <= '9') {
		while (n < body.size() && body[n] >= '0' && body[n] <= '9')
			++n;
		return n;
	}
	switch (first) {
		case '?': case '#': case '$': case '!': case '@': case '*': case '-':
			return 1;
		default:
			break;
	}
	return shell_name::take(body);
}

constexpr bool is_ascii_letter(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// Where the expansion at `text[at]`, a `$`, ends: past a `${...}` or `$(...)`
// and its nesting, or a name with any `[...]` after it. Quotes and
// backslashes inside are skipped, never read.
size_t nested_expansion_end(std::string_view text, size_t at) noexcept {
	size_t i = at + 1;
	const auto balanced = [&](char open, char close) {
		size_t depth = 0;
		for (; i < text.size(); ++i) {
			const char c = text[i];
			if (c == '\\') {
				++i;
			} else if (c == open) {
				++depth;
			} else if (c == close && --depth == 0) {
				++i;
				return;
			}
		}
	};
	if (text[i] == '{' || text[i] == '(') {
		balanced(text[i], text[i] == '{' ? '}' : ')');
		return i;
	}
	i = shell_name::end(text, i);
	if (i == at + 1)
		return i;
	while (i < text.size() && text[i] == '[')
		balanced('[', ']');
	return i;
}

// The first `separator` in `text` that is not quoted and not inside a nested
// `${...}`, `$(...)` or `$((...))` - what separates a substring's offset from its
// length, and a substitution's pattern from its replacement.
//
// A bare parenthesis does NOT hide a colon, which is zsh's rule and not bash's:
// `${x:(1?2:3)}` is an error in zsh 5.9 and `cdef` in bash 5.3. The nested
// expansion is the spelling both accept, `${x:$((1?2:3))}`. Nor does a bracket
// hide a slash, in either shell: `${x/[/]/X}` is the pattern `[`. A subscript's
// comma it does hide (`parentheses`): `$a[1,f(1,4)]` is a range (#444).
size_t unnested(std::string_view text, char separator, bool parentheses = false) noexcept {
	size_t depth = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '\\') {
			++i;
		} else if (c == '\'' || c == '"' || c == '`') {
			for (++i; i < text.size() && text[i] != c; ++i)
				if (c != '\'' && text[i] == '\\')
					++i;
		} else if (c == '$' && i + 1 < text.size() &&
		           (text[i + 1] == '{' || text[i + 1] == '(')) {
			++depth;
			++i;
		} else if ((depth > 0 && (c == '{' || c == '(')) || (parentheses && c == '(')) {
			++depth;
		} else if (depth > 0 && (c == '}' || c == ')')) {
			--depth;
		} else if (depth == 0 && c == separator) {
			return i;
		}
	}
	return std::string_view::npos;
}

// `${name:` has been read and what follows is not `-`, `=`, `?` or `+`: the
// substring form, zsh's modifiers, or one of the shapes zsh refuses (#239).
//
// zsh reads a LETTER straight after the colon as a modifier - `${x:a}` is an
// absolute path, `${x:h}` a dirname, `${x:&}` the last substitution again -
// where bash reads it as arithmetic on a variable. So it is `modify` here
// (#372), and the expander refuses it under the presets whose shells read it
// otherwise: a script for one must not be silently wrong in the other. A
// blank first makes it arithmetic in both: `${x: i}`.
//
// Modifiers may follow the offset or the length too: `${x:1:h}` and
// `${x:1:2:u}` slice and then modify, in zsh. zsh refuses an empty length
// (`${x:2:}`, which bash reads as zero) and anything after the length that
// is not a modifier (`${x:1:2:3}`). An empty OFFSET is zero in both.
bool modifier_first(std::string_view text) noexcept {
	return !text.empty() && (is_ascii_letter(text[0]) || text[0] == '&');
}

void parse_substring(std::string_view rest, parsed_parameter& out) noexcept {
	if (rest.empty()) {
		out.op = param_op::invalid;
		return;
	}
	if (modifier_first(rest)) {
		out.op = param_op::modify;
		out.argument = rest;
		return;
	}
	out.op = param_op::substring;
	const size_t colon = unnested(rest, ':');
	if (colon == std::string_view::npos) {
		out.argument = rest;
		return;
	}
	out.argument = rest.substr(0, colon);
	const std::string_view after = rest.substr(colon + 1);
	if (modifier_first(after)) [[unlikely]] {
		out.replacement = after;
		return;
	}
	const size_t second = unnested(after, ':');
	out.length = after.substr(0, second);
	out.has_length = true;
	if (out.length.empty() ||
	    (second != std::string_view::npos && second + 1 == after.size())) [[unlikely]] {
		// `${x:2:}`, `${x:1:2:}`: an empty modifier, which zsh names as one.
		out.op = param_op::modify;
		out.argument = {};
		return;
	}
	if (second != std::string_view::npos) [[unlikely]]
		out.replacement = after.substr(second + 1);
}

// bash's reading of the same text (#469): what follows the colon is arithmetic,
// a letter or not, and the length begins at the first colon that is outside
// parentheses and belongs to no `?`. An empty length is zero.
[[gnu::noinline]] void parse_bash_slice(std::string_view body, parsed_parameter& out) noexcept {
	const char* const before =
		out.subscripts.empty() ? out.name.data() + out.name.size()
		                       : out.subscripts.data() + out.subscripts.size();
	const std::string_view rest = body.substr(static_cast<size_t>(before - body.data()) + 1);
	out.op = param_op::substring;
	out.replacement = {};
	size_t questions = 0;
	size_t from = 0;
	size_t colon = std::string_view::npos;
	for (size_t i = 0; i < rest.size(); ++i) {
		if (rest[i] == '?' && i >= from) {
			++questions;
		} else if (rest[i] == ':' && i >= from) {
			if (questions == 0) {
				colon = i;
				break;
			}
			--questions;
		} else if (i >= from && std::string_view{"$([\"'`\\"}.find(rest[i]) != std::string_view::npos) {
			// Past a quoted or parenthesised run: to the next colon outside it.
			const size_t next = unnested(rest.substr(i), ':', true);
			const size_t question = unnested(rest.substr(i), '?', true);
			const size_t stop = std::min(next, question);
			if (stop == std::string_view::npos)
				break;
			from = i + stop;
		}
	}
	out.argument = rest.substr(0, colon);
	out.has_length = colon != std::string_view::npos;
	out.length = out.has_length ? rest.substr(colon + 1) : std::string_view{};
}

// bash's `${name/...}` (#469): no anchor after the doubled slash, whose pattern
// is never empty - `${x////c}` replaces each `/` by `c` - and no `#%`.
[[gnu::noinline]] void parse_bash_replacement(std::string_view body,
                                              parsed_parameter& out) noexcept {
	const char* const before =
		out.subscripts.empty() ? out.name.data() + out.name.size()
		                       : out.subscripts.data() + out.subscripts.size();
	std::string_view rest = body.substr(static_cast<size_t>(before - body.data()) + 1);
	const char kind = rest.empty() ? '\0' : rest[0];
	out.kind = kind == '/'   ? replace_kind::all
	           : kind == '#' ? replace_kind::prefix
	           : kind == '%' ? replace_kind::suffix
	                         : replace_kind::first;
	if (out.kind != replace_kind::first)
		rest.remove_prefix(1);
	const size_t from = kind == '/' && rest.starts_with('/') ? 1 : 0;
	const size_t slash = unnested(rest.substr(from), '/');
	out.argument = rest.substr(0, slash == std::string_view::npos ? slash : from + slash);
	out.replacement =
		slash == std::string_view::npos ? std::string_view{} : rest.substr(from + slash + 1);
}

// `${name/` has been read: pattern substitution (#240). `rest` is what follows
// that slash, or for zsh's `${name:/pat/rep}` what follows `:/`.
//
// zsh's grammar, which is bash's plus two readings bash does not have: an anchor
// after the DOUBLED slash (`${x//#a/X}` anchors in zsh and looks for `#a` in
// bash), and `#%`, which anchors both ends. Only the first byte or two can be
// an anchor: `${x/%#c/X}` is the suffix `#c` in both shells.
//
// The pattern ends at the first unquoted `/` - a QUOTED one is part of it, which
// is bash's reading. zsh ends the pattern at a quoted slash too, but that cuts
// the quotes in half, and the lexer has already read them as balanced.
void parse_replacement(std::string_view rest, bool whole, parsed_parameter& out) noexcept {
	out.op = param_op::replace;
	out.kind = whole ? replace_kind::whole : replace_kind::first;
	if (!whole) {
		if (!rest.empty() && rest[0] == '/') {
			out.kind = replace_kind::all;
			rest.remove_prefix(1);
		}
		if (rest.starts_with("#%")) {
			out.kind = replace_kind::whole;
			rest.remove_prefix(2);
		} else if (!rest.empty() && rest[0] == '#') {
			out.kind = replace_kind::prefix;
			rest.remove_prefix(1);
		} else if (!rest.empty() && rest[0] == '%') {
			out.kind = replace_kind::suffix;
			rest.remove_prefix(1);
		}
	}
	const size_t slash = unnested(rest, '/');
	out.argument = rest.substr(0, slash);
	if (slash != std::string_view::npos)
		out.replacement = rest.substr(slash + 1);
}

// `${#f[2]}`, `${#f[1,2]}`: the length of a selection (#283), when `rest` -
// the body after its `#` - is a name and subscripts and nothing else. Out of
// line so parse_parameter keeps its one inlined name scan.
[[gnu::noinline]] bool length_of_selection(std::string_view rest, parsed_parameter& out) noexcept {
	const size_t n = parameter_name_length(rest);
	if (n == 0 || n >= rest.size() || rest[n] != '[' || !is_assignable_name(rest.substr(0, n)) ||
	    subscript_run(rest, n, false) != rest.size())
		return false;
	out.op = param_op::length;
	out.name = rest.substr(0, n);
	out.subscripts = rest.substr(n);
	return true;
}

parsed_parameter parse_parameter(std::string_view body) noexcept {
	parsed_parameter out;
	if (body.empty()) {
		out.op = param_op::invalid;  // `${}`
		return out;
	}

	// A body that is exactly one special parameter is a NAME, not an operator.
	// `$?` is the exit status; `${x?msg}` is the error-if-unset form. Without this
	// the operator scan reads `?` as the operator and leaves an empty name, which
	// turned `echo $?` into "parameter null or not set".
	if (body.size() == 1) {
		switch (body[0]) {
			case '?': case '#': case '$': case '!': case '@': case '*': case '-':
				out.name = body;
				return out;
			default:
				break;
		}
		if (body[0] >= '0' && body[0] <= '9') {
			out.name = body;
			return out;
		}
	}

	if (body[0] == '#' && body.size() > 1 && is_length_target(body.substr(1))) {
		// ${#x} is length - but `$#` alone is the positional count, which reaches
		// here as a bare name rather than through this branch, and `${#-y}` is that
		// count with a default rather than the length of a parameter called `-y`.
		out.op = param_op::length;
		out.name = body.substr(1);
		return out;
	}
	if (body[0] == '#' && body.size() > 1 && length_of_selection(body.substr(1), out)) [[unlikely]]
		return out;

	// The operator starts right after the NAME, read by the name's own grammar.
	// `#` is itself a parameter name and every operator character can follow it:
	// `${#-y}`, `${#+y}`, `${#=y}`.
	//
	// This used to scan forward to the first operator character instead, which
	// made whatever came before it part of the name: `${x/a/b}` looked up a
	// variable called `x/a/b` and substituted nothing at status zero (#239).
	size_t at = parameter_name_length(body);
	if (at == 0) {
		out.op = param_op::invalid;  // `${!y}`, `${=x}`, `${ x}`
		return out;
	}
	out.name = body.substr(0, at);
	if (at >= body.size())
		return out;

	if (body[at] == '[') [[unlikely]] {
		// Subscripts (#283), on a variable only: `${1[1]}` is not one.
		const size_t end = subscript_run(body, at, false);
		if (end == std::string_view::npos || !is_assignable_name(out.name)) {
			out.op = param_op::invalid;
			return out;
		}
		out.subscripts = body.substr(at, end - at);
		at = end;
		if (at >= body.size())
			return out;
	}

	if (body[at] == '/') {
		parse_replacement(body.substr(at + 1), false, out);
		return out;
	}
	if (body[at] == ':') {
		const char next = at + 1 < body.size() ? body[at + 1] : '\0';
		if (next == '/') {
			// zsh's whole-value form; bash reads `/...` as arithmetic and fails.
			parse_replacement(body.substr(at + 2), true, out);
			return out;
		}
		if (next == '#') [[unlikely]] {
			// zsh's `${x:#pat}` (#368); bash reads `#...` as arithmetic and fails.
			out.op = param_op::filter;
			out.argument = body.substr(at + 2);
			return out;
		}
		if (next != '-' && next != '=' && next != '?' && next != '+') {
			// zsh's `${x::=w}`, `${a:|b}`, `${a:*b}`, `${a:^b}` and `${a:^^b}`:
			// no name-first parse takes them, so they reach the flagged
			// evaluation through the refusal (see expand_unnamed). Arithmetic
			// could not start with any of them, so no substring is lost.
			if ((next == ':' && at + 2 < body.size() && body[at + 2] == '=') || next == '|' ||
			    next == '*' || next == '^') [[unlikely]] {
				out.op = param_op::invalid;
				return out;
			}
			parse_substring(body.substr(at + 1), out);
			return out;
		}
		out.colon = true;
		++at;
	}

	const char op = body[at];
	// Only `#` and `%` have a doubled form. Testing every operator for a repeated
	// character ate the first byte of the ARGUMENT: `${u--x}` is the default `-x`,
	// not a `--` operator, and it substituted `x` where dash gives `-x`. That was
	// three of fsplit-p.tst's cases, whose defaults all begin with a hyphen.
	const bool doubled = (op == '#' || op == '%') && at + 1 < body.size() &&
	                     body[at + 1] == op;
	switch (op) {
		case '-': out.op = param_op::use_default; break;
		case '=': out.op = param_op::assign_default; break;
		case '?': out.op = param_op::error_if_unset; break;
		case '+': out.op = param_op::use_alternate; break;
		case '#':
			if (body.size() == 2 && body[0] == '!') [[unlikely]] {
				out.op = param_op::invalid;  // bash's last argument; see expand_unnamed
				return out;
			}
			out.op = doubled ? param_op::trim_prefix_long : param_op::trim_prefix_short; break;
		case '%': out.op = doubled ? param_op::trim_suffix_long : param_op::trim_suffix_short; break;
		case '^': case ',': case '~':
			// bash's case modification (#429), `argument` the pattern each
			// character is matched against. The expander refuses it outside
			// the bash preset, as zsh and dash do.
			out.op = param_op::change_case;
			out.replacement = body.substr(at, at + 1 < body.size() && body[at + 1] == op ? 2 : 1);
			out.argument = body.substr(at + out.replacement.size());
			return out;
		default: out.op = param_op::invalid; return out;  // `${x@Q}`, `${x!}`
	}
	at += doubled ? 2 : 1;
	out.argument = at <= body.size() ? body.substr(at) : std::string_view{};
	return out;
}

// ${x/pat/rep} on one value (#240), handed to `sink` a piece at a time: the
// unmatched runs of `value` and a copy of `replacement` for each match. Pieces
// rather than a built string, because every caller appends what it gets - to a
// field, to a split field, to one element of "$@" - so building it first would
// copy every byte twice. `sink` is called at least once, so an empty result
// still reaches it.
//
// At each position the LONGEST match wins - in zsh, where the pattern has
// `(a|b)` or a repeat, the first one found (first_end) - and the search resumes
// after it: the replacement is never rescanned, so `${x//a/aa}` terminates. An
// empty match (`${x///X}`, `${x//$empty/X}`) inserts the replacement and steps
// over one character, and the end of a non-empty value is never a match position - so
// zsh's `XaXbXc` for `abc`, and its `X` for an empty value. bash substitutes
// nothing for an empty pattern; zsh is the parity target.
template <class Sink>
void substitute(std::string_view value, const search_pattern& pattern, replace_kind kind,
                std::string_view replacement, Sink&& sink) {
	const bool ascii = pattern.is_literal || is_ascii_text(value);
	switch (kind) {
		case replace_kind::whole:
			sink(matches_whole(pattern, value) ? replacement : value);
			return;
		case replace_kind::prefix: {
			const size_t n = match_longest_at(pattern, value, 0, ascii);
			if (n == no_match) {
				sink(value);
				return;
			}
			sink(replacement);
			sink(value.substr(n));
			return;
		}
		case replace_kind::suffix: {
			const size_t n = match_longest_suffix(pattern, value, ascii);
			if (n == no_match) {
				sink(value);
				return;
			}
			sink(value.substr(0, value.size() - n));
			sink(replacement);
			return;
		}
		case replace_kind::first:
		case replace_kind::all:
			break;
	}

	size_t copied = 0;
	for (size_t at = 0;;) {
		const match_span m = find_longest(pattern, value, at, ascii);
		if (m.start == no_match || (m.start == value.size() && !value.empty()))
			break;
		if (m.start > copied)
			sink(value.substr(copied, m.start - copied));
		sink(replacement);
		at = m.start + m.length;
		copied = at;
		if (kind == replace_kind::first || at >= value.size())
			break;
		if (m.length == 0)  // the character after an empty match is kept
			at += grapheme::character_length(value, at);
	}
	sink(value.substr(copied));
}

// True when expanding `text` as a word could only give back `text`: no quote, no
// escape, no expansion, no tilde. Conservative - a `~` anywhere sends it the
// long way, though only some positions are tilde prefixes.
bool is_plain_text(std::string_view text) noexcept {
	for (const char c : text) {
		if (c == '$' || c == '`' || c == '\\' || c == '\'' || c == '"' || c == '~')
			return false;
	}
	return true;
}

// The code inside `$(...)` or backticks.
std::string_view substitution_body(std::string_view segment) noexcept {
	if (segment.size() >= 2 && segment[0] == '`')
		return segment.substr(1, segment.size() >= 2 ? segment.size() - 2 : 0);
	// `$\<newline>(` is a command substitution too, so the paren is looked for
	// past the continuations rather than assumed at offset 1 (#272 B-11: the body
	// is no longer stripped of them first).
	const size_t open = syntax::past_continuations(segment, 1);
	if (open < segment.size() && segment[open] == '(' && segment.size() >= open + 2)
		return segment.substr(open + 1, segment.size() - open - 2);
	return {};
}

} // namespace

void expander::append(std::string_view bytes) noexcept {
	// The pattern form only exists once a quoted metacharacter has diverged it -
	// until then the field is its own pattern, so this costs one branch per run of
	// bytes and nothing else.
	// One copy per run rather than a push per byte: `s=$s.x` hands this the
	// whole of `s` every time.
	// Empty and large in one compare: the memory limit's question (#493) is only
	// for the second.
	if (bytes.size() - 1 < tl::memory_limit::kCounted - 1) [[likely]] {
		if (_field_escaped)
			copy_bytes(_pattern->extend(bytes.size()), bytes.data(), bytes.size());
		copy_bytes(_current->extend(bytes.size()), bytes.data(), bytes.size());
	} else if (!bytes.empty()) {
		append_large(bytes);
	}
	// Content, so any separator run is over even when `bytes` is empty: `''` after
	// a separator starts a field, which is what makes `bracket ''$b''` two fields
	// rather than one (fsplit-p.tst 'empty field removal').
	_run = split_run::none;
	_run_closed_a_field = false;
	_field_started = true;
}

void expander::too_large(const char* what) noexcept {
	(void)tl::memory_limit::take();
	if (_fatal_error)
		return;  // said once
	fail("%s: too large: the shell may hold %llu MiB of memory", what, tl::memory_limit::mebibytes());
}

void expander::append_large(std::string_view bytes) noexcept {
	if (_fatal_error)
		return;
	const size_t wanted = _current->size() + bytes.size();
	if (wanted > _current->capacity() &&
	    !tl::memory_limit::has_room(std::max(wanted, _current->capacity() * 2))) {
		too_large("expansion");
		return;
	}
	if (_field_escaped)
		copy_bytes(_pattern->extend(bytes.size()), bytes.data(), bytes.size());
	copy_bytes(_current->extend(bytes.size()), bytes.data(), bytes.size());
}

// A replacement can make a value many times as long, one short piece at a time.
void expander::put_replaced(tl::arena_array<char>& built, std::string_view piece) noexcept {
	const size_t wanted = built.size() + piece.size();
	if (wanted > built.capacity() && wanted >= tl::memory_limit::kCounted) [[unlikely]] {
		if (_fatal_error)
			return;
		if (!tl::memory_limit::has_room(std::max(wanted, built.capacity() * 2))) {
			too_large("expansion");
			return;
		}
	}
	copy_bytes(built.extend(piece.size()), piece.data(), piece.size());
}

// A large value in pieces, because its fields can take many times its size: each
// is a view and a block of its own.
template <bool Literal>
void expander::split_large(std::string_view bytes,
                           tl::arena_array<std::string_view>& out) noexcept {
	constexpr size_t kPiece = tl::memory_limit::kCounted - 1;
	while (!bytes.empty() && !_fatal_error) {
		if (!tl::memory_limit::has_room(tl::memory_limit::kCounted)) {
			too_large("expansion");
			return;
		}
		size_t n = std::min(kPiece, bytes.size());
		// Not inside a character, which may be one of IFS.
		for (int back = 0; n < bytes.size() && back < 3 && (bytes[n] & 0xC0) == 0x80; ++back)
			--n;
		append_split<Literal>(bytes.substr(0, n), out);
		bytes.remove_prefix(n);
	}
}

// Splits on IFS as it appends. Only the RESULT of an unquoted expansion is split;
// literal text never is, which is why `a b` is one word and `$x` holding "a b" is
// two fields. Getting that distinction wrong is the classic shell bug.
//
// POSIX 2.6.5 gives a separator a SHAPE rather than a set of bytes: IFS white
// space, then at most one non-white-space IFS character, then more IFS white
// space. Two consequences the previous "drop every IFS byte" loop got wrong, for
// ten of fsplit-p.tst's twelve failures: `IFS=-; echo [$a]` on `a=1--2` has an
// EMPTY field between the two separators, and a separator that has used its
// non-white-space slot ends the run, so a second one starts a new separator.
// White space at the very start of the word is not a separator at all, which is
// why the two cases below differ.
template <bool Literal>
void expander::append_split(std::string_view bytes,
                            tl::arena_array<std::string_view>& out) noexcept {
	if (bytes.size() >= tl::memory_limit::kCounted) [[unlikely]]
		return split_large<Literal>(bytes, out);
	const std::string_view ifs = _params.ifs();
	for (size_t i = 0; i < bytes.size(); ++i) {
		const char c = bytes[i];
		if (!is_ifs(c, ifs)) {
			if constexpr (Literal)
				if (_pattern != nullptr && is_pattern_syntax(c))
					escape_in_pattern();
			push_byte(c);
			continue;
		}
		// zsh and bash split at characters, dash at bytes.
		if (static_cast<unsigned char>(c) >= 0x80 &&
		    (zsh_expansion() || _options.on(zsh_opt::opt::basharrays))) [[unlikely]] {
			const size_t length = ifs_character(bytes.substr(i), ifs);
			if (length == 0) {
				push_byte(c);
				continue;
			}
			i += length - 1;
		}
		const bool white = is_ifs_whitespace(c, ifs);
		if (_run == split_run::none) {
			// White space closes a field that EXISTS; before the word's first byte
			// there is nothing to close, so `echo [$a]` on `a=' 1'` is one field
			// while `echo [-$a]` is two. A non-white-space IFS character always ends
			// a field, even an empty one: `IFS=-; echo [$a]` on `a=-1` yields an
			// empty field and then `1`.
			const bool closed = finish_field(out, /*even_if_empty=*/!white);
			_run = white ? split_run::white : split_run::delimited;
			_run_closed_a_field = closed;
			continue;
		}
		if (white)
			continue;  // trailing white space of the same separator
		if (_run == split_run::white && _run_closed_a_field) {
			// Fills this separator's one non-white-space slot, and the leading white
			// space has already ended the field, so nothing more is owed:
			// `IFS=' -'; a='1 -2'` is two fields, not three.
			_run = split_run::delimited;
			continue;
		}
		// Either the leading white space had no field to close - `IFS=' -'` on
		// `'  --33'` - or the separator has already used its slot, so this byte
		// begins a NEW one and the field between them is empty. Both owe one.
		std::ignore = finish_field(out, /*even_if_empty=*/true);
		_run = split_run::delimited;
		_run_closed_a_field = true;
	}
}

void expander::next_split_element(tl::arena_array<std::string_view>& out) noexcept {
	const std::string_view ifs = _params.ifs();
	// bash joins by a first character that is no white space, and splits that.
	if (!ifs.empty() && (zsh_expansion() || (!is_ifs_whitespace(ifs[0], ifs) &&
	                                        _options.on(zsh_opt::opt::basharrays))))
		append_split(ifs.substr(0, 1), out);
	else
		finish_field(out);
}

// What zsh does with an unquoted expansion's value (#336, #337), as two
// options: shwordsplit splits it - a command substitution always splits, so
// its caller passes `split` - and globsubst makes its bytes a pattern. Without
// globsubst a metacharacter in it is DATA to a glob the rest of the word may
// still be: `q='*'; echo f$q*` matches names that begin `f*`.
// A length, split like any other result: `$((708))` below has the same rule.
void expander::append_length(size_t length, expand_context ctx,
                             tl::arena_array<std::string_view>& out) noexcept {
	char digits[24];
	const std::string_view text{digits, static_cast<size_t>(
	                                        std::to_chars(digits, digits + sizeof digits, length).ptr - digits)};
	if (ctx.split && _options.on(zsh_opt::opt::shwordsplit))
		append_unquoted(text, ctx, true, out);
	else
		append(text);
}

void expander::append_unquoted(std::string_view value, expand_context ctx, bool split,
                               tl::arena_array<std::string_view>& out, bool ends) noexcept {
	if (_options.on(zsh_opt::opt::globsubst)) {
		if (!value.empty() && value[0] == '~' && _current->empty()) [[unlikely]]
			value = append_value_tilde(value, ctx);
		if (has_pattern_characters(value, glob_characters()))
			_field_globbable = true;
		if (split) {
			append_split(value, out);
			if (ends)
				end_split();
		} else if (!value.empty()) {
			append(value);
		}
		return;
	}
	if (split) {
		append_split<true>(value, out);
		if (ends)
			end_split();
	} else if (!value.empty()) {
		append_quoted(value, ctx);
	}
}

// zsh's globsubst reads a tilde at the start of a word in a value too, as
// `${~x}` (#444): x='~a/b' is a/b under the directory a names. Not in the
// POSIX and bash presets, whose globsubst is only pathname expansion. The value
// after the prefix comes back, or all of it when the prefix names nothing.
[[gnu::cold, gnu::noinline]] std::string_view
expander::append_value_tilde(std::string_view value, expand_context ctx) noexcept {
	if (!zsh_expansion())
		return value;
	const size_t end = std::min(value.find('/'), value.size());
	std::string_view home = _params.home_directory();
	if (end > 1 && !_params.home_directory_of(value.substr(1, end - 1), home)) {
		(void)refuses_tilde(value.substr(1, end - 1));
		return value;
	}
	append_quoted(home, ctx);
	return value.substr(end);
}

// zsh's `~[name]`: the directory zsh_directory_name, or a function that
// $zsh_directory_name_functions lists, leaves in `reply` when it is called with
// `n` and the name (#347).
[[gnu::cold, gnu::noinline]] expansion_status
expander::append_named_by_function(std::string_view body, expand_context ctx) noexcept {
	static constexpr std::string_view kAsk =
		"() { local f; for f in zsh_directory_name $zsh_directory_name_functions; do "
		"(( $+functions[$f] )) && $f n \"$1\" && return; done; return 1 } \"$REPLY\"";
	tl::vector<tl::small_string> replies;
	const glob_reply answer =
		_runner->run_glob_code(kAsk, body.substr(2, body.size() - 3), "globqual", replies);
	if (answer == glob_reply::leaving)
		return expansion_status::expansion_error;
	if (answer == glob_reply::keep && !replies.empty()) {
		append_quoted(replies[0].view(), ctx);
		return expansion_status::ok;
	}
	if (_options.on(zsh_opt::opt::nomatch)) {
		fail("no directory expansion: %.*s", static_cast<int>(body.size()), body.data());
		return expansion_status::expansion_error;
	}
	append(body);
	return expansion_status::ok;
}

// zsh under nomatch: `~nosuch` is an error, as a pattern without a match is
// (#471). Not where nothing may run, which is completion looking at a word.
[[gnu::cold, gnu::noinline]] bool expander::refuses_tilde(std::string_view name) noexcept {
	if (_runner == nullptr || !_options.on(zsh_opt::opt::nomatch))
		return false;
	const std::string_view digits = name.substr(name[0] == '+' || name[0] == '-' ? 1 : 0);
	if (!digits.empty() && digits.find_first_not_of("0123456789") == std::string_view::npos) {
		fail("not enough directory stack entries.");
		return true;
	}
	for (const char c : name)  // `~=` and `~@x` name no user
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      c == '_' || c == '.' || c == '-' || static_cast<unsigned char>(c) >= 0x80))
			return false;
	fail("no such user or named directory: %.*s", static_cast<int>(name.size()), name.data());
	return true;
}

// Bytes a pattern matcher must read as DATA. Escaping rather than removing the
// quotes is how the quoting survives expansion: `\*` is the only channel there is
// for telling the matcher that an asterisk is an asterisk.
void expander::append_quoted(std::string_view bytes, expand_context ctx) noexcept {
	// A quoted byte of a bash `=~` is matched as itself (#320): escaped for
	// regcomp, which a one-value role reads straight out of the field.
	if (ctx.quoted != expand_context::quoted_form::plain) [[unlikely]] {
		const std::string_view special =
			ctx.quoted == expand_context::quoted_form::regex ? "\\.[]()*+?{}|^$" : "\\&";
		for (const char c : bytes) {
			if (special.find(c) != std::string_view::npos)
				_current->push('\\');
			push_byte(c);
		}
		_field_started = true;
		return;
	}
	if (!ctx.pattern) {
		// An ordinary word has no escape channel in the FIELD - the field is what
		// quote removal produced, and `echo "*"` prints one asterisk - so the escape
		// goes into the pattern form beside it, which is what the walk reads (#210).
		// Without one being built there is nothing to say and this is quote removal.
		if (_pattern == nullptr || bytes.empty()) {
			append(bytes);
			return;
		}
		for (const char c : bytes) {
			if (is_pattern_syntax(c))
				escape_in_pattern();
			push_byte(c);
		}
		return;
	}
	// A true pattern context - a `case` pattern or a `${x#pat}` argument - escapes
	// the FIELD, because there the field IS the pattern and nothing else reads it.
	// The two channels are mutually exclusive by construction: a pattern role is
	// one_value and so builds no pattern form, and every other pattern context
	// arrives through expand_to_value, which puts the outer one aside.
	LESH_ASSERT(_pattern == nullptr);
	for (const char c : bytes) {
		if (is_pattern_syntax(c))
			_current->push('\\');
		push_byte(c);
	}
	_field_started = true;
}

void expander::append_value(std::string_view bytes, expand_context ctx) noexcept {
	// Only a value that was inside double quotes is data. An unquoted one is a
	// PATTERN, which is what makes `${w#${a}b}` and `${w#"${a}b"}` differ when a
	// holds an asterisk - param-p.tst's 'parameter expansion in embedded pattern'.
	if (ctx.double_quoted || ctx.literal_values) {
		append_quoted(bytes, ctx);
		return;
	}
	// Verbatim in BOTH forms, backslashes and metacharacters alike. Spelled out
	// rather than passed to append_quoted under a context with `pattern` cleared,
	// which is what this used to be: that context was indistinguishable from an
	// ordinary word's, so the day quoted bytes started escaping into a pattern
	// form beside the field (#210) an unquoted value would have escaped into it
	// too - and `x='*'; echo $x` would have stopped globbing.
	if (!bytes.empty() && bytes[0] == '~' && _current->empty() &&
	    _options.on(zsh_opt::opt::globsubst)) [[unlikely]]
		bytes = append_value_tilde(bytes, ctx);
	note_alternatives(bytes, ctx);
	append(bytes);
}

namespace {
// Whether a `[` or `(` of the text may have no other half in it. A plain set and
// a group of plain text are closed at a glance; is_unbalanced reads the rest.
bool may_be_open(std::string_view text) noexcept {
	int depth = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '(') {
			++depth;
		} else if (c == ')') {
			depth -= depth > 0 ? 1 : 0;  // a `)` too many is text
		} else if (c == '[') {
			i += i + 1 < text.size() && (text[i + 1] == '!' || text[i + 1] == '^') ? 2 : 1;
			if (i >= text.size() || text[i] == ']' || text[i] == '[' || text[i] == '\\')
				return true;
			while (++i < text.size() && text[i] != ']')
				if (text[i] == '[' || text[i] == '\\')
					return true;
			if (i == text.size())
				return true;
		}
	}
	return depth != 0;
}
} // namespace

inline void expander::note_alternatives(std::string_view value, expand_context ctx) noexcept {
	if (ctx.pattern) [[unlikely]]
		note_pattern_value(value);
}

[[gnu::noinline]] void expander::note_pattern_value(std::string_view value) noexcept {
	static constexpr auto kNotes = [] {
		std::array<uint8_t, 256> notes{};
		notes['|'] = value_alternatives;
		notes['['] = notes['('] = notes[')'] = value_brackets;
		return notes;
	}();
	uint8_t seen = 0;
	for (const char c : value)
		seen |= kNotes[static_cast<unsigned char>(c)];
	if (seen == 0) [[likely]]
		return;
	if ((seen & value_alternatives) != 0 && !_options.on(zsh_opt::opt::shglob) && has_alternatives(value))
		_value_notes |= value_alternatives;
	if ((seen & value_brackets) != 0 && _options.on(zsh_opt::opt::zshdiagnostics))
		_value_notes |= value_brackets;
}

// The same of the pattern's own text: `${v#[a}` is a bad pattern (#511).
void expander::note_pattern_text(std::string_view text) noexcept {
	if (may_be_open(text) && _options.on(zsh_opt::opt::zshexpansion))
		_value_notes |= value_brackets;
}

// Whether a `[`, `(` or `)` has no other half, which zsh calls a bad pattern.
// A `[]` that nothing closes is not one there.
[[gnu::cold, gnu::noinline]] bool expander::is_unbalanced(std::string_view pattern) const noexcept {
	if (zsh_opt::patterns_off != 0)
		return false;
	const bool groups = !_options.on(zsh_opt::opt::shglob);
	int depth = 0;
	for (size_t i = 0; i < pattern.size(); ++i) {
		const char c = pattern[i];
		if (c == '\\') {
			++i;
		} else if (c == '[') {
			size_t past = i;
			bool well_formed = true;
			std::ignore = pattern_detail::bracket(pattern, past, 0, well_formed);
			if (well_formed)
				i = past - 1;
			else
				return i + 1 == pattern.size() || pattern[i + 1] != ']';
		} else if (groups && c == '(') {
			++depth;
		} else if (groups && c == ')' && --depth < 0) {
			return true;
		}
	}
	return depth != 0;
}

// What the values of a pattern asked for, once all of it is there.
[[gnu::cold, gnu::noinline]] void expander::settle_pattern(tl::arena_array<char>& pattern) noexcept {
	if ((_value_notes & value_brackets) != 0 && is_unbalanced({pattern.data(), pattern.size()}))
		refuse_pattern({pattern.data(), pattern.size()});
	else if ((_value_notes & value_alternatives) != 0)
		group_alternatives(pattern);
}

// A `|` of the value outside its groups, which source text cannot have there.
[[gnu::cold, gnu::noinline]] bool expander::has_alternatives(std::string_view pattern) const noexcept {
	if (_options.on(zsh_opt::opt::basharrays) || pattern.find("(#") != std::string_view::npos)
		return false;
	int depth = 0;
	bool found = false;
	for (size_t i = 0; i < pattern.size(); ++i) {
		const char c = pattern[i];
		if (c == '\\')
			++i;
		else if (c == '(')
			++depth;
		else if (c == ')' && --depth < 0)
			return false;
		else if (c == '|' && depth == 0)
			found = true;
	}
	return found && depth == 0;
}

// `a|b` is a pattern of two alternatives in zsh. The matcher reads them in a
// group, so the whole pattern becomes one.
[[gnu::cold, gnu::noinline]] void expander::group_alternatives(tl::arena_array<char>& pattern) noexcept {
	const size_t n = pattern.size();
	_grouped = true;
	pattern.push(')');
	pattern.push(')');
	for (size_t i = n; i > 0; --i)
		pattern[i] = pattern[i - 1];
	pattern[0] = '(';
}

// The interior of an expansion with its LINE CONTINUATIONS removed - except inside
// SINGLE quotes, where a backslash-newline is two literal bytes and nothing else.
//
// POSIX 2.2.1 removes them before the input is tokenised, but the lexer records
// the extent a segment SPANS rather than the text it means, so the expander is
// where `${\<newline>f\<newline>}` has to become `${f}`. It cannot be done by the
// lexer without rewriting the input, and it cannot be left to the literal-segment
// handler either: by then the NAME and the OPERATOR have already been read off the
// raw bytes, and `${f\<newline>#\<newline>f}` had a name of `f\<newline>` and no
// operator at all (quote-p.tst's 'line continuation in parameter expansion').
//
// Returns the body unchanged when there is nothing to remove, which is almost
// always, and costs no allocation then.
std::string_view expander::without_continuations(std::string_view body) noexcept {
	if (tl::find_byte(body, '\\') == std::string_view::npos)
		return body;
	char* block = _blocks.take(body.empty() ? 1 : body.size(), 1);
	size_t written = 0;
	// The quoting that decides whether a backslash-newline is one: a single quote
	// is a quote only outside double quotes, and an ESCAPED byte - `\\` before a
	// newline, `\'` - is data that neither joins a line nor toggles a quote. The
	// bare toggle this replaced read `${u-a\\<newline>b}` as a continuation
	// (#272 B-11).
	bool in_single_quotes = false;
	bool in_double_quotes = false;
	for (size_t i = 0; i < body.size(); ++i) {
		const char c = body[i];
		if (in_single_quotes) {
			in_single_quotes = c != '\'';
		} else if (c == '\\' && i + 1 < body.size()) {
			if (body[i + 1] == '\n') {
				++i;
				continue;
			}
			block[written++] = c;
			block[written++] = body[++i];
			continue;
		} else if (c == '"') {
			in_double_quotes = !in_double_quotes;
		} else if (c == '\'' && !in_double_quotes) {
			in_single_quotes = true;
		}
		block[written++] = c;
	}
	return {block, written};
}

// The code inside backquotes, with the escapes POSIX 2.6.3 removes.
//
// A backslash there retains its literal meaning EXCEPT before `$`, a backquote or
// another backslash - and, inside double quotes, before a `"`, which is only in
// the source to stop the quoted string ending. Removing them is unconditional
// rather than quote-aware, which is the standard's rule and observably so:
// `` `echoraw '\$y'` `` prints `$y`, so the `\$` inside SINGLE quotes was still
// unescaped before the body was ever parsed.
//
// Without this the body was handed to the parser exactly as written, so
// `` `echo \`echo x\`` `` was a syntax error rather than a nested substitution and
// `"`echo \"1\"`"` printed `"1"` - four of cmdsub-p.tst's cases.
std::string_view expander::unescape_backquotes(std::string_view code,
                                               bool in_double_quotes) noexcept {
	if (code.find('\\') == std::string_view::npos)
		return code;
	char* block = _blocks.take(code.empty() ? 1 : code.size(), 1);
	size_t written = 0;
	for (size_t i = 0; i < code.size(); ++i) {
		if (code[i] == '\\' && i + 1 < code.size()) {
			const char next = code[i + 1];
			if (next == '$' || next == '`' || next == '\\' ||
			    (in_double_quotes && next == '"')) {
				block[written++] = next;
				++i;
				continue;
			}
		}
		block[written++] = code[i];
	}
	return {block, written};
}

// The same context, marked as the interior of a `${...}`. Named rather than
// written out at each of the four argument sites, because forgetting it at one of
// them is a difference nobody would see until a `}` came out with a backslash.
//
// A here-document body's rule that `"` is a byte stops at the brace: inside
// `${u-"d"}` bash and dash read the quotes as they would in `"${u-"d"}"` (#273).
expander::expand_context expander::brace_ctx(expand_context ctx) noexcept {
	ctx.in_braces = true;
	if (ctx.mode == lex_mode::here_doc_body)
		ctx.mode = lex_mode::double_quote_interior;
	return ctx;
}

// One byte of ordinary text. Ends any separator run in progress, which is what
// makes a separator's trailing white space belong to the separator rather than
// to the field after it.
void expander::push_byte(char c) noexcept {
	_run = split_run::none;
	_run_closed_a_field = false;
	if (_field_escaped)
		_pattern->push(c);
	_current->push(c);
	_field_started = true;
}

// The pattern form's one divergence point: the byte about to be appended arrived
// QUOTED, so the matcher has to be told it is data.
//
// Catching the pattern form up here rather than mirroring every byte into it is
// what keeps a field with no quoting at exactly its old cost - and it is safe
// because the two forms are byte-for-byte equal until this fires: nothing else
// writes to one and not the other.
void expander::escape_in_pattern() noexcept {
	if (!_field_escaped) {
		const std::string_view so_far{_current->data(), _current->size()};
		for (const char c : so_far)
			_pattern->push(c);
		_field_escaped = true;
	}
	_pattern->push('\\');
}

// Closes the field under construction. Returns whether a field was actually
// emitted, which is what append_split needs to know whether a separator run still
// owes one.
bool expander::finish_field(tl::arena_array<std::string_view>& out, bool even_if_empty) noexcept {
	// A separator run is over the moment a field boundary is taken, so the next
	// byte starts a fresh one. Cleared here rather than at every call site because
	// "$@" takes boundaries too.
	_run = split_run::none;
	_run_closed_a_field = false;
	if (!_field_started && !even_if_empty)
		return false;
	const size_t n = _current->size();
	// A copy out of the accumulator: the accumulator relocates as it grows, so a
	// view into it would dangle the moment the next field is built. One byte
	// longer than the field and NUL-terminated, so an argv can point at it
	// rather than copy it again (#326).
	char* block = _blocks.take(n + 1, 1);
	if (n > 0)
		copy_bytes(block, _current->data(), n);
	block[n] = '\0';
	out.push(std::string_view(block, n));
	_current->truncate(0);
	_field_started = false;
	// The pattern form of the field just emitted, in lockstep with `out` so the
	// two can be indexed together. A field with no quoted metacharacter in it is
	// its own pattern and SHARES the block rather than copying it, which is every
	// field in almost every script - and while every field of the word so far is
	// that, the list stays EMPTY and the glob reads the fields themselves (#326).
	// The first escaped field catches the list up with the fields before it.
	if (_pattern_fields != nullptr && (_field_escaped || !_pattern_fields->empty())) {
		const size_t this_field = out.size() - 1 - _pattern_first_field;
		while (_pattern_fields->size() < this_field)
			_pattern_fields->push(out[_pattern_first_field + _pattern_fields->size()]);
		if (!_field_escaped) {
			_pattern_fields->push(std::string_view(block, n));
		} else {
			const size_t m = _pattern->size();
			char* escaped = _blocks.take(m);
			copy_bytes(escaped, _pattern->data(), m);
			_pattern_fields->push(std::string_view(escaped, m));
			_pattern->truncate(0);
		}
	}
	_field_escaped = false;
	return true;
}

// Resolves a parameter name, including the special ones. `$?`, `$#`, `$$` and
// `$1` are not variables and are not in the variable table.
bool expander::lookup_parameter(std::string_view name, std::string_view& out,
                                bool& is_array) noexcept {
	if (name.empty())
		return false;

	if (name == "?") {
		out = int_to_scratch(_params.last_status_value());
		return true;
	}
	if (name == "#") {
		out = int_to_scratch(static_cast<int>(_params.positional_count()));
		return true;
	}
	if (name == "$") {
		out = int_to_scratch(_params.process_id_value());
		return true;
	}
	if (name == "0") {
		out = _params.script_name_value();
		return true;
	}
	if (name == "-") {
		out = _params.option_flags();
		return true;
	}
	if (name == "@" || name == "*") {
		// ALWAYS set, even with no positional parameters: `${@-unset}` is empty in
		// dash rather than `unset`, and only the colon forms treat it as absent.
		// Reported unset, `${@=x}` took the assignment path and reported a bad
		// variable name where dash substitutes nothing at status zero.
		tl::arena_array<char> joined{_pool, 32};
		const std::string_view sep = _params.ifs();
		const size_t count = _params.positional_count();
		for (size_t i = 1; i <= count; ++i) {
			std::string_view arg;
			if (!_params.positional_at(i, arg))
				continue;
			if (i > 1 && !sep.empty())
				joined.push(sep[0]);
			for (const char c : arg)
				joined.push(c);
		}
		char* block = _blocks.take(joined.size() == 0 ? 1 : joined.size(), 1);
		if (joined.size() > 0)
			copy_bytes(block, joined.data(), joined.size());
		out = std::string_view(block, joined.size());
		return true;
	}
	// From `0`, because a leading zero is still a decimal index: `${01}` is `$1`,
	// `${010}` the tenth and `${00}` `$0` in bash, dash and zsh (#273).
	if (name[0] >= '0' && name[0] <= '9') {
		// AN INDEX PAST THE END IS AN UNSET PARAMETER, so this site CLAMPS - and the
		// clamp is not a compromise here, it is the right answer arrived at cheaply.
		// INT64_MAX is past every $# there can be, so a value too large to represent
		// substitutes nothing, which is what `${18446744073709551617}` should always
		// have done. It used to accumulate into a size_t and WRAP: 2^64 + 1 came back
		// as 1, and the expansion substituted `$1` (#63).
		//
		// A name that is not all digits is not an index at all - `1a` is a variable
		// name - so not_a_number falls through to the ordinary lookup rather than
		// being refused. dash, bash and zsh disagree with each other about where the
		// wrap happens; none of them substitutes an argument the script did not ask
		// for once the number is past their own limit.
		const numeric_result parsed =
			parse_integer(name, numeric_site::positional_parameter_index);
		if (parsed.status == numeric_parse::not_a_number)
			return _params.lookup(name, out);
		if (parsed.value == 0) {
			out = _params.script_name_value();
			return true;
		}
		return _params.positional_at(static_cast<size_t>(parsed.value), out);
	}
	// A variable, which may hold an Array (#283). One virtual call either way,
	// as `lookup` was; an Array's elements are read again by the caller's slow
	// path, so a scalar carries nothing of them.
	parameter_value v;
	if (!_params.peek_value(name, v))
		return false;
	is_array = v.is_array;
	out = v.scalar;
	return true;
}

// What `${(flags)...}` asked for; see expand_flagged.
struct expander::flag_spec {
	struct pad {
		bool on = false;
		int64_t width = 0;
		std::string_view fill;   // repeated; empty means a blank
		std::string_view first;  // once, beside the word
		bool has_first = false;
	};
	// What the value is.
	bool indirect = false;  // P
	bool at = false;        // @
	uint8_t array = 0;      // A, AA
	bool type = false;      // t
	bool keys = false;      // k
	bool values = false;    // v
	// What a `#`, `%`, `/` or `:#` operator gives back, and how it searches.
	bool match = false;      // M
	bool begin = false;      // B
	bool end = false;        // E
	bool length = false;     // N
	bool rest = false;       // R
	bool substring = false;  // S
	int64_t nth = 1;         // I:expr:
	bool report_errors = false;  // X
	// `${(c)#a}`, `${(w)#a}`, `${(W)#a}`.
	bool count_chars = false;
	bool count_words = false;
	bool count_empty_words = false;
	bool char_eval = false;  // (#)
	bool extended_glob = false;  // *
	// Joining and splitting.
	bool has_join = false;
	bool join_is_pattern = false;  // (~j.|.)
	std::string_view join;
	bool has_split = false;
	std::string_view split;
	bool lex = false;              // z, Z:opts:
	bool lex_keep_comments = false;   // Z:c:
	bool lex_strip_comments = false;  // Z:C:
	bool lex_newline_blank = false;   // Z:n:
	// Transformations, in the Rules' order.
	char case_mode = 0;  // L, U, C
	bool escapes = false;  // g:opts:
	std::string_view escape_options;
	uint8_t percent = 0;  // %
	int quoting = 0;      // one more for each q and b, one less for each Q
	uint8_t quote = 0;    // q, qq, qqq, qqqq
	char quote_style = 0; // q- or q+, or ' for a q after a q+
	bool pattern_quote = false;  // b
	bool directories = false;    // D
	bool visible = false;        // V
	bool unique = false;         // u
	bool sort = false;           // o
	bool sort_descending = false;  // O
	bool sort_index = false;       // a
	bool sort_fold = false;        // i
	bool sort_numeric = false;     // n
	bool sort_signed = false;      // -
	bool eval = false;             // e
	pad left;   // l:expr::fill::first:
	pad right;  // r:expr::fill::first:
	bool operator_only = false;  // no flag written: `${a[@]#x}` on an Array
};

bool expander::emit_elements(array_view elements, uint32_t first, uint32_t last, bool as_fields,
                             expand_context ctx, tl::arena_array<std::string_view>& out) noexcept {
	if (_keep_elements && ctx.fields && (as_fields || !ctx.double_quoted)) [[unlikely]] {
		// A nested level being collected (expand_to_list): a word per element.
		// Unquoted, an empty one is none and shwordsplit splits each.
		_list_is_array = true;
		const bool split = !ctx.double_quoted && _options.on(zsh_opt::opt::shwordsplit);
		bool any = false;
		for (uint32_t i = first; i < last; ++i) {
			const std::string_view e = elements[i];
			if (!ctx.double_quoted && e.empty())
				continue;
			if (any)
				finish_field(out, true);
			any = true;
			if (split)
				append_split(e, out);
			else
				append_value(e, ctx);
			_field_started = true;
		}
		if (!any)
			saw_empty_at();
		return any;
	}
	if (ctx.double_quoted && ctx.fields && as_fields) {
		// "$f[@]": "$@"'s layout. No elements is no field at all, not even the
		// one the quotes would start - the enclosing seg_double_quoted reads this.
		if (first >= last) {
			saw_empty_at();
			return false;
		}
		_saw_other_content |= kElement;
		for (uint32_t i = first; i < last; ++i) {
			if (i > first)
				finish_field(out);
			append_value(elements[i], ctx);  // data: an element's `*` is a byte
		}
		return true;
	}
	if (!ctx.split) {
		// One value: "$f", x=$f, x="$f[@]" - joined by IFS's first character, as
		// "$*" is, so `IFS=:; echo "$f"` prints `a:b`. bash's `[@]` by a space.
		const std::optional<char> joiner = value_joiner(as_fields);
		for (uint32_t i = first; i < last; ++i) {
			if (i > first && joiner)
				append_value(std::string_view(&*joiner, 1), ctx);
			append_value(elements[i], ctx);
		}
		_field_started = true;
		return true;
	}
	// Two options, as in zsh (#329): shwordsplit splits each element,
	// globsubst makes its bytes a pattern.
	const bool glob_subst = _options.on(zsh_opt::opt::globsubst);
	if (!_options.on(zsh_opt::opt::shwordsplit)) {
		// zsh's own reading: an element is one field, whatever it holds, and an
		// empty one is nothing - unless text beside it makes the field: the
		// first element joins what comes before it and the last what follows,
		// so `x${f[@]}y` on ("" z) is `x` and `zy` (#348). Without globsubst
		// its bytes are QUOTED, so a `*` in one is data to a glob the rest of
		// the word may still be.
		for (uint32_t i = first; i < last; ++i) {
			const std::string_view e = elements[i];
			if (i > first)
				finish_field(out);  // only a field something started
			if (e.empty())
				continue;
			if (glob_subst) {
				if (has_pattern_characters(e, glob_characters()))
					_field_globbable = true;
				append(e);
			} else {
				append_quoted(e, ctx);
			}
		}
		return true;
	}
	// sh's reading, which is `$@`'s: a field per element, then each split -
	// and with globsubst glob-eligible - as any unquoted value is. An empty
	// element vanishes, as an empty `$1` does.
	for (uint32_t i = first; i < last; ++i) {
		const std::string_view e = elements[i];
		if (i > first)
			next_split_element(out);
		if (glob_subst && has_pattern_characters(e, glob_characters()))
			_field_globbable = true;
		append_split(e, out);
	}
	end_split();
	return true;
}

// zsh's subscript flags (#368, #394): `(r)`, `(R)`, `(i)` and `(I)` search,
// `(e)` compares instead of matching, `(n:N:)` takes the Nth match - a
// negative N counting from the other end - and `(b:N:)` starts the search at
// N. `(w)` reads a scalar's subscript in words and `(f)` in lines; `(s:x:)`
// makes x the words' separator and `(p)` reads print's escapes in it. On an
// Array the word flags read nothing, as zsh's do.
//
// `f.present` is false when the parenthesis does not hold flags, and the
// group is then arithmetic, as `$a[(1+1)]` is. `rest` is what follows
// the flags: a search's pattern, or a word's number, up to a range's comma.
expansion_status expander::parse_subscript_flags(std::string_view inner, subscript_flags& f,
                                                 std::string_view& rest) noexcept {
	f.how = 0;
	f.present = false;
	f.exact = false;
	f.word = false;
	f.nth = 1;
	f.begin = 0;
	f.pattern = {};
	f.separator = {};
	char found = 0;
	bool word = false;
	bool escapes = false;
	size_t at = 1;
	// A flag's argument, between a delimiter and its next occurrence:
	// `n:2:`, `s.:.`. False when unterminated, which makes the text no flags.
	const auto argument = [&](std::string_view& arg) {
		if (at + 1 >= inner.size())
			return false;
		const size_t close = inner.find(inner[at + 1], at + 2);
		if (close == std::string_view::npos)
			return false;
		arg = inner.substr(at + 2, close - at - 2);
		at = close;
		return true;
	};
	for (; at < inner.size() && inner[at] != ')'; ++at) {
		const char c = inner[at];
		std::string_view arg;
		switch (c) {
		case 'r': case 'R': case 'i': case 'I': case 'k': case 'K':
			found = c;
			break;
		case 'e':
			f.exact = true;
			break;
		case 'w':
			word = true;
			break;
		case 'f':
			word = true;
			f.separator = "\n";
			break;
		case 'p':
			escapes = true;
			break;
		case 's':
			if (!argument(arg))
				return expansion_status::ok;
			f.separator = arg;
			break;
		case 'n': {
			if (!argument(arg))
				return expansion_status::ok;
			int64_t count = 0;  // arithmetic too
			const auto parsed = std::from_chars(arg.data(), arg.data() + arg.size(), count);
			if ((parsed.ec != std::errc{} || parsed.ptr != arg.data() + arg.size()) &&
			    evaluate_arithmetic(arg, count) != expansion_status::ok)
				return expansion_status::expansion_error;
			f.nth = count == 0 ? 1 : count;
			break;
		}
		case 'b':
			// Where the search starts, arithmetic.
			if (!argument(arg))
				return expansion_status::ok;
			if (evaluate_arithmetic(arg, f.begin) != expansion_status::ok)
				return expansion_status::expansion_error;
			break;
		default:
			return expansion_status::ok;
		}
	}
	if (at >= inner.size() || at == 1)
		return expansion_status::ok;
	if (f.nth < 0 && found != 0) {
		f.nth = -f.nth;
		found = found == 'r' ? 'R' : found == 'R' ? 'r' : found == 'i' ? 'I'
		        : found == 'I' ? 'i' : found == 'k' ? 'K' : 'k';
	}
	if (escapes && f.separator.find('\\') != std::string_view::npos) {
		// print's escapes, the few a separator is ever spelled with.
		char* const bytes = _blocks.take(f.separator.size(), 1);
		size_t n = 0;
		for (size_t i = 0; i < f.separator.size(); ++i) {
			char c = f.separator[i];
			if (c == '\\' && i + 1 < f.separator.size()) {
				const char e = f.separator[++i];
				c = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e == 'e' ? '\033' : e;
			}
			bytes[n++] = c;
		}
		f.separator = {bytes, n};
	}
	f.how = found;
	f.word = word;
	f.present = true;
	rest = inner.substr(at + 1);
	return expansion_status::ok;
}

// A search's text, expanded (#368, #394), as zsh reads it whatever quotes
// are around the expansion: as a here-document's body, a quote a byte and a
// backslash escaping only `$`, a backquote and itself, the expansions in it
// expanded. As a PATTERN a backslash left then escapes a pattern character -
// `$a[(i)\*]` is a literal star, `$a[(i)\\\\?]` a backslash and any
// character - and before anything else is a byte of its own: `$a[(i)x\"y]`
// matches `x\"y`. A parameter's value in it is a pattern whatever globsubst
// says: zsh's `a=(x '*'); f='*'; ${a[(i)$f]}` is 1. With `(e)` the text is
// the string; the text `(k)` matches a hash's keys against is read as a key.
expansion_status expander::subscript_pattern(std::string_view text, search_text kind,
                                             bool double_quoted, std::string_view& out) noexcept {
	const bool was_fatal = _fatal_error;
	// The pattern is not content of the quotes around the expansion: a
	// search that finds nothing in `"${(@)h[(I)x]}"` is no field at all.
	const uint8_t outer_other = _saw_other_content;
	if (_quoted_subscript && kind != search_text::key &&
	    text.find("\\\"") != std::string_view::npos) [[unlikely]] {
		char* const bytes = _blocks.take(text.size(), 1);
		size_t n = 0;
		for (size_t i = 0; i < text.size(); ++i) {
			if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == '"')
				++i;
			bytes[n++] = text[i];
		}
		text = {bytes, n};
	}
	if (kind == search_text::key)
		out = hash_key(text, double_quoted || _quoted_subscript);
	else if (text.find_first_of("\\$`") == std::string_view::npos)
		out = text;
	else
		out = expand_value(text, value_context::here_document_body);
	_saw_other_content = outer_other;
	if (_fatal_error && !was_fatal)
		return expansion_status::expansion_error;
	if (kind != search_text::pattern)
		return expansion_status::ok;
	static constexpr uint8_t kBar = 1, kBackslash = 2, kBracket = 4;
	static constexpr auto kKinds = [] {
		std::array<uint8_t, 256> kinds{};
		kinds['|'] = kBar;
		kinds['\\'] = kBackslash;
		kinds['['] = kinds['('] = kinds[')'] = kBracket;
		return kinds;
	}();
	uint8_t seen = 0;
	for (const char c : out)
		seen |= kKinds[static_cast<unsigned char>(c)];
	if ((seen & kBracket) != 0 && _options.on(zsh_opt::opt::zshdiagnostics) && is_unbalanced(out)) [[unlikely]]
		out = "[[:none:]]";  // finds nothing, and zsh says nothing of it
	if ((seen & kBar) != 0 && !_options.on(zsh_opt::opt::shglob) && has_alternatives(out)) {
		char* const bytes = _blocks.take(out.size() + 2, 1);
		bytes[0] = '(';
		copy_bytes(bytes + 1, out.data(), out.size());
		bytes[out.size() + 1] = ')';
		out = {bytes, out.size() + 2};
	}
	// A bad pattern finds nothing here, and zsh says nothing of it.
	_search_text = out.data();
	if ((seen & kBackslash) == 0)
		return expansion_status::ok;
	char* const bytes = _blocks.take(out.size() * 2, 1);
	size_t n = 0;
	for (size_t i = 0; i < out.size(); ++i) {
		const char c = out[i];
		if (c != '\\') {
			bytes[n++] = c;
			continue;
		}
		const char next = i + 1 < out.size() ? out[i + 1] : '\0';
		bytes[n++] = '\\';
		if (next != '\0' && std::string_view{"\\*?[]()|#^~<>"}.find(next) != std::string_view::npos) {
			bytes[n++] = next;
			++i;
		} else {
			bytes[n++] = '\\';  // a byte of its own
		}
	}
	out = {bytes, n};
	_search_text = bytes;
	return expansion_status::ok;
}

// The words `(w)` and `(f)` read in a scalar: the runs between separators,
// blanks when none is given, an empty run skipped - zsh's `(ws: :)3` on
// `one two  three` is `three`.
void expander::subscript_words(std::string_view value, std::string_view separator,
                               tl::arena_array<std::string_view>& out) noexcept {
	if (separator.empty()) {
		const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\n'; };
		for (size_t i = 0; i < value.size();) {
			while (i < value.size() && blank(value[i]))
				++i;
			const size_t start = i;
			while (i < value.size() && !blank(value[i]))
				++i;
			if (i > start)
				out.push(value.substr(start, i - start));
		}
		return;
	}
	for (size_t start = 0;;) {
		size_t end = value.find(separator, start);
		if (end == std::string_view::npos)
			end = value.size();
		if (end > start)
			out.push(value.substr(start, end - start));
		if (end == value.size())
			return;
		start = end + separator.size();
	}
}

// The `f.nth` match of a search, as a 1-based element or character position,
// or 0 for none. A scalar's search is at every character and the empty end,
// the pattern matching a prefix there; `length`, when wanted, is the match's
// length in characters - the shortest for a forward search, the longest for
// a backward one, which is where a range's end lands (zsh's `$s[1,(r)X*]` on
// `aXbXc` is `aX`, `$s[1,(R)X*]` all of it).
int64_t expander::subscript_search(const subscript_flags& f, bool list, array_view elements,
                                   uint32_t first, int64_t n, std::string_view value,
                                   int64_t* length) noexcept {
	const bool backwards = f.how == 'R' || f.how == 'I';
	const int64_t positions = list ? n : n + 1;
	int64_t lo = 1;
	int64_t hi = positions;
	if (f.begin != 0) [[unlikely]] {
		// `(b:i:)` starts the search at position i, either way.
		const int64_t b = f.begin < 0 ? n + 1 + f.begin : f.begin;
		// From past the end a backward one finds nothing.
		if (backwards)
			hi = b > n ? 0 : b;
		else
			lo = b > lo ? b : lo;
	}
	int64_t wanted = f.nth;
	for (int64_t at = backwards ? hi : lo; at >= lo && at <= hi; at += backwards ? -1 : 1) {
		if (list) {
			const std::string_view e = elements[first + static_cast<uint32_t>(at) - 1];
			if ((f.exact ? e == f.pattern : pmatch(f.pattern, e)) && --wanted == 0)
				return at;
			continue;
		}
		const size_t off = grapheme::advance_characters(value, 0, static_cast<size_t>(at - 1));
		const std::string_view rest = value.substr(off);
		size_t bytes = 0;
		if (f.exact) {
			if (!rest.starts_with(f.pattern))
				continue;
			bytes = f.pattern.size();
		} else {
			bytes = trim_match(f.pattern, rest, true, backwards);
			if (bytes == no_match)
				continue;
			// `(R)` takes the longest match here, whatever a trim takes.
			if (backwards && f.pattern.find_first_of("(#^~") != std::string_view::npos)
				for (size_t e = rest.size(); e > bytes; e = grapheme::character_before(rest, e))
					if (pmatch(f.pattern, rest.substr(0, e))) {
						bytes = e;
						break;
					}
		}
		if (--wanted != 0)
			continue;
		if (length != nullptr)
			*length = static_cast<int64_t>(grapheme::characters(rest.substr(0, bytes)));
		return at;
	}
	return 0;
}

// Where a flagged side of a range lands (#368, #394): a 1-based element or
// character position, as an arithmetic side would give it. A search finding
// nothing is one past the end for the forward flags and 0 for the backward
// ones; a scalar's match ends a range where the match does, and a word
// starts or ends it where the word does.
int64_t expander::flagged_position(const subscript_flags& f, int64_t plain, bool end, bool list,
                                   array_view elements, uint32_t first, int64_t n,
                                   std::string_view value) noexcept {
	const bool ksh = _options.on(zsh_opt::opt::ksharrays);
	if (list || !f.word) {
		if (f.how == 0)
			return zsh_opt::subscript_index(plain, ksh);
		int64_t length = 0;
		const int64_t found =
			subscript_search(f, list, elements, first, n, value, end ? &length : nullptr);
		if (found == 0)
			return f.how == 'r' || f.how == 'i' ? n + 1 : 0;
		return end && !list ? found + length - 1 : found;
	}
	tl::arena_array<std::string_view> words{_pool, 8};
	subscript_words(value, f.separator, words);
	const auto count = static_cast<int64_t>(words.size());
	int64_t i = 0;
	if (f.how == 0) {
		if (count != 0) {
			i = plain < 0 ? count + 1 + plain : plain;
			i = i < 1 ? 1 : i > count ? count : i;
		}
	} else {
		i = word_search(f, words);
	}
	if (i == 0)
		return f.how == 0 ? (end ? 0 : 1) : end ? 0 : n + 1;
	const std::string_view w = words[static_cast<size_t>(i - 1)];
	const auto off = static_cast<size_t>(w.data() - value.data());
	return end ? static_cast<int64_t>(grapheme::characters(value.substr(0, off + w.size())))
	           : static_cast<int64_t>(grapheme::characters(value.substr(0, off))) + 1;
}

// The `f.nth` word `f.pattern` matches, all of it, 1-based; 0 for none.
int64_t expander::word_search(const subscript_flags& f,
                              const tl::arena_array<std::string_view>& words) noexcept {
	const auto count = static_cast<int64_t>(words.size());
	const bool backwards = f.how == 'R' || f.how == 'I';
	int64_t wanted = f.nth;
	for (int64_t i = backwards ? count : 1; i >= 1 && i <= count; i += backwards ? -1 : 1) {
		const std::string_view e = words[static_cast<size_t>(i - 1)];
		if ((f.exact ? e == f.pattern : pmatch(f.pattern, e)) && --wanted == 0)
			return i;
	}
	return 0;
}

// zsh's range of an Array, `a` and `b` 1-based and negative from the end,
// narrowing `first` and `last`. One that starts outside the elements is a single
// empty element (getarrvalue's nular), so `${#a[-5,-1]}` of three is 1; one that
// ends before it starts has none, wherever it is, nor has one past the last
// element whose ends are equal: `a[5,5]` is `a[5]`.
void select_range(int64_t a, int64_t b, array_view& elements, uint32_t& first,
                  uint32_t& last) noexcept {
	static constexpr uint32_t kEmptyEnds[1] = {0};
	const int64_t n = last - first;
	a = a == 0 ? 1 : a < 0 ? n + 1 + a : a;
	b = b < 0 ? n + 1 + b : b;
	if (a > b || (a == b && a > n)) {
		last = first;
	} else if (a < 1 || a > n) [[unlikely]] {
		elements = {"", kEmptyEnds, 1};
		first = 0;
		last = 1;
	} else {
		last = first + static_cast<uint32_t>(b > n ? n : b);
		first += static_cast<uint32_t>(a) - 1;
	}
}

// One group with a flagged side (#368, #394), applied to what the groups
// before it selected. Out of line: `$a[1]` never comes here.
void expander::apply_flagged_group(const subscript_flags* fa, const subscript_flags* fb,
                                   bool range, int64_t a, int64_t b, array_view& elements,
                                   subscript_state& now, std::string_view& value,
                                   uint32_t& first, uint32_t& last,
                                   const array_indices& gapped) noexcept {
	const bool list = now == subscript_state::list;
	const bool ksh = _options.on(zsh_opt::opt::ksharrays);
	const int64_t n = list ? last - first : static_cast<int64_t>(grapheme::characters(value));
	const auto from_end = [](int64_t i, int64_t count) { return i < 0 ? count + 1 + i : i; };
	// A scalar's words, read once, when a side asks for them.
	tl::arena_array<std::string_view> words{_pool, 8};
	bool split = false;
	const auto word_list = [&](const subscript_flags& f) -> tl::arena_array<std::string_view>& {
		if (!split)
			subscript_words(value, f.separator, words);
		split = true;
		return words;
	};
	// The word a number names, clamped to the words there are, as zsh's is;
	// 0 when there are none.
	const auto word_at = [&](const subscript_flags& f, int64_t i) -> int64_t {
		const auto count = static_cast<int64_t>(word_list(f).size());
		if (count == 0)
			return 0;
		i = from_end(i, count);
		return i < 1 ? 1 : i > count ? count : i;
	};
	// Where word i starts, or ends, in characters.
	const auto word_edge = [&](int64_t i, bool end) -> int64_t {
		const std::string_view w = words[static_cast<size_t>(i - 1)];
		const auto off = static_cast<size_t>(w.data() - value.data());
		return end ? static_cast<int64_t>(grapheme::characters(value.substr(0, off + w.size())))
		           : static_cast<int64_t>(grapheme::characters(value.substr(0, off))) + 1;
	};
	const bool zero_is_first = this->zero_is_first();

	if (!range) {
		const subscript_flags& f = *fa;
		if (list || !f.word) {
			if (f.how == 0) {
				// `(w)` on an Array: the element.
				int64_t i = from_end(zsh_opt::subscript_index(a, ksh), n);
				if (i == 0 && zero_is_first)
					i = 1;
				if (i < 1 || i > n) {
					now = subscript_state::unset;
				} else {
					value = elements[first + static_cast<uint32_t>(i) - 1];
					now = subscript_state::scalar;
				}
				return;
			}
			const int64_t found = subscript_search(f, list, elements, first, n, value, nullptr);
			if (!list && (n == 0 || (found == 0 && f.how == 'R'))) {
				// An empty value has no character to find, nor one past its
				// end, and an `(R)` that finds none is unset.
				value = {};
				if (f.how == 'i' || f.how == 'I')
					value = "0";
				else
					now = subscript_state::unset;
				return;
			}
			if ((f.how == 'i' || f.how == 'I') && !(list && _index_is_value)) {
				// Not found is one past the end for `i` and 0 for `I`, which
				// ksharrays does not shift: zsh's `(I)` is 0 there too.
				const int64_t base = ksh ? 1 : 0;
				const int64_t answer = found != 0 ? found - base : f.how == 'i' ? n + 1 - base : 0;
				value = int_to_scratch(static_cast<int>(answer));
				if (gapped.count != 0 && answer + base != 0) [[unlikely]]  // its index (#349)
					value = own_field(tl::decimal{
						static_cast<uint64_t>(found != 0 ? gapped.at[found - 1] : gapped.end()) + 1 -
						static_cast<uint64_t>(base)}.view());
				now = subscript_state::scalar;
			} else if (found == 0) {
				// `(R)` finding nothing is index 0, which kshzerosubscript
				// makes the first element.
				if (list && f.how == 'R' && zero_is_first && n > 0) {
					value = elements[first];
					now = subscript_state::scalar;
				} else if (list) {
					now = subscript_state::unset;
				} else {
					value = {};
				}
			} else if (list) {
				value = elements[first + static_cast<uint32_t>(found) - 1];
				now = subscript_state::scalar;
			} else {
				const size_t off =
					grapheme::advance_characters(value, 0, static_cast<size_t>(found - 1));
				value = value.substr(off, grapheme::advance_characters(value, off, 1) - off);
			}
			return;
		}
		// A scalar's words: `(w)2` the second, `(wr)pat` the first matching,
		// `(wi)pat` the character it starts at, 0 when none does.
		if (f.how == 0) {
			const int64_t i = word_at(f, a);
			value = i == 0 ? std::string_view{} : words[static_cast<size_t>(i - 1)];
			return;
		}
		const int64_t found = word_search(f, word_list(f));
		if (f.how == 'i' || f.how == 'I')
			value = int_to_scratch(static_cast<int>(found == 0 ? 0 : word_edge(found, false)));
		else
			value = found == 0 ? std::string_view{} : words[static_cast<size_t>(found - 1)];
		return;
	}

	// A range: each side becomes a position, and the range is then read as a
	// plain one.
	int64_t lo = fa == nullptr ? a : flagged_position(*fa, a, false, list, elements, first, n, value);
	int64_t hi = fb == nullptr ? b : flagged_position(*fb, b, true, list, elements, first, n, value);
	if (list) {
		select_range(lo, hi, elements, first, last);
		return;
	}
	lo = from_end(lo, n);
	hi = from_end(hi, n);
	lo = lo < 1 ? 1 : lo;
	if (lo > hi) {
		value = {};
		return;
	}
	const size_t start = grapheme::advance_characters(value, 0, static_cast<size_t>(lo - 1));
	const size_t end = grapheme::advance_characters(value, start, static_cast<size_t>(hi - lo + 1));
	value = value.substr(start, end - start);
}

// One side of a subscript group (#368, #394): flags and what follows them up
// to a range's comma, or arithmetic. `text` is the group from this side on;
// `end` is where the side stopped in it, at the comma or the end. With `f`,
// flags are read into it and `f->present` says whether there were any that
// matter here - `(e)` alone changes nothing, and the side is arithmetic.
expansion_status expander::read_subscript_side(std::string_view text, subscript_flags* f,
                                               int64_t& value, size_t& end) noexcept {
	const bool ksh = _options.on(zsh_opt::opt::ksharrays);
	if (f != nullptr) {
		std::string_view rest;
		const expansion_status parsed = parse_subscript_flags(text, *f, rest);
		if (parsed != expansion_status::ok)
			return parsed;
		if (f->present) {
			const size_t comma = unnested(rest, ',');
			const std::string_view operand = rest.substr(0, comma);
			end = comma == std::string_view::npos ? text.size() : text.size() - rest.size() + comma;
			if (f->how == 0 && !f->word) {
				f->present = false;
				const expansion_status s = evaluate_arithmetic(operand, value);
				value = zsh_opt::subscript_index(value, ksh);
				return s;
			}
			if (f->how == 0)
				return evaluate_arithmetic(operand, value);
			// `(k)` and `(K)` are `(r)` and `(R)` on what is not a hash.
			if (f->how == 'k' || f->how == 'K')
				f->how = f->how == 'k' ? 'r' : 'R';
			return subscript_pattern(
				operand, f->exact ? search_text::string : search_text::pattern, false, f->pattern);
		}
	}
	end = unnested(text, ',', true);
	// bash's comma is arithmetic's: `${a[1,3]}` is `${a[3]}` (#349).
	if (end == std::string_view::npos || _options.on(zsh_opt::opt::basharrays))
		end = text.size();
	const expansion_status s = evaluate_arithmetic(text.substr(0, end), value);
	// Without ksharrays a side is what was written, INT64_MIN included.
	if (ksh) [[unlikely]]
		value = zsh_opt::subscript_index(value, true);
	return s;
}

// zsh's `(i)` and `(I)` give an index, which can end a range and not start one.
bool expander::starts_no_range(const subscript_flags& f) noexcept {
	if ((f.how != 'i' && f.how != 'I') || _index_is_value)
		return false;
	fail("invalid subscript");
	return true;
}

bool expander::assign_subscripted(std::string_view name, std::string_view subscripts,
                                  std::string_view value, bool double_quoted) noexcept {
	if (_assign == nullptr)
		return false;
	const uint32_t close = syntax::subscript_end(subscripts, 0, double_quoted);
	if (close != subscripts.size()) {
		report("%.*s%.*s: bad variable name", static_cast<int>(name.size()), name.data(),
		       static_cast<int>(subscripts.size()), subscripts.data());
		return false;
	}
	const std::string_view interior = subscripts.substr(1, close - 2);
	if (_params.names_hash(name)) {
		const bool was_fatal = _fatal_error;
		const std::string_view key = hash_key(
			interior.starts_with("(e)") ? interior.substr(3) : interior, double_quoted);
		if (_fatal_error && !was_fatal)
			return false;
		return _assign->assign_key(name, key, value);
	}
	int64_t first = 0;
	int64_t last = 0;
	bool range = false;
	const bool flagged = interior.find('(') != std::string_view::npos;
	if ((flagged ? flagged_write_subscript(name, interior, first, last, range)
	             : evaluate_subscript(interior, first, last, range)) != expansion_status::ok)
		return false;
	const bool ksh = _options.on(zsh_opt::opt::ksharrays);
	if (!flagged) {
		first = zsh_opt::subscript_index(first, ksh);
		last = zsh_opt::subscript_index(last, ksh);
	}
	if (!range)
		last = first;
	else if (first == 0 && last != 0 && !ksh)
		first = 1;
	return _assign->assign_element(name, first, last, value);
}

expansion_status expander::selected_text(std::string_view name, std::string_view subscripts,
                                         tl::string& out) noexcept {
	selection sel;
	const expansion_status s = select_subscripts(name, subscripts, false, sel);
	if (s != expansion_status::ok || !sel.found)
		return s;
	if (!sel.is_array)
		out.append(sel.scalar);
	for (uint32_t i = sel.first; sel.is_array && i < sel.last; ++i) {
		if (i != sel.first)
			out.push_back(' ');
		out.append(sel.elements[i]);
	}
	return s;
}

// An assignment's subscript that opens with flags (#368, #394), resolved
// against what `name` holds now: the positions the flags find, 1-based and
// past ksharrays already, as `first` and `last`. On a scalar a word is the
// range of its characters, so `s[(w)2]=X` replaces the second word.
expansion_status expander::flagged_write_subscript(std::string_view name,
                                                   std::string_view interior, int64_t& first,
                                                   int64_t& last, bool& range) noexcept {
	subscript_flags fa;
	subscript_flags fb;
	fa.present = fb.present = false;
	int64_t a = 0;
	int64_t b = 0;
	size_t end = 0;
	expansion_status s = read_subscript_side(
		interior, !interior.empty() && interior[0] == '(' ? &fa : nullptr, a, end);
	if (s != expansion_status::ok)
		return s;
	range = end < interior.size();
	if (range) {
		if (fa.present && starts_no_range(fa))
			return expansion_status::expansion_error;
		const std::string_view second = interior.substr(end + 1);
		size_t second_end = 0;
		s = read_subscript_side(second, !second.empty() && second[0] == '(' ? &fb : nullptr, b,
		                        second_end);
		if (s != expansion_status::ok)
			return s;
	}
	parameter_value v;
	const bool set = _params.lookup_value(name, v) && !v.is_hash();
	const bool list = set && v.is_array;
	const std::string_view value = set && !list ? v.scalar : std::string_view{};
	const int64_t n = list ? v.elements.count : static_cast<int64_t>(grapheme::characters(value));
	const auto at = [&](const subscript_flags& f, int64_t plain, bool at_end) {
		if (!f.present)
			return plain;
		const int64_t found = flagged_position(f, plain, at_end, list, v.elements, 0, n, value);
		if (v.shape != array_shape::gapped || f.how == 0 || found == 0) [[likely]]
			return found;
		const array_indices gapped = _params.lookup_indices(name);  // its index (#349)
		return static_cast<int64_t>(
			(found > n ? gapped.end() : static_cast<uint64_t>(gapped.at[found - 1])) + 1);
	};
	if (!range && fa.present && fa.word && !list) {
		first = at(fa, a, false);
		last = at(fa, a, true);
		range = true;
		return expansion_status::ok;
	}
	first = at(fa, a, false);
	last = range ? at(fb, b, true) : first;
	return expansion_status::ok;
}

// The selection model of #283. Every group is evaluated first - `$f[i++]`
// assigns, and an array_view held across that would point at storage the
// assignment may have moved - and the name is read after, once.
//
// zsh's rules: an Array's element index is 1-based, a negative one counts from
// the end, and one outside 1..count is UNSET; a range ends at the last element
// there is, and select_range says what one that starts outside them is. A scalar's subscripts select
// characters, and one out of range is empty but SET.
bool expander::select_if_hash(std::string_view name, std::string_view subscripts,
                              bool inside_double_quotes, selection& out,
                              expansion_status& status) noexcept {
	if (!_params.names_hash(name))
		return false;
	status = select_hash(name, subscripts, inside_double_quotes, out);
	return true;
}

expansion_status expander::select_subscripts(std::string_view name, std::string_view subscripts,
                                             bool inside_double_quotes,
                                             selection& out,
                                             const parameter_value* given) noexcept {
	// A HASH reads its subscripts as keys (#365), so what `name` holds is
	// asked before they are evaluated: while no hash exists, a load and a
	// branch.
	// `$functions` and its like (kZshHashNames) are hashes no storage counts,
	// so a name that may be one of them asks too.
	if (given == nullptr &&
	    (g_hashes_alive.load(std::memory_order_relaxed) != 0 ||
	     kZshHashNames.may_have(name))) [[unlikely]] {
		expansion_status status = expansion_status::ok;
		if (select_if_hash(name, subscripts, inside_double_quotes, out, status))
			return status;
	}
	enum class group_kind : uint8_t { all_fields, all_joined, index, range };
	// A side held in `flags` (#368, #394), or arithmetic.
	constexpr uint8_t kPlain = 0xff;
	struct group {
		group_kind kind;
		uint8_t fa;  // the first side's flags
		uint8_t fb;  // a range's second side's
		int64_t a;
		int64_t b;
	};
	// Bounded so a chain costs no allocation. Sixteen is more than any chain
	// anyone writes; zsh has no limit, and past this lesh refuses rather than
	// guessing.
	constexpr size_t kMaxGroups = 16;
	constexpr size_t kMaxFlagged = 8;
	group groups[kMaxGroups];
	// Raw storage: a subscript without flags constructs none of them.
	alignas(subscript_flags) unsigned char flag_bytes[kMaxFlagged * sizeof(subscript_flags)];
	auto* const flags = reinterpret_cast<subscript_flags*>(flag_bytes);
	size_t flagged = 0;
	// One side of a group, its flags kept in `flags` when it has any.
	const auto read_side = [&](std::string_view text, uint8_t& slot, int64_t& value,
	                           size_t& end) -> expansion_status {
		slot = kPlain;
		if (text.empty() || text[0] != '(') [[likely]]
			return read_subscript_side(text, nullptr, value, end);
		if (_options.on(zsh_opt::opt::basharrays))
			return read_subscript_side(text, nullptr, value, end);
		if (flagged == kMaxFlagged) {
			report("%.*s: too many subscripts", static_cast<int>(name.size()), name.data());
			_fatal_error = true;
			return expansion_status::expansion_error;
		}
		subscript_flags* const f = new (&flags[flagged]) subscript_flags;
		const expansion_status s = read_subscript_side(text, f, value, end);
		if (f->present)
			slot = static_cast<uint8_t>(flagged++);
		return s;
	};
	// The groups of a value that is not an Array without gaps, made ready for
	// the loop below. True when `out` is the answer already.
	const auto settle_shape = [this](group* groups, size_t count, std::string_view name,
	                                 parameter_value& v, selection& out)
	                              __attribute__((noinline)) -> bool {
		if (!v.is_array) {
			// bash's scalar is an Array of one (#349): element 0 is all of it, no
			// other is set, and nothing counts back from its end.
			for (size_t k = 0; k < count; ++k) {
				if (groups[k].kind != group_kind::index)
					continue;
				const int64_t at = zsh_opt::index_named(groups[k].a, 0);
				if (at < 0)
					report("%.*s: bad array subscript", static_cast<int>(name.size()), name.data());
				if (at != 0)
					return true;
			}
			out.found = true;
			out.scalar = v.scalar;
			return true;
		}
		if (v.is_hash())
			return true;
		// An Array with gaps (#349): the first group's numbers are indices, and
		// become the positions of the elements that have them. A group with flags
		// takes the indices themselves, and only when it is the first: v.shape
		// says they are still due.
		out.gapped = true;
		if (!_options.on(zsh_opt::opt::ksharrays)) {
			for (size_t k = 0; k < count; ++k) {
				groups[k].a = zsh_opt::subscript_index(groups[k].a, false);
				groups[k].b = zsh_opt::subscript_index(groups[k].b, false);
			}
		}
		size_t k = 0;
		while (k < count && (groups[k].kind == group_kind::all_fields ||
		                     groups[k].kind == group_kind::all_joined))
			++k;
		if (k == count || (groups[k].fa & groups[k].fb) != kPlain)
			return false;
		v.shape = array_shape::dense;
		const array_indices gapped = _params.lookup_indices(name);
		group& g = groups[k];
		const int64_t from = zsh_opt::index_named(g.a, gapped.end());
		if (g.kind == group_kind::range) {
			const int64_t to = zsh_opt::index_named(g.b, gapped.end());
			g.a = from < 0 ? 1 : int64_t{gapped.position(from)} + 1;
			g.b = to < 0 ? 0 : int64_t{gapped.position(to)} + (gapped.has(to) ? 1 : 0);
			if (g.a > g.b)
				g.a = 1, g.b = 0;
		} else if (from >= 0) {
			g.a = gapped.has(from) ? int64_t{gapped.position(from)} + 1 : int64_t{gapped.count} + 1;
		}
		return false;
	};
	// Out of line: inlined, its constants are loaded for a group with no range too.
	const auto clamp_sides = [](int64_t& a, int64_t& b) __attribute__((noinline)) {
		a = zsh_opt::range_side(a);
		b = zsh_opt::range_side(b);
	};
	size_t count = 0;
	for (size_t at = 0; at < subscripts.size();) {
		const uint32_t close = syntax::subscript_end(subscripts, static_cast<uint32_t>(at),
		                                             inside_double_quotes);
		LESH_ASSERT(close > at);
		const std::string_view inner = subscripts.substr(at + 1, close - at - 2);
		at = close;
		if (count == kMaxGroups) {
			report("%.*s: too many subscripts", static_cast<int>(name.size()), name.data());
			_fatal_error = true;
			return expansion_status::expansion_error;
		}
		group& g = groups[count++];
		g.a = g.b = 0;
		g.fa = g.fb = kPlain;
		if (inner == "@") {
			g.kind = group_kind::all_fields;
			continue;
		}
		if (inner == "*") {
			g.kind = group_kind::all_joined;
			continue;
		}
		size_t end = 0;
		const expansion_status first = read_side(inner, g.fa, g.a, end);
		if (first != expansion_status::ok)
			return first;
		g.kind = end >= inner.size() ? group_kind::index : group_kind::range;
		if (g.kind == group_kind::range) {
			if (g.fa != kPlain && starts_no_range(flags[g.fa])) [[unlikely]]
				return expansion_status::expansion_error;
			size_t second_end = 0;
			const expansion_status second = read_side(inner.substr(end + 1), g.fb, g.b, second_end);
			if (second != expansion_status::ok)
				return second;
			if (_options.on(zsh_opt::opt::ksharrays))
				clamp_sides(g.a, g.b);
		}
	}

	// `name` is a variable name, never a special parameter, so the port answers
	// directly.
	out = selection{};
	// Unset, and every subscript of it too - as is a name one of the
	// subscripts made a hash, which only the next expansion reads as one.
	parameter_value v;
	if (given != nullptr) {
		v = *given;  // a hash's keys or values, which have no gaps
	} else {
		if (!_params.lookup_value(name, v)) {
			if (count != 0 && groups[0].a < 0 && _options.on(zsh_opt::opt::basharrays)) [[unlikely]]
				report("%.*s: bad array subscript", static_cast<int>(name.size()), name.data());
			return expansion_status::ok;
		}
		// Out of line, so an Array without gaps pays for one test.
		if (v.is_array) [[likely]] {
			if (v.shape != array_shape::dense) [[unlikely]]
				if (settle_shape(groups, count, name, v, out))
					return expansion_status::ok;
		} else if (_options.on(zsh_opt::opt::basharrays)) [[unlikely]] {
			if (settle_shape(groups, count, name, v, out))
				return expansion_status::ok;
		}
	}
	std::string_view value = v.scalar;
	array_view elements = v.elements;
	const bool is_array = v.is_array;

	// A 1-based position from a subscript, negatives counted back from `n`.
	const auto from_end = [](int64_t i, int64_t n) { return i < 0 ? n + 1 + i : i; };
	using state = subscript_state;
	state now = is_array ? state::list : state::scalar;
	uint32_t first = 0;
	uint32_t last = is_array ? elements.count : 0;
	bool as_fields = false;
	for (size_t k = 0; k < count && now != state::unset; ++k) {
		const group& g = groups[k];
		if (g.kind == group_kind::all_fields || g.kind == group_kind::all_joined) {
			as_fields = g.kind == group_kind::all_fields;  // on a scalar, the scalar
			continue;
		}
		if ((g.fa & g.fb) != kPlain) [[unlikely]] {
			apply_flagged_group(g.fa == kPlain ? nullptr : &flags[g.fa],
			                    g.fb == kPlain ? nullptr : &flags[g.fb],
			                    g.kind == group_kind::range, g.a, g.b, elements, now, value,
			                    first, last,
			                    v.shape == array_shape::gapped ? _params.lookup_indices(name)
			                                                   : array_indices{});
			v.shape = array_shape::dense;
			continue;
		}
		if (now == state::list) {
			const int64_t n = last - first;
			if (g.kind == group_kind::index) {
				const int64_t i = from_end(g.a, n);
				if (i < 1 || i > n) {
					// kshzerosubscript: element 0 is element 1.
					if (i == 0 && n > 0 && zero_is_first()) {
						value = elements[first];
						now = state::scalar;
					} else {
						now = state::unset;
						if (i < 1 && _options.on(zsh_opt::opt::basharrays)) [[unlikely]]
							report("%.*s: bad array subscript", static_cast<int>(name.size()),
							       name.data());
					}
				} else {
					value = elements[first + static_cast<uint32_t>(i) - 1];
					now = state::scalar;
				}
				continue;
			}
			if (g.a == 0 && g.b == 0 && !zero_is_first()) [[unlikely]] {
				if (k == 0 && given == nullptr) {
					now = state::unset;
					out.no_range = true;
					out.one_empty = n == 0;
					continue;
				}
				// `${a[@][0,0]}` is set: no element, or one empty one of none.
				if (n == 0) {
					select_range(2, 3, elements, first, last);
					continue;
				}
			}
			select_range(g.a, g.b, elements, first, last);
			continue;
		}
		// Characters of a scalar, in the unit `${#x}` counts.
		int64_t a = g.a;
		int64_t b = g.kind == group_kind::index ? g.a : g.b;
		if (a < 0 || b < 0) {
			const auto n = static_cast<int64_t>(grapheme::characters(value));
			a = from_end(a, n);
			b = from_end(b, n);
		}
		if (g.kind == group_kind::index && a < 1) {
			// `$s[0]` is unset, or `$s[1]` under kshzerosubscript; before the
			// start, or of an element's text, is empty and set.
			if (g.a == 0 && zero_is_first())
				a = b = 1;
			else {
				if (g.a == 0 && k == 0 && given == nullptr)
					now = state::unset;
				value = {};
				continue;
			}
		}
		a = a < 1 ? 1 : a;
		if (a > b) {
			value = {};
			continue;
		}
		const size_t start = grapheme::advance_characters(value, 0, static_cast<size_t>(a - 1));
		const size_t end =
			grapheme::advance_characters(value, start, static_cast<size_t>(b - a + 1));
		value = value.substr(start, end - start);
	}

	out.from_array = is_array;
	if (now == state::unset)
		return expansion_status::ok;
	out.found = true;
	if (now == state::scalar) {
		out.scalar = value;
		return expansion_status::ok;
	}
	out.is_array = true;
	out.elements = elements;
	out.first = first;
	out.last = last;
	out.as_fields = as_fields;
	return expansion_status::ok;
}

// What a hash's subscript selects (#365). zsh's rules: a key is looked up as
// written, `@` and `*` are every value, and the flags search - `(r)` and
// `(R)` match the values against a pattern, `(i)` and `(I)` the keys, and
// `(k)` and `(K)` take each KEY as a pattern for the text. The lower-case
// flags take the first match, in insertion order (ADR-0022), and the
// upper-case ones every match. `(i)` and `(I)` give keys, the rest values. A
// search that matches nothing is set and empty.
expansion_status expander::select_hash(std::string_view name, std::string_view subscripts,
                                       bool inside_double_quotes, selection& out) noexcept {
	out = selection{};
	out.from_array = true;
	hash_pick& picked = *new (_blocks.take(sizeof(hash_pick), alignof(hash_pick))) hash_pick{};
	out.picked = &picked;
	// No subscript at all is the whole hash, as `[*]` is.
	const uint32_t close =
		subscripts.empty() ? 0 : syntax::subscript_end(subscripts, 0, inside_double_quotes);
	LESH_ASSERT(subscripts.empty() || close > 0);
	const std::string_view inner = subscripts.empty() ? std::string_view{"*"}
	                                                  : subscripts.substr(1, close - 2);
	const std::string_view rest = subscripts.substr(close);
	// Any group after the first reads what the first selected, as the groups
	// of a nested expansion's words do.
	const auto then = [&](const parameter_value& given) {
		const expansion_status s = select_subscripts(name, rest, inside_double_quotes, out, &given);
		out.from_array = true;
		return s;
	};
	parameter_value v;
	if (inner == "@" || inner == "*") {
		if (!_params.lookup_value(name, v))
			return expansion_status::ok;
		if (!rest.empty()) {
			parameter_value given;
			given.is_array = true;
			given.elements = v.elements;
			return then(given);
		}
		out.found = true;
		out.is_array = true;
		out.elements = picked.values = v.elements;
		picked.keys = keys_of(name, v);
		out.last = v.elements.count;
		out.as_fields = inner == "@";
		return expansion_status::ok;
	}
	char how = 0;
	bool exact = false;
	std::string_view pattern;
	// The key's text: the subscript, or what follows flags that search for
	// nothing - `$h[(e)*]` is the key `*`.
	std::string_view key_text = inner;
	if (!inner.empty() && inner[0] == '(') {
		subscript_flags f;
		std::string_view rest;
		const expansion_status flagged = parse_subscript_flags(inner, f, rest);
		if (flagged != expansion_status::ok)
			return flagged;
		if (f.present && f.how == 0)
			key_text = rest;
		if (f.how != 0) {
			how = f.how;
			exact = f.exact;
			// `(k)` and `(K)` take each KEY as the pattern, so the text is data.
			const expansion_status expanded = subscript_pattern(
				rest,
				how == 'k' || how == 'K' ? search_text::key
				: exact                  ? search_text::string
				                         : search_text::pattern,
				inside_double_quotes, pattern);
			if (expanded != expansion_status::ok)
				return expanded;
		}
	}
	if (how == 0) {
		const bool was_fatal = _fatal_error;
		const std::string_view key = hash_key(key_text, inside_double_quotes || _quoted_subscript);
		if (_fatal_error && !was_fatal)
			return expansion_status::expansion_error;
		std::string_view value;
		if (!_params.lookup_key(name, key, value))
			return expansion_status::ok;  // no such key: unset
		if (!rest.empty()) {
			parameter_value given;
			given.scalar = value;
			return then(given);
		}
		out.found = true;
		out.scalar = picked.value = value;
		picked.key = key;
		picked.looked_up = true;
		return expansion_status::ok;
	}
	if (!_params.lookup_value(name, v))
		return expansion_status::ok;
	const array_view all_keys = keys_of(name, v);
	const bool every = how == 'R' || how == 'I' || how == 'K';
	const bool by_key = how == 'i' || how == 'I';
	const bool key_patterns = how == 'k' || how == 'K';
	const auto matches = [&](uint32_t i) {
		if (key_patterns)
			return exact ? all_keys[i] == pattern : pmatch(all_keys[i], pattern);
		const std::string_view subject = by_key ? all_keys[i] : v.elements[i];
		return exact ? subject == pattern : pmatch(pattern, subject);
	};
	if (!every) {
		// An Array of the one element, where it is.
		const auto alone = [&](std::string_view element) {
			auto* const end = reinterpret_cast<uint32_t*>(_blocks.take(sizeof(uint32_t), alignof(uint32_t)));
			*end = static_cast<uint32_t>(element.size());
			return array_view{element.data(), end, 1};
		};
		for (uint32_t i = 0; i < v.elements.count; ++i) {
			if (!matches(i))
				continue;
			const std::string_view chosen = by_key ? all_keys[i] : v.elements[i];
			// The value `(r)` or `(k)` found is an Array of one: `$#h[(r)a*]` is 1.
			const array_view one = by_key ? array_view{} : alone(chosen);
			if (!rest.empty()) {
				parameter_value given;
				given.is_array = !by_key;
				given.elements = one;
				given.scalar = chosen;
				return then(given);
			}
			out.found = true;
			if (!by_key) {
				picked.keys = alone(all_keys[i]);
				picked.values = out.elements = one;
				out.is_array = true;
				out.last = 1;
				return expansion_status::ok;
			}
			out.scalar = chosen;
			picked.key = all_keys[i];
			picked.value = v.elements[i];
			return expansion_status::ok;
		}
		// Nothing matched: set and empty, as zsh's searches of a hash are.
		if (!rest.empty())
			return then(parameter_value{});
		out.found = true;
		return expansion_status::ok;
	}
	tl::arena_array<std::string_view> keys{_pool, 8};
	tl::arena_array<std::string_view> values{_pool, 8};
	for (uint32_t i = 0; i < v.elements.count; ++i) {
		if (!matches(i))
			continue;
		keys.push(all_keys[i]);
		values.push(v.elements[i]);
	}
	picked.keys = pack_views(keys.data(), keys.size());
	picked.values = pack_views(values.data(), values.size());
	out.elements = by_key ? picked.keys : picked.values;
	if (!rest.empty()) {
		parameter_value given;
		given.is_array = true;
		given.elements = out.elements;
		return then(given);
	}
	out.found = true;
	out.is_array = true;
	out.last = out.elements.count;
	return expansion_status::ok;
}

array_view expander::keys_of(std::string_view name, const parameter_value& v) const noexcept {
	array_view keys;
	if (!_params.lookup_keys(name, v.elements, keys) || keys.count != v.elements.count)
		return {};
	return keys;
}

array_view expander::pack_views(const std::string_view* views, size_t count) noexcept {
	size_t total = 0;
	for (size_t i = 0; i < count; ++i)
		total += views[i].size();
	char* const bytes = _blocks.take(total == 0 ? 1 : total, 1);
	auto* const ends = reinterpret_cast<uint32_t*>(
		_blocks.take((count == 0 ? 1 : count) * sizeof(uint32_t), alignof(uint32_t)));
	size_t at = 0;
	for (size_t i = 0; i < count; ++i) {
		if (!views[i].empty())
			copy_bytes(bytes + at, views[i].data(), views[i].size());
		at += views[i].size();
		ends[i] = static_cast<uint32_t>(at);
	}
	return {bytes, ends, static_cast<uint32_t>(count)};
}

std::string_view expander::hash_key(std::string_view interior, bool double_quoted) noexcept {
	// bash's: the word's quotes removed, as any word's are, and never split
	// or globbed.
	if (_options.on(zsh_opt::opt::basharrays))
		return expand_value(interior, value_context::redirection_operand);
	// zsh's: the text as written, its expansions expanded. A subscript with
	// none is its own key and costs nothing more.
	if (interior.find_first_of("\\$`") == std::string_view::npos)
		return interior;
	// A backslash before a bracket - or before a quote inside double quotes -
	// is taken off here; what is left is read as a here-document's body is,
	// where a quote is a byte and a backslash escapes `$`, a backquote and
	// itself.
	char* const text = _blocks.take(interior.size() == 0 ? 1 : interior.size(), 1);
	size_t n = 0;
	for (size_t i = 0; i < interior.size(); ++i) {
		const char c = interior[i];
		if (c == '$' && i + 1 < interior.size()) {
			// A nested expansion keeps its own text: `$A[$s[(r)\[]]`'s key
			// is what `$s[(r)\[]` gives.
			const size_t end = nested_expansion_end(interior, i);
			copy_bytes(text + n, interior.data() + i, end - i);
			n += end - i;
			i = end - 1;
			continue;
		}
		if (c == '\\' && i + 1 < interior.size()) {
			const char next = interior[i + 1];
			if (next == '[' || next == ']' || (double_quoted && next == '"')) {
				text[n++] = next;
				++i;
				continue;
			}
			text[n++] = c;
			text[n++] = next;
			++i;
			continue;
		}
		text[n++] = c;
	}
	// Inside double quotes a `\"` in a nested subscript is a quote too: zsh's
	// `"$A[$A[(i)a\"b]]"` searches for `a"b`.
	const bool outer = _quoted_subscript;
	_quoted_subscript = outer || double_quoted;
	const std::string_view key = expand_value({text, n}, value_context::here_document_body);
	_quoted_subscript = outer;
	return key;
}

expansion_status expander::evaluate_subscript(std::string_view interior, int64_t& first,
                                              int64_t& last, bool& range) noexcept {
	const size_t comma = _options.on(zsh_opt::opt::basharrays) ? std::string_view::npos
	                                                          : unnested(interior, ',', true);
	range = comma != std::string_view::npos;
	expansion_status s = evaluate_arithmetic(interior.substr(0, comma), first);
	if (s == expansion_status::ok && range)
		s = evaluate_arithmetic(interior.substr(comma + 1), last);
	if (s != expansion_status::ok)
		_fatal_error = true;
	return s;
}

// What an unbraced `$name` takes from the text after it (#283): a `[...]`
// group, or for `$#` a name to count. By value, so no caller's local is given
// an address: the lambda this replaced captured expand_text's lexer by
// reference, and every segment of every word paid for it.
expander::unbraced_tail expander::take_unbraced_tail(std::string_view text, size_t end,
                                                     std::string_view name,
                                                     bool double_quoted,
                                                     bool arithmetic) const noexcept {
	unbraced_tail out;
	if (text[end] == '[') {
		const uint32_t close =
			syntax::subscript_end(text, static_cast<uint32_t>(end), double_quoted);
		if (close > end && is_assignable_name(name) && !_options.on(zsh_opt::opt::ksharrays))
			out.resume = close;
		return out;
	}
	bool number = false;
	if (!shell_name::starts(text, end)) {
		if (name != "#")
			return out;
		// zsh's `$#*` and `$#@` count the positional parameters: `$(( $#*3 ))` is
		// `${#*}3`. So are `$#-` and `$#?` in a word (#534), but not in arithmetic:
		// zsh's `$(( $#-1 ))` is the length of `$-` and a 1, and lesh keeps the
		// count there. `$#$` is the length of `$$`, not before what
		// makes the second `$` an expansion with brackets of its own.
		if ((text[end] == '*' || text[end] == '@' ||
		     (!arithmetic && (text[end] == '-' || text[end] == '?')) ||
		     (text[end] == '$' && (end + 1 >= text.size() ||
		                           (text[end + 1] != '(' && text[end + 1] != '{')))) &&
		    !_options.on(zsh_opt::opt::posixidentifiers)) {
			out.counted = text.substr(end, 1);
			out.resume = static_cast<uint32_t>(end + 1);
			return out;
		}
		number = text[end] >= '0' && text[end] <= '9';  // `$#1`, `$#12`
		if (!number)
			return out;
	}
	size_t e = end + 1;
	if (number) {
		while (e < text.size() && text[e] >= '0' && text[e] <= '9')
			++e;
	} else {
		e = shell_name::end(text, end);
	}
	const std::string_view counted = text.substr(end, e - end);
	if (!_options.on(zsh_opt::opt::posixidentifiers)) {
		out.counted = counted;
		out.resume = static_cast<uint32_t>(e);
	}
	return out;
}

// An Array, or a parameter with subscripts (#283): everything such a `$`
// expansion does that a scalar's does not. `handled` says the segment is done;
// otherwise what is left - an unset, absent or one-element result - goes on
// down the scalar path as `found`, `value` and the name messages use.
expander::array_step expander::expand_array_parameter(
	std::string_view name, param_op op, bool colon, std::string_view argument,
	std::string_view subscripts, std::string_view text, size_t end, std::string_view body,
	const substring_bounds& bounds, expand_context ctx,
	tl::arena_array<std::string_view>& out, std::string_view replacement) noexcept {
	// `${a:1:2:h}`'s chain travels in `replacement`; see parsed_parameter.
	const std::string_view modifiers = op == param_op::substring ? replacement : std::string_view{};
	array_step step;
	step.name = name;
	step.op = op;
	// An unbraced `$f[...]` or `$#f`: one group binds, as in zsh. Under
	// ksharrays (`$f[1]`) or posixidentifiers (`$#f`) neither does, whatever
	// `f` holds, so a POSIX script's `$x[1]` and `$#x` keep their POSIX
	// meaning - the sh, ksh and bash presets (#329, which retired ADR-0014's
	// Array-only fallback, as zsh has none).
	bool subscripts_quoted = false;
	if (subscripts.empty() && end < text.size() && op == param_op::none && body.size() >= 2 &&
	    body[1] != '{') {
		const unbraced_tail tail =
			take_unbraced_tail(text, end, name, ctx.double_quoted, ctx.arithmetic);
		if (tail.resume != 0) {
			step.resume = tail.resume;
			if (tail.counted.empty()) {
				subscripts = text.substr(end, tail.resume - end);
				subscripts_quoted = ctx.double_quoted;
			} else {
				name = step.name = tail.counted;
				op = step.op = param_op::length;
				// `$#a[2]`, the length of the element.
				if (step.resume < text.size() && text[step.resume] == '[' && is_assignable_name(name)) [[unlikely]] {
					const unbraced_tail group =
						take_unbraced_tail(text, step.resume, name, ctx.double_quoted, ctx.arithmetic);
					if (group.resume != 0) {
						subscripts = text.substr(step.resume, group.resume - step.resume);
						subscripts_quoted = ctx.double_quoted;
						step.resume = group.resume;
					}
				}
			}
		}
	}
	if (subscripts.empty()) {
		// No subscript after all: a scalar, or a special parameter, goes back
		// to the caller as it found it; an Array is read whole below.
		bool is_array = false;
		step.found = lookup_parameter(name, step.value, is_array);
		if (!is_array)
			return step;
		if (_options.on(zsh_opt::opt::basharrays) && expand_listed_reference(step, body, ctx, out))
			return step;
		step.found = false;
		step.value = {};
		// Under ksharrays (#345) an Array without a subscript is its first
		// element, for every operator: `$a` and `${#a}` read `${a[0]}`.
		// zsh has a hash's first value there, bash its key 0.
		if (_options.on(zsh_opt::opt::ksharrays)) {
			if (parameter_value v; _options.on(zsh_opt::opt::zshdiagnostics) &&
			                       _params.lookup_value(name, v) && v.is_hash()) [[unlikely]] {
				step.found = true;
				step.value = v.elements.count != 0 ? v.elements[0] : std::string_view{};
				return step;
			}
			subscripts = "[0]";
		}
	}
	if (_options.on(zsh_opt::opt::basharrays) &&
	    syntax::subscript_end(subscripts, 0, subscripts_quoted) != subscripts.size()) [[unlikely]] {
		bad_substitution(body);  // `${a[0][0]}` has one subscript too many
		_fatal_error = true;
		step.status = expansion_status::expansion_error;
		step.handled = true;
		return step;
	}
	selection sel;
	// bash does not look at the subscript of an unset name it counts: `${#u[-1]}`.
	parameter_value counted;
	if (op != param_op::length || !_options.on(zsh_opt::opt::basharrays) ||
	    _params.lookup_value(name, counted)) [[likely]] {
		const expansion_status selected = select_subscripts(name, subscripts, subscripts_quoted, sel);
		if (selected != expansion_status::ok) {
			step.status = selected;
			step.handled = true;
			return step;
		}
	}
	// Every message from here names the selection as written, `f[5]: parameter
	// not set`, and `${f[9]=x}` is refused as a name that cannot be assigned.
	// Contiguous unless a line continuation was taken out of the body.
	if (!subscripts.empty() && subscripts.data() == name.data() + name.size())
		step.name = std::string_view(name.data(), name.size() + subscripts.size());

	if (!sel.is_array) {
		if (!sel.found && ctx.double_quoted && ctx.fields && subscripts == "[@]" &&
		    _options.on(zsh_opt::opt::basharrays) &&
		    op != param_op::length && op != param_op::use_default &&
		    op != param_op::assign_default && op != param_op::error_if_unset) [[unlikely]] {
			// bash's `"${a[@]}"` with no `a` is no field, as with an empty one.
			saw_empty_at();
			step.handled = step.no_content = true;
			return step;
		}
		if (op == param_op::substring && ctx.double_quoted && ctx.fields && subscripts == "[@]" &&
		    _options.on(zsh_opt::opt::basharrays)) [[unlikely]] {
			// Nor is a scalar's slice that starts outside it.
			const auto n = static_cast<int64_t>(grapheme::characters(sel.scalar));
			if (bounds.offset > n || bounds.offset < -n) {
				saw_empty_at();
				step.handled = step.no_content = true;
				return step;
			}
		}
		if (op == param_op::length && sel.one_empty) [[unlikely]] {
			append("1");
			step.handled = true;
			return step;
		}
		if (op == param_op::length && _options.on(zsh_opt::opt::basharrays) &&
		    subscripts.data() == name.data() + name.size()) [[unlikely]] {
			// bash: `${#s[@]}` is 1 for a scalar, and an element an Array does
			// not have has length 0 under `set -u` too.
			const bool whole = subscripts == "[@]" || subscripts == "[*]";
			parameter_value v;
			if (whole ? sel.found : !sel.found && _params.lookup_value(name, v) && v.is_array) {
				append(whole ? "1" : "0");
				step.handled = true;
				return step;
			}
			if (whole)
				step.name = name;  // refused by its name under `set -u`
		}
		step.found = sel.found;
		step.value = sel.scalar;
		// An element without shwordsplit, substituted unquoted: one field, or
		// none - never split, and a pattern only under globsubst. Substituted
		// means no operator, or `-`, `=` or `?` on an element that is there.
		if (sel.from_array && sel.found && ctx.split &&
		    !_options.on(zsh_opt::opt::shwordsplit)) {
			const bool present = !(colon && sel.scalar.empty());
			if (op == param_op::none ||
			    (present && (op == param_op::use_default || op == param_op::assign_default ||
			                 op == param_op::error_if_unset))) {
				if (sel.scalar.empty()) {
					// nothing: an empty element is no field
				} else if (_options.on(zsh_opt::opt::globsubst)) {
					if (has_pattern_characters(sel.scalar, glob_characters()))
						_field_globbable = true;
					append(sel.scalar);
				} else {
					append_quoted(sel.scalar, ctx);
				}
				step.handled = true;
			}
		}
		return step;
	}

	step.handled = true;
	if (op == param_op::none) {
		step.no_content = !emit_elements(sel.elements, sel.first, sel.last, sel.as_fields, ctx, out);
		return step;
	}
	if (op == param_op::length) {
		append_length(sel.last - sel.first, ctx, out);
		return step;
	}
	if (op == param_op::substring && modifiers.empty()) {
		// A slice of the elements (#348): `${a[@]:1:2}`, `${a:1:2}` without
		// ksharrays, `${a[2,4]:1}`. The offset counts from 0 whatever ksharrays
		// says, in zsh and bash alike; the bounds follow slice_characters.
		uint32_t first = 0;
		uint32_t last = 0;
		// zsh counts `$argv`'s from `$0`, as it does `$@`'s.
		if (name == "argv" &&
		    expand_argv_slice(subscripts, body, sel.as_fields, ctx, out, step.status)) [[unlikely]]
			return step;
		const bool whole = sel.first == 0 && sel.last == sel.elements.count;
		if (sel.picked != nullptr && _options.on(zsh_opt::opt::basharrays)) [[unlikely]] {
			// bash counts a hash's elements from 1, and 0 is the first too.
			const int64_t n = sel.last;
			const int64_t at = bounds.offset < 0 ? bounds.offset + n + 1 : bounds.offset;
			first = at < 0 || at > n ? sel.last : static_cast<uint32_t>(at == 0 ? 0 : at - 1);
			last = bounds.has_length && bounds.length < n - first
			           ? first + static_cast<uint32_t>(bounds.length) : sel.last;
		} else if (!(whole && (sel.gapped || _options.on(zsh_opt::opt::basharrays))
		          ? slice_by_index(sel.gapped ? _params.lookup_indices(name) : array_indices{},
		                           sel.last, bounds, first, last)
		          : slice_elements(sel.last - sel.first, bounds, first, last))) {
			step.status = expansion_status::expansion_error;
			return step;
		}
		step.no_content =
			!emit_elements(sel.elements, sel.first + first, sel.first + last,
		                   sel.as_fields && (ctx.fields || !ctx.double_quoted), ctx, out);
		return step;
	}
	if (op == param_op::filter) {
		step.no_content = !filter_elements(sel, argument, ctx, out);
		return step;
	}
	if (op == param_op::modify || (op == param_op::substring && !modifiers.empty())) {
		// zsh's modifiers on each element (#372), after the slice when there
		// is one: the operators' evaluation, as below.
		step.status = expand_modifier_operator(name, true, body, ctx, out, step.no_content);
		return step;
	}
	if (op == param_op::change_case) [[unlikely]] {
		// bash's, each element before any join (#429).
		step.status = case_elements(sel, replacement, argument, body, ctx, out, step.no_content);
		return step;
	}
	if (op != param_op::use_default && op != param_op::assign_default &&
	    op != param_op::error_if_unset && op != param_op::use_alternate) {
		// The pattern operators and the replacement on a whole Array: zsh's,
		// each element on its own, evaluated as a flagged expansion with no
		// flags.
		bool nothing = false;
		flag_spec flags{};
		flags.operator_only = true;
		if (ctx.double_quoted && !sel.as_fields && _options.on(zsh_opt::opt::basharrays)) {
			// bash's "${a[*]#x}": the operator on each, joined after.
			const std::string_view sep = _params.ifs();
			flags.at = flags.has_join = true;
			flags.join = sep.substr(0, sep.empty() ? 0 : 1);
		}
		if (!expand_with_flags(flags, parameter_body(without_continuations(body)), ctx, out,
		                       step.status, nothing)) {
			bad_substitution(body);
			step.status = expansion_status::expansion_error;
			_fatal_error = true;
		}
		step.no_content = nothing;
		return step;
	}
	// bash: an Array with no element is unset to `-`, `+`, `=` and `?` (#469).
	// `"${a[@]+x}"` and `"${a[@]:+x}"` of one are no field.
	if ((!colon || op == param_op::use_alternate) && sel.first >= sel.last &&
	    _options.on(zsh_opt::opt::basharrays)) {
		step.handled = step.no_content = op == param_op::use_alternate && sel.as_fields &&
		                                 ctx.double_quoted && ctx.fields;
		if (step.no_content)
			saw_empty_at();
		return step;
	}
	// What the colon forms make of an Array: absent when its elements join to
	// nothing, which is zsh's reading - `()` and `("")` are both "empty" to
	// `${f:-d}`, `("" "")` is not. Absent goes on as an unset scalar would.
	if (colon) {
		const std::string_view sep = _params.ifs();
		// bash joins `[@]` by a space here, whatever IFS is.
		const bool spaced = sel.as_fields && _options.on(zsh_opt::opt::basharrays);
		// zsh's `[@]` and `$@` are absent only with no element at all.
		bool absent = !((sel.as_fields || !ctx.double_quoted) && !_options.on(zsh_opt::opt::basharrays) &&
		                _options.on(zsh_opt::opt::zshdiagnostics)) || sel.first >= sel.last;
		for (uint32_t i = sel.first; i < sel.last && absent; ++i)
			absent = sel.elements[i].empty() && (i == sel.first || (sep.empty() && !spaced));
		if (absent) {
			step.handled = false;
			return step;
		}
	}
	if (op == param_op::use_alternate) {
		expand_context arg = brace_ctx(ctx);
		arg.substituted = _options.on(zsh_opt::opt::shwordsplit);
		if (argument.find('{') == std::string_view::npos ||
		    !expand_operand_braces(argument, arg, out, step.status)) [[likely]]
			step.status = expand_text(argument, arg, out);
		return step;
	}
	// A set Array under `-`, `=` or `?`: the Array itself.
	step.no_content = !emit_elements(sel.elements, sel.first, sel.last, sel.as_fields, ctx, out);
	return step;
}

// The pattern of `${x:#pat}` (#368), expanded as a trim's is: quoting makes a
// byte data, and a parameter's value is data too unless globsubst says not.
std::string_view expander::filter_pattern(std::string_view argument) noexcept {
	// Not content of the word: "${(@)a:#*}" is no field.
	const bool outer_empty_at = _saw_empty_at;
	const uint8_t outer_other = _saw_other_content;
	const std::string_view pattern =
		expand_to_value(argument,
	                    expand_context{.split = false,
	                                   .fields = false,
	                                   .double_quoted = false,
	                                   .pattern = true,
	                                   .literal_values = !_options.on(zsh_opt::opt::globsubst),
	                                   .mode = lex_mode::word_interior});
	_saw_empty_at = outer_empty_at;
	_saw_other_content = outer_other;
	return pattern;
}

// `${s:#pat}` on a scalar: nothing when the whole value matches, the value
// when it does not.
void expander::expand_filter(std::string_view value, std::string_view argument,
                             expand_context ctx, tl::arena_array<std::string_view>& out) noexcept {
	if (pmatch(filter_pattern(argument), value))
		return;
	if (ctx.split)
		append_unquoted(value, ctx, _options.on(zsh_opt::opt::shwordsplit), out);
	else
		append_value(value, ctx);
}

// `${a:#pat}` on an Array: the elements that do not match, laid out as the
// Array would be. Inside double quotes without `[@]` the elements are joined
// first and the joined value filtered, as zsh does. False when nothing was
// laid out, emit_elements' answer.
bool expander::filter_elements(const selection& sel, std::string_view argument,
                               expand_context ctx, tl::arena_array<std::string_view>& out) noexcept {
	// COPIED before the pattern is expanded: expanding it may write a
	// variable, and `sel` views the variable table (array_view's rule).
	const uint32_t n = sel.last - sel.first;
	size_t total = 0;
	for (uint32_t i = sel.first; i < sel.last; ++i)
		total += sel.elements[i].size();
	const bool join = ctx.double_quoted && !sel.as_fields;
	const std::string_view sep = _params.ifs();
	const size_t joiners = join && !sep.empty() && n > 1 ? n - 1 : 0;
	char* const bytes = _blocks.take(total + joiners + 1, 1);
	auto* const ends = reinterpret_cast<uint32_t*>(
		_blocks.take((n == 0 ? 1 : n) * sizeof(uint32_t), alignof(uint32_t)));
	size_t at = 0;
	for (uint32_t i = 0; i < n; ++i) {
		if (i > 0 && joiners != 0)
			bytes[at++] = sep[0];
		const std::string_view e = sel.elements[sel.first + i];
		copy_bytes(bytes + at, e.data(), e.size());
		at += e.size();
		ends[i] = static_cast<uint32_t>(at);
	}
	const std::string_view pat = filter_pattern(argument);
	if (join) {
		const std::string_view joined{bytes, at};
		if (!pmatch(pat, joined))
			append_value(joined, ctx);
		_field_started = true;
		return true;
	}
	const uint8_t dialect = dialect_of(pat);
	// The kept ones compacted in place: each moves down or stays.
	uint32_t kept = 0;
	uint32_t begin = 0;
	size_t write = 0;
	for (uint32_t i = 0; i < n; ++i) {
		const uint32_t end = ends[i];
		const std::string_view e{bytes + begin, end - begin};
		begin = end;
		if (pmatch(pat, e, dialect))
			continue;
		if (!e.empty())
			std::memmove(bytes + write, e.data(), e.size());
		write += e.size();
		ends[kept++] = static_cast<uint32_t>(write);
	}
	return emit_elements(array_view{bytes, ends, kept}, 0, kept, sel.as_fields, ctx, out);
}

// `set -u` met an unset parameter. Returns true when that is an error, so the
// caller can stop rather than substitute nothing.
//
// The message matches dash's `x: parameter not set` because dash is the reference
// for the POSIX floor, minus its line number, which lesh does not track.
bool expander::report_unset(std::string_view name, bool arithmetic) noexcept {
	if (!_unset_is_error)
		return false;
	// zsh's prefix and its error abort, status 1, for a name arithmetic read
	// and an expansion alike.
	(void)arithmetic;
	if (_options.on(zsh_opt::opt::basharrays)) {
		// All of an array that has nothing is no error.
		if (name.ends_with("[@]") || name.ends_with("[*]"))
			return false;
		fail("%.*s: unbound variable", static_cast<int>(name.size()), name.data());
		_zsh_exit = true;
		return true;
	}
	fail("%.*s: parameter not set", static_cast<int>(name.size()), name.data());
	return true;
}

// `${x=word}` refused, and said so already: zsh's error abort, which `eval` contains.
void expander::refuse_assignment() noexcept {
	_fatal_error = true;
	_zsh_error = _zsh_error || _options.on(zsh_opt::opt::zshdiagnostics);
}

// The word scan could not see this one, so the expander is where it is reported.
// Worded as the parser words it, from the same table, so `echo $((1` and
// `echo ${x-$((1}` - the same defect one nesting level apart - do not answer
// differently depending on which layer noticed.
//
// zsh's text is a value read again, by `${(e)x}` or a prompt: a `${` that does
// not end is its error abort, and in the flag anything else unfinished is
// nothing, quietly.
void expander::report_malformed(token_error error) noexcept {
	if (_options.on(zsh_opt::opt::zshdiagnostics)) {
		const bool parameter = error == token_error::unterminated_parameter_expansion;
		if (_evaluating && !parameter)
			return;
		report_zsh({}, parameter ? "bad substitution" : "parse error");
		_zsh_error = true;
		_fatal_error = true;
		return;
	}
	const char* phrase = syntax::error_phrase(error);
	report("syntax error: %s",
	       phrase != nullptr ? phrase : "malformed expansion");
	_fatal_error = true;
}

// ZSH'S `=cmd` (#342), under the equals option: a word whose first byte is an
// unquoted `=` is the pathname of the command the rest of it names, the rest
// expanded first - `=$x` and `="ls"` are `=ls` - and the result is one field,
// not split and not a pattern. An alias, a function or a builtin does not
// count: `=echo` is /bin/echo. A name that is no command is zsh's error
// abort, `ls not found`. False when the rest expanded to nothing, which
// leaves the word itself.
bool expander::expand_equals(std::string_view rest,
                             tl::arena_array<std::string_view>& out) noexcept {
	const std::string_view name = expand_value(rest, value_context::redirection_operand);
	if (_fatal_error)
		return true;
	if (name.empty())
		return false;
	out.push(command_field(name));
	return true;
}

[[clang::minsize]] std::string_view expander::command_field(std::string_view name) noexcept {
	tl::string path;
	if (!_runner->command_path(name, path)) {
		if (_options.on(zsh_opt::opt::zshdiagnostics))
			report_zsh({}, "%.*s not found", static_cast<int>(name.size()), name.data());
		else
			report("%.*s not found", static_cast<int>(name.size()), name.data());
		_zsh_error = true;
		_fatal_error = true;
		return {};
	}
	return own_field(path);
}

// An unquoted `~` or `=` that comes first in a field with something quoted or expanded
// beside it: `~$user`, `""~/x`, `$empty~`, `=$words`. zsh reads both in the finished
// field, so the field it is first in is looked at once the word is done (#471).
[[gnu::cold, gnu::noinline, clang::minsize]] void expander::note_late_prefix(char first, expand_context ctx,
                                                             size_t field) noexcept {
	const bool assigned = ctx.mode == lex_mode::assignment_interior;
	if (ctx.aside || ctx.double_quoted || ctx.pattern || ctx.arithmetic ||
	    ctx.quoted != expand_context::quoted_form::plain || _runner == nullptr ||
	    !zsh_expansion() || (first == '=' && !_options.on(zsh_opt::opt::equals)))
		return;
	const size_t at = _current->size();
	// And after a `:` in an assignment: `x=a:~$user`.
	if (at != 0 && (!assigned || _current->data()[at - 1] != ':'))
		return;
	_late = new late_prefix{_current, assigned ? at : field, _late, assigned ? '\0' : first};
	_value_notes |= value_late_prefix;
}

// An assignment's. Only the bytes that were written in the
// source are there: a `~` out of a value stays one.
[[gnu::cold, gnu::noinline, clang::minsize]] void
expander::settle_late_values(tl::arena_array<char>& value) noexcept {
	tl::string whole{std::string_view{value.data(), value.size()}};
	while (_late != nullptr && _late->into == &value) {  // from behind, so that offsets hold
		late_prefix* const last = std::exchange(_late, _late->before);
		const size_t at = last->at;
		const bool assigned = last->word == '\0';
		delete last;
		if (!assigned || _fatal_error)
			continue;
		const std::string_view rest = whole.view().substr(at);
		const std::string_view name =
			rest.substr(1, rest.find_first_of(rest[0] == '=' ? ":" : "/:", 1) - 1);
		std::string_view found = _params.home_directory();
		if (rest[0] == '=') {
			if (name.empty())
				continue;
			found = command_field(name);
		} else if (!name.empty() && !_params.home_directory_of(name, found)) {
			_fatal_error = refuses_tilde(name) || _fatal_error;
			continue;
		}
		tl::string next = tl::concat(whole.view().substr(0, at), found);
		next.append(rest.substr(1 + name.size()));
		whole = static_cast<tl::string&&>(next);
	}
	value.truncate(0);
	copy_bytes(value.extend(whole.size()), whole.data(), whole.size());
}

[[gnu::cold, gnu::noinline, clang::minsize]] expansion_status
expander::settle_word(std::string_view text, tl::arena_array<char>& accumulator, bool one_value,
                      tl::arena_array<std::string_view>& out,
                      tl::arena_array<std::string_view>& patterns, size_t first) noexcept {
	settle_pattern(accumulator);
	_value_notes = 0;
	finish_field(out, /*even_if_empty=*/one_value);
	// The first of the word's; the others are in the middle of the field or the next.
	char prefix = '\0';
	size_t in = 0;
	while (_late != nullptr && _late->into == &accumulator) {
		late_prefix* const last = std::exchange(_late, _late->before);
		if (last->word != '\0') {
			prefix = last->word;
			in = last->at;
		}
		delete last;
	}
	if (prefix == '\0')
		return expansion_status::ok;
	const bool each = text.find("$^") != std::string_view::npos ||
	                  text.find("${^") != std::string_view::npos;  // `=$^words`
	for (size_t i = in; i < (each ? out.size() : std::min(in + 1, out.size())); ++i) {
		const std::string_view field = out[i];
		if (field.empty() || field[0] != prefix)
			continue;
		if (prefix == '=') {
			if (field.size() > 1)
				out[i] = command_field(field.substr(1));
			if (_fatal_error)
				return expansion_status::expansion_error;
			continue;
		}
		const size_t end = std::min(field.find('/'), field.size());
		std::string_view home = _params.home_directory();
		if (end > 1 && !_params.home_directory_of(field.substr(1, end - 1), home)) {
			if (refuses_tilde(field.substr(1, end - 1)))
				return expansion_status::expansion_error;
			continue;
		}
		const tl::string whole = tl::concat(home, field.substr(end));
		const size_t at = i - first;
		bool special = false;
		for (const char c : home)
			special = special || is_pattern_syntax(c);
		if (at < patterns.size() || special) {
			// The directory is data beside a `*` that is not.
			while (patterns.size() <= at)
				patterns.push(out[first + patterns.size()]);
			const std::string_view behind = patterns[at].substr(std::min(patterns[at].find('/'), patterns[at].size()));
			tl::string escaped;
			for (const char c : home) {
				if (is_pattern_syntax(c))
					escaped.push_back('\\');
				escaped.push_back(c);
			}
			escaped.append(behind);
			patterns[at] = own_field(escaped);
		}
		out[i] = own_field(whole);
	}
	return expansion_status::ok;
}

// An assignment's value under equals (#342): `=cmd` first in it and after each
// unquoted `:` outside an expansion, as tilde expansion is - `x=a:=ls:b` is
// `a:/bin/ls:b`. Each piece is expanded on its own and the pieces joined, so a
// value with no such `=` is expanded whole as it always was.
std::string_view expander::equals_value(std::string_view text) noexcept {
	expand_context ctx;
	ctx.double_quoted = false;
	ctx.mode = lex_mode::assignment_interior;
	// The top-level `:`s, found as the lexer would: not inside quotes, `${ }`
	// or `$( )`.
	tl::arena_array<size_t> colons{_pool, 4};
	bool any = text[0] == '=';
	int depth = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '\\') {
			++i;
		} else if (c == '\'' && depth == 0) {
			const size_t close = text.find('\'', i + 1);
			i = close == std::string_view::npos ? text.size() : close;
		} else if (c == '"' && depth == 0) {
			for (++i; i < text.size() && text[i] != '"'; ++i)
				if (text[i] == '\\')
					++i;
		} else if (c == '$' && i + 1 < text.size() && (text[i + 1] == '{' || text[i + 1] == '(')) {
			++depth;
			++i;
		} else if ((c == '}' || c == ')') && depth > 0) {
			--depth;
		} else if (c == ':' && depth == 0) {
			colons.push(i);
			if (i + 1 < text.size() && text[i + 1] == '=')
				any = true;
		}
	}
	if (!any)
		return expand_to_value(text, ctx);
	tl::string joined;
	size_t start = 0;
	for (size_t k = 0; k <= colons.size(); ++k) {
		const size_t end = k < colons.size() ? colons[k] : text.size();
		const std::string_view piece = text.substr(start, end - start);
		if (k != 0)
			joined += ':';
		tl::arena_array<std::string_view> field{_pool, 1};
		if (piece.size() > 1 && piece[0] == '=' && expand_equals(piece.substr(1), field)) {
			if (_fatal_error)
				return {};
			joined.append(field[0]);
		} else {
			joined.append(expand_to_value(piece, ctx));
		}
		start = end + 1;
	}
	return own_field(joined);
}

// zsh's `no matches found: PAT` (#338), once per expander: zsh stops at the
// first, and so does build_argv.
int expander::literal_word_globs(const syntax::node& n, std::string_view text,
                                 uint8_t flags) noexcept {
	// A pattern of `[[ == ]]` or `case`, which the option is not asked about (#511).
	if ((flags & syntax::flag_open_bracket) != 0 && n.kind == syntax::node_kind::word &&
	    (static_cast<syntax::word_role>(n.aux) == syntax::word_role::cond_pattern ||
	     static_cast<syntax::word_role>(n.aux) == syntax::word_role::pattern) &&
	    _options.on(zsh_opt::opt::zshexpansion) && zsh_opt::patterns_off == 0) {
		refuse_pattern(text);
		return _refused ? -1 : 0;
	}
	if (!_glob_enabled || n.kind != syntax::node_kind::word ||
	    (static_cast<syntax::word_role>(n.aux) != syntax::word_role::ordinary &&
	     static_cast<syntax::word_role>(n.aux) != syntax::word_role::command_name))
		return 0;
	if ((flags & syntax::flag_open_bracket) != 0 && text.size() > 1 &&
	    _options.on(zsh_opt::opt::badpattern) && !_options.on(zsh_opt::opt::shglob) &&
	    zsh_opt::patterns_off == 0) {
		report_zsh({}, "bad pattern: %.*s", static_cast<int>(text.size()), text.data());
		glob_fails();
		return -1;
	}
	return (flags & syntax::flag_extended) != 0 && _options.on(zsh_opt::opt::extendedglob) ? 1
	                                                                                        : 0;
}

namespace {

// One GLOBIGNORE pattern against a whole pathname: neither `*` nor `?` matches
// a slash, so each component is matched by its own.
bool ignores(std::string_view pattern, std::string_view path, uint8_t dialect) noexcept {
	if (pattern.empty())
		return false;
	for (;;) {
		const size_t p = pattern.find('/');
		const size_t s = path.find('/');
		if ((p == std::string_view::npos) != (s == std::string_view::npos) ||
		    !pattern_match_dialect(pattern.substr(0, p), path.substr(0, s), false, dialect,
		                           nullptr))
			return false;
		if (p == std::string_view::npos)
			return true;
		pattern.remove_prefix(p + 1);
		path.remove_prefix(s + 1);
	}
}

} // namespace

// bash's GLOBIGNORE (#469): what one of its patterns, separated by colons,
// matches whole is no match, and neither are `.` and `..`.
void expander::drop_ignored(std::string_view ignore, uint8_t dialect, size_t mark,
                            tl::arena_array<std::string_view>& globbed) noexcept {
	size_t kept = mark;
	for (size_t i = mark; i < globbed.size(); ++i) {
		const std::string_view path = globbed[i];
		const std::string_view last = path.substr(path.rfind('/') + 1);
		bool drop = last == "." || last == "..";
		size_t at = 0;
		while (!drop && at <= ignore.size()) {
			// A colon inside a bracket expression separates nothing.
			size_t end = at;
			for (bool bracket = false; end < ignore.size(); ++end) {
				const char c = ignore[end];
				if (c == '\\' && end + 1 < ignore.size())
					++end;
				else if (c == '[')
					bracket = ignore.find(']', end) != std::string_view::npos;
				else if (c == ']')
					bracket = false;
				else if (c == ':' && !bracket)
					break;
			}
			drop = ignores(ignore.substr(at, end - at), path, dialect);
			at = end + 1;
		}
		if (!drop)
			globbed[kept++] = path;
	}
	globbed.truncate(kept);
}

// One field's walk with zsh's globbing. 1 when it was a pattern, 0 when not
// (the field pushed as it is), -1 for a bad pattern or qualifier, reported.
int expander::glob_zsh(std::string_view pattern, std::string_view field,
                       tl::arena_array<std::string_view>& globbed, bool null_glob,
                       bool report_unmatched, uint8_t walk) {
	const bool sh = _options.on(zsh_opt::opt::shglob);
	if (zsh_opt::patterns_off != 0) [[unlikely]] {
		char* const escaped = _blocks.take(2 * pattern.size() + 1, 1);
		pattern = {escaped, escape_disabled_patterns(pattern, escaped)};
	}
	const uint8_t dialect = static_cast<uint8_t>(
		zsh_opt::glob_dialect(_options.bits) | (sh ? 0 : pattern_groups | pattern_numeric));
	if (!sh)
		walk |= glob_recursive;
	if (_options.on(zsh_opt::opt::basharrays))
		walk |= glob_plain_names;
	std::string_view ignore;
	if ((_options.bits & zsh_opt::kBashGlobNote) != 0 && _options.on(zsh_opt::opt::basharrays)) {
		const parameter_source::bash_glob bash = _params.bash_glob_settings();
		walk |= (bash.star ? glob_star : 0) | (bash.dot_dirs ? glob_dot_dirs : 0);
		ignore = bash.ignore;
	}
	glob_qualifiers q;
	const glob_qualifiers* qualifiers = nullptr;
	std::string_view walked = pattern;
	if (!sh) {
		const size_t open =
			find_glob_qualifiers(pattern, _options.on(zsh_opt::opt::bareglobqual),
			                     _options.on(zsh_opt::opt::extendedglob),
			                     _options.on(zsh_opt::opt::kshglob));
		if (open != std::string_view::npos) {
			char bad = 0;
			const char* const refused = parse_glob_qualifiers(
				_blocks, pattern.substr(open + 1, pattern.size() - open - 2), q, bad);
			if (refused != nullptr || (q.has_code && _runner == nullptr)) {
				if (refused != nullptr)
					report_zsh({}, refused, bad);
				glob_fails();
				return -1;
			}
			q.runner = _runner;
			qualifiers = &q;
			walked = pattern.substr(0, open);
			if (q.null_glob) {
				null_glob = true;
				report_unmatched = false;
			}
			if (q.dots)
				walk |= glob_dots;
			if (q.numeric)
				walk |= glob_numeric_sort;
		}
	}
	const size_t mark = globbed.size();
	if (!expand_pathnames(_blocks, walked, field, globbed, false, walk, dialect, qualifiers)) {
		if (_options.on(zsh_opt::opt::badpattern) && glob_pattern_bad(walked, dialect)) {
			report_zsh({}, "bad pattern: %.*s", static_cast<int>(field.size()), field.data());
			glob_fails();
			return -1;
		}
		globbed.push(field);
		return 0;
	}
	if (q.leaving) [[unlikely]] {
		_fatal_error = true;
		return -1;
	}
	++_patterns;
	// Whatever it found: a `(`, `)` or `[` without its other half, `d/(e|x`, is a
	// bad pattern.
	if (globbed.size() != mark && !sh && glob_refuses(walked, dialect)) [[unlikely]]
		globbed.truncate(mark);
	if (!ignore.empty())
		drop_ignored(ignore, dialect, mark, globbed);
	if (globbed.size() == mark) {
		// `fg %?text`: zsh's job reference is no pattern (#275).
		if (_options.on(zsh_opt::opt::nomatch) && field.starts_with("%?") &&
		    !is_pattern(field.substr(2))) {
			globbed.push(field);
			return 0;
		}
		if ((_options.on(zsh_opt::opt::badpattern) || _options.on(zsh_opt::opt::zshdiagnostics)) &&
		    glob_pattern_bad(walked, dialect)) {
			if (!_options.on(zsh_opt::opt::badpattern)) {
				globbed.push(field);
				return 0;
			}
			report_zsh({}, "bad pattern: %.*s", static_cast<int>(field.size()), field.data());
			glob_fails();
			return -1;
		}
		if (report_unmatched) {
			report_no_match(field);
			globbed.push(field);
		} else if (!null_glob) {
			globbed.push(field);
		}
		return 1;
	}
	++_patterns_matched;
	if (!q.modifiers.empty()) {
		tl::arena_array<std::string_view> values{_pool, globbed.size() - mark};
		for (size_t i = mark; i < globbed.size(); ++i)
			values.push(globbed[i]);
		if (apply_modifiers(q.modifiers, values) != expansion_status::ok)
			return -1;
		// A modifier can shorten a path in place, and a field is read up to its
		// NUL: each is copied, terminated.
		globbed.truncate(mark);
		for (const std::string_view v : values) {
			char* copy = _blocks.take(v.size() + 1, 1);
			if (!v.empty())
				std::memcpy(copy, v.data(), v.size());
			copy[v.size()] = '\0';
			globbed.push({copy, v.size()});
		}
		// zsh sorts what the modifiers made, unless an order was asked for.
		const bool by_name = q.sort_count == 1 && q.sorts[0] == 'n';
		if ((q.sort_count == 0 || by_name) && !q.subscript) {
			std::sort(globbed.begin() + static_cast<ptrdiff_t>(mark), globbed.end());
			if (by_name && q.descending[0])
				std::reverse(globbed.begin() + static_cast<ptrdiff_t>(mark), globbed.end());
		}
	}
	if (q.word_count != 0) {
		tl::arena_array<std::string_view> values{_pool, globbed.size() - mark};
		for (size_t i = mark; i < globbed.size(); ++i)
			values.push(globbed[i]);
		globbed.truncate(mark);
		for (const std::string_view v : values) {
			for (uint8_t w = 0; w < q.word_count; ++w)
				if (!q.word_after[w])
					globbed.push(q.words[w]);
			globbed.push(v);
			for (uint8_t w = 0; w < q.word_count; ++w)
				if (q.word_after[w])
					globbed.push(q.words[w]);
		}
	}
	return 1;
}

expansion_status expander::expand_condition_glob(std::string_view text,
                                                 tl::arena_array<std::string_view>& out) {
	// The text as the right side of `==` reads it: quoted bytes escaped, and a
	// value's too without globsubst.
	const expand_context ctx{.split = false, .fields = false, .pattern = true,
	                         .literal_values = !_options.on(zsh_opt::opt::globsubst)};
	tl::arena_array<std::string_view> patterns{_pool, 1};
	tl::arena_array<char> accumulator{_pool, 64};
	_current = &accumulator;
	_field_started = false;
	_field_escaped = false;
	_run = split_run::none;
	_run_closed_a_field = false;
	const expansion_status status = expand_text(text, ctx, patterns);
	finish_field(patterns, /*even_if_empty=*/true);
	_current = nullptr;
	if (status != expansion_status::ok || patterns.empty())
		return status;
	const std::string_view pattern = patterns[0];
	char* const plain = _blocks.take(pattern.size() + 1, 1);
	const size_t n = remove_pattern_escapes(pattern, plain);
	plain[n] = '\0';
	tl::arena_array<std::string_view> globbed{_pool, 4};
	const bool null_glob = _options.on(zsh_opt::opt::nullglob);
	if (glob_zsh(pattern, {plain, n}, globbed, null_glob,
	             !null_glob && _options.on(zsh_opt::opt::nomatch),
	             static_cast<uint8_t>(
	                 (_options.on(zsh_opt::opt::globdots) ? glob_dots : 0) |
	                 (_options.on(zsh_opt::opt::zshexpansion) ? glob_whole_sets : 0))) < 0)
		return expansion_status::expansion_error;
	size_t size = 0;
	for (const std::string_view name : globbed)
		size += name.size() + 1;
	char* const joined = _blocks.take(size + 1, 1);
	size = 0;
	for (const std::string_view name : globbed) {
		if (size != 0)
			joined[size++] = ' ';
		std::memcpy(joined + size, name.data(), name.size());
		size += name.size();
	}
	joined[size] = '\0';
	out.push({joined, size});
	return _fatal_error ? expansion_status::expansion_error : expansion_status::ok;
}

void expander::report_no_match(std::string_view pattern) noexcept {
	if (!_glob_failed) {
		if (_options.on(zsh_opt::opt::basharrays))
			report("no match: %.*s", static_cast<int>(pattern.size()), pattern.data());
		else if (_options.on(zsh_opt::opt::zshdiagnostics))
			report_zsh({}, "no matches found: %.*s", static_cast<int>(pattern.size()),
			           pattern.data());
		else
			report("no matches found: %.*s", static_cast<int>(pattern.size()), pattern.data());
	}
	glob_fails();
}

void expander::report_csh_no_match() noexcept {
	if (_options.on(zsh_opt::opt::zshdiagnostics))
		report_zsh({}, "no match");
	else
		report("no match");
	glob_fails();
}

// Arithmetic that would not evaluate. POSIX 2.8.1 makes it an EXPANSION ERROR,
// which is fatal to a non-interactive shell - and until this existed there was no
// message at all: `echo $((1/0))` printed an empty line and reported success.
//
// dash's shape, minus the line number lesh does not track:
// `dash: 1: arithmetic expression: division by zero: "1/0"`. The expression is
// quoted back because the evaluator's `why` alone cannot say which of several
// `$(( ))` on a line is the one that failed.
void expander::report_arithmetic(const arithmetic_result& r, std::string_view expression) noexcept {
	// zsh's words, and zsh's status: 1, the command abandoned.
	if (_options.on(zsh_opt::opt::zshdiagnostics)) {
		report_zsh({}, "%s", r.zsh_error != nullptr ? r.zsh_error : "bad math expression");
		_zsh_error = true;
		_fatal_error = true;
		return;
	}
	report("arithmetic expression: %s: \"%.*s\"",
	       r.error != nullptr ? r.error : "invalid expression",
	       static_cast<int>(expression.size()), expression.data());
	_fatal_error = true;
	_arithmetic_error = true;
}

namespace {

// A substring operand that is nothing but a decimal number - `${x:3:5}`, `${x: -2}`
// - which is nearly every one written. Answered without expanding or evaluating
// anything, so the common case costs a few compares, and so completion's mode,
// which has no arithmetic state, can still take it. The digits are read by
// scan_digits against numeric.h's substring_operand row, which saturates an
// overlong literal exactly as the evaluator does, so the fast path and `$(( ))`
// agree on every input both accept (#239). A leading zero (octal) is left to the evaluator. Blank or empty is
// zero, as arithmetic on nothing is.
bool plain_integer(std::string_view text, int64_t& out) noexcept {
	const numeric_policy& policy = policy_for(numeric_site::substring_operand);
	size_t at = 0;
	while (at < text.size() && is_blank(text[at], policy.blanks))
		++at;
	const bool negative = at < text.size() && text[at] == '-';
	at += negative || (at < text.size() && text[at] == '+');
	const digit_run run = scan_digits(text.substr(at), 10, numeric_limit(policy, negative));
	if (run.consumed == 0 && at != 0 && !is_blank(text[at - 1], policy.blanks))
		return false;  // a sign alone is no number
	if (run.consumed > 1 && text[at] == '0')
		return false;  // octal
	at += run.consumed;
	while (at < text.size() && is_blank(text[at], policy.blanks))
		++at;
	if (at != text.size())
		return false;  // an operator, a name, an expansion
	// Unsigned negation, defined for every magnitude the row's limit admits.
	out = static_cast<int64_t>(negative ? uint64_t{0} - run.value : run.value);
	return true;
}

// Whether arithmetic text holds anything its double-quoted expansion would
// change. `~` is not on the list, unlike is_plain_text's: inside double quotes
// it is literal, and in arithmetic it is an operator.
bool has_arithmetic_expansions(std::string_view text) noexcept {
	for (const char c : text) {
		if (c == '$' || c == '`' || c == '\\' || c == '\'' || c == '"')
			return true;
	}
	return false;
}

// A `'` in the expression itself, which bash refuses: not one in a subscript,
// where it quotes a key, nor one inside `$( )`, `${ }` or backquotes.
[[nodiscard]] bool has_bare_single_quote(std::string_view text) noexcept {
	if (text.find('\'') == std::string_view::npos) [[likely]]
		return false;
	int inside = 0;
	bool backquoted = false;
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == '\\')
			++i;
		else if (c == '`')
			backquoted = !backquoted;
		else if (c == '[' || c == '{' || (c == '(' && (inside > 0 || (i > 0 && text[i - 1] == '$'))))
			++inside;
		else if ((c == ']' || c == '}' || c == ')') && inside > 0)
			--inside;
		else if (c == '\'' && inside == 0 && !backquoted)
			return true;
	}
	return false;
}

} // namespace

expansion_status expander::evaluate_arithmetic(std::string_view text, arithmetic_result& out,
                                               bool blank_is_zero, arith_modes extra_mode,
                                               arithmetic_format* format) noexcept {
	if (_options.on(zsh_opt::opt::basharrays) && has_bare_single_quote(text)) [[unlikely]] {
		out.ok = false;
		out.error = "unexpected character";
		report_arithmetic(out, text);
		return expansion_status::expansion_error;
	}
	// The text is expanded first: `$((x + $y))` is legal, and the evaluator sees
	// only arithmetic. Double-quoted rules, because the evaluator wants the bytes
	// the user wrote rather than a shell-quoted version of them.
	//
	// Text with nothing double-quoted rules would act on - no `$`, backquote,
	// quote or backslash - expands to itself, so it goes to the evaluator as it
	// is rather than through a second lex (#325). That is nearly every `$(( ))`:
	// its names are read as variables by the evaluator, not here.
	std::string_view resolved = text;
	if (has_arithmetic_expansions(text)) {
		// The operand is not content of the quotes around the expansion:
		// `"${@[1,$n]}"` with nothing in the range is no field.
		const bool outer_empty_at = _saw_empty_at;
		const uint8_t outer_other = _saw_other_content;
		resolved = expand_to_value(text, expand_context{.split = false,
		                                                .fields = false,
		                                                .double_quoted = true,
		                                                .arithmetic = true,
		                                                .mode = lex_mode::word_interior});
		_saw_empty_at = outer_empty_at;
		_saw_other_content = outer_other;
	}

	// A substring operand that EXPANDED to nothing is zero in zsh and bash alike:
	// `${x:1:$unset}` is empty. `$(( ))` is not an operand, and keeps its refusal.
	if (blank_is_zero && plain_integer(resolved, out.value))
		return expansion_status::ok;

	if (_vars == nullptr) {
		// No mutable state - completion's mode. Evaluating would still be safe for
		// reads, but an assignment would mutate the shell as a side effect of
		// drawing a suggestion.
		return expansion_status::unsupported_construct;
	}
	// The mode from the snapshot, not through a virtual call per evaluation.
	const auto mode = static_cast<arith_modes>(
		(_options.on(zsh_opt::opt::octalzeroes) ? arith_octal_zeroes : 0) |
		(_options.on(zsh_opt::opt::cprecedences) ? arith_c_precedences : 0) |
		(_options.on(zsh_opt::opt::basharrays) ? arith_bash : 0) |
		(_options.on(zsh_opt::opt::zsharithmetic) ? arith_zsh | extra_mode | _vars->recorded_mode() : 0));
	evaluate_into(resolved, *_vars, mode, out, format);
	const arithmetic_result& r = out;
	if (!r.ok) {
		// bash: what expands to nothing is 0 - `$(( ))`, `${a[$i]}` with no `i` -
		// and `a[]` is refused. Asked here, where a blank has failed already.
		if (!text.empty() && _options.on(zsh_opt::opt::basharrays) &&
		    resolved.find_first_not_of(" \t\n") == std::string_view::npos) {
			out = {};
			return expansion_status::ok;
		}
		// A refused assignment - `readonly x; echo $((x=1))` - is a variable
		// assignment error rather than a malformed expression, and POSIX makes it
		// fatal to a non-interactive shell. shell_state has already named the
		// variable, the way dash does, so there is nothing to add here.
		// So is a math function the shell is leaving from (#444), reported there.
		if (r.assignment_refused) {
			_fatal_error = true;
			_zsh_error = _options.on(zsh_opt::opt::zshdiagnostics);
			return expansion_status::expansion_error;
		}
		// EVERY other refusal is an expansion error too, and this is the line #39
		// named: it turned all of them into unsupported_construct, which nothing
		// treats as fatal, so `echo $((1/0))` and `echo $((--))` reached the command
		// line as an empty field at status zero. The evaluator had already refused
		// both; the report was thrown away above it.
		//
		// unsupported_construct now means only what it says - a construct lesh has
		// not built - and the one such case here is the branch above, where there is
		// no mutable state to evaluate against.
		report_arithmetic(r, resolved);
		return expansion_status::expansion_error;
	}
	// POSIX applies `set -u` inside arithmetic too, so `$((x))` on an unset x is an
	// error rather than zero. dash does NOT do this and fails option-p.tst's
	// 'nounset on: unset variable $((foo))'; divergence in lesh's favour, recorded
	// rather than copied.
	if (!r.unset_name.empty() && report_unset(r.unset_name, true))
		return expansion_status::parameter_unset;
	return expansion_status::ok;
}

expansion_status expander::evaluate_arithmetic(std::string_view text, int64_t& value,
                                               bool blank_is_zero, arith_modes extra_mode) noexcept {
	arithmetic_result r;
	const expansion_status s = evaluate_arithmetic(text, r, blank_is_zero, extra_mode);
	if (s == expansion_status::ok)
		value = r.value;
	return s;
}

// Whether reading a slice's bound can neither fail nor change anything: `n`,
// ` -2`, `n-1`. Asked in the bash preset alone, where names are ASCII.
static bool plain_bound(std::string_view text) noexcept {
	for (const char c : text)
		if (!shell_name::is_ascii_rest(c) && c != '-' && c != ' ')
			return false;
	return !text.empty() && text.back() != '-' && text.back() != ' ';
}

[[gnu::always_inline]] inline expansion_status expander::evaluate_substring(
	std::string_view offset, std::string_view length, bool has_length, std::string_view name,
	std::string_view subscripts, substring_bounds& out) noexcept {
	out.has_length = has_length;
	const bool plain = plain_integer(offset, out.offset);
	if (!plain) {
		if (_options.on(zsh_opt::opt::basharrays) && !plain_bound(offset) && !name.empty()) [[unlikely]]
			return bash_substring(offset, length, name, subscripts, out);
		const expansion_status s = evaluate_arithmetic(offset, out.offset, true);
		if (s != expansion_status::ok)
			return s;
	}
	if (!has_length)
		return expansion_status::ok;
	if (!plain_integer(length, out.length)) {
		if (_options.on(zsh_opt::opt::basharrays) && !plain_bound(length) && !name.empty()) [[unlikely]]
			return bash_substring(offset, length, name, subscripts, out);
		const expansion_status s = evaluate_arithmetic(length, out.length, true);
		if (s != expansion_status::ok)
			return s;
	}
	// A list takes no length below 0 in bash.
	if (out.length < 0 && _options.on(zsh_opt::opt::basharrays) && !name.empty()) [[unlikely]]
		return bash_substring(offset, length, name, subscripts, out);
	return expansion_status::ok;
}

// bash reads no operand it has no use for: neither of a parameter that is unset,
// nor the length when the offset is outside the value. A length below 0 is an
// error for a list.
expansion_status expander::bash_substring(std::string_view offset, std::string_view length,
                                          std::string_view name, std::string_view subscripts,
                                          substring_bounds& out) noexcept {
	const bool arguments = name == "@" || name == "*";
	const bool whole = subscripts == "[@]" || subscripts == "[*]";
	parameter_value v;
	bool list = arguments;
	bool there = arguments;
	int64_t size = 0;   // what a negative offset counts back from
	int64_t limit = 0;  // the last offset that is not outside
	if (arguments) {
		limit = size = static_cast<int64_t>(_params.positional_count()) + 1;
	} else if (is_assignable_name(name) && _params.lookup_value(name, v)) {
		list = whole && v.is_array;
		if (v.is_hash()) {
			limit = v.elements.count;
			size = limit + 1;
		} else if (v.is_array) {
			size = v.shape == array_shape::gapped ? static_cast<int64_t>(_params.lookup_indices(name).end())
			                                      : int64_t{v.elements.count};
			limit = size - 1;
		}
		there = !whole || !v.is_array || v.elements.count != 0;
	} else {
		bool is_array = false;
		there = subscripts.empty() && lookup_parameter(name, v.scalar, is_array);
	}
	constexpr int64_t kOutside = INT64_MAX;
	if (!there) {
		out = {.offset = kOutside};
		return expansion_status::ok;
	}
	if (const expansion_status s = evaluate_arithmetic(offset, out.offset, true); s != expansion_status::ok)
		return s;
	if (!out.has_length)
		return expansion_status::ok;
	if (list || (!v.is_array && (subscripts.empty() || whole))) {
		if (!list)
			limit = size = static_cast<int64_t>(grapheme::characters(v.scalar));
		const int64_t at = out.offset < 0 ? out.offset + size : out.offset;
		if (at < 0 || at > limit) {
			out = {.offset = kOutside};
			return expansion_status::ok;
		}
	}
	if (const expansion_status s = evaluate_arithmetic(length, out.length, true); s != expansion_status::ok)
		return s;
	if (list && out.length < 0) {
		report("%lld: substring expression < 0", static_cast<long long>(out.length));
		_fatal_error = true;
		return expansion_status::expansion_error;
	}
	return expansion_status::ok;
}

// zsh's words, which say which two positions crossed: `${x:4:-3}` on `abcdef` is
// "substring expression: 3 < 4". bash's "-3: substring expression < 0" names
// only the operand.
void expander::report_substring_order(int64_t end, int64_t start) noexcept {
	// zsh's error, status 1 there (#372).
	if (_options.on(zsh_opt::opt::zshdiagnostics)) {
		report_zsh({}, "substring expression: %lld < %lld", static_cast<long long>(end),
		           static_cast<long long>(start));
		_zsh_error = true;
	} else {
		_arithmetic_error = true;
		report("substring expression: %lld < %lld", static_cast<long long>(end),
		       static_cast<long long>(start));
	}
	_fatal_error = true;
}

// zsh 5.9's rules, measured against bash 5.3 where they part:
//   - a negative offset counts from the end and is CLAMPED to the start
//     (`${x: -10}` is all of x; bash substitutes nothing);
//   - a negative length counts from the end too, and an end before the offset is
//     an error, the offset not clamped first (`${x:10:-1}` on six characters is
//     "5 < 10" in zsh; bash substitutes nothing).
bool expander::slice_characters(std::string_view value, const substring_bounds& b,
                                std::string_view& out) noexcept {
	if (b.offset >= 0 && (!b.has_length || b.length >= 0)) {
		// Counted from the front only, so the length of the whole value is never
		// needed - and on ASCII, never decoded.
		const size_t start =
			grapheme::advance_characters(value, 0, static_cast<size_t>(b.offset));
		const size_t end =
			b.has_length ? grapheme::advance_characters(value, start,
			                                            static_cast<size_t>(b.length))
			             : value.size();
		out = value.substr(start, end - start);
		return true;
	}
	const auto n = static_cast<int64_t>(grapheme::characters(value));
	int64_t first = b.offset;
	if (first + n < 0 && first < 0 && _options.on(zsh_opt::opt::basharrays)) {
		out = {};  // zsh and ksh start at the first character
		return true;
	}
	if (first < 0)
		first = first + n < 0 ? 0 : first + n;
	int64_t last = n;
	if (b.has_length) {
		if (b.length >= 0) {
			last = b.length > n - first ? n : first + b.length;
		} else {
			last = n + b.length;
			if (last < first) {
				report_substring_order(last, first);
				return false;
			}
		}
	}
	if (first >= last) {
		out = {};
		return true;
	}
	const size_t start = grapheme::advance_characters(value, 0, static_cast<size_t>(first));
	const size_t end =
		grapheme::advance_characters(value, start, static_cast<size_t>(last - first));
	out = value.substr(start, end - start);
	return true;
}

// The run of a list of `n` elements a slice selects (#348), [first, last) and
// 0-based: zsh's rules, which slice_characters follows - a negative offset
// counts from the end and clamps to the start, a negative length counts from
// the end and is an error when it ends before the offset.
// bash's slice of a whole Array (#349): the offset is an index, the length how
// many set elements to take from there. An offset before the start takes none.
bool expander::slice_by_index(const array_indices& gapped, uint32_t n, const substring_bounds& b,
                              uint32_t& first, uint32_t& last) noexcept {
	if (b.has_length && b.length < 0) {
		report("%lld: substring expression < 0", static_cast<long long>(b.length));
		_fatal_error = true;
		return false;
	}
	const int64_t from = b.offset >= 0 ? b.offset
	                                   : zsh_opt::index_named(b.offset == INT64_MIN ? -INT64_MAX : b.offset,
	                                                          gapped.count != 0 ? gapped.end() : n);
	first = last = 0;
	if (from < 0)
		return true;
	first = gapped.count != 0 ? gapped.position(from) : static_cast<uint32_t>(std::min<int64_t>(from, n));
	last = b.has_length && b.length < int64_t{n} - first ? first + static_cast<uint32_t>(b.length) : n;
	return true;
}

bool expander::slice_elements(uint32_t n, const substring_bounds& b, uint32_t& first,
                              uint32_t& last) noexcept {
	const auto size = static_cast<int64_t>(n);
	int64_t start = b.offset;
	if (start < 0)
		start = start + size < 0 ? 0 : start + size;
	int64_t end = size;
	if (b.has_length) {
		if (b.length >= 0) {
			end = start >= size || b.length > size - start ? size : start + b.length;
		} else {
			end = size + b.length;
			if (end < start) {
				report_substring_order(end, start);
				return false;
			}
		}
	}
	if (start > size)
		start = size;
	if (end < start)
		end = start;
	first = static_cast<uint32_t>(start);
	last = static_cast<uint32_t>(end);
	return true;
}

// The list `${@:...}` slices is the positional parameters, with `$0` in front of
// them only when the offset is ZERO - in zsh and bash alike, so `${@:0:2}` is `$0
// $1` while `${@: -2}` counts back from the last argument and never reaches `$0`.
// The bounds otherwise follow slice_characters, zsh's rules: a negative offset
// clamps, a negative length counts from the end.
bool expander::slice_arguments(const substring_bounds& b, size_t& first,
                               size_t& last) noexcept {
	const auto count = static_cast<int64_t>(_params.positional_count());
	// bash counts back from the end over `$0` too, and takes nothing from
	// before it.
	const bool from_end = b.offset < 0 && _options.on(zsh_opt::opt::basharrays);
	if (from_end && count + 1 + b.offset < 0) {
		first = last = 1;
		return true;
	}
	const int64_t base = b.offset == 0 || from_end ? 0 : 1;
	const int64_t size = base == 0 ? count + 1 : count;
	int64_t start = 0;
	if (from_end)
		start = count + 1 + b.offset;
	else if (b.offset > 0)
		start = b.offset - 1;
	else if (b.offset < 0)
		start = count + b.offset < 0 ? 0 : count + b.offset;
	int64_t end = size;
	if (b.has_length) {
		if (b.length >= 0) {
			end = b.length > size - start ? size : start + b.length;
		} else {
			end = size + b.length;
			if (end < start) {
				report_substring_order(end, start);
				return false;
			}
		}
	}
	if (start > size)
		start = size;
	if (end < start)
		end = start;
	first = static_cast<size_t>(base + start);
	last = static_cast<size_t>(base + end);
	return true;
}

// The positional parameters one at a time, laid out exactly as `$@` and `$*` are
// in expand_text: a field each in "${@...}", joined by IFS's first character
// where there is one value to make (`x=${@...}`, `x="${@...}"`), and split
// unquoted, and glob-eligible unquoted as any value is (#213, #245). "${@...}"
// with no parameters is no field at all, as "$@" is.
std::optional<char> expander::value_joiner(bool at) const noexcept {
	if (at && _options.on(zsh_opt::opt::basharrays))
		return ' ';
	const std::string_view ifs = _params.ifs();
	return ifs.empty() ? std::nullopt : std::optional{ifs[0]};
}

template <class Each>
void expander::each_argument(std::optional<char> joiner, expand_context ctx, tl::arena_array<std::string_view>& out,
                             bool& nothing, Each&& each) noexcept {
	const size_t count = _params.positional_count();
	if (ctx.double_quoted && ctx.fields && count == 0) {
		nothing = true;
		saw_empty_at();
		return;
	}
	// A value, so quoted it is DATA: `"${@#q}"*` must not let the parameter's own
	// `*` wildcard beside the live one (#273 B-10).
	const auto into_field = [this, ctx](std::string_view piece) { append_value(piece, ctx); };
	const bool split = _options.on(zsh_opt::opt::shwordsplit);
	const auto into_split = [&](std::string_view piece) {
		append_unquoted(piece, ctx, split, out, false);
	};
	for (size_t i = 1; i <= count; ++i) {
		std::string_view arg;
		if (!_params.positional_at(i, arg))
			continue;
		if (ctx.double_quoted && ctx.fields) {
			if (i > 1)
				finish_field(out);  // one field each
			each(arg, into_field);
		} else if (!ctx.split) {
			if (i > 1 && joiner)
				append_value(std::string_view(&*joiner, 1), ctx);
			each(arg, into_field);
		} else {
			if (i > 1) {
				if (split)
					next_split_element(out);
				else
					finish_field(out);
			}
			each(arg, into_split);
		}
	}
	if (ctx.split && !(ctx.double_quoted && ctx.fields))
		end_split();
	if (!ctx.split && !(ctx.double_quoted && ctx.fields))
		_field_started = true;
}

namespace {

// A replacement with its escapes, for one match: `&` is `match`, `\\&` and
// `\\\\` are the second byte, and any other backslash stands.
template <class Put>
void put_replacement(std::string_view text, std::string_view match, const Put& put) {
	size_t from = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] == '&') {
			put(text.substr(from, i - from));
			put(match);
			from = i + 1;
		} else if (text[i] == '\\' && i + 1 < text.size() &&
		           (text[i + 1] == '&' || text[i + 1] == '\\')) {
			put(text.substr(from, i - from));
			from = ++i;
		}
	}
	put(text.substr(from));
}

} // namespace

expander::bash_replacement expander::expand_bash_replacement(std::string_view text) noexcept {
	const bool ampersand = _params.ampersand_is_match();
	if (!is_plain_text(text))
		text = expand_to_value(text, expand_context{
			.split = false,
			.fields = false,
			.quoted = ampersand ? expand_context::quoted_form::replacement
			                    : expand_context::quoted_form::plain});
	if (!ampersand || text.find_first_of("&\\") == std::string_view::npos)
		return {text, false};
	bool active = false;
	for (size_t i = 0; i < text.size() && !active; ++i) {
		active = text[i] == '&';
		if (text[i] == '\\')
			++i;
	}
	if (active)
		return {text, true};
	tl::arena_array<char> built{_pool, 64};
	put_replacement(text, {}, [&](std::string_view piece) {
		copy_bytes(built.extend(piece.size()), piece.data(), piece.size());
	});
	return {pin(std::string_view{built.data(), built.size()}), false};
}

std::string_view expander::substitute_captured(std::string_view value,
                                               const search_pattern& pattern, replace_kind kind,
                                               std::string_view replacement,
                                               expand_context ctx, bool ampersand) noexcept {
	tl::arena_array<char> built{_pool, 64};
	const auto put = [&](std::string_view piece) { put_replaced(built, piece); };
	character_count counted;
	// One match, published, and the replacement it makes.
	const auto replace = [&](size_t start, size_t end) {
		if (ampersand) {
			put_replacement(replacement, value.substr(start, end - start), put);
			return;
		}
		pattern_captures caps;
		if (_assign != nullptr && search_captures(pattern, value, start, end, caps)) {
			caps.match_begin = start;
			caps.match_end = end;
			publish_captures(*_assign, value, caps, _options.on(zsh_opt::opt::ksharrays) ? 0 : 1,
			                 &counted);
		}
		const bool outer_empty_at = _saw_empty_at;
		const uint8_t outer_other = _saw_other_content;
		put(expand_to_value(replacement, ctx));
		_saw_empty_at = outer_empty_at;
		_saw_other_content = outer_other;
	};
	const bool ascii = is_ascii_text(value);
	switch (kind) {
		case replace_kind::whole:
			if (matches_whole(pattern, value))
				replace(0, value.size());
			else
				put(value);
			break;
		case replace_kind::prefix: {
			const size_t n = match_longest_at(pattern, value, 0, ascii);
			if (n == no_match) {
				put(value);
				break;
			}
			replace(0, n);
			put(value.substr(n));
			break;
		}
		case replace_kind::suffix: {
			const size_t n = match_longest_suffix(pattern, value, ascii);
			if (n == no_match) {
				put(value);
				break;
			}
			put(value.substr(0, value.size() - n));
			replace(value.size() - n, value.size());
			break;
		}
		case replace_kind::first:
		case replace_kind::all: {
			size_t copied = 0;
			for (size_t at = 0;;) {
				const match_span m = find_longest(pattern, value, at, ascii);
				if (m.start == no_match || (m.start == value.size() && !value.empty()))
					break;
				if (m.start > copied)
					put(value.substr(copied, m.start - copied));
				replace(m.start, m.start + m.length);
				at = m.start + m.length;
				copied = at;
				if (kind == replace_kind::first || at >= value.size())
					break;
				if (m.length == 0)
					at += grapheme::character_length(value, at);
			}
			put(value.substr(copied));
			break;
		}
	}
	return pin(std::string_view{built.data(), built.size()});
}

[[gnu::noinline]] std::string_view expander::replace_pattern(std::string_view value,
                                                            std::string_view left,
                                                            std::string_view right,
                                                            bool global) noexcept {
	parsed_parameter anchors;
	parse_replacement(left.substr(0, 2), false, anchors);
	replace_kind kind = anchors.kind;
	if (left.starts_with('/'))
		kind = replace_kind::first;
	left.remove_prefix(kind == replace_kind::whole ? 2 : kind == replace_kind::first ? 0 : 1);
	if (global && kind == replace_kind::first)
		kind = replace_kind::all;
	const expand_context word{.split = false,
	                          .fields = false,
	                          .double_quoted = false,
	                          .mode = lex_mode::word_interior};
	expand_context pattern = word;
	pattern.pattern = true;
	pattern.literal_values = !_options.on(zsh_opt::opt::globsubst);
	const std::string_view pat = expand_to_value(left, pattern);
	char* const scratch =
		pat.find('\\') != std::string_view::npos ? _blocks.take(pat.size(), 1) : nullptr;
	const search_pattern search = prepare_search(
		pat, scratch,
		static_cast<uint8_t>(dialect_of(pat) |
		                     (_options.on(zsh_opt::opt::shglob) ? 0 : pattern_groups)));
	// A glob's modifier comes in the pattern's own form, `'${match\[1\]}'`.
	if (right.find('\\') != std::string_view::npos) {
		char* const plain = _blocks.take(right.size(), 1);
		size_t n = 0;
		for (size_t i = 0; i < right.size(); ++i) {
			if (right[i] == '\\' && i + 1 < right.size()) {
				if (right[i + 1] == '\\' || !is_pattern_syntax(right[i + 1]))
					plain[n++] = right[i];
				++i;
			}
			plain[n++] = right[i];
		}
		right = {plain, n};
	}
	return substitute_captured(value, search, kind, right, word, false);
}

// ${@#pat} and its kin (#244), out of line for the reason expand_replacement is:
// the trim on one parameter keeps the code it had. The pattern is expanded once,
// as ${x#pat}'s is, and shared by every parameter; what it expands is not content
// of the word, so "${@#$u}" with no parameters is still zero fields.
[[gnu::noinline]] expansion_status expander::expand_trim_arguments(
	char name, param_op op, std::string_view pattern, expand_context ctx,
	tl::arena_array<std::string_view>& out, bool& nothing) noexcept {
	const bool prefix = op == param_op::trim_prefix_short || op == param_op::trim_prefix_long;
	const bool longest = op == param_op::trim_prefix_long || op == param_op::trim_suffix_long;
	ctx.fields = ctx.fields && !(name == '*' && ctx.double_quoted);
	const bool outer_empty_at = _saw_empty_at;
	const uint8_t outer_other = _saw_other_content;
	const std::string_view pat = expand_to_value(
		pattern, expand_context{.split = false,
		                        .fields = false,
		                        .double_quoted = false,
		                        .pattern = true,
		                        .literal_values = !_options.on(zsh_opt::opt::globsubst),
		                        .mode = lex_mode::word_interior});
	_saw_empty_at = outer_empty_at;
	_saw_other_content = outer_other;
	each_argument(value_joiner(name == '@' && !ctx.double_quoted), ctx, out, nothing, [&](std::string_view arg, const auto& into) {
		const size_t n = trim_match(pat, arg, prefix, longest);
		if (n != no_match && n > 0)
			arg = prefix ? arg.substr(n) : arg.substr(0, arg.size() - n);
		into(arg);  // glob-eligible unquoted: each_argument marks it
	});
	return expansion_status::ok;
}

// ${x/pat/rep} (#240), all of it. Out of line, so that a word without one pays
// nothing for the code: measured, the same code inlined into expand_text cost
// every plain `${x}` about fifty instructions, unused.
//
// The pattern and the replacement are expanded once, first - expand_to_value
// borrows the expander, so nothing may be half-appended while it runs - and
// shared by every element of "$@". The pattern exactly as ${x#pat}'s. The
// replacement as the word of `${x=word}`: quote removal, no splitting of its own,
// and inside double quotes the reading `"${x-'q'}"` already has (zsh's: `'` is a
// byte there). `&` is an ordinary byte, as in zsh; bash 5.2+ reads it as the
// match.
[[gnu::noinline]] expansion_status expander::expand_replacement(
	std::string_view name, bool found, std::string_view value, std::string_view pattern,
	std::string_view replacement,
	replace_kind kind, expand_context ctx, tl::arena_array<std::string_view>& out,
	bool& nothing) noexcept {
	// What the two expansions see is theirs, not this word's: content in them must
	// not stop `"${@/a/b}"` with no parameters from being zero fields.
	//
	// Text with nothing to expand or remove IS its value, in both roles, and is
	// most of what scripts write - `${x//-/_}`, `${x/.txt/.md}` - so it skips the
	// lexer and the copy (measured: a third of a literal substitution's cost).
	const bool outer_empty_at = _saw_empty_at;
	const uint8_t outer_other = _saw_other_content;
	// Either word may assign the variable being substituted into; see pin_value.
	value = pin_value(value, is_plain_text(pattern) ? replacement : pattern);
	const std::string_view pat = is_plain_text(pattern)
		? pattern
		: expand_to_value(pattern, expand_context{.split = false,
		                                          .fields = false,
		                                          .double_quoted = false,
		                                          .pattern = true,
		                                          .literal_values = !_options.on(zsh_opt::opt::globsubst),
		                                          .mode = lex_mode::word_interior});
	if (pat.data() == pattern.data() && may_be_open(pat) &&
	    _options.on(zsh_opt::opt::zshexpansion) && is_unbalanced(pat)) [[unlikely]]
		refuse_pattern(pat);
	// bash's empty pattern matches only where it is anchored.
	if (pat.empty() && (kind == replace_kind::all || kind == replace_kind::first) &&
	    _options.on(zsh_opt::opt::basharrays)) [[unlikely]]
		replacement = {};
	expand_context word = brace_ctx(ctx);
	word.pattern = false;
	char* const scratch =
		pat.find('\\') != std::string_view::npos ? _blocks.take(pat.size(), 1) : nullptr;
	const search_pattern search = prepare_search(
		pat, scratch,
		static_cast<uint8_t>(dialect_of(pat) |
		                     (_options.on(zsh_opt::opt::shglob) ? 0 : pattern_groups)));
	// A pattern recording (#b) or (#m) expands its replacement per match.
	const bool captured = search.extended && [&] {
		const extended_pattern* x = extended_cached(search.text, search.dialect);
		if (x == nullptr)
			refuse_pattern(pat);
		return x != nullptr && x->wants_captures();
	}();
	bool ampersand = false;
	std::string_view with = replacement;
	if (!captured && _options.on(zsh_opt::opt::basharrays) &&
	    !(is_plain_text(replacement) && replacement.find('&') == std::string_view::npos)) {
		const bash_replacement bash = expand_bash_replacement(replacement);
		with = bash.text;
		ampersand = bash.active;
	} else if (!captured && !is_plain_text(replacement)) {
		with = expand_to_value(replacement, word);
	}
	_saw_empty_at = outer_empty_at;
	_saw_other_content = outer_other;
	// Each positional parameter on its own - except "${*/...}", which zsh joins
	// FIRST and substitutes into once, as lesh does for "${*#pat}" too; bash
	// joins after.
	const bool each = name == "@" || (name == "*" && (!ctx.double_quoted ||
	                                                  _options.on(zsh_opt::opt::basharrays)));
	if (each && name == "*" && ctx.double_quoted)
		ctx.fields = false;
	if (captured || ampersand) [[unlikely]] {
		if (each) {
			each_argument(value_joiner(name == "@" && !ctx.double_quoted), ctx, out, nothing, [&](std::string_view arg, const auto& into) {
				into(substitute_captured(arg, search, kind, with, word, ampersand));
			});
			return expansion_status::ok;
		}
		if (!found) {
			if (report_unset(name))
				return expansion_status::parameter_unset;
			if (_options.on(zsh_opt::opt::basharrays))
				return expansion_status::ok;
			value = {};
		}
		const std::string_view built =
			substitute_captured(value, search, kind, with, word, ampersand);
		if (ctx.split)
			append_unquoted(built, ctx, _options.on(zsh_opt::opt::shwordsplit), out);
		else
			append_value(built, ctx);
		return expansion_status::ok;
	}

	if (each) {
		each_argument(value_joiner(name == "@" && !ctx.double_quoted), ctx, out, nothing, [&](std::string_view arg, const auto& into) {
			substitute(arg, search, kind, with, into);
		});
		return expansion_status::ok;
	}

	// Unset is EMPTY, and substituted into: `${u/#/b}` is `b` in zsh and nothing
	// in bash.
	if (!found) {
		if (report_unset(name))
			return expansion_status::parameter_unset;
		if (_options.on(zsh_opt::opt::basharrays))
			return expansion_status::ok;
		value = {};
	}
	// A value like any other from here: split and glob-eligible unquoted, one
	// piece of data inside double quotes.
	if (ctx.split) {
		const bool split = _options.on(zsh_opt::opt::shwordsplit);
		substitute(value, search, kind, with, [&](std::string_view piece) {
			if (!tl::memory_limit::passed()) [[likely]]
				append_unquoted(piece, ctx, split, out, false);
		});
		end_split();
	} else {
		// Many short pieces come to any size, and `append` asks about large ones.
		substitute(value, search, kind, with, [&](std::string_view piece) {
			if (!tl::memory_limit::passed()) [[likely]]
				append_value(piece, ctx);
		});
	}
	if (tl::memory_limit::passed()) [[unlikely]] {
		too_large("expansion");
		return expansion_status::expansion_error;
	}
	return expansion_status::ok;
}

bool expander::expand_unnamed(std::string_view pbody, expand_context ctx,
                              tl::arena_array<std::string_view>& out, expansion_status& status,
                              bool& no_content) noexcept {
	// `${=x}`, `${~x}` and their doubles (#351); the inner expansion says
	// whether there was content.
	// `${=:-word}` has no name: the flagged path, as `${:-word}` below.
	size_t switches = 0;
	while (switches < pbody.size() && (pbody[switches] == '=' || pbody[switches] == '~'))
		++switches;
	if (switches != 0 && switches < pbody.size()) {
		if (pbody[switches] == ':' && zsh_bodies()) [[unlikely]]
			return expand_with_flags(flag_spec{}, pbody, ctx, out, status, no_content);
		const expansion_status switched = expand_switched(pbody, true, ctx, out);
		if (switched != expansion_status::ok)
			status = switched;
		no_content = true;
		return true;
	}
	if (_options.on(zsh_opt::opt::basharrays)) {
		// `${!!x}` and `${!#x}`: one prefix is all bash reads.
		if (pbody.size() > 2 && pbody[0] == '!' && (pbody[1] == '!' || pbody[1] == '#') &&
		    shell_name::starts(pbody, 2))
			return false;
		if (pbody.size() > 1 && pbody[0] == '!')
			return expand_indirect(pbody.substr(1), ctx, out, status, no_content);
		if (expand_transformed(pbody, ctx, out, status, no_content))
			return true;
	} else if (pbody == "!#") {
		status = expand_rebuilt({}, "!", {}, ctx, out);  // `$!` with nothing trimmed
		return true;
	}
	// bash's `${!a[@]}` and `${!a[*]}` (#348), under ksharrays - ksh's array
	// model, whose ksh93 has them too; zsh refuses them.
	if (pbody.size() > 4 && pbody[0] == '!' && _options.on(zsh_opt::opt::ksharrays))
		return expand_indices(pbody.substr(1), ctx, out, no_content);
	// zsh's own (#368): flags, `${+name}`, and a nested expansion of a name.
	// Neither is the sh, ksh or bash presets': there both stay a bad
	// substitution, as in dash and bash.
	const bool zsh_forms = zsh_bodies();
	if (pbody.size() > 2 && pbody[0] == '(' && zsh_forms)
		return expand_flagged(pbody, ctx, out, status, no_content);
	// zsh's `${:-word}` and its kin: no name, so unset - evaluated as a
	// flagged expansion with no flags.
	if (pbody.size() > 1 && pbody[0] == ':' && zsh_forms)
		return expand_with_flags(flag_spec{}, pbody, ctx, out, status, no_content);
	if (pbody.size() > 1 && pbody[0] == '+') {
		if (!expand_is_set(pbody.substr(1)))
			return false;
		if (_fatal_error)
			status = expansion_status::expansion_error;
		return true;
	}
	// Nested (#368, #372): `${${x}...}`, `${$(cmd)...}`, `${"$(cmd)"...}`, and
	// a count of one or of a modified name, `${#${x}}` and `${#x:h}`. The
	// flagged evaluation with no flags reads the inner level as words and
	// applies the rest to them, and refuses what zsh refuses - a name after
	// the inner level. An unbraced `${$x}` never gets there.
	if (pbody.size() > 2 && zsh_forms &&
	    ((pbody[0] == '$' && (pbody[1] == '{' || pbody[1] == '(')) || pbody[0] == '"' ||
	     pbody[0] == '#'))
		return expand_with_flags(flag_spec{}, pbody, ctx, out, status, no_content);
	// A name, its subscripts, and one of zsh's operators no name-first parse
	// takes: `::=`, `:|`, `:*`, `:^`, `:^^` (see parse_parameter).
	if (zsh_forms && !pbody.empty()) {
		const size_t n = parameter_name_length(pbody);
		size_t at = n;
		if (n != 0 && at < pbody.size() && pbody[at] == '[')
			at = subscript_run(pbody, at, false);
		if (n != 0 && at != std::string_view::npos && at + 1 < pbody.size() && pbody[at] == ':')
			return expand_with_flags(flag_spec{}, pbody, ctx, out, status, no_content);
	}
	return false;
}

// `${+spec}` (#368): `1` when the parameter - or the element a subscript
// selects - is set, `0` when not. False when `spec` is neither a parameter's
// name nor a variable with subscripts, which stays a bad substitution, as is a
// parameter named by a sign, `${+@}`.
bool expander::expand_is_set(std::string_view spec) noexcept {
	const size_t n = parameter_name_length(spec);
	// `$+@` and its like are no test.
	if (n == 0 || !shell_name::goes_on(spec))
		return false;
	const std::string_view name = spec.substr(0, n);
	bool set = false;
	if (n == spec.size()) {
		std::string_view ignored;
		bool is_array = false;
		set = lookup_parameter(name, ignored, is_array);
	} else {
		if (!is_assignable_name(name) || subscript_run(spec, n, false) != spec.size())
			return false;
		selection sel;
		if (select_subscripts(name, spec.substr(n), false, sel) != expansion_status::ok)
			return true;  // reported, and fatal
		set = sel.found;
	}
	append(set ? std::string_view{"1"} : std::string_view{"0"});
	return true;
}

// `${(P)n}` at the start of `rest`, where it names a hash, or an array with a
// subscript after it: that name with what follows, else `rest` as it is.
std::string_view expander::through_nested_hash(std::string_view rest) noexcept {
	const size_t close = rest.find('}');
	if (close == std::string_view::npos)
		return rest;
	std::string_view name = rest.substr(2, close - 2);
	name.remove_prefix(3);
	const std::string_view after = rest.substr(close + 1);
	if (name.empty() || parameter_name_length(name) != name.size() ||
	    shell_name::goes_on(after))
		return rest;
	if (!indirect_target(name, name) || !is_assignable_name(name))
		return rest;
	parameter_value v;
	if (!_params.lookup_value(name, v) ||
	    !(v.is_hash() || (v.is_array && after.starts_with('['))))
		return rest;
	char* const text = _blocks.take(name.size() + after.size() + 1, 1);
	copy_bytes(text, name.data(), name.size());
	copy_bytes(text + name.size(), after.data(), after.size());
	return {text, name.size() + after.size()};
}

// The name `name`'s value names, for `${(P)name}` (#368): a variable, a
// variable with subscripts, or a positional or special parameter. Anything
// else - an empty value, `a b`, a subscript that would run code - is false,
// and zsh substitutes nothing for it. The subscripts are checked for `$` and
// a backquote because the target is expanded as if written in the source.
bool expander::indirect_target(std::string_view name, std::string_view& target) noexcept {
	if (name.empty())
		return false;
	std::string_view value;
	bool is_array = false;
	if (!lookup_parameter(name, value, is_array))
		return false;
	if (is_array) [[unlikely]] {
		// zsh names the first element's parameter, and refuses an Array of
		// more than one in a nested level.
		parameter_value v;
		if (!_params.lookup_value(name, v) || !v.is_array || v.is_hash() || v.elements.count == 0)
			return false;
		if (v.elements.count > 1 && _keep_elements) {
			fail("parameter name reference used with array");
			return false;
		}
		value = v.elements[0];
	} else {
		// The name as assigned: `typeset -u x=upper` still names `upper`.
		std::string_view raw;
		if (_params.assigned_value(name, raw))
			value = raw;
	}
	const size_t n = value.empty() ? 0 : parameter_name_length(value);
	if (n == 0)
		return false;
	if (n < value.size()) {
		if (!is_assignable_name(value.substr(0, n)) ||
		    subscript_run(value, n, false) != value.size() ||
		    value.find_first_of("$`") != std::string_view::npos)
			return false;
	}
	if (_params.leaves_to_read(value)) [[unlikely]] {
		_fatal_error = true;
		return false;
	}
	// Pinned: expanding the rebuilt text may write the variable that holds it.
	char* const copy = _blocks.take(value.size(), 1);
	copy_bytes(copy, value.data(), value.size());
	target = {copy, value.size()};
	return true;
}

expansion_status expander::expand_rebuilt(std::string_view prefix, std::string_view target,
                                          std::string_view rest, expand_context ctx,
                                          tl::arena_array<std::string_view>& out) noexcept {
	const size_t n = 3 + prefix.size() + target.size() + rest.size();
	char* const block = _blocks.take(n, 1);
	block[0] = '$';
	block[1] = '{';
	size_t w = 2;
	copy_bytes(block + w, prefix.data(), prefix.size());
	w += prefix.size();
	copy_bytes(block + w, target.data(), target.size());
	w += target.size();
	copy_bytes(block + w, rest.data(), rest.size());
	block[n - 1] = '}';
	return expand_text(std::string_view{block, n}, ctx, out);
}

// zsh's parameter expansion flags: `${(flags)rest}`.
//
// THE SHAPE. A flagged expansion is evaluated as zsh's "Rules" (zshexpn) lay
// it out, on a list of words and a bit saying whether the list is an Array:
// the value is fetched (subscripts and `(P)` included), joined if it sits in
// double quotes without `(@)`, put through its operator one word at a time,
// counted, joined and split again, transformed, and only then laid out as
// fields. Every step is a test of one field of flag_spec, so a flag is one
// field and one case in the parser, and its step sits where the Rules put it.
//
// A NESTED level is collected the same way: expand_to_list sets
// _keep_elements, under which every Array - a flagged level's words, a plain
// `${a}`, `$@` - is laid out one word per element and _list_is_array says
// whether it was one. The level above then decides what to join, as zsh's
// "flags are not propagated up" has it.
//
// None of this is reached by a plain `$x`, `${x}` or `${x#y}`: the parse sends
// only a body that opens with `(` here, and the two other forms that share the
// evaluation - an operator on a whole Array, `${:-word}` - arrive from paths
// that refused them before.

namespace {

constexpr char closing_delimiter(char open) noexcept {
	switch (open) {
		case '(': return ')';
		case '[': return ']';
		case '{': return '}';
		case '<': return '>';
		default: return open;
	}
}

char ascii_lower(char c) noexcept {
	return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

bool is_digit(char c) noexcept {
	return c >= '0' && c <= '9';
}

// zsh's `(n)` order: where both strings have a run of digits at the first
// difference, the runs compare as numbers, and equal numbers written
// differently leave it to the words themselves: `01` before `1`, but `0`
// before `00`. `signed_numbers` is `(-)`: a `-` before
// a run makes it negative. Byte order everywhere else, case-folded under (i).
// `by_number` says that numbers decided it.
int compare_numeric(std::string_view a, std::string_view b, bool fold,
                    bool signed_numbers, bool& by_number) noexcept {
	size_t i = 0;
	size_t j = 0;
	while (i < a.size() && j < b.size()) {
		const bool neg_a = signed_numbers && a[i] == '-' && i + 1 < a.size() && is_digit(a[i + 1]);
		const bool neg_b = signed_numbers && b[j] == '-' && j + 1 < b.size() && is_digit(b[j + 1]);
		if ((is_digit(a[i]) || neg_a) && (is_digit(b[j]) || neg_b)) {
			const size_t sa = i + (neg_a ? 1 : 0);
			const size_t sb = j + (neg_b ? 1 : 0);
			size_t ea = sa;
			while (ea < a.size() && is_digit(a[ea]))
				++ea;
			size_t eb = sb;
			while (eb < b.size() && is_digit(b[eb]))
				++eb;
			size_t za = sa;
			while (za + 1 < ea && a[za] == '0')
				++za;
			size_t zb = sb;
			while (zb + 1 < eb && b[zb] == '0')
				++zb;
			int magnitude = 0;
			if (ea - za != eb - zb)
				magnitude = ea - za < eb - zb ? -1 : 1;
			else
				magnitude = a.substr(za, ea - za).compare(b.substr(zb, eb - zb));
			if (magnitude > 0)
				magnitude = 1;
			else if (magnitude < 0)
				magnitude = -1;
			int order = 0;
			if (neg_a != neg_b)
				order = neg_a ? -1 : 1;
			else
				order = neg_a ? -magnitude : magnitude;
			by_number = true;
			if (order != 0)
				return order;
			by_number = false;
			if (za - sa != zb - sb) {
				// `0-14` and `00`: a negative number meets a digit, and is less.
				const std::string_view rest = ea - sa < eb - sb ? a.substr(ea) : b.substr(eb);
				by_number = signed_numbers && rest.size() > 1 && rest[0] == '-' && is_digit(rest[1]);
				return a.substr(sa).compare(b.substr(sb));
			}
			i = ea;
			j = eb;
			continue;
		}
		const char ca = fold ? ascii_lower(a[i]) : a[i];
		const char cb = fold ? ascii_lower(b[j]) : b[j];
		if (ca != cb)
			return static_cast<unsigned char>(ca) < static_cast<unsigned char>(cb) ? -1 : 1;
		++i;
		++j;
	}
	if (i < a.size())
		return 1;
	if (j < b.size())
		return -1;
	return 0;
}

int compare_folded(std::string_view a, std::string_view b) noexcept {
	const size_t n = a.size() < b.size() ? a.size() : b.size();
	for (size_t k = 0; k < n; ++k) {
		const char ca = ascii_lower(a[k]);
		const char cb = ascii_lower(b[k]);
		if (ca != cb)
			return static_cast<unsigned char>(ca) < static_cast<unsigned char>(cb) ? -1 : 1;
	}
	return a.size() == b.size() ? 0 : (a.size() < b.size() ? -1 : 1);
}

// The bytes the shell gives a meaning to, which `(q)` escapes. zsh's
// SPECCHARS, and `!` where it is a history expansion.
bool is_shell_special(char c) noexcept {
	return std::string_view{"#$^*()=|{}[]`<>?~;&\n\t \\'\""}.find(c) != std::string_view::npos ||
	       (c == '!' && zsh_opt::bang_is_special());
}

// The bytes that stand for themselves wherever they are.
constexpr auto kPlain = [] {
	std::array<bool, 256> plain{};
	for (unsigned c = 0x20; c < 0x7f; ++c)
		plain[c] = std::string_view{"#$^*()=|{}[]`<>?~;& \\'\"!"}.find(static_cast<char>(c)) == std::string_view::npos;
	return plain;
}();

// The same byte in its place in the word: a `=` or a `~` means something at
// the start, after a `=` or a `:` under magicequalsubst, and a `~` anywhere
// under extendedglob.
struct quoting_rules {
	bool magic_equal = false;
	bool extended_glob = false;
	[[nodiscard]] bool escapes(std::string_view w, size_t i) const noexcept {
		const char c = w[i];
		if (kPlain[static_cast<unsigned char>(c)]) [[likely]]
			return false;
		if (c != '=' && c != '~')
			return is_shell_special(c) || c == '\0';
		return i == 0 || (magic_equal && (w[i - 1] == '=' || w[i - 1] == ':')) ||
		       (c == '~' && extended_glob);
	}
};

bool is_printable(unsigned char c) noexcept {
	return c >= 0x20 && c != 0x7f;
}

}  // namespace

std::string_view expander::pin(std::string_view bytes) noexcept {
	char* const block = _blocks.take(bytes.empty() ? 1 : bytes.size(), 1);
	if (!bytes.empty())
		copy_bytes(block, bytes.data(), bytes.size());
	return {block, bytes.size()};
}

std::string_view expander::join_words(const word_list& words, std::string_view sep) noexcept {
	if (words.size() == 1)
		return words[0];
	size_t total = 0;
	for (const std::string_view w : words)
		total += w.size() + sep.size();
	if (total >= tl::memory_limit::kCounted && !tl::memory_limit::has_room(total)) [[unlikely]] {
		too_large("expansion");
		return {};
	}
	char* const block = _blocks.take(total == 0 ? 1 : total, 1);
	size_t at = 0;
	for (size_t i = 0; i < words.size(); ++i) {
		if (i > 0) {
			copy_bytes(block + at, sep.data(), sep.size());
			at += sep.size();
		}
		copy_bytes(block + at, words[i].data(), words[i].size());
		at += words[i].size();
	}
	return {block, at};
}

// One delimited argument of a flag, `at` on its opening delimiter and left
// past its closing one. Any byte delimits, and the four brackets pair. A
// string argument (`escapes`) with a `p` before it (`dollar_name`) has print's
// escapes read in it, or is a lone `$name`, that parameter's value; without `p`
// it is taken as it stands, as in zsh.
bool expander::flag_argument(std::string_view body, size_t& at, bool dollar_name, bool escapes,
                             std::string_view& arg) noexcept {
	if (at >= body.size())
		return false;
	if (static_cast<unsigned char>(body[at]) >= 0x80) [[unlikely]] {
		// A multibyte delimiter, `(r£5££X£)`: the same character closes it.
		const std::string_view open = body.substr(at, grapheme::character_length(body, at));
		const size_t end = body.find(open, at + open.size());
		if (end == std::string_view::npos)
			return false;
		arg = body.substr(at + open.size(), end - at - open.size());
		at = end + open.size();
	} else {
		const char close = closing_delimiter(body[at]);
		const size_t end = body.find(close, at + 1);
		if (end == std::string_view::npos)
			return false;
		arg = body.substr(at + 1, end - at - 1);
		at = end + 1;
	}
	if (!escapes || !dollar_name)
		return true;
	if (arg.size() > 1 && arg[0] == '$' &&
	    parameter_name_length(arg.substr(1)) == arg.size() - 1) {
		std::string_view value;
		bool is_array = false;
		if (!lookup_parameter(arg.substr(1), value, is_array))
			value = {};
		arg = pin(value);
		return true;
	}
	if (arg.find('\\') == std::string_view::npos)
		return true;
	char* const block = _blocks.take(arg.size(), 1);
	size_t n = 0;
	for (size_t i = 0; i < arg.size();) {
		const syntax::ansi_c_step step = decode_escape(arg, i);
		if (step.truncates)
			break;
		for (uint8_t k = 0; k < step.count; ++k)
			block[n++] = static_cast<char>(step.bytes[k]);
		i += step.consumed;
	}
	arg = {block, n};
	return true;
}

// One step of `$'...'`, as this preset reads it. `truncates` is left on only
// where the string ends at a NUL.
syntax::ansi_c_step expander::decode_escape(std::string_view body, size_t at) const noexcept {
	if (!zsh_expansion())
		return syntax::decode_ansi_c_escape(body, at);
	syntax::ansi_c_step step = syntax::decode_zsh_escape(body, at);
	if (step.truncates && !(_vars != nullptr && _vars->strings_end_at_nul())) {
		nul_in_values = true;
		step.truncates = false;
	}
	return step;
}

// Reads the flags of `${(flags)...}` into `f`, leaving `at` on the closing
// parenthesis. False for a letter zsh does not have, or an argument that does
// not close - a bad substitution.
bool expander::parse_parameter_flags(std::string_view body, flag_spec& f, size_t& at) noexcept {
	bool print_escapes = false;  // p
	bool pattern_arguments = false;  // ~; only (j)'s is built
	// zsh's: nothing is 0, and a minus sign is dropped.
	const auto arithmetic = [&](std::string_view expr, int64_t& value) {
		if (evaluate_arithmetic(expr, value, true, arith_blank_zero) != expansion_status::ok)
			return false;
		if (value < 0)
			value = value == INT64_MIN ? INT64_MAX : -value;
		return true;
	};
	at = 1;
	while (at < body.size() && body[at] != ')') {
		const char c = body[at++];
		switch (c) {
			case 'P': f.indirect = true; break;
			case '@': f.at = true; break;
			case 'A': f.array = static_cast<uint8_t>(f.array + 1); break;
			case 't': f.type = true; break;
			case 'k': f.keys = true; break;
			case 'v': f.values = true; break;
			case 'M': f.match = true; break;
			case 'B': f.begin = true; break;
			case 'E': f.end = true; break;
			case 'N': f.length = true; break;
			case 'R': f.rest = true; break;
			case 'S': f.substring = true; break;
			case 'X': f.report_errors = true; break;
			case 'c': f.count_chars = true; break;
			case 'w': f.count_words = true; break;
			case 'W': f.count_empty_words = true; break;
			case '#': f.char_eval = true; break;
			case 'L': case 'U': case 'C': f.case_mode = c; break;
			case '%': f.percent = static_cast<uint8_t>(f.percent + 1); break;
			case 'q':
				if (const bool styled = at < body.size() && (body[at] == '-' || body[at] == '+');
				    f.quote == 4 || f.pattern_quote ||
				    (styled ? f.quoting != 0 : f.quote_style == '-')) {
					--at;
					return false;
				} else if (styled) {
					f.quote_style = body[at++];
					f.quote = 1;
				} else if (f.quote_style != 0) {
					f.quote_style = '\'';
				} else {
					++f.quote;
				}
				++f.quoting;
				break;
			case 'Q': --f.quoting; break;
			case 'b':
				if (f.quoting != 0 || f.quote != 0) {
					--at;
					return false;
				}
				f.pattern_quote = true;
				f.quoting = 1;
				break;
			case 'D': f.directories = true; break;
			case 'V': f.visible = true; break;
			case 'u': f.unique = true; break;
			case 'o': f.sort = true; break;
			case 'O': f.sort = true; f.sort_descending = true; break;
			case 'a': f.sort = true; f.sort_index = true; break;
			case 'i': f.sort = true; f.sort_fold = true; break;
			case 'n': f.sort = true; f.sort_numeric = true; break;
			case '-': f.sort = true; f.sort_numeric = true; f.sort_signed = true; break;
			case 'e': f.eval = true; break;
			case '*': f.extended_glob = true; break;
			case 'm': break;  // widths: every character is one wide here
			case 'p': print_escapes = true; break;
			case '~': pattern_arguments = !pattern_arguments; break;
			case 'z': f.lex = true; break;
			case 'f': f.has_split = true; f.split = "\n"; break;
			case 'F': f.has_join = true; f.join = "\n"; break;
			case '0': f.has_split = true; f.split = std::string_view{"\0", 1}; break;
			case 'j':
				if (!flag_argument(body, at, print_escapes, true, f.join))
					return false;
				f.has_join = true;
				f.join_is_pattern = pattern_arguments;
				break;
			case 's':
				if (!flag_argument(body, at, print_escapes, true, f.split))
					return false;
				f.has_split = true;
				break;
			case 'g':
				if (!flag_argument(body, at, false, false, f.escape_options))
					return false;
				f.escapes = true;
				break;
			case 'Z': {
				std::string_view options;
				if (!flag_argument(body, at, false, false, options))
					return false;
				f.lex = true;
				for (size_t k = 0; k < options.size(); ++k) {
					const char o = options[k];
					if (o == 'c') {
						f.lex_keep_comments = true;
					} else if (o == 'C') {
						f.lex_strip_comments = true;
					} else if (o == 'n') {
						f.lex_newline_blank = true;
					} else {
						at = static_cast<size_t>(options.data() - body.data()) + k;
						return false;
					}
				}
				break;
			}
			case '_': {
				std::string_view reserved;
				if (!flag_argument(body, at, false, false, reserved) || !reserved.empty())
					return false;
				break;
			}
			case 'I': {
				std::string_view expr;
				if (!flag_argument(body, at, false, false, expr) || !arithmetic(expr, f.nth))
					return false;
				break;
			}
			case 'l':
			case 'r': {
				flag_spec::pad& p = c == 'l' ? f.left : f.right;
				if (at >= body.size())
					return false;
				const std::string_view open = body.substr(at, grapheme::character_length(body, at));
				const auto opens = [&] { return body.substr(at, open.size()) == open; };
				std::string_view expr;
				if (!flag_argument(body, at, false, false, expr) || !arithmetic(expr, p.width))
					return false;
				p.on = p.width != 0;
				p.fill = {};
				p.has_first = false;
				if (at < body.size() && opens()) {
					if (!flag_argument(body, at, print_escapes, true, p.fill))
						return false;
					if (p.fill.empty())
						p.fill = pin(_params.ifs().substr(0, 1));
					if (at < body.size() && opens()) {
						if (!flag_argument(body, at, print_escapes, true, p.first))
							return false;
						if (p.first.empty())
							p.first = pin(_params.ifs().substr(0, 1));
						p.has_first = true;
					}
				}
				break;
			}
			default:
				--at;  // the letter itself, for the message
				return false;
		}
	}
	// `(qQ)` does nothing.
	if (f.quoting <= 0) {
		f.quote = 0;
		f.pattern_quote = false;
	}
	return at < body.size();
}

// The words a nested level gives, laid out as the Rules want them: each Array
// element one word, a scalar one word, an empty Array none. `ctx` is the
// level's own - double quotes join an Array without `(@)` there, as they
// would at the top - and unquoted, what an unquoted expansion splits still
// splits: a command substitution, and a parameter under shwordsplit.
expansion_status expander::expand_to_list(std::string_view text, expand_context ctx,
                                          word_list& words, bool& is_array) noexcept {
	tl::arena_array<char>* const outer_current = _current;
	const bool outer_started = _field_started;
	const bool outer_globbable = _field_globbable;
	tl::arena_array<char>* const outer_pattern = _pattern;
	tl::arena_array<std::string_view>* const outer_pattern_fields = _pattern_fields;
	const bool outer_escaped = _field_escaped;
	const split_run outer_run = _run;
	const bool outer_run_closed = _run_closed_a_field;
	const bool outer_empty_at = _saw_empty_at;
	const uint8_t outer_other = _saw_other_content;
	const bool outer_keep = _keep_elements;
	const bool outer_is_array = _list_is_array;

	tl::arena_array<char> accumulator{_pool, 64};
	_current = &accumulator;
	_field_started = false;
	_field_globbable = false;
	_pattern = nullptr;
	_pattern_fields = nullptr;
	_field_escaped = false;
	_run = split_run::none;
	_run_closed_a_field = false;
	_saw_empty_at = false;
	_saw_other_content = 0;
	_keep_elements = true;
	_list_is_array = false;

	ctx.aside = true;
	ctx.fields = true;
	ctx.split = !ctx.double_quoted;
	ctx.pattern = false;
	ctx.literal_values = false;
	ctx.quoted = expand_context::quoted_form::plain;
	const size_t before = words.size();
	const expansion_status status = expand_text(text, ctx, words);
	if (_field_started)
		finish_field(words, true);
	else if (words.size() == before && !_saw_empty_at)
		words.push(std::string_view{});
	is_array = _list_is_array || words.size() - before != 1;

	_current = outer_current;
	_field_started = outer_started;
	_field_globbable = outer_globbable;
	_pattern = outer_pattern;
	_pattern_fields = outer_pattern_fields;
	_field_escaped = outer_escaped;
	_run = outer_run;
	_run_closed_a_field = outer_run_closed;
	_saw_empty_at = outer_empty_at;
	_saw_other_content = outer_other;
	_keep_elements = outer_keep;
	_list_is_array = outer_is_array;
	return status;
}

// A parameter's value as words, copied out of the table: expanding an
// operator's word may assign the parameter. `as_fields` is a `[@]`.
bool expander::fetch_parameter(std::string_view name, std::string_view subscripts,
                               bool double_quoted, word_list& words, bool& is_array,
                               bool& found, bool& as_fields, expansion_status& status,
                               hash_half half) noexcept {
	// A hash's entries as `(k)`, `(v)` or `(kv)` asked (#365).
	const auto entries = [&](const array_view& keys, const array_view& values, uint32_t first,
	                         uint32_t last) {
		for (uint32_t i = first; i < last; ++i) {
			if (half != hash_half::values)
				words.push(pin(keys[i]));
			if (half != hash_half::keys)
				words.push(pin(values[i]));
		}
	};
	is_array = false;
	found = false;
	as_fields = false;
	if (name.empty())
		return true;
	if (name == "@" || name == "*") {
		found = true;
		is_array = true;
		as_fields = name == "@";
		const size_t count = _params.positional_count();
		for (size_t i = 1; i <= count; ++i) {
			std::string_view arg;
			if (_params.positional_at(i, arg))
				words.push(pin(arg));
		}
		return true;
	}
	if (!subscripts.empty()) {
		// `${(v)a[(i)x]}` of an Array is the element, which may start a range too.
		const bool outer_index_is_value = _index_is_value;
		parameter_value whole;
		_index_is_value = half == hash_half::values && _params.lookup_value(name, whole) && whole.is_array;
		selection sel;
		const expansion_status selected = select_subscripts(name, subscripts, double_quoted, sel);
		_index_is_value = outer_index_is_value;
		if (selected != expansion_status::ok) {
			status = selected;
			return false;
		}
		// `(k)` makes a side of a range on an Array an index, which starts none.
		if (half == hash_half::keys && sel.picked == nullptr && sel.from_array &&
		    unnested(subscripts.substr(1), ',', true) != std::string_view::npos) [[unlikely]] {
			fail("invalid subscript");
			status = expansion_status::expansion_error;
			return false;
		}
		found = sel.found;
		if (!sel.found) {
			is_array = sel.no_range;
			if (sel.one_empty)
				words.push(std::string_view{});
			return true;
		}
		if (sel.picked != nullptr && half != hash_half::natural) [[unlikely]] {
			as_fields = sel.as_fields;
			if (sel.is_array) {
				is_array = true;
				entries(sel.picked->keys, sel.picked->values, sel.first, sel.last);
			} else {
				if (half == hash_half::both && sel.picked->looked_up)
					half = hash_half::values;
				is_array = half == hash_half::both;
				if (half != hash_half::values)
					words.push(pin(sel.picked->key));
				if (half != hash_half::keys)
					words.push(pin(sel.picked->value));
			}
			return true;
		}
		if (sel.is_array) {
			is_array = true;
			as_fields = sel.as_fields;
			for (uint32_t i = sel.first; i < sel.last; ++i)
				words.push(pin(sel.elements[i]));
		} else {
			words.push(pin(sel.scalar));
		}
		return true;
	}
	if (is_assignable_name(name)) {
		parameter_value v;
		if (!_params.lookup_value(name, v))
			return true;
		found = true;
		if (v.is_hash() && _options.on(zsh_opt::opt::ksharrays)) [[unlikely]] {
			words.push(v.elements.count != 0 ? pin(v.elements[0]) : std::string_view{});
		} else if (v.is_hash() && half != hash_half::natural && half != hash_half::values) [[unlikely]] {
			is_array = true;
			entries(keys_of(name, v), v.elements, 0, v.elements.count);
		} else if (v.is_array && _options.on(zsh_opt::opt::ksharrays)) [[unlikely]] {
			// Its first element, as it is without flags.
			found = v.elements.count != 0 &&
			        (v.shape != array_shape::gapped || _params.lookup_indices(name).at[0] == 0);
			if (found)
				words.push(pin(v.elements[0]));
		} else if (v.is_array) {
			is_array = true;
			for (uint32_t i = 0; i < v.elements.count; ++i)
				words.push(pin(v.elements[i]));
		} else {
			words.push(pin(v.scalar));
		}
		return true;
	}
	std::string_view value;
	bool array = false;
	found = lookup_parameter(name, value, array);
	if (found)
		words.push(pin(value));
	return true;
}

bool expander::left_to_read(std::string_view name, expansion_status& status) noexcept {
	if (!_params.leaves_to_read(name))
		return false;
	_fatal_error = true;
	status = expansion_status::expansion_error;
	return true;
}

// zsh's `bad pattern: #a`, the error abort of `${x#pat}`, `case` and the
// others. The other presets match nothing with one, as they did.
void expander::refuse_pattern(std::string_view pattern) noexcept {
	if (pattern.data() == _search_text || _fatal_error ||
	    !_options.on(zsh_opt::opt::zshdiagnostics))
		return;
	if (_grouped && pattern.size() > 2)
		pattern = pattern.substr(1, pattern.size() - 2);
	_refused = true;
	// Written without the escapes a quoted byte has.
	char* const plain = _blocks.take(pattern.size() + 1, 1);
	fail("bad pattern: %.*s", static_cast<int>(remove_pattern_escapes(pattern, plain)), plain);
}

void expander::check_pattern(std::string_view pattern, uint8_t dialect) noexcept {
	if (needs_extended(pattern, dialect) && extended_cached(pattern, dialect) == nullptr)
		refuse_pattern(pattern);
}

bool expander::pmatch_dialect(std::string_view pattern, std::string_view text,
                              uint8_t dialect) noexcept {
	pattern_captures caps;
	const bool matched = pattern_match_dialect(pattern, text, false, dialect, &caps);
	if (!matched)
		check_pattern(pattern, dialect);
	if (matched && caps.wanted() && _assign != nullptr)
		publish_captures(*_assign, text, caps, _options.on(zsh_opt::opt::ksharrays) ? 0 : 1);
	return matched;
}

size_t expander::trim_match_dialect(std::string_view pattern, std::string_view text, bool prefix,
                                    bool longest, uint8_t dialect) noexcept {
	// bash's nocasematch says nothing of a trim.
	dialect &= static_cast<uint8_t>(~pattern_nocase);
	pattern_captures caps;
	const size_t n = match_affix_dialect(pattern, text, prefix, longest, dialect, &caps);
	if (n == no_match)
		check_pattern(pattern, dialect);
	if (n != no_match && caps.wanted() && _assign != nullptr)
		publish_captures(*_assign, text, caps, _options.on(zsh_opt::opt::ksharrays) ? 0 : 1);
	return n;
}

const extended_pattern* expander::searching(std::string_view pattern,
                                            extended_pattern::taking& long_end) noexcept {
	uint8_t dialect = dialect_of(pattern);
	if (!_options.on(zsh_opt::opt::shglob))
		dialect |= pattern_groups;
	else if (pattern.find('(') != std::string_view::npos)
		return nullptr;  // the two matchers may read it differently
	const extended_pattern* const x = extended_cached(pattern, dialect);
	if (x == nullptr || !x->searches())
		return nullptr;
	long_end = may_end_early(pattern) && needs_extended(pattern, dialect)
	               ? x->long_end()
	               : extended_pattern::taking::longest;
	return x;
}

bool expander::span_match(std::string_view pattern, std::string_view text, size_t s, size_t e,
                          bool publish) noexcept {
	const uint8_t dialect = dialect_of(pattern);
	if (dialect == 0 || !needs_extended(pattern, dialect))
		return pattern_match(pattern, text.substr(s, e - s));
	const extended_pattern* x = extended_cached(pattern, dialect);
	if (x == nullptr) {
		refuse_pattern(pattern);
		return false;
	}
	if (!publish)
		return x->match(text, s, e, false, nullptr);
	pattern_captures caps;
	const bool matched = x->match(text, s, e, false, &caps);
	if (matched && caps.wanted() && _assign != nullptr)
		publish_captures(*_assign, text, caps, _options.on(zsh_opt::opt::ksharrays) ? 0 : 1);
	return matched;
}

// `#`, `##`, `%` and `%%` with zsh's match flags. Without `S` the match is
// anchored, as the plain operators' are; with it, `#` searches from the start
// for the first position a match begins at - the `I`th such position - and
// `%` from the end, the shorter forms taking the shortest match there and the
// doubled ones the longest. What comes back is the rest by default, and with
// `M`, `R`, `B`, `E` and `N` those pieces in that order, a blank between:
// the match, the rest, 1-based begin and end-plus-one, the match's length.
std::string_view expander::match_operator(std::string_view word, std::string_view pattern,
                                          bool prefix, bool longest,
                                          const flag_spec& f) noexcept {
	size_t start = no_match;
	size_t stop = 0;
	if (!f.substring) {
		const size_t n = trim_match(pattern, word, prefix, longest);
		if (n != no_match) {
			start = prefix ? 0 : word.size() - n;
			stop = prefix ? n : word.size();
		}
	} else if (extended_pattern::taking end; const extended_pattern* const x = searching(pattern, end)) {
		using taking = extended_pattern::taking;
		if (!longest)
			end = taking::shortest;
		size_t from = 0;
		size_t last = word.size();
		for (int64_t wanted = f.nth < 1 ? 1 : f.nth;;) {
			const auto found = prefix ? x->search(word, from, last, end)
			                          : x->search(word, 0, last, taking::last_start);
			start = found.begin;
			stop = found.end;
			if (start == no_match || --wanted == 0)
				break;
			if (start == (prefix ? word.size() : 0)) {
				start = no_match;  // there are fewer
				break;
			}
			if (prefix)
				from = start + grapheme::character_length(word, start);
			else
				last = grapheme::character_before(word, start);
		}
		if (start != no_match && !prefix)
			stop = x->search(word, start, start, end).end;
		if (start != no_match)
			std::ignore = span_match(pattern, word, start, stop, true);
	} else {
		// The character boundaries, then the starts in search order.
		const size_t chars = grapheme::characters(word);
		const auto offset = [&](size_t k) { return grapheme::advance_characters(word, 0, k); };
		int64_t wanted = f.nth < 1 ? 1 : f.nth;
		for (size_t step = 0; step <= chars && start == no_match; ++step) {
			const size_t s = offset(prefix ? step : chars - step);
			size_t best = no_match;
			for (size_t e = s;; e += grapheme::character_length(word, e)) {
				if (span_match(pattern, word, s, e, false)) {
					best = e;
					if (!longest)
						break;
				}
				if (e >= word.size())
					break;
			}
			if (best != no_match && --wanted == 0) {
				start = s;
				stop = best;
			}
		}
		if (start != no_match && longest && may_end_early(pattern)) [[unlikely]]
			stop = first_end(pattern, word, start, stop, dialect_of(pattern));
		if (start != no_match)
			std::ignore = span_match(pattern, word, start, stop, true);
	}
	const bool matched = start != no_match;
	if (!matched)
		start = stop = 0;
	const bool want_rest = f.rest || !(f.match || f.begin || f.end || f.length);
	if (want_rest && !f.match && !f.begin && !f.end && !f.length) {
		if (!matched)
			return word;
		if (start == 0)
			return word.substr(stop);
		if (stop == word.size())
			return word.substr(0, start);
	}
	tl::arena_array<char> built{_pool, 64};
	bool first_piece = true;
	const auto add = [&](std::string_view a, std::string_view b = {}) {
		if (!first_piece)
			built.push(' ');
		first_piece = false;
		copy_bytes(built.extend(a.size()), a.data(), a.size());
		copy_bytes(built.extend(b.size()), b.data(), b.size());
	};
	const auto add_number = [&](size_t n) {
		char digits[24];
		const int k = std::snprintf(digits, sizeof(digits), "%zu", n);
		add(std::string_view{digits, k > 0 ? static_cast<size_t>(k) : 0});
	};
	if (f.match)
		add(word.substr(start, stop - start));
	if (want_rest)
		add(word.substr(0, start), word.substr(stop));
	const size_t b = grapheme::characters(word.substr(0, start));
	const size_t e = grapheme::characters(word.substr(0, stop));
	if (f.begin)
		add_number(b + 1);
	if (f.end)
		add_number(e + 1);
	if (f.length)
		add_number(e - b);
	return pin(std::string_view{built.data(), built.size()});
}

// `${x/pat/rep}` and its forms under `S` and `I`: `S` takes the shortest
// match at a position instead of the longest, and `I:n:` starts at the nth
// position a match begins at - the only match replaced for `/`, the first of
// all of them for `//`.
std::string_view expander::replace_flagged(std::string_view word, std::string_view pattern,
                                           replace_kind kind, std::string_view with,
                                           const flag_spec& f, const lazy_replacement* lazy) noexcept {
	tl::arena_array<char> built{_pool, 64};
	const auto put = [&](std::string_view piece) { put_replaced(built, piece); };
	// The replacement for the match word[s, e): `with`, or under (#b) and (#m)
	// the replacement expanded now, the match published first.
	const auto put_with = [&](size_t s, size_t e) {
		if (lazy == nullptr) {
			put(with);
			return;
		}
		if (lazy->ampersand) {
			put_replacement(lazy->text, word.substr(s, e - s), put);
			return;
		}
		std::ignore = span_match(pattern, word, s, e, true);
		const bool outer_empty_at = _saw_empty_at;
		const uint8_t outer_other = _saw_other_content;
		put(expand_to_value(lazy->text, lazy->ctx));
		_saw_empty_at = outer_empty_at;
		_saw_other_content = outer_other;
	};
	using taking = extended_pattern::taking;
	taking end = taking::shortest;
	const auto prepare = [&] {
		const extended_pattern* const found = searching(pattern, end);
		if (f.substring)
			end = taking::shortest;
		return found;
	};
	const extended_pattern* x = kind == replace_kind::whole ? nullptr : prepare();
	// The end of the match at `s` - shortest or longest - or no_match.
	const auto match_at = [&](size_t s) {
		if (x != nullptr)
			return x->search(word, s, s, end).end;
		size_t best = no_match;
		for (size_t e = s;; e += grapheme::character_length(word, e)) {
			if (span_match(pattern, word, s, e, false)) {
				best = e;
				if (f.substring)
					break;
			}
			if (e >= word.size())
				break;
		}
		return best == no_match || f.substring || !may_end_early(pattern)
		           ? best
		           : first_end(pattern, word, s, best, dialect_of(pattern));
	};
	switch (kind) {
		case replace_kind::whole:
			if (lazy != nullptr) {
				if (!span_match(pattern, word, 0, word.size(), false))
					return word;
				put_with(0, word.size());
				return pin(std::string_view{built.data(), built.size()});
			}
			return pmatch(pattern, word) ? with : word;
		case replace_kind::prefix: {
			const size_t e = match_at(0);
			if (e == no_match)
				return word;
			put_with(0, e);
			put(word.substr(e));
			return pin(std::string_view{built.data(), built.size()});
		}
		case replace_kind::suffix: {
			// Ends at the end: the longest from the first start that matches,
			// the shortest (S) from the last.
			size_t s = no_match;
			if (x != nullptr)
				s = x->search(word, 0, word.size(), f.substring ? taking::to_end_last : taking::to_end).begin;
			for (size_t at = 0; x == nullptr; at += grapheme::character_length(word, at)) {
				if (span_match(pattern, word, at, word.size(), false)) {
					s = at;
					if (!f.substring)
						break;
				}
				if (at >= word.size())
					break;
			}
			if (s == no_match)
				return word;
			put(word.substr(0, s));
			put_with(s, word.size());
			return pin(std::string_view{built.data(), built.size()});
		}
		case replace_kind::first:
		case replace_kind::all:
			break;
	}
	int64_t skip = f.nth < 1 ? 0 : f.nth - 1;
	size_t copied = 0;
	bool replaced = false;
	for (size_t at = 0; at <= word.size();) {
		size_t e = no_match;
		if (x == nullptr) {
			e = match_at(at);
		} else if (const auto found = x->search(word, at, word.size(), end); found.begin != no_match) {
			at = found.begin;
			e = found.end;
		} else {
			break;
		}
		if (e == no_match || (at == word.size() && !word.empty())) {
			if (at >= word.size())
				break;
			at += grapheme::character_length(word, at);
			continue;
		}
		if (skip > 0) {
			--skip;
			at = e > at ? e : at + grapheme::character_length(word, at);
			continue;
		}
		put(word.substr(copied, at - copied));
		put_with(at, e);
		if (lazy != nullptr)
			x = prepare();  // the replacement may have used other patterns
		replaced = true;
		copied = e;
		if (kind == replace_kind::first)
			break;
		if (e == at) {
			if (at >= word.size())
				break;
			const size_t next = at + grapheme::character_length(word, at);
			put(word.substr(at, next - at));
			copied = next;
			at = next;
		} else {
			at = e;
		}
	}
	if (!replaced)
		return word;
	put(word.substr(copied));
	return pin(std::string_view{built.data(), built.size()});
}

// The positional parameters first..last-1 for a nested level: one word each,
// split under shwordsplit when unquoted.
void expander::emit_positional_elements(size_t first, size_t last, expand_context ctx,
                                        tl::arena_array<std::string_view>& out) noexcept {
	_list_is_array = true;
	if (first >= last) {
		saw_empty_at();
		return;
	}
	const bool split = !ctx.double_quoted && _options.on(zsh_opt::opt::shwordsplit);
	for (size_t i = first; i < last; ++i) {
		std::string_view arg;
		if (i == 0)
			arg = _params.script_name_value();
		else if (!_params.positional_at(i, arg))
			continue;
		if (i > first)
			finish_field(out, true);
		if (split)
			append_split(arg, out);
		else
			append_value(arg, ctx);
		_field_started = true;
	}
}

// The words of a flagged level, laid out where the expansion sits. `separate`
// keeps them apart inside double quotes - `(@)`, or a split - and `glob`
// makes them patterns, as globsubst or `~` would.
void expander::emit_flag_words(const word_list& words, bool is_array, bool separate, bool glob,
                               expand_context ctx, tl::arena_array<std::string_view>& out,
                               bool& no_content) noexcept {
	if (_keep_elements && ctx.fields) {
		// A nested level: the level above reads the words. Unquoted, an empty
		// one is gone already (Rule 24 applies at every level).
		_list_is_array = is_array || words.size() != 1;
		size_t emitted = 0;
		const bool drops_empty = !ctx.double_quoted && !_rc_elements && words.size() != 1;
		for (const std::string_view w : words) {
			if (drops_empty && w.empty())
				continue;
			if (emitted++ > 0)
				finish_field(out, true);
			append_value(w, ctx);
			_field_started = true;
		}
		if (emitted == 0) {
			saw_empty_at();
			no_content = true;
		}
		return;
	}
	const std::string_view ifs = _params.ifs();
	const std::string_view joiner = ifs.substr(0, ifs.empty() ? 0 : 1);
	if (!ctx.fields || (!ctx.split && !ctx.double_quoted) || (ctx.double_quoted && !separate)) {
		// One value - an assignment, a pattern, double quotes - joined by
		// IFS's first character (Rule 23).
		const std::string_view joined = words.size() == 0 ? std::string_view{} : join_words(words, joiner);
		if (glob && !ctx.double_quoted) {
			if (has_pattern_characters(joined, glob_characters()))
				_field_globbable = true;
			note_alternatives(joined, ctx);
			append(joined);
		} else {
			append_value(joined, ctx);
		}
		_field_started = true;
		return;
	}
	if (ctx.double_quoted) {
		// "$@"'s layout.
		if (words.size() == 0) {
			saw_empty_at();
			no_content = true;
			return;
		}
		for (size_t i = 0; i < words.size(); ++i) {
			if (i > 0)
				finish_field(out);
			append_value(words[i], ctx);
		}
		_field_started = true;
		return;
	}
	// Unquoted: a field per word, an empty one none, the first joining what
	// comes before it and the last what follows - an Array's layout.
	for (size_t i = 0; i < words.size(); ++i) {
		const std::string_view w = words[i];
		if (i > 0)
			finish_field(out);
		if (w.empty())
			continue;
		if (glob) {
			if (has_pattern_characters(w, glob_characters()))
				_field_globbable = true;
			append(w);
		} else {
			append_quoted(w, ctx);
		}
	}
	if (words.size() == 0)
		no_content = true;
}

// `${(flags)rest}`: the flags read, then the evaluation.
bool expander::expand_flagged(std::string_view pbody, expand_context ctx,
                              tl::arena_array<std::string_view>& out, expansion_status& status,
                              bool& no_content) noexcept {
	flag_spec f;
	size_t at = 0;
	if (!parse_parameter_flags(pbody, f, at)) {
		if (_fatal_error) {
			status = expansion_status::expansion_error;
			return true;  // an argument's arithmetic, reported
		}
		// zsh's words, the position 1-based in `${...}` as written.
		fail("error in flags near position %zu in '${%.*s}'", at + 3,
		       static_cast<int>(pbody.size()), pbody.data());
		status = expansion_status::expansion_error;
		_fatal_error = true;
		return true;
	}
	if (f.extended_glob) {
		// `(*)`: this one expansion's patterns are extendedglob's.
		const zsh_opt::option_flags outer = _options;
		_options.bits |= zsh_opt::flag(zsh_opt::opt::extendedglob);
		const bool handled =
			expand_with_flags(f, pbody.substr(at + 1), ctx, out, status, no_content);
		_options = outer;
		return handled;
	}
	return expand_with_flags(f, pbody.substr(at + 1), ctx, out, status, no_content);
}

void expander::fail(const char* fmt, ...) noexcept {
	std::va_list args;
	va_start(args, fmt);
	if (_options.on(zsh_opt::opt::zshdiagnostics)) {
		write_zsh_prefix(stderr, {});
		write_visible(stderr, fmt, args);
		std::fputc('\n', stderr);
		_zsh_error = true;
	} else {
		vreport(fmt, args);
	}
	va_end(args);
	_fatal_error = true;
}

// `${x?message}` fired. zsh exits a script for it even from inside an
// `eval`, status 1; an interactive shell abandons the line.
void expander::report_unset_message(std::string_view name, std::string_view message) noexcept {
	fail("%.*s: %.*s", static_cast<int>(name.size()), name.data(), static_cast<int>(message.size()),
	     message.data());
	_zsh_exit = zsh_error();
}

// bash's `${x@Z}: bad substitution`, or zsh's bare `bad substitution`.
void expander::bad_substitution(std::string_view body) noexcept {
	if (_options.on(zsh_opt::opt::zshdiagnostics))
		fail("bad substitution");
	else
		fail("%.*s: bad substitution", static_cast<int>(body.size()), body.data());
}

// zsh's operators on two Arrays (zshexpn): `${a:|b}` the words of `a` not in
// the Array `b`, `${a:*b}` those in it, `${a:^b}` the two zipped up to the
// shorter's end and `${a:^^b}` up to the longer's, the shorter repeated. `b`
// is a NAME, never expanded: an Array's elements, and for the two set
// operators nothing for anything else; a zip takes a scalar as one word.
// `words` holds `a`'s words, joined already when they are in double quotes.
bool expander::combine_arrays(std::string_view spec, std::string_view name, bool found,
                              word_list& words, bool& is_array, expansion_status& status) noexcept {
	const char op = spec[0];
	const bool repeat = op == '^' && spec.size() > 1 && spec[1] == '^';
	const std::string_view other_name = spec.substr(repeat ? 2 : 1);
	if (!shell_name::is_run(other_name)) {
		fail("not an identifier: %.*s", static_cast<int>(other_name.size()), other_name.data());
		status = expansion_status::expansion_error;
		return false;
	}
	if (!found) {
		if (!name.empty() && report_unset(name)) {
			status = expansion_status::parameter_unset;
			return false;
		}
		words.truncate(0);
	}
	word_list other{_pool, 8};
	bool other_array = false;
	bool other_found = false;
	bool as_fields = false;
	// The whole of it, under ksharrays too.
	const std::string_view all = _options.on(zsh_opt::opt::ksharrays) ? "[@]" : "";
	if (!fetch_parameter(other_name, all, false, other, other_array, other_found, as_fields, status))
		return false;
	if (!other_found && op == '^' && report_unset(other_name)) {
		status = expansion_status::parameter_unset;
		return false;
	}
	if (op != '^') {
		if (!other_array)
			other.truncate(0);
		size_t kept = 0;
		for_each_in_other(
			static_cast<uint32_t>(words.size()), [&](uint32_t i) { return words[i]; },
			static_cast<uint32_t>(other.size()), [&](uint32_t i) { return other[i]; },
			[&](uint32_t i, bool in_other) {
				if (in_other == (op == '*'))
					words[kept++] = words[i];
			});
		words.truncate(kept);
		return true;
	}
	const size_t a = words.size();
	const size_t b = other.size();
	size_t pairs = a < b ? a : b;
	if (repeat && a != 0 && b != 0)
		pairs = a > b ? a : b;
	word_list zipped{_pool, 2 * pairs + 1};
	if (repeat && (a == 0 || b == 0)) {
		// `:^^` with one side empty is the other side.
		for (const std::string_view w : a == 0 ? other : words)
			zipped.push(w);
	} else {
		for (size_t i = 0; i < pairs; ++i) {
			zipped.push(words[i % a]);
			zipped.push(other[i % b]);
		}
	}
	words.truncate(0);
	for (const std::string_view w : zipped)
		words.push(w);
	is_array = true;
	return true;
}

namespace {

// How `$'...'` spells a byte it cannot show: the C escapes zsh names, else
// octal. `control` is `(q+)`'s spelling, `\C-x`, for all but tab and newline.
// A NUL is `\0`, or `\000` where a digit follows it.
void dollar_escape(unsigned char c, bool control, bool digit_next, tl::arena_array<char>& out) {
	const char* named = nullptr;
	switch (c) {
		case '\n': named = "\\n"; break;
		case '\t': named = "\\t"; break;
		case '\a': named = control ? nullptr : "\\a"; break;
		case '\b': named = control ? nullptr : "\\b"; break;
		case '\f': named = control ? nullptr : "\\f"; break;
		case '\r': named = control ? nullptr : "\\r"; break;
		case '\v': named = control ? nullptr : "\\v"; break;
		default: break;
	}
	char buf[8];
	int n = 0;
	if (named != nullptr)
		n = std::snprintf(buf, sizeof(buf), "%s", named);
	else if (control && (c < 0x20 || c == 0x7f))
		n = std::snprintf(buf, sizeof(buf), "\\C-%c", c == 0x7f ? '?' : static_cast<char>(c + '@'));
	else
		n = std::snprintf(buf, sizeof(buf), c == 0 && !digit_next ? "\\%o" : "\\%03o", c);
	copy_bytes(out.extend(static_cast<size_t>(n)), buf, static_cast<size_t>(n));
}

// zsh's `(q)`: a backslash before every byte the shell reads specially, and
// `$'\NNN'` for one it cannot show. An empty word is `''`.
void quote_backslashes(std::string_view w, quoting_rules rules, tl::arena_array<char>& out) {
	if (w.empty()) {
		out.push('\'');
		out.push('\'');
		return;
	}
	for (size_t i = 0; i < w.size(); ++i) {
		const auto c = static_cast<unsigned char>(w[i]);
		if (kPlain[c]) [[likely]] {
			out.push(static_cast<char>(c));
			continue;
		}
		if (c >= 0x80) [[unlikely]] {
			// A whole character is shown as it is; a byte that is not part of
			// one is `$'\300'`, as zsh spells it.
			const grapheme::decoded d = grapheme::decode(w, i);
			if (d.valid) {
				copy_bytes(out.extend(d.length), w.data() + i, d.length);
				i += d.length - 1;
				continue;
			}
		}
		if (!is_printable(c) || c >= 0x80) {
			out.push('$');
			out.push('\'');
			dollar_escape(c, false, i + 1 < w.size() && w[i + 1] >= '0' && w[i + 1] <= '7', out);
			out.push('\'');
			continue;
		}
		if (rules.escapes(w, i))
			out.push('\\');
		out.push(static_cast<char>(c));
	}
}

void quote_single(std::string_view w, bool rc, tl::arena_array<char>& out) {
	out.push('\'');
	for (;;) {
		const size_t quote = w.find('\'');
		const std::string_view run = w.substr(0, quote);
		copy_bytes(out.extend(run.size()), run.data(), run.size());
		if (quote == std::string_view::npos)
			break;
		const std::string_view as = rc ? "''" : "'\\''";
		copy_bytes(out.extend(as.size()), as.data(), as.size());
		w.remove_prefix(quote + 1);
	}
	out.push('\'');
}

void quote_double(std::string_view w, tl::arena_array<char>& out) {
	out.push('"');
	for (const char c : w) {
		if (c == '"' || c == '$' || c == '`' || c == '\\')
			out.push('\\');
		out.push(c);
	}
	out.push('"');
}

void quote_dollar(std::string_view w, bool control, tl::arena_array<char>& out) {
	out.push('$');
	out.push('\'');
	for (size_t i = 0; i < w.size(); ++i) {
		const char ch = w[i];
		const auto c = static_cast<unsigned char>(ch);
		if (c == '\\' || c == '\'') {
			out.push('\\');
			out.push(ch);
		} else if (!is_printable(c)) {
			dollar_escape(c, control, i + 1 < w.size() && w[i + 1] >= '0' && w[i + 1] <= '7', out);
		} else {
			out.push(ch);
		}
	}
	out.push('\'');
}

// `(q-)` and `(q+)`: quotes only where needed. Each run between single quotes
// is quoted when it holds a special byte, and each `'` is `\'` - the most
// readable spelling, as zsh's own. `(q+)` spells an unprintable byte as
// `$'...'` instead.
[[gnu::noinline]] void quote_minimal(std::string_view w, bool extended, bool rc, quoting_rules rules,
                                     tl::arena_array<char>& out) {
	if (w.empty()) {
		out.push('\'');
		out.push('\'');
		return;
	}
	if (extended) {
		for (const char c : w) {
			if (!is_printable(static_cast<unsigned char>(c)) &&
			    static_cast<unsigned char>(c) < 0x80) {
				quote_dollar(w, true, out);
				return;
			}
		}
	}
	// `(q+)` quotes every run once one of them asks for it: `'a'\''b c'`. Under
	// rcquotes the quotes stay open from the first run that needs them:
	// `(q-)` gives `a\''b c''d'`, `(q+)` `'a''b c''d'`.
	bool all = false;
	if (extended || rc) {
		size_t from = std::string_view::npos;  // where the first such run begins
		size_t run = 0;
		for (size_t i = 0; i < w.size() && from == std::string_view::npos; ++i) {
			const char c = w[i];
			if (c == '\'')
				run = i + 1;
			if (c == '\'' ? extended : extended ? is_shell_special(c) && c != '\n' : rules.escapes(w, i))
				from = extended ? 0 : run;
		}
		all = extended && from == 0;
		if (rc && from != std::string_view::npos) {
			for (const char c : w.substr(0, from)) {
				if (c == '\'')
					out.push('\\');
				out.push(c);
			}
			quote_single(w.substr(from), true, out);
			return;
		}
	}
	size_t at = 0;
	for (;;) {
		const size_t quote = w.find('\'', at);
		const std::string_view run = w.substr(at, quote == std::string_view::npos ? w.npos : quote - at);
		bool special = all && !run.empty();
		for (size_t i = at; i < at + run.size(); ++i)
			special = special || (extended ? !kPlain[static_cast<unsigned char>(w[i])] && (is_shell_special(w[i]) || !is_printable(static_cast<unsigned char>(w[i])))
			                               : rules.escapes(w, i));
		if (special) {
			out.push('\'');
			copy_bytes(out.extend(run.size()), run.data(), run.size());
			out.push('\'');
		} else {
			copy_bytes(out.extend(run.size()), run.data(), run.size());
		}
		if (quote == std::string_view::npos)
			break;
		out.push('\\');
		out.push('\'');
		at = quote + 1;
	}
}

// `(Q)`: one level of quoting removed - '...', "...", $'...' and backslashes.
// False when a quote does not close, which `(X)` reports.
bool remove_quotes(std::string_view w, bool rc, tl::arena_array<char>& out, char& unmatched) {
	for (size_t i = 0; i < w.size(); ++i) {
		const char c = w[i];
		if (c == '\\') {
			if (i + 1 < w.size())
				out.push(w[++i]);
			continue;
		}
		if (c == '\'') {
			const size_t close = w.find('\'', i + 1);
			if (close == std::string_view::npos) {
				unmatched = '\'';
				return false;
			}
			const std::string_view in = w.substr(i + 1, close - i - 1);
			copy_bytes(out.extend(in.size()), in.data(), in.size());
			i = close;
			// `''` in the quotes is a quote under rcquotes, and they go on.
			if (rc && i + 1 < w.size() && w[i + 1] == '\'')
				out.push('\'');
			continue;
		}
		if (c == '$' && i + 1 < w.size() && w[i + 1] == '\'') {
			size_t j = i + 2;
			while (j < w.size() && w[j] != '\'')
				j += w[j] == '\\' && j + 1 < w.size() ? 2 : 1;
			if (j >= w.size()) {
				unmatched = '\'';
				return false;
			}
			const std::string_view in = w.substr(i + 2, j - i - 2);
			for (size_t k = 0; k < in.size();) {
				const syntax::ansi_c_step step = syntax::decode_zsh_escape(in, k);
				nul_in_values = nul_in_values || step.truncates;
				for (uint8_t b = 0; b < step.count; ++b)
					out.push(static_cast<char>(step.bytes[b]));
				k += step.consumed;
			}
			i = j;
			continue;
		}
		if (c == '"') {
			size_t j = i + 1;
			for (; j < w.size() && w[j] != '"'; ++j) {
				if (w[j] == '\\' && j + 1 < w.size() &&
				    std::string_view{"$`\"\\\n"}.find(w[j + 1]) != std::string_view::npos)
					++j;
				out.push(w[j]);
			}
			if (j >= w.size()) {
				unmatched = '"';
				return false;
			}
			i = j;
			continue;
		}
		out.push(c);
	}
	return true;
}

// `(V)`: control bytes as `^X`, DEL as `^?`, a newline and a tab as `\n` and
// `\t`, and a byte of the upper half that is not UTF-8 as `\M-` and the byte
// below it.
template <class Out>
void make_visible(std::string_view w, Out& out) {
	for (size_t i = 0; i < w.size();) {
		const auto c = static_cast<unsigned char>(w[i]);
		if (c >= 0x80) {
			const size_t n = grapheme::character_length(w, i);
			if (n > 1) {
				for (const size_t end = i + n; i < end; ++i)
					out.push(w[i]);
				continue;
			}
			out.push('\\');
			out.push('M');
			out.push('-');
			const auto low = static_cast<unsigned char>(c & 0x7f);
			if (low < 0x20 || low == 0x7f) {
				out.push('^');
				out.push(low == 0x7f ? '?' : static_cast<char>(low + '@'));
			} else {
				out.push(static_cast<char>(low));
			}
			++i;
			continue;
		}
		if (c == '\n') {
			out.push('\\');
			out.push('n');
		} else if (c == '\t') {
			out.push('\\');
			out.push('t');
		} else if (c < 0x20) {
			out.push('^');
			out.push(static_cast<char>(c + '@'));
		} else if (c == 0x7f) {
			out.push('^');
			out.push('?');
		} else {
			out.push(static_cast<char>(c));
		}
		++i;
	}
}

// The escapes of `(g)`: echo's, or with `o` octal without a leading zero,
// with `c` also `^X`, with `e` also `\M-x` and `\C-x`, as print reads them.
void process_escapes(std::string_view w, std::string_view options, tl::arena_array<char>& out) {
	const bool octal_bare = options.find('o') != std::string_view::npos;
	const bool control = options.find('c') != std::string_view::npos;
	const bool emacs = options.find('e') != std::string_view::npos;
	for (size_t i = 0; i < w.size(); ++i) {
		const char c = w[i];
		if (control && c == '^' && i + 1 < w.size()) {
			const char n = w[++i];
			out.push(n == '?' ? '\x7f' : static_cast<char>(n & 0x1f));
			continue;
		}
		if (c != '\\' || i + 1 >= w.size()) {
			out.push(c);
			continue;
		}
		const char e = w[++i];
		if (emacs && (e == 'M' || e == 'C') && i + 1 < w.size() && w[i + 1] == '-' &&
		    i + 2 < w.size()) {
			i += 2;
			unsigned char v = static_cast<unsigned char>(w[i]);
			if (w[i] == '\\' && i + 1 < w.size()) {
				// one nested octal escape: \C-\130
				const digit_run run = scan_digits(w.substr(i + 1, 3), 8, UINT64_MAX);
				v = static_cast<unsigned char>(run.value);
				i += run.consumed;
			}
			if (e == 'M')
				v = static_cast<unsigned char>(v | 0x80);
			else
				v = v == '?' ? 0x7f : static_cast<unsigned char>(v & 0x1f);
			out.push(static_cast<char>(v));
			continue;
		}
		switch (e) {
			case 'a': out.push('\a'); break;
			case 'b': out.push('\b'); break;
			case 'e': case 'E': out.push('\x1b'); break;
			case 'f': out.push('\f'); break;
			case 'n': out.push('\n'); break;
			case 'r': out.push('\r'); break;
			case 't': out.push('\t'); break;
			case 'v': out.push('\v'); break;
			case '\\': out.push('\\'); break;
			case 'x': {
				const digit_run run = scan_digits(w.substr(i + 1, 2), 16, UINT64_MAX);
				i += run.consumed;
				out.push(static_cast<char>(run.value));
				break;
			}
			case 'u':
			case 'U': {
				const digit_run run = scan_digits(w.substr(i + 1, e == 'u' ? 4 : 8), 16, UINT64_MAX);
				i += run.consumed;
				const auto value = static_cast<uint32_t>(run.value);
				char utf8[4];
				size_t n = 0;
				if (value < 0x80) {
					utf8[n++] = static_cast<char>(value);
				} else if (value < 0x800) {
					utf8[n++] = static_cast<char>(0xc0 | (value >> 6));
					utf8[n++] = static_cast<char>(0x80 | (value & 0x3f));
				} else if (value < 0x10000) {
					utf8[n++] = static_cast<char>(0xe0 | (value >> 12));
					utf8[n++] = static_cast<char>(0x80 | ((value >> 6) & 0x3f));
					utf8[n++] = static_cast<char>(0x80 | (value & 0x3f));
				} else {
					utf8[n++] = static_cast<char>(0xf0 | (value >> 18));
					utf8[n++] = static_cast<char>(0x80 | ((value >> 12) & 0x3f));
					utf8[n++] = static_cast<char>(0x80 | ((value >> 6) & 0x3f));
					utf8[n++] = static_cast<char>(0x80 | (value & 0x3f));
				}
				copy_bytes(out.extend(n), utf8, n);
				break;
			}
			default:
				if (e >= '0' && e <= '7' && (octal_bare || e == '0')) {
					const size_t k = e == '0' && !octal_bare ? i + 1 : i;
					const digit_run run = scan_digits(w.substr(k, 3), 8, UINT64_MAX);
					i = k + run.consumed - 1;
					out.push(static_cast<char>(run.value));
					break;
				}
				out.push('\\');
				out.push(e);
				break;
		}
	}
}

// Field splitting on IFS, the `=` switch's and shwordsplit's: white space
// runs collapse and do not start or end a word, another IFS byte ends one.
// `edges`: a separator at either end is an empty word there, so that text
// beside an unquoted expansion stays apart from it - `x${=:- a }y` is three.
void split_on_ifs(std::string_view w, std::string_view ifs, auto&& push, bool edges = false) {
	const auto white = [&](char c) { return (c == ' ' || c == '\t' || c == '\n') && ifs.find(c) != std::string_view::npos; };
	size_t at = 0;
	if (edges && !w.empty() && ifs.find(w[0]) != std::string_view::npos)
		push(std::string_view{});
	const bool trailing = edges && !w.empty() && ifs.find(w.back()) != std::string_view::npos;
	struct pusher_end {
		bool on;
		decltype(push)& p;
		~pusher_end() {
			if (on)
				p(std::string_view{});
		}
	} end_guard{trailing, push};
	while (at < w.size() && white(w[at]))
		++at;
	while (at < w.size()) {
		size_t end = at;
		while (end < w.size() && ifs.find(w[end]) == std::string_view::npos)
			++end;
		push(w.substr(at, end - at));
		at = end;
		while (at < w.size() && white(w[at]))
			++at;
		if (at < w.size() && ifs.find(w[at]) != std::string_view::npos) {
			++at;
			while (at < w.size() && white(w[at]))
				++at;
		}
	}
}

// One past the construct opening at `at` - a quoted run, `$(...)`, `${...}`,
// or a parenthesised group - or the end of `text` when it does not close,
// which is how zsh's `(z)` treats a construct it cannot finish: the rest of
// the text is the word. `quoted`: a `${...}` in double quotes, where a `'` is
// only that.
size_t lex_construct_end(std::string_view text, size_t at, bool quoted = false) noexcept {
	const char c = text[at];
	if (c == '\\')
		return at + 2 < text.size() ? at + 2 : text.size();
	if (c == '\'') {
		const size_t close = text.find('\'', at + 1);
		return close == std::string_view::npos ? text.size() : close + 1;
	}
	if (c == '"' || c == '`') {
		for (size_t i = at + 1; i < text.size(); ++i) {
			if (text[i] == '\\')
				++i;
			else if (text[i] == c)
				return i + 1;
			// `"$(p "a b")"` is one word: the quotes in there are its own.
			else if (c == '"' && (text[i] == '`' || text.substr(i).starts_with("$(") ||
			                      text.substr(i).starts_with("${")))
				i = lex_construct_end(text, i, text[i] == '$' && text[i + 1] == '{') - 1;
		}
		return text.size();
	}
	// `$(`, `${`, `$((`, `$[` or a bare `(`: balanced, quotes skipped.
	size_t i = at;
	if (c == '$')
		++i;
	const char open = text[i];
	const char close = open == '{' ? '}' : open == '[' ? ']' : ')';
	int depth = 0;
	for (; i < text.size(); ++i) {
		const char k = text[i];
		if (k == '\\' || (k == '\'' && !quoted) || k == '"' || k == '`') {
			i = lex_construct_end(text, i) - 1;
			continue;
		}
		if (k == open)
			++depth;
		else if (k == close && --depth == 0)
			return i + 1;
	}
	return text.size();
}

// zsh's `(z)`: `text` split as the shell's lexer would split a command line,
// quoting kept. Operators are words of their own, an unquoted newline is a
// `;` (a blank under `Z:n:`), a comment is text unless `Z:c:` keeps it as one
// word or `Z:C:` drops it, `((...))` in command position is one word, and a
// construct that does not close takes the rest of the text with it.
// `spelled(written, digit, shown)` is the word for an operator that zsh spells
// another way: its first `digit` bytes and `shown`, or what was written.
void lex_words(std::string_view text, bool keep_comments, bool strip_comments,
               bool newline_blank, auto&& spelled, auto&& push) {
	// Each operator, and zsh's one spelling where it has several.
	struct spelling {
		std::string_view written, shown = written;
	};
	constexpr spelling operators[] = {
		{"&>>|", ">>&|"}, {"&>>!", ">>&|"}, {">>&|"}, {">>&!", ">>&|"}, {"&>>", ">>&"}, {">>&"},
		{"&>|"}, {"&>!", "&>|"}, {">&|", "&>|"}, {">&!", "&>|"}, {">>|"}, {">>!", ">>|"},
		{"<<<"}, {"<<-"}, {";;"}, {";&"}, {";|"}, {"&&"}, {"||"}, {"|&"}, {"&!", "&|"}, {"&|"},
		{">>"}, {"<<"}, {"<&"}, {">&"}, {">|"}, {">!", ">|"}, {"<>"}, {"&>"}, {";"}, {"&"},
		{"|"}, {"<"}, {">"}, {"("}, {")"}};
	// Past a numeric pattern, `<1-5>`, at `i`; 0 where none is.
	const auto past_range = [&](size_t i) -> size_t {
		const auto digits = [&] {
			while (i < text.size() && text[i] >= '0' && text[i] <= '9')
				++i;
		};
		if (i >= text.size() || text[i++] != '<')
			return 0;
		digits();
		if (i >= text.size() || text[i++] != '-')
			return 0;
		digits();
		return i < text.size() && text[i] == '>' ? i + 1 : 0;
	};
	const auto is_blank = [&](char c) { return c == ' ' || c == '\t' || (newline_blank && c == '\n'); };
	const auto ends_word = [](char c) {
		return c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '&' || c == '|' ||
		       c == '<' || c == '>' || c == '(' || c == ')';
	};
	// Where a command may start, `(` opens a subshell or arithmetic; elsewhere it
	// opens a pattern, and that is one word: `a (b|c d)`, `a ((1))`.
	bool command_start = true;
	bool after_redirection = false;  // the target: a word, whatever comes after it
	bool in_list = false;            // `x=(...)`, `for x (...)`
	bool in_array = false;           // the first of the two
	bool in_condition = false;       // `[[ ... ]]`
	// What a reserved word expects: the name of a loop, then its list; a count.
	enum class expected : uint8_t { none, header, name, list, count } next = expected::none;
	const auto starts_commands = [](std::string_view word) {
		constexpr std::string_view reserved[] = {
			"if", "then", "elif", "else", "fi", "while", "until", "do", "done", "end", "esac",
			"time", "coproc", "nocorrect", "function", "repeat", "!", "{", "}", "[["};
		return std::find(std::begin(reserved), std::end(reserved), word) != std::end(reserved);
	};
	size_t at = 0;
	while (at < text.size()) {
		const char c = text[at];
		if (is_blank(c)) {
			++at;
			continue;
		}
		if (c == '\n') {
			push(std::string_view{";"});
			command_start = true;
			after_redirection = in_list = in_array = false;
			next = expected::none;
			++at;
			continue;
		}
		if (c == '#' && (keep_comments || strip_comments)) {
			size_t end = text.find('\n', at);
			if (end == std::string_view::npos)
				end = text.size();
			if (keep_comments)
				push(text.substr(at, end - at));
			at = end;
			continue;
		}
		const bool in_command = command_start && !after_redirection && !in_list;
		const bool loop_header = next == expected::header;
		if (c == '(' && at + 1 < text.size() && text[at + 1] == '(' && (in_command || loop_header)) {
			// Arithmetic: `((` closed by `))` at depth zero.
			// One that does not close is arithmetic to the end of the text; one
			// whose first `)` back to depth one is not `))` is a subshell.
			int depth = 0;
			size_t close = std::string_view::npos;
			bool arithmetic = true;
			for (size_t i = at; i < text.size(); ++i) {
				if (text[i] == '\\') {
					++i;
				} else if (text[i] == '(') {
					++depth;
				} else if (text[i] == ')' && --depth == 1) {
					if (i + 1 < text.size() && text[i + 1] == ')')
						close = i + 2;
					else
						arithmetic = false;
					break;
				}
			}
			if (arithmetic && loop_header && close != std::string_view::npos) {
				// `for ((a; b; c))`: the three parts, each with its `;`.
				push(std::string_view{"(("});
				size_t from = at + 2;
				const size_t inner_end = close - 2;
				while (from < inner_end) {
					while (from < inner_end && is_blank(text[from]))
						++from;
					size_t semi = text.find(';', from);
					if (semi == std::string_view::npos || semi >= inner_end)
						semi = inner_end - 1;
					push(text.substr(from, semi + 1 - from));
					from = semi + 1;
				}
				push(std::string_view{"))"});
				command_start = true;
				next = expected::none;
				at = close;
				continue;
			}
			if (arithmetic) {
				const size_t end = close == std::string_view::npos ? text.size() : close;
				push(text.substr(at, end - at));
				command_start = true;
				next = expected::none;
				at = end;
				continue;
			}
		}
		// The descriptor stays with its operator, one digit as in zsh: apart, a
		// `kill $$ 2>f` put together again would name process 2 (#496).
		const std::string_view after = text.substr(at + 1);
		const size_t digit = c >= '0' && c <= '9' && (after.starts_with('<') || after.starts_with('>') ||
		                                              after.starts_with("&>")) ? 1 : 0;
		const std::string_view from = text.substr(at + digit);
		if (from.starts_with("()")) {
			push(text.substr(at, 2));
			command_start = true;
			at += 2;
			continue;
		}
		const bool process_sub = from.starts_with("<(") || from.starts_with(">(") || from.starts_with("=(");
		const bool pattern = c == '(' && !in_command;
		spelling op;
		if (!process_sub && !pattern && past_range(at + digit) == 0)
			for (const spelling& o : operators)
				if (from.starts_with(o.written)) {
					op = o;
					break;
				}
		if (!op.written.empty()) {
			push(op.shown == op.written ? text.substr(at, digit + op.written.size())
			                            : spelled(text.substr(at, digit + op.written.size()), digit, op.shown));
			if (op.written.find_first_of("<>") != std::string_view::npos) {
				after_redirection = true;
			} else {
				after_redirection = false;
				if (c == '(') {
					in_list = next == expected::list;
				} else {
					// `(a) (b)`: the second is a pattern, but not after an assignment.
					command_start = c != ')' || in_array;
					in_list = in_array = false;
				}
				next = expected::none;
			}
			at += digit + op.written.size();
			continue;
		}
		// A word.
		const size_t start = at;
		if (process_sub)
			at = lex_construct_end(text, at + digit + 1);
		bool array_open = false;
		int depth = 0;
		while (at < text.size()) {
			const char k = text[at];
			if (k == '\\' || k == '\'' || k == '"' || k == '`' ||
			    (k == '$' && at + 1 < text.size() &&
			     (text[at + 1] == '(' || text[at + 1] == '{' || text[at + 1] == '['))) {
				at = lex_construct_end(text, at);
				continue;
			}
			if (k == '(') {
				// `name=(`: an Array assignment opens; its elements are words.
				size_t name_n = parameter_name_length(text.substr(start));
				if (name_n != 0 && text[start + name_n] == '[')
					name_n = lex_construct_end(text, start + name_n) - start;
				const bool plus = at - start >= 2 && text[at - 2] == '+';
				if (depth == 0 && in_command && at > start && text[at - 1] == '=' && name_n != 0 &&
				    name_n + 1 + (plus ? 1 : 0) == at - start) {
					++at;
					array_open = true;
					break;
				}
				if (text.substr(at).starts_with("()"))
					break;
				++depth;
				++at;
				continue;
			}
			// Inside a pattern blanks and `|` belong to it.
			if (depth > 0 && (is_blank(k) || k == '\n' || k == '|' || k == ')')) {
				depth -= k == ')' ? 1 : 0;
				++at;
				continue;
			}
			if (const size_t past = k == '<' ? past_range(at) : 0; past != 0) {
				at = past;
				continue;
			}
			if (ends_word(k))
				break;
			++at;
		}
		push(text.substr(start, at - start));
		const std::string_view word = text.substr(start, at - start);
		if (std::exchange(after_redirection, false) || in_list)
			continue;
		if (array_open) {
			in_list = in_array = true;
		} else if (in_condition && word == "]]") {
			in_condition = false;
			command_start = true;
		} else if (next == expected::header || next == expected::name || next == expected::count) {
			command_start = true;
			next = next == expected::count ? expected::none : expected::list;
		} else if (command_start) {
			next = word == "for"                           ? expected::header
			       : word == "foreach" || word == "select" ? expected::name
			       : word == "repeat"                      ? expected::count
			                                               : expected::none;
			in_condition = in_condition || word == "[[";
			command_start = starts_commands(word) || word.find('=') != std::string_view::npos;
		} else {
			next = expected::none;
		}
	}
}

}  // namespace

// THE EVALUATION. `rest` is what follows the flags: the switches, the
// operand - a name with its subscripts, or a nested `${...}`, `$(...)` or
// `"..."` - and the operator. Each numbered step is zshexpn's Rule of that
// number.
bool expander::expand_with_flags(const flag_spec& f, std::string_view rest, expand_context ctx,
                                 tl::arena_array<std::string_view>& out, expansion_status& status,
                                 bool& no_content) noexcept {
	// For the words of this level alone, and not for one nested in it.
	const bool rc_elements = std::exchange(_rc_elements, false);
	// The switches zsh reads after the flags.
	bool length = false;
	bool set_test = false;
	int split_switch = -1;
	int glob_switch = -1;
	bool operand_split = false;  // `=` split a `:-` or `:+` word as it expanded
	size_t at = 0;
	while (at < rest.size()) {
		const char c = rest[at];
		if (c == '#' && at + 1 < rest.size()) {
			length = true;
			++at;
		} else if (c == '+' && at + 1 < rest.size()) {
			set_test = true;
			++at;
		} else if (c == '=' || c == '~' || c == '^') {
			const bool doubled = at + 1 < rest.size() && rest[at + 1] == c;
			if (c == '=')
				split_switch = doubled ? 0 : 1;
			else if (c == '~')
				glob_switch = doubled ? 0 : 1;
			at += doubled ? 2 : 1;
		} else {
			break;
		}
	}
	rest.remove_prefix(at);
	if (set_test && !rest.empty() && std::string_view{"@*#?-$!"}.find(rest[0]) != std::string_view::npos &&
	    !rest.starts_with("${") && !rest.starts_with("$("))
		return false;
	if (!rest.empty() && (rest[0] == '@' || rest[0] == '*' || (rest[0] >= '0' && rest[0] <= '9')))
		[[unlikely]] {
		bool fields = false;
		rest = subscripted_special(rest, fields);
	}

	// `(k)` and `(v)` choose a hash's half (#365); on anything else they
	// change nothing, as in zsh.
	const hash_half half = f.keys ? (f.values ? hash_half::both : hash_half::keys)
	                               : f.values ? hash_half::values : hash_half::natural;
	word_list words{_pool, 8};
	bool is_array = false;
	bool found = false;
	bool as_fields = false;
	std::string_view name;   // for an assignment and messages
	std::string_view after;  // the operator, and nested subscripts
	std::string_view assign_subscripts;  // the name's, for `${h[k]::=w}`
	bool nested = false;

	// `${${(P)n}[key]}` and `${(kv)${(P)n}}` are of the hash itself.
	if (rest.starts_with("${(P)")) [[unlikely]]
		rest = through_nested_hash(rest);

	// 1, 3, 4: the value, with its subscripts and `(P)`.
	if (!rest.empty() && (rest[0] == '"' || rest[0] == '`' ||
	                      (rest[0] == '$' && rest.size() > 1 &&
	                       (rest[1] == '{' || rest[1] == '(' || rest[1] == '\'')))) {
		lexer lx = word_lexer(rest);
		if (ctx.double_quoted)
			lx.nest_braces(false);  // the `{` of "${${u:-{a}}}" is a byte
		const token seg = lx.next(lex_mode::word_interior);
		if (seg.offset != 0 || seg.error != token_error::none)
			return false;
		const std::string_view operand = rest.substr(0, seg.length);
		after = rest.substr(seg.length);
		nested = true;
		found = true;
		expand_context inner = ctx;
		inner.in_braces = false;
		switch (seg.kind) {
			case token_kind::seg_parameter: {
				const expansion_status s = expand_to_list(operand, inner, words, is_array);
				if (s != expansion_status::ok) {
					status = s;
					return true;
				}
				break;
			}
			case token_kind::seg_command_sub: {
				// A command substitution splits unless quoted, at this level too.
				inner.split = false;
				inner.fields = false;
				const std::string_view value = expand_to_value(operand, inner);
				if (ctx.double_quoted) {
					words.push(value);
				} else {
					split_on_ifs(value, _params.ifs(), [&](std::string_view w) { words.push(w); });
					is_array = true;
				}
				if (_fatal_error) {
					status = expansion_status::expansion_error;
					return true;
				}
				break;
			}
			case token_kind::seg_arithmetic:
			case token_kind::seg_double_quoted:
			case token_kind::seg_dollar_single_quoted: {
				inner.split = false;
				inner.fields = false;
				words.push(expand_to_value(operand, inner));
				break;
			}
			default:
				return false;
		}
		if (f.indirect) {
			// Rule 25: the value names the parameter.
			const std::string_view joined = pin(join_words(words, " "));
			words.truncate(0);
			if (left_to_read(joined, status)) [[unlikely]]
				return true;
			is_array = false;
			found = false;
			const size_t n = joined.empty() ? 0 : parameter_name_length(joined);
			if (n != 0 && (n == joined.size() ||
			               (is_assignable_name(joined.substr(0, n)) &&
			                subscript_run(joined, n, false) == joined.size()))) {
				name = joined.substr(0, n);
				if (!fetch_parameter(name, joined.substr(n), ctx.double_quoted, words, is_array,
				                     found, as_fields, status, half))
					return true;
			}
			nested = false;
		}
	} else {
		const size_t n = rest.empty() ? 0 : parameter_name_length(rest);
		name = rest.substr(0, n);
		size_t end = n;
		if (n < rest.size() && rest[n] == '[' && is_assignable_name(name)) {
			end = subscript_run(rest, n, ctx.double_quoted);
			if (end == std::string_view::npos)
				return false;
		}
		std::string_view subscripts = rest.substr(n, end - n);
		after = rest.substr(end);
		if (f.indirect) {
			// `${(P)x[2]}` names whatever `${x[2]}` holds; the operators after
			// it apply to the target.
			std::string_view target;
			bool named = false;
			if (!subscripts.empty()) {
				word_list held{_pool, 2};
				bool held_array = false;
				bool held_found = false;
				bool held_fields = false;
				if (!fetch_parameter(name, subscripts, ctx.double_quoted, held, held_array,
				                     held_found, held_fields, status))
					return true;
				if (held_found && !held_array && held.size() == 1) {
					const std::string_view v = held[0];
					if (left_to_read(v, status)) [[unlikely]]
						return true;
					const size_t k = v.empty() ? 0 : parameter_name_length(v);
					if (k != 0 && (k == v.size() || (is_assignable_name(v.substr(0, k)) &&
					                                 subscript_run(v, k, false) == v.size() &&
					                                 v.find_first_of("$`") == std::string_view::npos))) {
						target = v;
						named = true;
					}
				}
			} else {
				named = indirect_target(name, target);
				if (_fatal_error) [[unlikely]] {
					status = expansion_status::expansion_error;
					return true;
				}
			}
			if (!named) {
				name = {};
				subscripts = {};
			} else {
				const size_t k = parameter_name_length(target);
				name = target.substr(0, k);
				subscripts = target.substr(k);
			}
		}
		if (!fetch_parameter(name, subscripts, ctx.double_quoted, words, is_array, found,
		                     as_fields, status, half))
			return true;
		assign_subscripts = subscripts;
	}
	const bool at_flag = f.at || (as_fields && ctx.double_quoted);

	// Nested subscripts: `${${(@)a}[2]}`, on the words as they are.
	if (nested && !after.empty() && after[0] == '[') {
		const size_t end = subscript_run(after, 0, ctx.double_quoted);
		if (end == std::string_view::npos)
			return false;
		// Packed as an Array's elements are, so select_subscripts reads them.
		size_t total = 0;
		for (const std::string_view w : words)
			total += w.size();
		char* const bytes = _blocks.take(total == 0 ? 1 : total, 1);
		auto* const ends = reinterpret_cast<uint32_t*>(
			_blocks.take((words.size() == 0 ? 1 : words.size()) * sizeof(uint32_t), alignof(uint32_t)));
		size_t w_at = 0;
		for (size_t i = 0; i < words.size(); ++i) {
			copy_bytes(bytes + w_at, words[i].data(), words[i].size());
			w_at += words[i].size();
			ends[i] = static_cast<uint32_t>(w_at);
		}
		parameter_value given;
		given.is_array = is_array;
		if (is_array)
			given.elements = array_view{bytes, ends, static_cast<uint32_t>(words.size())};
		else
			given.scalar = words.size() == 0 ? std::string_view{} : words[0];
		selection sel;
		const expansion_status selected =
			select_subscripts("", after.substr(0, end), ctx.double_quoted, sel, &given);
		if (selected != expansion_status::ok) {
			status = selected;
			return true;
		}
		after.remove_prefix(end);
		words.truncate(0);
		is_array = sel.is_array;
		found = sel.found;
		if (sel.found) {
			if (sel.is_array) {
				for (uint32_t i = sel.first; i < sel.last; ++i)
					words.push(sel.elements[i]);
			} else {
				words.push(sel.scalar);
			}
		}
	}

	if (f.type) {
		char buffer[128];
		const size_t n = name.empty() ? 0 : _params.describe_parameter(name, buffer, sizeof buffer);
		words.truncate(0);
		words.push(pin(std::string_view{buffer, n}));
		is_array = false;
		found = true;
	}
	if (f.array != 0 && after.empty())
		is_array = true;

	if (set_test) {
		words.truncate(0);
		words.push(found ? std::string_view{"1"} : std::string_view{"0"});
		is_array = false;
		after = {};
	}
	if (!found && after.empty() && report_unset(name.empty() ? std::string_view{"?"} : name)) {
		status = expansion_status::parameter_unset;
		return true;
	}
	if (!found && !is_array && words.size() == 0)
		words.push(std::string_view{});

	// Read only where a word is joined or split by it.
	const auto ifs_first = [&] {
		const std::string_view ifs = _params.ifs();
		// bash's `x=${a[@]%b}` under an empty IFS is joined by a space.
		if (ifs.empty())
			return as_fields && _options.on(zsh_opt::opt::basharrays) ? std::string_view{" "} : ifs;
		return ifs.substr(0, 1);
	};

	// 5: double-quoted joining - by `(j)`'s string when there is one.
	bool joined = false;
	std::span<const std::string_view> apart;  // the elements, for a slice of them
	if (ctx.double_quoted && !at_flag && !length && is_array) {
		if (!nested && after.starts_with(':')) {
			auto* const kept = reinterpret_cast<std::string_view*>(_blocks.take(
				(words.size() + 1) * sizeof(std::string_view), alignof(std::string_view)));
			std::copy(words.begin(), words.end(), kept);
			apart = {kept, words.size()};
		}
		const std::string_view w = join_words(words, f.has_join ? f.join : ifs_first());
		words.truncate(0);
		words.push(w);
		is_array = false;
		joined = true;
	}

	// 7: the operator, on each word - or zsh's operators on two whole
	// Arrays, out of line.
	if (!after.empty()) {
		if (after[0] == ':' && after.size() > 1 &&
		    (after[1] == '|' || after[1] == '*' || after[1] == '^')) [[unlikely]] {
			if (!combine_arrays(after.substr(1), name, found, words, is_array, status))
				return true;
			// A zip's words stay apart inside double quotes, as a split's do.
			if (after[1] == '^')
				operand_split = true;
			goto operated;
		}
		parsed_parameter p;
		bool always_assign = false;
		if (after.starts_with("::=")) {
			p.op = param_op::assign_default;
			p.argument = after.substr(3);
			always_assign = true;
		} else {
			char* const block = _blocks.take(after.size() + 1, 1);
			block[0] = 'x';
			copy_bytes(block + 1, after.data(), after.size());
			p = parse_parameter(std::string_view{block, after.size() + 1});
			if (!p.subscripts.empty())
				p.op = param_op::invalid;
		}
		if (p.op == param_op::invalid || p.op == param_op::length || p.op == param_op::none) {
			// Not one this evaluation builds: the plain path's, on a name, else a
			// bad substitution.
			if (nested || name.empty() || f.indirect)
				return false;
			char* const block = _blocks.take(rest.size() + 3, 1);
			block[0] = '$';
			block[1] = '{';
			copy_bytes(block + 2, rest.data(), rest.size());
			block[rest.size() + 2] = '}';
			words.truncate(0);
			const expansion_status s =
				expand_to_list(std::string_view{block, rest.size() + 3}, ctx, words, is_array);
			if (s != expansion_status::ok) {
				status = s;
				return true;
			}
		} else {
			bool absent = !found;
			if (!absent && p.colon) {
				absent = true;
				for (const std::string_view w : words)
					absent = absent && w.empty();
				absent = absent && words.size() <= 1;
			}
			// `split_words`: the word split as it is expanded, as shwordsplit
			// splits one - what `(A)` with `=` assigns, quoted parts whole.
			const auto argument_words = [&](std::string_view text, word_list& into, bool& array,
			                                bool split_words = false) {
				expand_context arg = brace_ctx(ctx);
				const zsh_opt::option_flags outer = _options;
				if (split_words) {
					arg.double_quoted = false;
					arg.substituted = true;
					_options.bits |= zsh_opt::flag(zsh_opt::opt::shwordsplit);
				}
				word_list texts{_pool, 8};
				if (operand_brace_words(text, arg, texts)) [[unlikely]] {
					for (size_t i = 0; i < texts.size() && !_fatal_error; ++i) {
						bool one = false;
						std::ignore = expand_to_list(texts[i], arg, into, one);
					}
					array = true;
					_options = outer;
					if (_fatal_error)
						status = expansion_status::expansion_error;
					return !_fatal_error;
				}
				const expansion_status s = expand_to_list(text, arg, into, array);
				_options = outer;
				if (s != expansion_status::ok)
					status = s;
				return s == expansion_status::ok;
			};
			switch (p.op) {
				// Under `=` zsh splits the word as shwordsplit would, quoted parts
				// whole, inside double quotes too, and the words stay apart.
				case param_op::use_default:
					if (absent) {
						words.truncate(0);
						if (!argument_words(p.argument, words, is_array, split_switch == 1))
							return true;
						if (split_switch == 1) {
							split_switch = 0;
							operand_split = is_array = true;
						}
					}
					break;
				case param_op::use_alternate:
					words.truncate(0);
					is_array = false;
					if (!absent) {
						if (!argument_words(p.argument, words, is_array, split_switch == 1))
							return true;
						if (split_switch == 1) {
							split_switch = 0;
							operand_split = is_array = true;
						}
					} else {
						words.push(std::string_view{});
					}
					break;
				case param_op::assign_default:
					if (absent || always_assign) {
						if ((!is_assignable_name(name) && !assigns_positional(name)) || nested) {
							report("%.*s: bad variable name", static_cast<int>(name.size()),
							       name.data());
							status = expansion_status::expansion_error;
							_fatal_error = true;
							return true;
						}
						words.truncate(0);
						if (!argument_words(p.argument, words, is_array, f.array != 0 && split_switch == 1))
							return true;
						if (f.array != 0) {
							if (split_switch == 1)
								split_switch = 0;  // split already, as it was assigned
							if (_assign != nullptr &&
							    !_assign->assign_array(name, std::span<const std::string_view>{
							                                     words.data(), words.size()}))
								refuse_assignment();
							is_array = true;
						} else {
							const std::string_view v = join_words(words, " ");
							words.truncate(0);
							words.push(v);
							is_array = false;
							if (!assign_subscripts.empty()) [[unlikely]] {
								if (!assign_subscripted(name, assign_subscripts, v,
								                        ctx.double_quoted))
									refuse_assignment();
							} else if (_assign != nullptr && !_assign->assign_parameter(name, v)) {
								refuse_assignment();
							}
						}
					}
					break;
				case param_op::error_if_unset:
					if (absent) {
						const std::string_view message =
							p.argument.empty()
								? unset_words(_options, p.colon)
								: expand_to_value(p.argument, brace_ctx(ctx));
						report_unset_message(name, message);
						status = expansion_status::parameter_unset;
						_fatal_error = true;
						return true;
					}
					break;
				case param_op::trim_prefix_short:
				case param_op::trim_prefix_long:
				case param_op::trim_suffix_short:
				case param_op::trim_suffix_long:
				case param_op::filter: {
					const std::string_view pat = filter_pattern(p.argument);
					const uint8_t dialect = p.op == param_op::filter ? dialect_of(pat) : 0;
					const bool prefix = p.op == param_op::trim_prefix_short ||
					                    p.op == param_op::trim_prefix_long;
					const bool longest = p.op == param_op::trim_prefix_long ||
					                     p.op == param_op::trim_suffix_long;
					size_t kept = 0;
					for (size_t i = 0; i < words.size(); ++i) {
						const std::string_view w = words[i];
						if (p.op == param_op::filter) {
							// `(M)` keeps what matches instead.
							if (pmatch(pat, w, dialect) == f.match)
								words[kept++] = w;
							continue;
						}
						words[kept++] = match_operator(w, pat, prefix, longest, f);
					}
					words.truncate(kept);
					if (p.op == param_op::filter && !is_array && kept == 0)
						words.push(std::string_view{});
					break;
				}
				case param_op::replace: {
					const std::string_view pat =
						is_plain_text(p.argument) ? p.argument : filter_pattern(p.argument);
					expand_context word = brace_ctx(ctx);
					word.pattern = false;
					// A pattern recording (#b) or (#m) expands the replacement
					// once per match instead.
					const uint8_t dialect = dialect_of(pat);
					const bool captured = dialect != 0 && !is_plain_text(p.replacement) &&
					                      needs_extended(pat, dialect) && [&] {
						const extended_pattern* x = extended_cached(pat, dialect);
						return x != nullptr && x->wants_captures();
					}();
					lazy_replacement lazy{p.replacement, word};
					std::string_view with = p.replacement;
					if (!captured && _options.on(zsh_opt::opt::basharrays)) {
						const bash_replacement bash = expand_bash_replacement(p.replacement);
						with = lazy.text = bash.text;
						lazy.ampersand = bash.active;
					} else if (!captured && !is_plain_text(p.replacement)) {
						with = expand_to_value(p.replacement, word);
					}
					if (!captured && !lazy.ampersand && !f.substring && f.nth <= 1) {
						// As without flags. replace_flagged tries every end at every
						// start: 10 s for 10 KB.
						char* const scratch =
							pat.find('\\') != std::string_view::npos ? _blocks.take(pat.size(), 1) : nullptr;
						const search_pattern search = prepare_search(
							pat, scratch,
							static_cast<uint8_t>(dialect | (_options.on(zsh_opt::opt::shglob) ? 0 : pattern_groups)));
						for (std::string_view& w : words) {
							tl::arena_array<char> built{_pool, 64};
							substitute(w, search, p.kind, with,
							           [&](std::string_view piece) { put_replaced(built, piece); });
							w = pin(std::string_view{built.data(), built.size()});
						}
						break;
					}
					for (size_t i = 0; i < words.size(); ++i)
						words[i] = replace_flagged(words[i], pat, p.kind, with, f,
						                           captured || lazy.ampersand ? &lazy : nullptr);
					break;
				}
				case param_op::substring: {
					substring_bounds bounds;
					const expansion_status evaluated =
						evaluate_substring(p.argument, p.length, p.has_length,
						                   nested ? std::string_view{} : name, assign_subscripts, bounds);
					if (evaluated != expansion_status::ok) {
						status = evaluated;
						return true;
					}
					if (!nested && (name == "@" || name == "*")) {
						// The positional parameters count from `$0`, as the plain
						// `${@:1:2}` does: offset 1 is `$1`, offset 0 takes `$0` too.
						size_t first = 0;
						size_t last = 0;
						if (!slice_arguments(bounds, first, last)) {
							status = expansion_status::expansion_error;
							return true;
						}
						words.truncate(0);
						for (size_t i = first; i < last; ++i) {
							std::string_view arg = _params.script_name_value();
							if (i == 0 || _params.positional_at(i, arg))
								words.push(pin(arg));
						}
						is_array = true;
						if (joined) {
							const std::string_view w = join_words(words, f.has_join ? f.join : ifs_first());
							words.truncate(0);
							words.push(w);
							is_array = false;
						}
					} else if (is_array || (joined && !nested)) {
						// Elements, inside quotes too: `"${(U)a:1}"` leaves out the
						// first, and joins after.
						if (joined) {
							words.truncate(0);
							for (const std::string_view w : apart)
								words.push(w);
						}
						uint32_t first = 0;
						uint32_t last = 0;
						if (!slice_elements(static_cast<uint32_t>(words.size()), bounds, first, last)) {
							status = expansion_status::expansion_error;
							return true;
						}
						size_t kept = 0;
						for (uint32_t i = first; i < last; ++i)
							words[kept++] = words[i];
						words.truncate(kept);
						if (joined) {
							const std::string_view w = join_words(words, f.has_join ? f.join : ifs_first());
							words.truncate(0);
							words.push(w);
						}
					} else {
						std::string_view sliced;
						if (!slice_characters(words.size() == 0 ? std::string_view{} : words[0], bounds,
						                      sliced)) {
							status = expansion_status::expansion_error;
							return true;
						}
						words.truncate(0);
						words.push(sliced);
					}
					// `${x:1:2:h}` (#372): the slice, then its modifiers.
					if (!p.replacement.empty()) {
						const expansion_status modified = apply_modifiers(p.replacement, words);
						if (modified != expansion_status::ok) {
							status = modified;
							return true;
						}
					}
					break;
				}
				case param_op::modify: {
					// zsh's modifiers (#372), the same rule 7 as the operators: each
					// word of this level.
					if (!zsh_expansion())
						return false;
					const expansion_status modified = apply_modifiers(p.argument, words);
					if (modified != expansion_status::ok) {
						status = modified;
						return true;
					}
					break;
				}
				case param_op::change_case: {
					// bash's (#429), behind zsh's flags in the bash preset only.
					if (!_options.on(zsh_opt::opt::basharrays))
						return false;
					const std::string_view pat =
						p.argument.empty() ? p.argument : filter_pattern(p.argument);
					for (size_t i = 0; i < words.size(); ++i)
						words[i] = case_changed(words[i], p.replacement, pat);
					break;
				}
				case param_op::none:
				case param_op::length:
				case param_op::invalid:
					break;
			}
		}
	}
operated:

	// 9: the length - of the words, or with `(c)` of their characters as if
	// joined by blanks, or with `(w)`/`(W)` of the words a split makes.
	if (length) {
		size_t n = 0;
		if (f.count_words || f.count_empty_words) {
			for (const std::string_view w : words) {
				if (f.has_split) {
					size_t from = 0;
					for (;;) {
						const size_t hit = f.split.empty() ? (from < w.size() ? from + 1 : w.npos)
						                                   : w.find(f.split, from);
						const size_t piece_end = hit == w.npos ? w.size() : hit;
						if (f.count_empty_words || piece_end > from)
							++n;
						if (hit == w.npos)
							break;
						from = hit + (f.split.empty() ? 0 : f.split.size());
					}
				} else {
					split_on_ifs(w, _params.ifs(), [&](std::string_view piece) {
						if (f.count_empty_words || !piece.empty())
							++n;
					});
				}
			}
		} else if (is_array && !f.count_chars) {
			n = words.size();
		} else {
			for (size_t i = 0; i < words.size(); ++i)
				n += grapheme::characters(words[i]) + (i > 0 ? 1 : 0);
		}
		char digits[24];
		const int k = std::snprintf(digits, sizeof(digits), "%zu", n);
		words.truncate(0);
		words.push(pin(std::string_view{digits, k > 0 ? static_cast<size_t>(k) : 0}));
		is_array = false;
	}

	// 10: forced joining - `(j)`, or a split to come without `(@)`.
	// Where one string is wanted - an assignment, a side of `[[ ]]`, a case
	// subject, a here-string - zsh joins now and neither splits nor sorts:
	// `x=${(f)y}` keeps the newlines (#347). A level inside it is a list.
	const bool one_string = !ctx.fields && !ctx.in_braces;
	const bool splitting = !one_string && (f.has_split || split_switch == 1);
	// `${(~j.|.)a}`: the string between the words is a pattern and the words are
	// not (#347), so they are kept apart until they are written.
	const bool pattern_join =
		f.join_is_pattern && is_array && !ctx.double_quoted && !_keep_elements && !splitting && !f.lex &&
		!f.eval && !(glob_switch == 1 || (glob_switch != 0 && _options.on(zsh_opt::opt::globsubst)));
	if (!pattern_join && !joined && is_array && (f.has_join || ((one_string || splitting) && !f.at))) {
		const std::string_view w = join_words(words, f.has_join ? f.join : ifs_first());
		words.truncate(0);
		words.push(w);
		is_array = false;
	}

	// 11: splitting - on `(s)`'s string, on IFS for `=`, or under shwordsplit
	// unquoted.
	bool split_done = operand_split;
	const bool shell_split = !one_string && !f.has_split && split_switch != 0 && !ctx.double_quoted &&
	                         (split_switch == 1 || _options.on(zsh_opt::opt::shwordsplit));
	if (shell_split && f.operator_only && split_switch != 1 && !_keep_elements) {
		// Laid out as `${a[@]}` is: an IFS that is no white space keeps an
		// empty element, and the empty field in `a::b`.
		const bool glob = glob_switch == 1 ||
		                  (glob_switch != 0 && _options.on(zsh_opt::opt::globsubst));
		for (size_t i = 0; i < words.size(); ++i) {
			if (i > 0)
				next_split_element(out);
			if (glob && has_pattern_characters(words[i], glob_characters()))
				_field_globbable = true;
			append_split(words[i], out);
		}
		end_split();
		no_content = words.size() == 0;
		return true;
	}
	if ((f.has_split && !one_string) || shell_split) {
		word_list split{_pool, 16};
		for (const std::string_view w : words) {
			if (!f.has_split) {
				split_on_ifs(w, _params.ifs(), [&](std::string_view piece) { split.push(piece); }, true);
				continue;
			}
			if (f.split.empty()) {
				for (size_t i = 0; i < w.size();) {
					const size_t n = grapheme::character_length(w, i);
					split.push(w.substr(i, n));
					i += n;
				}
				continue;
			}
			size_t from = 0;
			for (;;) {
				const size_t hit = w.find(f.split, from);
				split.push(w.substr(from, hit == w.npos ? w.npos : hit - from));
				if (hit == w.npos)
					break;
				if ((split.size() & 4095) == 0 && tl::memory_limit::passed()) [[unlikely]] {
					too_large("expansion");
					status = expansion_status::expansion_error;
					return true;
				}
				from = hit + f.split.size();
			}
		}
		words.truncate(0);
		for (size_t i = 0; i < split.size(); ++i) {
			// Inside double quotes without `(@)`, a split drops its empty words -
			// all but the first and the last, which zsh keeps.
			if (f.has_split && ctx.double_quoted && !f.at && split[i].empty() && i != 0 &&
			    i + 1 != split.size())
				continue;
			words.push(split[i]);
		}
		if (f.has_split && ctx.double_quoted && words.size() == 0)
			words.push(std::string_view{});  // quoted, no text is one word, `(@)` or not
		is_array = true;
		split_done = true;
	}

	// 8: `(#)`, each word evaluated and taken as a character code - after the
	// split, as zsh does it: `${(#)=:-97 98}` is `a b`.
	if (f.char_eval) {
		for (size_t i = 0; i < words.size(); ++i) {
			int64_t code = 0;
			if (evaluate_arithmetic(words[i], code) != expansion_status::ok) {
				status = expansion_status::expansion_error;
				return true;
			}
			char utf8[4];
			size_t n = 0;
			const auto v = static_cast<uint32_t>(code);
			if (v < 0x80) {
				utf8[n++] = static_cast<char>(v);
			} else if (v < 0x800) {
				utf8[n++] = static_cast<char>(0xc0 | (v >> 6));
				utf8[n++] = static_cast<char>(0x80 | (v & 0x3f));
			} else if (v < 0x10000) {
				utf8[n++] = static_cast<char>(0xe0 | (v >> 12));
				utf8[n++] = static_cast<char>(0x80 | ((v >> 6) & 0x3f));
				utf8[n++] = static_cast<char>(0x80 | (v & 0x3f));
			} else {
				utf8[n++] = static_cast<char>(0xf0 | ((v >> 18) & 0x07));
				utf8[n++] = static_cast<char>(0x80 | ((v >> 12) & 0x3f));
				utf8[n++] = static_cast<char>(0x80 | ((v >> 6) & 0x3f));
				utf8[n++] = static_cast<char>(0x80 | (v & 0x3f));
			}
			words[i] = pin(std::string_view{utf8, n});
		}
	}

	// An Array with nothing in it is one empty word to what can make something of
	// one: `${(q)a}` is `''` and `${(l:2:)a}` two blanks. Not with `[@]` or `(@)`.
	if ((f.quote != 0 || f.left.on || f.right.on) && words.size() == 0 && is_array && !f.at &&
	    !as_fields && !rc_elements)
		words.push(std::string_view{});

	// The transformations that rewrite each word.
	const auto rewrite = [&](auto&& each) {
		for (size_t i = 0; i < words.size(); ++i) {
			tl::arena_array<char> built{_pool, 64};
			each(words[i], built);
			words[i] = pin(std::string_view{built.data(), built.size()});
		}
	};
	// 12: case.
	if (f.case_mode != 0) {
		// Every character by Unicode's simple case mapping (#397), and for (C)
		// a word starts after any character that is not [:alnum:].
		const unicode::case_change mode = f.case_mode == 'L'   ? unicode::case_change::lower
		                                  : f.case_mode == 'U' ? unicode::case_change::upper
		                                                       : unicode::case_change::capitalize;
		rewrite([&](std::string_view w, tl::arena_array<char>& b) {
			unicode::change_case(w, mode, [&](char c) { b.push(c); });
		});
	}
	// 13: escapes, then prompt sequences (#370): `(%)` the escapes, `(%%)` a
	// prompt's whole expansion. A source with no shell behind it has only `%%`.
	if (f.escapes)
		rewrite([&](std::string_view w, tl::arena_array<char>& b) { process_escapes(w, f.escape_options, b); });
	if (f.percent != 0) {
		rewrite([&](std::string_view w, tl::arena_array<char>& b) {
			tl::string expanded;
			if (_params.expand_prompt(w, f.percent >= 2, expanded)) {
				for (const char c : expanded.view())
					b.push(c);
				return;
			}
			for (size_t i = 0; i < w.size(); ++i) {
				if (w[i] == '%' && i + 1 < w.size() && w[i + 1] == '%')
					++i;
				b.push(w[i]);
			}
		});
	}
	// 14: quoting and unquoting.
	if (f.quoting < 0) {
		for (int level = f.quoting; level < 0; ++level) {
			for (size_t i = 0; i < words.size(); ++i) {
				tl::arena_array<char> built{_pool, 64};
				char unmatched = 0;
				if (!remove_quotes(words[i], _options.on(zsh_opt::opt::rcquotes), built, unmatched)) {
					if (f.report_errors) {
						fail("unmatched %c", unmatched);
						status = expansion_status::expansion_error;
						_fatal_error = true;
						return true;
					}
					continue;
				}
				words[i] = pin(std::string_view{built.data(), built.size()});
			}
		}
	}
	if (f.pattern_quote) {
		rewrite([&](std::string_view w, tl::arena_array<char>& b) {
			for (const char c : w) {
				if (std::string_view{"*?[]<>()|^#~\\"}.find(c) != std::string_view::npos)
					b.push('\\');
				b.push(c);
			}
		});
	}
	if (f.quote != 0) {
		static constexpr auto magic = static_cast<size_t>(zsh_opt::row("magicequalsubst"));
		const quoting_rules rules = f.quote == 1 ? quoting_rules{_params.option_flipped(magic),
		                                                         _options.on(zsh_opt::opt::extendedglob)}
		                                         : quoting_rules{};
		rewrite([&](std::string_view w, tl::arena_array<char>& b) {
			if (f.quote_style == '\'') {
				b.push('\'');
				copy_bytes(b.extend(w.size()), w.data(), w.size());
				b.push('\'');
			} else if (f.quote_style != 0)
				quote_minimal(w, f.quote_style == '+', _options.on(zsh_opt::opt::rcquotes), rules, b);
			else if (f.quote == 1)
				quote_backslashes(w, rules, b);
			else if (f.quote == 2)
				quote_single(w, _options.on(zsh_opt::opt::rcquotes), b);
			else if (f.quote == 3)
				quote_double(w, b);
			else
				quote_dollar(w, false, b);
		});
	}
	// 15: a directory as `~`.
	if (f.directories) {
		const std::string_view home = _params.home_directory();
		rewrite([&](std::string_view w, tl::arena_array<char>& b) {
			const directory_base base = _params.directory_base_of(w, home);
			if (under_directory(w, base.path)) {
				b.push('~');
				copy_bytes(b.extend(base.name.size()), base.name.data(), base.name.size());
				w.remove_prefix(base.path.size());
			}
			copy_bytes(b.extend(w.size()), w.data(), w.size());
		});
	}
	// 16: visible.
	if (f.visible)
		rewrite([&](std::string_view w, tl::arena_array<char>& b) { make_visible(w, b); });
	// 17: lexical splitting.
	if (f.lex) {
		word_list lexed{_pool, 16};
		for (const std::string_view w : words)
			lex_words(w, f.lex_keep_comments, f.lex_strip_comments, f.lex_newline_blank,
			          [&](std::string_view written, size_t digit, std::string_view shown) {
						  if (digit == 0)
							  return shown;
						  char both[8] = {written[0]};
						  copy_bytes(both + 1, shown.data(), shown.size());
						  return pin({both, shown.size() + 1});
					  },
			          [&](std::string_view piece) { lexed.push(piece); });
		words.truncate(0);
		for (const std::string_view w : lexed)
			words.push(w);
		if (ctx.double_quoted && words.size() == 0)
			words.push(std::string_view{});
		is_array = true;
		split_done = true;
	}
	// 18: unique - the first of equal words kept.
	if (f.unique && !pattern_join && !one_string && words.size() > 1) {
		const auto count = static_cast<uint32_t>(words.size());
		tl::vector<uint32_t> repeats;
		find_repeats(count, 0, count, [&words](uint32_t i) { return words[i]; }, repeats);
		size_t kept = 0;
		size_t next = 0;
		for (uint32_t i = 0; i < count; ++i) {
			if (next < repeats.size() && repeats[next] == i)
				++next;
			else
				words[kept++] = words[i];
		}
		words.truncate(kept);
	}
	// 19: ordering. The locale's order (#486), which is byte order without one
	// and under C, and words that compare equal keep their order, as zsh's do:
	// std::sort over (word, index) pairs, the index breaking ties, so the order
	// is total and nothing allocates (std::stable_sort would, and the release
	// link has no operator new for it).
	if (f.sort && !pattern_join && !one_string && is_array && words.size() > 1) {
		if (f.sort_index) {
			if (f.sort_descending)
				std::reverse(words.begin(), words.end());
		} else {
			struct ranked {
				std::string_view word;
				size_t index;
				const char* key;  // for the locale: NUL-terminated, lowered under (i)
			};
			const ::locale_t locale = collate::named(collate::sorting_name(
				[this](std::string_view name, std::string_view& value) { return _params.lookup(name, value); }));
			// Twice the words: the merge sort's spare half.
			tl::arena_array<ranked> order{_pool, f.sort_numeric && locale != nullptr ? words.size() * 2
			                                                                         : words.size()};
			for (size_t i = 0; i < words.size(); ++i) {
				const std::string_view word = words[i];
				char* key = nullptr;
				if (locale != nullptr) {
					key = _blocks.take(word.size() + 1, 1);
					copy_bytes(key, word.data(), word.size());
					key[word.size()] = '\0';
					if (f.sort_fold)
						for (size_t k = 0; k < word.size(); ++k)
							key[k] = ascii_lower(key[k]);
				}
				order.push(ranked{word, i, key});
			}
			const bool numeric = f.sort_numeric;
			const bool fold = f.sort_fold;
			const bool signed_numbers = f.sort_signed;
			const bool descending = f.sort_descending;
			const auto compare = [&](const ranked& a, const ranked& b) {
				bool by_number = false;
				int c = numeric ? compare_numeric(a.word, b.word, fold, signed_numbers, by_number)
				        : locale != nullptr ? 0
				        : fold  ? compare_folded(a.word, b.word)
				                : a.word.compare(b.word);
				if (locale != nullptr && !by_number)
					c = collate_values({a.key, a.word.size()}, {b.key, b.word.size()}, locale);
				if (c == 0)
					return a.index < b.index ? -1 : 1;
				return descending ? -c : c;
			};
			// Numbers and a locale together may be no order at all; see merge_sort.
			if (numeric && locale != nullptr)
				tl::merge_sort(order.begin(), order.size(), order.end(), compare);
			else
				std::sort(order.begin(), order.end(),
				          [&](const ranked& a, const ranked& b) { return compare(a, b) < 0; });
			for (size_t i = 0; i < words.size(); ++i)
				words[i] = order[i].word;
		}
	}
	// 21: re-evaluation - parameters, commands and arithmetic in each word,
	// whose quotes stay; unquoted, what a command substitution gives splits.
	if (f.eval) {
		word_list evaluated{_pool, 8};
		for (const std::string_view w : words) {
			expand_context e = ctx;
			e.mode = lex_mode::here_doc_body;
			e.in_braces = false;
			bool array = false;
			const bool outer = std::exchange(_evaluating, true);
			const size_t before = evaluated.size();
			const expansion_status s = expand_to_list(w, e, evaluated, array);
			_evaluating = outer;
			if (s == expansion_status::malformed_expansion && !_fatal_error) {
				evaluated.truncate(before);
				evaluated.push({});
				continue;
			}
			if (s != expansion_status::ok) {
				status = s;
				return true;
			}
		}
		words.truncate(0);
		for (const std::string_view w : evaluated)
			words.push(w);
		if (words.size() != 1)
			is_array = true;
	}
	// 22: padding. Widths, fills and `first` strings all count characters, so
	// a multibyte fill (`(l.3..¥.)`) pads by whole characters.
	if (f.left.on || f.right.on) {
		// The k-th character of `fill`, cyclically; a space when there is none.
		const auto fill_char = [](std::string_view fill, size_t k) -> std::string_view {
			if (fill.empty())
				return " ";
			const size_t n = grapheme::characters(fill);
			const size_t at = grapheme::advance_characters(fill, 0, k % n);
			return fill.substr(at, grapheme::character_length(fill, at));
		};
		const auto push = [](tl::arena_array<char>& b, std::string_view text) {
			copy_bytes(b.extend(text.size()), text.data(), text.size());
		};
		rewrite([&](std::string_view w, tl::arena_array<char>& b) {
			const size_t chars = grapheme::characters(w);
			const auto offset = [&](size_t k) { return grapheme::advance_characters(w, 0, k); };
			// The fill of a width the limit has no room for is not begun.
			for (const auto* const side : {&f.left, &f.right}) {
				if (!side->on || side->width < static_cast<int64_t>(tl::memory_limit::kCounted))
					continue;
				const size_t unit = side->fill.empty()
				                        ? 1
				                        : side->fill.size() / grapheme::characters(side->fill) + 1;
				const auto width = static_cast<size_t>(side->width);
				if (width > SIZE_MAX / 8 || !tl::memory_limit::has_room(width * unit)) {
					too_large("expansion");
					return;
				}
			}
			size_t left_width = f.left.on ? static_cast<size_t>(f.left.width < 0 ? 0 : f.left.width) : 0;
			size_t right_width = f.right.on ? static_cast<size_t>(f.right.width < 0 ? 0 : f.right.width) : 0;
			// Both: the left takes the first half of the word, the right the rest.
			const size_t left_chars = f.left.on && f.right.on ? chars / 2 : (f.left.on ? chars : 0);
			std::string_view left_part = w.substr(0, offset(left_chars));
			std::string_view right_part = w.substr(left_part.size());
			const size_t right_chars = chars - left_chars;
			if (f.left.on) {
				if (left_chars >= left_width) {
					left_part = left_part.substr(grapheme::advance_characters(left_part, 0, left_chars - left_width));
				} else {
					const size_t pad = left_width - left_chars;
					// `first` beside the word, then `fill` repeated outwards.
					const std::string_view first = f.left.has_first ? f.left.first : std::string_view{};
					const size_t first_chars = grapheme::characters(first);
					const size_t first_n = first_chars < pad ? first_chars : pad;
					const size_t fill_n = pad - first_n;
					const std::string_view fill = f.left.fill;
					const size_t fill_chars = fill.empty() ? 1 : grapheme::characters(fill);
					for (size_t k = 0; k < fill_n; ++k) {
						const size_t from_word = fill_n - 1 - k;
						push(b, fill_char(fill, fill_chars - 1 - from_word % fill_chars));
					}
					push(b, first.substr(grapheme::advance_characters(first, 0, first_chars - first_n)));
				}
				push(b, left_part);
			} else {
				push(b, left_part);
			}
			if (f.right.on) {
				if (right_chars >= right_width) {
					push(b, right_part.substr(0, grapheme::advance_characters(right_part, 0, right_width)));
				} else {
					push(b, right_part);
					const size_t pad = right_width - right_chars;
					const std::string_view first = f.right.has_first ? f.right.first : std::string_view{};
					const size_t first_chars = grapheme::characters(first);
					const size_t first_n = first_chars < pad ? first_chars : pad;
					push(b, first.substr(0, grapheme::advance_characters(first, 0, first_n)));
					for (size_t k = 0; k < pad - first_n; ++k)
						push(b, fill_char(f.right.fill, k));
				}
			} else {
				push(b, right_part);
			}
		});
	}

	if (pattern_join) [[unlikely]] {
		if (has_pattern_characters(f.join, glob_characters()))
			_field_globbable = true;
		for (size_t i = 0; i < words.size(); ++i) {
			if (i > 0) {
				note_alternatives(f.join, ctx);
				append(f.join);
			}
			append_quoted(words[i], ctx);
		}
		_field_started = true;
		return true;
	}
	const bool glob = glob_switch == 1 || (glob_switch != 0 && _options.on(zsh_opt::opt::globsubst));
	const bool separate = at_flag || split_done || (f.eval && words.size() != 1 && !ctx.double_quoted);
	_rc_elements = rc_elements;
	emit_flag_words(words, is_array, separate, glob, ctx, out, no_content);
	_rc_elements = false;
	if (_fatal_error && status == expansion_status::ok)
		status = expansion_status::expansion_error;
	return true;
}

[[gnu::noinline]] expansion_status expander::expand_modifier_operator(
	std::string_view name, bool found, std::string_view body, expand_context ctx,
	tl::arena_array<std::string_view>& out, bool& nothing) noexcept {
	if (!zsh_expansion()) {
		bad_substitution(body);
		_fatal_error = true;
		return expansion_status::expansion_error;
	}
	if (!found && name != "@" && name != "*" && report_unset(name))
		return expansion_status::parameter_unset;
	expansion_status status = expansion_status::ok;
	if (!expand_with_flags(flag_spec{}, parameter_body(without_continuations(body)), ctx, out, status,
	                       nothing)) {
		bad_substitution(body);
		_fatal_error = true;
		return expansion_status::expansion_error;
	}
	return status;
}

// bash 5.3's case modification (#429). The pattern is matched against one
// character at a time - a code point, not a grapheme, as bash reads it - so
// `${x^^ll}` changes nothing and `${x^^*}` everything. The single operators
// look at the first character only: `${x^[e]}` on `hello` is `hello`. The
// mapping is Unicode's simple one, (U)'s and typeset -u's (#397), so `ß`
// stays and `ÿ` becomes `Ÿ`, as bash 5.3 gives in a UTF-8 locale; lesh reads
// every word as UTF-8, where bash in the C locale maps ASCII only. `~`
// toggles: a character with a lower case is lowered, any other raised.
std::string_view expander::case_changed(std::string_view value, std::string_view spelling,
                                        std::string_view pattern) noexcept {
	const char mode = spelling[0];
	const bool every = spelling.size() == 2;
	tl::arena_array<char> built{_pool, value.size() + 8};
	for (size_t i = 0; i < value.size();) {
		const grapheme::decoded d = grapheme::decode(value, i);
		const size_t length = d.valid ? d.length : 1;
		const std::string_view character = value.substr(i, length);
		if ((!every && i > 0) || !d.valid ||
		    (!pattern.empty() && !pmatch(pattern, character))) {
			copy_bytes(built.extend(length), character.data(), length);
			i += length;
			if (!every) {
				const std::string_view rest = value.substr(i);
				copy_bytes(built.extend(rest.size()), rest.data(), rest.size());
				break;
			}
			continue;
		}
		char32_t mapped = d.cp;
		if (mode == '^') {
			mapped = unicode::to_upper(d.cp);
		} else if (mode == ',') {
			mapped = unicode::to_lower(d.cp);
		} else {
			mapped = unicode::to_lower(d.cp);
			if (mapped == d.cp)
				mapped = unicode::to_upper(d.cp);
		}
		char bytes[4];
		const size_t n = unicode::encode_utf8(mapped, bytes);
		copy_bytes(built.extend(n), bytes, n);
		i += length;
	}
	return pin(std::string_view{built.data(), built.size()});
}

[[gnu::noinline]] expansion_status expander::expand_case_operator(
	std::string_view name, bool found, std::string_view value, std::string_view spelling,
	std::string_view argument, std::string_view body, expand_context ctx,
	tl::arena_array<std::string_view>& out, bool& nothing) noexcept {
	if (!_options.on(zsh_opt::opt::basharrays)) {
		bad_substitution(body);
		_fatal_error = true;
		return expansion_status::expansion_error;
	}
	// The pattern is not content of the word, and may assign the variable.
	const bool outer_empty_at = _saw_empty_at;
	const uint8_t outer_other = _saw_other_content;
	value = pin_value(value, argument);
	const std::string_view pat = argument.empty() ? argument : filter_pattern(argument);
	_saw_empty_at = outer_empty_at;
	_saw_other_content = outer_other;
	if (name == "@" || name == "*") {
		if (name == "*" && ctx.double_quoted) {
			// Each argument on its own, then joined: `"${*^}"` on `ab cd` is
			// `Ab Cd`.
			const std::string_view sep = _params.ifs();
			for (size_t i = 1; i <= _params.positional_count(); ++i) {
				std::string_view arg;
				if (!_params.positional_at(i, arg))
					continue;
				if (i > 1 && !sep.empty())
					append_value(sep.substr(0, 1), ctx);
				append_value(case_changed(arg, spelling, pat), ctx);
			}
			_field_started = true;
			return expansion_status::ok;
		}
		each_argument(value_joiner(name == "@" && !ctx.double_quoted), ctx, out, nothing, [&](std::string_view arg, const auto& into) {
			into(case_changed(arg, spelling, pat));
		});
		return expansion_status::ok;
	}
	if (!found) {
		if (report_unset(name))
			return expansion_status::parameter_unset;
		value = {};
	}
	const std::string_view built = case_changed(value, spelling, pat);
	if (ctx.split)
		append_unquoted(built, ctx, _options.on(zsh_opt::opt::shwordsplit), out);
	else
		append_value(built, ctx);
	return expansion_status::ok;
}

[[gnu::noinline]] expansion_status expander::case_elements(
	const selection& sel, std::string_view spelling, std::string_view argument,
	std::string_view body, expand_context ctx, tl::arena_array<std::string_view>& out,
	bool& nothing) noexcept {
	if (!_options.on(zsh_opt::opt::basharrays)) {
		bad_substitution(body);
		_fatal_error = true;
		return expansion_status::expansion_error;
	}
	// COPIED before the pattern is expanded, which may write the variable
	// `sel` views (array_view's rule).
	const uint32_t n = sel.last - sel.first;
	auto* const views = reinterpret_cast<std::string_view*>(
		_blocks.take((n == 0 ? 1 : n) * sizeof(std::string_view), alignof(std::string_view)));
	for (uint32_t i = 0; i < n; ++i)
		views[i] = sel.elements[sel.first + i];
	const array_view copy = pack_views(views, n);
	const std::string_view pat = argument.empty() ? argument : filter_pattern(argument);
	for (uint32_t i = 0; i < n; ++i)
		views[i] = case_changed(copy[i], spelling, pat);
	nothing = !emit_elements(pack_views(views, n), 0, n, sel.as_fields, ctx, out);
	return expansion_status::ok;
}

namespace {

// bash 5.3's `@Q`: single quotes, or `$'...'` when a byte does not print.
void quote_as_bash(std::string_view w, tl::arena_array<char>& out) {
	tl::string built;
	if (!modifier::append_ansi_c_quoted(w, built)) {
		quote_single(w, false, out);
		return;
	}
	copy_bytes(out.extend(built.size()), built.data(), built.size());
}

} // namespace

void write_visible(std::FILE* out, std::string_view text) {
	struct {
		std::FILE* file;
		void push(char c) { std::fputc(c, file); }
	} to{out};
	make_visible(text, to);
}

void write_visible(std::FILE* out, const char* fmt, std::va_list args) {
	char small[512];
	std::va_list again;
	va_copy(again, args);
	const int n = std::vsnprintf(small, sizeof small, fmt, args);
	if (n >= static_cast<int>(sizeof small)) {
		tl::string big;
		big.resize(static_cast<size_t>(n) + 1);
		(void)std::vsnprintf(big.data(), big.size(), fmt, again);
		write_visible(out, big.view().substr(0, static_cast<size_t>(n)));
	} else if (n > 0) {
		write_visible(out, std::string_view{small, static_cast<size_t>(n)});
	}
	va_end(again);
}

// One value through bash's `@` operator, for the letters that read a value.
std::string_view expander::transformed(char letter, std::string_view value) noexcept {
	switch (letter) {
		case 'U': return case_changed(value, "^^", {});
		case 'u': return case_changed(value, "^", {});
		case 'L': return case_changed(value, ",,", {});
		case 'P': {
			tl::string expanded;
			if (!_params.expand_prompt(value, true, expanded))
				return value;
			return pin(expanded.view());
		}
		case 'E': {
			tl::arena_array<char> built{_pool, value.size() + 8};
			for (size_t i = 0; i < value.size();) {
				const syntax::ansi_c_step step = syntax::decode_ansi_c_escape(value, i);
				if (step.truncates)
					break;
				for (uint8_t k = 0; k < step.count; ++k)
					built.push(static_cast<char>(step.bytes[k]));
				i += step.consumed;
			}
			return pin(std::string_view{built.data(), built.size()});
		}
		default: {
			tl::arena_array<char> built{_pool, value.size() + 8};
			quote_as_bash(value, built);
			return pin(std::string_view{built.data(), built.size()});
		}
	}
}

// bash's `${name@Q}` and its other letters (#469), on a parameter, an element
// or a whole Array:
//   Q quotes, E decodes `$'...'` escapes, P expands as a prompt, U u L change
//   case, a gives the attribute letters, A the declaration, K and k an Array's
//   indices with its elements - one word with the elements quoted, or a word
//   for each.
bool expander::expand_transformed(std::string_view pbody, expand_context ctx,
                                  tl::arena_array<std::string_view>& out, expansion_status& status,
                                  bool& no_content) noexcept {
	const size_t n = pbody.empty() ? 0 : parameter_name_length(pbody);
	if (n == 0)
		return false;
	const std::string_view name = pbody.substr(0, n);
	size_t at = n;
	if (at < pbody.size() && pbody[at] == '[') {
		at = subscript_run(pbody, at, false);
		if (at == std::string_view::npos || !is_assignable_name(name))
			return false;
	}
	if (at + 2 != pbody.size() || pbody[at] != '@')
		return false;
	const char letter = pbody[at + 1];
	// Nobody asks what an unset name's letter means.
	if (parameter_value held;
	    std::string_view{"QEPAaKkUuL"}.find(letter) == std::string_view::npos &&
	    (at != n || !is_assignable_name(name) || _params.lookup_value(name, held))) {
		_zsh_exit = true;  // and an unknown one ends the script
		return false;
	}
	const std::string_view subscripts = pbody.substr(n, at - n);
	const bool arguments = name == "@" || name == "*";
	const bool variable = is_assignable_name(name);

	word_list words{_pool, 8};
	bool whole = arguments;
	bool as_fields = name == "@";
	bool found = true;
	const parameter_value* listed = nullptr;
	parameter_value v;
	if (arguments) {
		for (size_t i = 1; i <= _params.positional_count(); ++i)
			if (std::string_view arg; _params.positional_at(i, arg))
				words.push(pin(arg));
	} else if (subscripts == "[@]" || subscripts == "[*]") {
		whole = true;
		as_fields = subscripts == "[@]";
		found = _params.lookup_value(name, v);
		if (found && v.is_array) {
			listed = &v;
			for (uint32_t i = 0; i < v.elements.count; ++i)
				words.push(v.elements[i]);
		} else if (found) {
			words.push(v.scalar);
			whole = letter != 'A';  // `${s[@]@A}` is `${s@A}`
		}
	} else {
		selection sel;
		if (variable && (!subscripts.empty() ||
		                 (_params.lookup_value(name, v) && v.is_array))) {
			const expansion_status selected =
				select_subscripts(name, subscripts.empty() ? "[0]" : subscripts, false, sel);
			if (selected != expansion_status::ok) {
				status = selected;
				return true;
			}
			found = sel.found;
			words.push(sel.scalar);
		} else {
			std::string_view value;
			bool is_array = false;
			found = lookup_parameter(name, value, is_array);
			words.push(value);
		}
	}

	tl::string text;
	if (letter == 'a' || letter == 'A') {
		const bool declared = variable && _params.attribute_letters(name, text);
		if (!found && !declared && !whole && report_unset(name)) {
			status = expansion_status::parameter_unset;
			return true;
		}
		if (letter == 'a') {
			if (!whole || words.size() == 0) {
				words.truncate(0);
				// One given `()` has no element to name them for; one with no value has.
				if (!whole || (declared && !found))
					words.push(pin(text.view()));
			} else {
				const std::string_view letters = pin(text.view());
				for (std::string_view& w : words)
					w = letters;
				if (letters.empty() && as_fields && !arguments)
					words.truncate(0);  // a scalar's: no field
			}
		} else if (whole) {
			// `"${a[@]@A}"` is a field for each word of the declaration when IFS
			// has a space, and any other form of it one text.
			text.clear();
			size_t starts[2] = {};
			if (arguments && words.size() != 0) {
				text.append("set --");
				for (std::string_view& w : words) {
					w = pin(transformed('Q', w));
					text.push_back(' ');
					text.append(w);
				}
				starts[0] = 4;
			} else if (declared) {
				_params.declaration_of(name, text);
				words.truncate(0);
				starts[0] = text.view().find(' ') + 1;
				starts[1] = starts[0] == 0 ? 0 : text.view().find(' ', starts[0]) + 1;
			}
			const std::string_view all = pin(text.view());
			const std::string_view ifs = _params.ifs();
			if ((!ifs.empty() && ifs.find(' ') == std::string_view::npos) || !as_fields || !ctx.double_quoted || !ctx.fields || starts[0] == 0) {
				words.truncate(0);
				if (!all.empty())
					words.push(all);
			} else if (arguments) {
				word_list with_set{_pool, words.size() + 2};
				with_set.push("set");
				with_set.push("--");
				for (const std::string_view w : words)
					with_set.push(w);
				words.truncate(0);
				for (const std::string_view w : with_set)
					words.push(w);
			} else {
				words.push(all.substr(0, starts[0] - 1));
				if (starts[1] != 0)
					words.push(all.substr(starts[0], starts[1] - starts[0] - 1));
				words.push(all.substr(std::max(starts[0], starts[1])));
			}
		} else {
			const std::string_view letters = pin(text.view());
			text.clear();
			if (declared && (found || !letters.empty())) {
				if (!letters.empty()) {
					text.append("declare -");
					text.append(letters);
					text.push_back(' ');
				}
				text.append(name);
				if (found) {
					text.push_back('=');
					text.append(transformed('Q', words[0]));
				}
			}
			words[0] = pin(text.view());
		}
	} else {
		if (!found && !whole) {
			if (report_unset(name)) {
				status = expansion_status::parameter_unset;
				return true;
			}
			words[0] = {};
		} else if (listed != nullptr && (letter == 'K' || letter == 'k')) {
			const bool hash = listed->is_hash();
			const array_view keys = hash ? keys_of(name, *listed) : array_view{};
			const array_indices gapped = _params.lookup_indices(name);
			word_list pairs{_pool, words.size() * 2 + 1};
			for (uint32_t i = 0; i < words.size(); ++i) {
				char digits[24];
				const int written = std::snprintf(
					digits, sizeof digits, "%lld",
					gapped.count != 0 ? static_cast<long long>(gapped.at[i]) : static_cast<long long>(i));
				pairs.push(hash ? keys[i] : pin({digits, static_cast<size_t>(written)}));
				pairs.push(words[i]);
			}
			words.truncate(0);
			if (letter == 'k') {
				for (const std::string_view w : pairs)
					words.push(w);
			} else if (pairs.size() != 0) {
				// `0 "a" 1 "b c"`, and a hash's ends in a space.
				output_sink sink{&text};
				for (size_t i = 0; i < pairs.size(); i += 2) {
					if (i != 0 && !hash)
						sink.put(' ');
					put_bash_key(sink, pairs[i]);
					sink.put(' ');
					put_bash_quoted(sink, pairs[i + 1]);
					if (hash)
						sink.put(' ');
				}
				words.push(pin(text.view()));
			}
		} else {
			for (std::string_view& w : words)
				w = transformed(letter, w);
		}
	}

	if (whole) {
		no_content = !emit_elements(pack_views(words.data(), words.size()), 0,
		                            static_cast<uint32_t>(words.size()), as_fields, ctx, out);
	} else if (ctx.split) {
		append_unquoted(words[0], ctx, _options.on(zsh_opt::opt::shwordsplit), out);
	} else {
		append_value(words[0], ctx);
	}
	return true;
}

// bash's indirect forms (#469), `spec` what follows the `!`:
//   `${!prefix*}` and `${!prefix@}`   the names that start so
//   `${!a[@]}` and `${!a[*]}`         an Array's indices or a hash's keys
//   `${!x...}`                        the parameter x's value names, with
//                                     whatever operator follows
bool expander::expand_indirect(std::string_view spec, expand_context ctx,
                               tl::arena_array<std::string_view>& out, expansion_status& status,
                               bool& no_content) noexcept {
	const char last = spec.back();
	if (spec.size() > 1 && (last == '*' || last == '@') &&
	    is_assignable_name(spec.substr(0, spec.size() - 1))) {
		tl::string names;
		_params.names_starting(spec.substr(0, spec.size() - 1), names);
		word_list words{_pool, 8};
		for (std::string_view rest = names.view(); !rest.empty();) {
			const size_t end = rest.find(' ');
			words.push(pin(rest.substr(0, end)));
			rest.remove_prefix(end + 1);
		}
		no_content = !emit_elements(pack_views(words.data(), words.size()), 0,
		                            static_cast<uint32_t>(words.size()), last == '@', ctx, out);
		return true;
	}
	if (expand_indices(spec, ctx, out, no_content))
		return true;
	const size_t n = parameter_name_length(spec);
	if (n == 0)
		return false;
	const std::string_view name = spec.substr(0, n);
	size_t at = n;
	if (at < spec.size() && spec[at] == '[') {
		at = subscript_run(spec, at, false);
		if (at == std::string_view::npos || !is_assignable_name(name))
			return false;
	}
	const std::string_view rest = spec.substr(at);
	if (std::string_view target; at == spec.size() && at == n &&
	                             _params.reference_target(name, target) && !target.empty()) {
		// The other way round: the name it holds, the last one of a chain.
		std::string_view next;
		for (int depth = 0; depth < 8 && _params.reference_target(target, next) && !next.empty();
		     ++depth)
			target = next;
		append_value(pin(target), ctx);
		return true;
	}
	if (is_assignable_name(name)) {
		parameter_value v;
		if (tl::string letters; !_params.lookup_value(name, v) &&
		                        !_params.attribute_letters(name, letters)) {
			fail("%.*s: invalid indirect expansion", static_cast<int>(at), spec.data());
			status = expansion_status::expansion_error;
			return true;
		}
	}
	// The name is what the parameter expands to, read before the rest is.
	const bool outer_empty_at = _saw_empty_at;
	const uint8_t outer_other = _saw_other_content;
	const bool unset_was_error = _unset_is_error;
	_unset_is_error = false;
	tl::arena_array<char> source{_pool, at + 3};
	source.push('$');
	source.push('{');
	copy_bytes(source.extend(at), spec.data(), at);
	source.push('}');
	const std::string_view target = pin(expand_value({source.data(), source.size()},
	                                                 value_context::assignment));
	_unset_is_error = unset_was_error;
	_saw_empty_at = outer_empty_at;
	_saw_other_content = outer_other;
	if (_fatal_error) {
		status = expansion_status::expansion_error;
		return true;
	}
	if (target.empty()) {
		// Set to nothing is an error below; an unset argument or element, or a
		// name only declared, names nothing and gives nothing.
		parameter_value v;
		std::string_view value;
		bool is_array = false;
		const bool absent = at != n ? true
		                    : is_assignable_name(name)
		                        ? !_params.lookup_value(name, v) || v.is_array
		                        : !lookup_parameter(name, value, is_array);
		if (absent) {
			if (!rest.empty() && (rest[0] == '-' || rest.starts_with(":-")))
				status = expand_text(rest.substr(rest[0] == ':' ? 2 : 1), brace_ctx(ctx), out);
			return true;
		}
	}
	const size_t named = target.empty() ? 0 : parameter_name_length(target);
	if (named == 0 ||
	    (named < target.size() &&
	     (!is_assignable_name(target.substr(0, named)) ||
	      subscript_run(target, named, false) != target.size()))) {
		fail("%.*s: invalid variable name", static_cast<int>(target.size()), target.data());
		status = expansion_status::expansion_error;
		return true;
	}
	if (left_to_read(target, status)) [[unlikely]]
		return true;
	status = expand_rebuilt({}, target, rest, ctx, out);
	no_content = _saw_empty_at;  // `"${!r}"` with r='a[@]' and no element: no field
	return true;
}

[[clang::minsize]] bool expander::expand_listed_reference(array_step& step, std::string_view body, expand_context ctx,
                                       tl::arena_array<std::string_view>& out) noexcept {
	std::string_view target;
	if (!_params.reference_target(step.name, target))
		return false;
	std::string_view next;
	for (int depth = 0; depth < 8 && _params.reference_target(target, next); ++depth)
		target = next;
	if (!target.ends_with("[@]"))
		return false;
	if (step.op == param_op::none && body.size() > 1 && body[1] != '{' && ctx.double_quoted &&
	    ctx.fields) {
		step.status = expand_rebuilt({}, pin(target), {}, ctx, out);
		step.no_content = _saw_empty_at;
		step.handled = true;
	} else {
		step.found = _params.lookup(step.name, step.value);
	}
	return true;
}

// `${!a[@]}` and `${!a[*]}` (#348): an Array's indices, 0-based as ksharrays
// counts them, laid out as the elements of `${a[@]}` and `${a[*]}` would be. A
// set scalar is element 0, and an unset name has none - bash's answers. False
// when `spec` is not a name and `[@]` or `[*]`, which stays a bad substitution.
bool expander::expand_indices(std::string_view spec, expand_context ctx,
                              tl::arena_array<std::string_view>& out, bool& no_content) noexcept {
	if (spec.size() < 4 || !(spec.ends_with("[@]") || spec.ends_with("[*]")))
		return false;
	const size_t n = spec.size() - 3;
	if (!is_assignable_name(spec.substr(0, n)))
		return false;
	parameter_value v;
	uint32_t count = 0;
	if (_params.lookup_value(spec.substr(0, n), v))
		count = v.is_array ? v.elements.count : 1;
	// A hash's indices are its keys (#365).
	if (v.is_hash()) [[unlikely]] {
		const array_view keys = keys_of(spec.substr(0, n), v);
		no_content = !emit_elements(keys, 0, keys.count, spec[n + 1] == '@', ctx, out);
		return true;
	}
	// The indices as one packed list, the shape emit_elements lays out, and one
	// byte more for the NUL snprintf writes.
	const array_indices gapped = _params.lookup_indices(spec.substr(0, n));
	const size_t kIndexDigits = gapped.count != 0 ? 19 : 10;  // INT64_MAX's, UINT32_MAX's
	char* const text = _blocks.take(size_t{count} * kIndexDigits + 1, 1);
	auto* const ends = reinterpret_cast<uint32_t*>(
		_blocks.take((count == 0 ? 1 : count) * sizeof(uint32_t), alignof(uint32_t)));
	size_t at = 0;
	for (uint32_t i = 0; i < count; ++i) {
		at += static_cast<size_t>(std::snprintf(text + at, kIndexDigits + 1, "%lld",
		                                        gapped.count != 0
		                                            ? static_cast<long long>(gapped.at[i])
		                                            : static_cast<long long>(i)));
		ends[i] = static_cast<uint32_t>(at);
	}
	const array_view indices{text, ends, count};
	no_content = !emit_elements(indices, 0, count, spec[n + 1] == '@', ctx, out);
	return true;
}

// zsh's switches (#351). Each one, read left to right, sets its option for this
// expansion, on when single and off when doubled - `${==x}` does not split under
// shwordsplit, `${~~x}` is data under globsubst - and the rest is an ordinary
// `${...}` or `$...`, expanded again with the options set. Everything inside it
// sees them, as in zsh: the default word of `${=u:-a $w}` splits, `$w`
// included.
//
// `~` also reaches the pattern roles, which decided at the top of the word that
// a value is data (literal_values): `[[ x == ${~p} ]]`, a `case` pattern and
// `${x#${~p}}` match against p's pattern.
//
// Inside double quotes `=` still splits, where a field list is being made: one
// value, then split_quoted. A quoted `~` is data, as in zsh.
// `${~x+"$y"}`: what the word gives is a pattern, its quoted parts too (#347),
// as `${~:-${x+"$y"}}` makes the whole one.
[[gnu::cold, gnu::noinline]] std::string_view
expander::with_pattern_operand(std::string_view rest) noexcept {
	const size_t end = shell_name::end(rest);
	const std::string_view op = rest.substr(end);
	const size_t colon = op.starts_with(':') ? 1 : 0;
	if (end == 0 || op.size() <= colon || (op[colon] != '+' && op[colon] != '-'))
		return rest;
	char* const whole = _blocks.take(rest.size() + 5, 1);
	copy_bytes(whole, ":-${", 4);
	copy_bytes(whole + 4, rest.data(), rest.size());
	whole[rest.size() + 4] = '}';
	return {whole, rest.size() + 5};
}

expansion_status expander::expand_switched(std::string_view spec, bool braced,
                                           expand_context ctx,
                                           tl::arena_array<std::string_view>& out) noexcept {
	int split = -1;
	int glob = -1;
	size_t at = 0;
	while (at < spec.size() && (spec[at] == '=' || spec[at] == '~')) {
		const char c = spec[at];
		const bool doubled = at + 1 < spec.size() && spec[at + 1] == c;
		(c == '=' ? split : glob) = doubled ? 0 : 1;
		at += doubled ? 2 : 1;
	}
	std::string_view rest = spec.substr(at);
	if (glob == 1 && braced && !ctx.double_quoted)
		for (const char c : rest)
			if (c == '"' || c == '\'' || c == '\\') [[unlikely]] {
				rest = with_pattern_operand(rest);
				break;
			}
	const size_t n = rest.size() + (braced ? 3 : 1);
	char* const block = _blocks.take(n, 1);
	block[0] = '$';
	size_t w = 1;
	if (braced)
		block[w++] = '{';
	copy_bytes(block + w, rest.data(), rest.size());
	if (braced)
		block[n - 1] = '}';
	const std::string_view inner{block, n};

	const zsh_opt::option_flags outer = _options;
	const auto set = [this](zsh_opt::opt o, int to) {
		if (to == 1)
			_options.bits |= zsh_opt::flag(o);
		else if (to == 0)
			_options.bits &= ~zsh_opt::flag(o);
	};
	set(zsh_opt::opt::shwordsplit, split);
	set(zsh_opt::opt::globsubst, glob);
	if (glob >= 0)
		ctx.literal_values = glob == 0 && ctx.pattern;

	expansion_status status = expansion_status::ok;
	if (split == 1 && ctx.double_quoted && ctx.fields) {
		const bool was_fatal = _fatal_error;
		const std::string_view value = expand_to_value(inner, ctx);
		if (_fatal_error && !was_fatal)
			status = expansion_status::expansion_error;
		else
			split_quoted(value, ctx, out);
		_saw_other_content = kContentLast;
	} else {
		status = expand_text(inner, ctx, out);
	}
	_options = outer;
	return status;
}

size_t expander::expand_unbraced_switch(std::string_view text, size_t at, expand_context ctx,
                                        tl::arena_array<std::string_view>& out,
                                        expansion_status& status) noexcept {
	if (text[at] == '[')
		return square_arithmetic(text, at, ctx, out, status);
	// bash's `$"..."`, for translation, is the double quotes alone.
	if (text[at] == '"')
		return _options.on(zsh_opt::opt::basharrays) && ctx.mode != lex_mode::here_doc_body ? at : 0;
	if (!zsh_expansion() ||
	    std::string_view{"=~+^"}.find(text[at]) == std::string_view::npos)
		return 0;
	if (text[at] == '+') {
		// zsh's unbraced `$+name` and `$+name[sub]`: `${+name...}`.
		if (at + 1 >= text.size() || text[at + 1] == '=' || text[at + 1] == '~')
			return 0;
		const size_t e = switched_unbraced_end(text, at + 1, ctx.double_quoted);
		if (e == 0 || !expand_is_set(text.substr(at + 1, e - at - 1)))
			return 0;
		if (_fatal_error)
			status = expansion_status::expansion_error;
		return e;
	}
	if (text[at] == '^' || (text[at] == '~' && ctx.fields && !ctx.double_quoted && !_rc_off &&
	                        _options.on(zsh_opt::opt::rcexpandparam))) {
		// `$^name`: the text from here on, as `${^name}` writes it.
		const size_t name = text[at] == '~' ? at : at + (at + 1 < text.size() && text[at + 1] == '^' ? 2 : 1);
		const size_t e = switched_unbraced_end(text, name, ctx.double_quoted);
		if (e == 0)
			return 0;
		const size_t n = text.size() - at + 3;
		char* const braced = _blocks.take(n, 1);
		braced[0] = '$';
		braced[1] = '{';
		copy_bytes(braced + 2, text.data() + at, e - at);
		braced[2 + e - at] = '}';
		copy_bytes(braced + 3 + e - at, text.data() + e, text.size() - e);
		if (const expansion_status s = expand_text({braced, n}, ctx, out);
		    s != expansion_status::ok)
			status = s;
		return text.size();
	}
	const size_t e = switched_unbraced_end(text, at, ctx.double_quoted);
	if (e == 0)
		return 0;
	const expansion_status switched = expand_switched(text.substr(at, e - at), false, ctx, out);
	if (switched != expansion_status::ok)
		status = switched;
	return e;
}

size_t expander::switched_unbraced_end(std::string_view text, size_t at,
                                       bool double_quoted) const noexcept {
	while (at < text.size() && (text[at] == '=' || text[at] == '~'))
		++at;
	if (at >= text.size())
		return 0;
	const size_t name_at = at;
	const char c = text[at];
	if (shell_name::starts(text, at)) {
		at = shell_name::end(text, at);
	} else if ((c >= '0' && c <= '9') || c == '?' || c == '#' || c == '$' || c == '!' ||
	           c == '@' || c == '*' || c == '-') {
		++at;
	} else {
		return 0;
	}
	// What the unbraced form takes after the name: a subscript, or the name
	// `$=#x` counts. The inner expansion reads it as `$x[1]` and `$#x` read it.
	const std::string_view name = text.substr(name_at, at - name_at);
	if (at < text.size() && text[at] == '[' && is_assignable_name(name) &&
	    !_options.on(zsh_opt::opt::ksharrays)) {
		const uint32_t close =
			syntax::subscript_end(text, static_cast<uint32_t>(at), double_quoted);
		if (close > at)
			at = close;
	} else if (name == "#" && shell_name::starts(text, at)) {
		return shell_name::end(text, at);
	} else if (name == "#" && at < text.size() && (text[at] == '-' || text[at] == '?')) {
		return at + 1;
	}
	// `$=x:t` and `$^a:h`, as `$x:t` takes its modifiers.
	if (at < text.size() && text[at] == ':' && !_options.on(zsh_opt::opt::ksharrays) &&
	    zsh_expansion())
		at = modifiers_end(text, at);
	return at;
}

// zsh's splitting of a quoted `${=x}`: separators as POSIX shapes them - IFS
// white space, at most one other IFS byte, more white space - but one at
// either end leaves an empty field there, so ` a ` is ``, `a`, `` and `` is
// one empty field. The first piece joins the text before it in the quotes.
void expander::split_quoted(std::string_view value, expand_context ctx,
                            tl::arena_array<std::string_view>& out) noexcept {
	const std::string_view ifs = _params.ifs();
	size_t at = 0;
	size_t start = 0;
	for (bool first = true;; first = false) {
		while (at < value.size() && !is_ifs(value[at], ifs))
			++at;
		if (!first)
			finish_field(out, /*even_if_empty=*/true);
		append_value(value.substr(start, at - start), ctx);
		_field_started = true;
		if (at >= value.size())
			return;
		while (at < value.size() && is_ifs_whitespace(value[at], ifs))
			++at;
		if (at < value.size() && !is_ifs_whitespace(value[at], ifs) && is_ifs(value[at], ifs)) {
			++at;
			while (at < value.size() && is_ifs_whitespace(value[at], ifs))
				++at;
		}
		start = at;
	}
}

// Formats an integer into arena storage so the returned view outlives the call.
std::string_view expander::int_to_scratch(int value) noexcept {
	char digits[24];
	const int n = std::snprintf(digits, sizeof(digits), "%d", value);
	const size_t len = n > 0 ? static_cast<size_t>(n) : 0;
	char* block = _blocks.take(len == 0 ? 1 : len, 1);
	copy_bytes(block, digits, len);
	return {block, len};
}

// A parameter's value is a VIEW into the variable's own storage, and expanding
// the operator word that follows it can assign that variable: in
// `${x#$((x=1111111111111111111))}` the pattern rewrites x under the view, which
// printed `111` where bash and dash print `abc` - and a write that reallocates
// leaves the view dangling outright (#271 B-5). The value is copied into the
// arena first, but only when the word could assign anything: plain text cannot,
// and it is what nearly every `${x#pat}` and `${x/a/b}` holds.
std::string_view expander::pin_value(std::string_view value,
                                     std::string_view word) noexcept {
	if (value.empty() || is_plain_text(word))
		return value;
	char* block = _blocks.take(value.size(), 1);
	copy_bytes(block, value.data(), value.size());
	return {block, value.size()};
}

namespace {
// A formatted answer's text, until the next one.
thread_local char t_shown[kArithmeticTextMax];
} // namespace

expansion_status expander::evaluate_arithmetic_segment(std::string_view inner, int64_t& value,
                                                       std::string_view& shown) noexcept {
	arithmetic_result r;
	arithmetic_format format;
	const expansion_status evaluated =
		evaluate_arithmetic(inner, r, false, arith_blank_zero, &format);
	if (evaluated != expansion_status::ok)
		return evaluated;
	value = r.value;
	if (r.formatted) [[unlikely]]
		shown = {t_shown, format_arithmetic(r.value, format, t_shown, sizeof t_shown)};
	return expansion_status::ok;
}

// A `${...}` whose body parse_parameter refused, `end` one past it in `text`:
// one of the forms that do not open with a name, or a bad substitution.
// Whether a parameter in double quotes is a field each: `${a[@]...}`, `$a[@]`,
// `$@`, `${@}` and `${(@)a}`.
static bool quoted_list(std::string_view body, std::string_view pbody,
                        std::string_view after) noexcept {
	if (body.size() > 1 && body[1] == '{') {
		if (pbody.starts_with('('))
			return pbody.substr(0, pbody.find(')')).find('@') != std::string_view::npos;
		if (pbody == "@")
			return true;
		const size_t name = shell_name::end(pbody);
		return name != 0 && pbody.substr(name).starts_with("[@]");
	}
	return body == "$@" ? !after.starts_with('[') && !after.starts_with(':') : after.starts_with("[@]");
}

expander::refused_step expander::expand_refused_body(std::string_view text, size_t end,
                                                     std::string_view body,
                                                     std::string_view pbody, expand_context ctx,
                                                     tl::arena_array<std::string_view>& out,
                                                     expansion_status& status) noexcept {
	// `${(o)^a}`, and in quotes `"${(@)^a}"`, is a field each too.
	if (ctx.fields && pbody.starts_with('(') && expand_flagged_rc(text, end, pbody, ctx, out, status)) {
		if (ctx.double_quoted) {
			saw_empty_at();
			_saw_other_content = 0;  // each field is finished
		}
		return refused_step::took_the_rest;
	}
	// zsh's `${^a}`: an element per word; `${^^a}` turns
	// rcexpandparam off for the one expansion, and in quotes
	// neither does anything.
	if (ctx.fields && !ctx.double_quoted && (pbody.starts_with("~^") || pbody.starts_with("=^")) &&
	    pbody.size() > 2 && pbody[2] != '^' && zsh_bodies()) {
		char* const switches = _blocks.take(pbody.size() - 1, 1);  // `${~^a}` is `${^~a}`
		switches[0] = pbody[0];
		copy_bytes(switches + 1, pbody.data() + 2, pbody.size() - 2);
		expand_rc(text, end, {switches, pbody.size() - 1}, ctx, out, status);
		return refused_step::took_the_rest;
	}
	if (pbody.size() > 1 && pbody[0] == '^' && zsh_bodies()) {
		// In quotes it is for `"$^@"` and `"${^a[@]}"`, a field each.
		if (pbody[1] != '^' && ctx.fields &&
		    (!ctx.double_quoted || quoted_list(body, pbody.substr(1), {}))) {
			expand_rc(text, end, pbody.substr(1), ctx, out,
			          status);
			if (ctx.double_quoted) {
				saw_empty_at();
				_saw_other_content = 0;
			}
			return refused_step::took_the_rest;
		}
		const std::string_view spec = pbody.substr(pbody[1] == '^' ? 2 : 1);
		char* const plain = _blocks.take(spec.size() + 3, 1);
		plain[0] = '$';
		plain[1] = '{';
		copy_bytes(plain + 2, spec.data(), spec.size());
		plain[spec.size() + 2] = '}';
		const bool was_off = _rc_off;
		_rc_off = pbody[1] == '^';
		const expansion_status s =
			expand_text(std::string_view{plain, spec.size() + 3}, ctx, out);
		_rc_off = was_off;
		if (s != expansion_status::ok)
			status = s;
		return refused_step::content;
	}
	if (expand_special_subscript(pbody, ctx, out, status))
		return _saw_other_content ? refused_step::content : refused_step::no_content;
	// A body the parse refuses may be one of the forms that do not
	// open with a name - `${=x}`, `${~x}` (#351), `${!a[@]}` (#348) -
	// asked out of line, so they cost the common path nothing.
	bool no_content = false;
	if (expand_unnamed(pbody, ctx, out, status, no_content))
		return no_content ? refused_step::no_content : refused_step::content;
	// bash's words. Fatal, as it is in dash, bash and zsh alike: the
	// script asked for something lesh cannot give, and substituting
	// anything at all would be a guess (#239).
	bad_substitution(body);
	status = expansion_status::expansion_error;
	_fatal_error = true;
	return refused_step::content;
}

// `${argv:1}`, `body`, as the slice of `$@` it is.
bool expander::at_drops_empty_text(std::string_view body) const noexcept {
	if (_current->size() != 0)
		return false;
	if (_options.on(zsh_opt::opt::basharrays))
		return (_saw_other_content & kElement) == 0;
	if ((_saw_other_content & kContentLast) != kContent || !_options.on(zsh_opt::opt::zshdiagnostics))
		return false;
	for (size_t i = 0; i < body.size(); ++i)
		if (body[i] == '`' || (body[i] == '(' && i != 0 && body[i - 1] == '$'))
			return false;
	return true;
}

bool expander::expand_argv_slice(std::string_view subscripts, std::string_view body,
                                 bool as_fields, expand_context ctx,
                                 tl::arena_array<std::string_view>& out,
                                 expansion_status& status) noexcept {
	if ((!subscripts.empty() && subscripts != "[@]") || !body.starts_with("${argv") ||
	    _options.on(zsh_opt::opt::ksharrays))
		return false;
	status = expand_arguments_as(as_fields || !ctx.double_quoted ? "${@" : "${*",
	                             body.substr(6 + subscripts.size()), ctx, out);
	return true;
}

expansion_status expander::expand_text(std::string_view text, expand_context ctx,
                                       tl::arena_array<std::string_view>& out) noexcept {
	// BOUNDED. Every nesting level in the input is a frame on this stack: a
	// parameter default and arithmetic's inner text both come back here through
	// expand_to_value. 2000 levels of the WELL-FORMED `${x-${x-...}}`
	// exhausted the stack on the debug build, so refusing malformed input is not
	// enough on its own - see kMaxExpansionDepth (#48).
	if (_depth >= kMaxExpansionDepth || stack_room::ended()) [[unlikely]] {
		report("expansion nested too deeply");
		_fatal_error = true;
		return expansion_status::malformed_expansion;
	}
	++_depth;

	expansion_status status = expansion_status::ok;
	lexer lx = word_lexer(text);
	if (ctx.process_subs) [[unlikely]]
		lx.allow_process_subs(true, true);
	// Where the last single-quoted segment ended: under rcquotes a second one
	// starting there means `''` inside the quotes, one quote.
	size_t single_quote_end = std::string_view::npos;

	for (;;) {
		const token seg = lx.next(ctx.mode);
		if (seg.kind == token_kind::end)
			break;
		// Refused HERE because nothing upstream could have refused it. `${x-$((1}`
		// is well formed at the command level - the word scan counts braces and the
		// `}` closes the expansion - so the parser sees no defect and the damage is
		// entirely inside the expansion. The lexer had recorded it on the segment
		// all along; this loop simply never asked, and the arithmetic case below
		// then stripped `$((` and `))` from a segment too short to hold them and
		// re-expanded the same bytes forever (#48).
		if (is_unterminated_substitution(seg.error)) {
			report_malformed(seg.error);
			status = expansion_status::malformed_expansion;
			break;
		}
		const std::string_view body = text.substr(seg.offset, seg.length);
		// Content unless proven otherwise, which only the empty `"$@"` below does.
		bool segment_is_content = true;

		switch (seg.kind) {
			case token_kind::seg_literal: {
				// The lexer's lone `$`, which before `=` or `~` may be zsh's unbraced
				// switch (#351): `$=x`, `$~x`. Not without
				// zshexpansion: the sh, ksh and bash presets print `$=x` as dash
				// and bash do.
				if (body.size() == 1 && body[0] == '$' && seg.offset + 1 < text.size()) [[unlikely]] {
					const size_t e = expand_unbraced_switch(text, seg.offset + 1, ctx, out, status);
					if (e != 0) {
						lx.seek(static_cast<uint32_t>(e));
						segment_is_content = text[seg.offset + 1] == '+' ||
						                     text[seg.offset + 1] == '[';
						break;
					}
				}
				if (body[0] == '~' || body[0] == '=') [[unlikely]]
					note_late_prefix(body[0], ctx, out.size());
				// Quoting suppresses pathname expansion: `echo "*.txt"` must print
				// *.txt, not a filename. So a field is only glob-eligible when a
				// metacharacter arrived from unquoted text.
				//
				// ELIGIBLE, not a pattern. This sees one segment, and a bracket
				// expression can open in one and close in another - `[a$x` with x=`]`
				// globs - so the segment test stays generous on purpose and
				// expand_pathnames decides on the assembled word (#204).
				if (ctx.split) {
					if (has_pattern_characters(body, glob_characters()))
						_field_globbable = true;
				} else if (ctx.pattern) {
					note_pattern_text(body);
				}
				// Backslash removal is part of quote removal, and which bytes a
				// backslash escapes depends on the context - see
				// expand_context::escapes, where the three sets live.
				for (size_t i = 0; i < body.size(); ++i) {
					if (body[i] == '\\' && i + 1 < body.size() && body[i + 1] == '\n') {
						// A line continuation: BOTH characters vanish. Removing only
						// the backslash left the newline in the field, so
						// `echo one\<newline>two` printed two lines.
						++i;
						continue;
					}
					if (body[i] == '\\' && i + 1 < body.size()) {
						const char next = body[i + 1];
						if (ctx.escapes(next)) {
							// An escaped byte is quoted, so it never separates fields even
							// where the unescaped one would: `${a+\ x}` is one field - and
							// in a pattern it stays escaped rather than turning back into a
							// metacharacter.
							append_quoted(body.substr(i + 1, 1), ctx);
							++i;
							continue;
						}
					}
					// Inside double quotes every literal byte arrived QUOTED, so it is
					// data to a matcher: escaped into the field where the field IS the
					// pattern, and into the pattern form beside it where one is being
					// built - `echo "a*b"*` matches the file literally called `a*b` and
					// nothing else (#210). The two channels are append_quoted's to
					// choose between; this only has to route the byte to it.
					if (ctx.double_quoted && (ctx.pattern || ctx.quoted != expand_context::quoted_form::plain ||
					                          _pattern != nullptr))
						append_quoted(body.substr(i, 1), ctx);
					else if (ctx.split && ctx.substituted)
						append_split(body.substr(i, 1), out);
					else
						push_byte(body[i]);
				}
			} break;

			case token_kind::seg_single_quoted: {
				// zsh's rcquotes: `'it''s'` is `it's`.
				if (seg.offset == single_quote_end && _options.on(zsh_opt::opt::rcquotes)) [[unlikely]]
					append_quoted("'", ctx);
				single_quote_end = seg.offset + seg.length;
				// Nothing inside single quotes is ever special, and the quotes
				// themselves are removed. An empty '' still starts a field. In a
				// pattern the quoting becomes escapes rather than nothing.
				if (body.size() >= 2)
					append_quoted(body.substr(1, body.size() - 2), ctx);
				_field_started = true;
			} break;

			case token_kind::seg_dollar_single_quoted: {
				// `$'...'` - ANSI-C quoting. THIS is where the decoded bytes live, and
				// choosing here was the design question of #75.
				//
				// The decoded text is not in the source: `$'a\nb'` spans six bytes and
				// means three, one of which is a newline that was never typed. The
				// obvious home was tree::add_text_region, which exists precisely so a
				// token can point at bytes that are not the input - but a region needs
				// an OWNER that outlives the tree, and alias text has one (shell_state,
				// ADR-0007) only because an alias is a named thing the shell already
				// keeps. A decoded word is nobody's: it would have to be allocated per
				// word, kept until the tree died, and freed by something - which is a
				// lifetime the lexer cannot have, since it owns no memory.
				//
				// And a region would be answering the wrong question. A region gives a
				// TOKEN somewhere real to point, for offsets, diagnostics and $LINENO.
				// This token already points at real typed text, exactly where the user
				// wrote it; only its VALUE differs from its spelling - which is true of
				// every segment here. `'x'` spans three bytes and means one, `${x}`
				// spans four and means whatever x holds. Turning spelling into value is
				// what expansion IS, and the expander is already building the field in
				// an arena buffer it owns, so a decoded byte is written exactly where a
				// literal one would be and costs no allocation of its own.
				//
				// Quoting: the bytes go through append_quoted, which is where
				// seg_single_quoted already sends its interior - so "not field-split"
				// and "not pathname-expanded" both fall out of reusing that path. No
				// new expand_context property and no new caller were needed, which is
				// the question #42 and #54 leave open for anything that looks like a
				// quoting form: #42 split the flag into six properties, #54 found the
				// missing piece was a caller. Here it was neither.
				if (body.size() >= 3) {
					const std::string_view inner = body.substr(2, body.size() - 3);
					for (size_t i = 0; i < inner.size();) {
						const syntax::ansi_c_step step = decode_escape(inner, i);
						if (step.truncates)
							break;  // a NUL ends the string, as in bash
						for (uint8_t k = 0; k < step.count; ++k) {
							const char decoded = static_cast<char>(step.bytes[k]);
							append_quoted(std::string_view(&decoded, 1), ctx);
						}
						i += step.consumed;
					}
				}
				// An empty `$''` still starts a field, exactly as `''` does.
				_field_started = true;
			} break;

			case token_kind::seg_double_quoted: {
				// Expansion happens inside, field splitting does not - but whether a
				// FIELD LIST is being built is the enclosing context's business, so
				// `"$@"` in a command argument still gives one field per parameter
				// while `x="$@"` joins.
				//
				// The quotes start a field, EXCEPT when all they contain is a `"$@"`
				// with no positional parameters: POSIX makes that zero fields, quotes
				// and all, so `set --; bracket "$@"` prints nothing. Forcing the field
				// here unconditionally printed one empty one (param-p.tst:560), while
				// `bracket "$null$@"` must still print it - an empty variable is
				// content and an absent `$@` is not. zsh and bash print none there
				// either (at_drops_empty_text).
				const bool outer_empty_at = _saw_empty_at;
				const uint8_t outer_other = _saw_other_content;
				_saw_empty_at = false;
				_saw_other_content = 0;
				const size_t fields_before = out.size();
				const bool started = _field_started;
				if (body.size() >= 2) {
					// The interior is lexed as the inside of double quotes: a single
					// quote there is an ordinary byte, not the start of a quoted run.
					const expansion_status inner =
						expand_text(body.substr(1, body.size() - 2),
						            expand_context{.split = false,
						                           .fields = ctx.fields,
						                           .double_quoted = true,
						                           .pattern = ctx.pattern,
						                           .literal_values = ctx.literal_values,
						                           .quoted = ctx.quoted,
						                           .mode = lex_mode::double_quote_interior},
						            out);
					if (inner != expansion_status::ok)
						status = inner;
				}
				const bool quotes_hold_only_an_absent_at =
					_saw_empty_at &&
					(_saw_other_content == 0 || (out.size() == fields_before && at_drops_empty_text(body)));
				_saw_empty_at = outer_empty_at;
				_saw_other_content = outer_other;
				if (!quotes_hold_only_an_absent_at) {
					_field_started = true;
				} else {
					if (out.size() == fields_before)
						_field_started = started;  // an empty "$a" beside the "$@" set it
					segment_is_content = false;
					if (_rc_quoted != kNoRc) [[unlikely]] {
						join_after_quotes(text.substr(seg.offset + seg.length), ctx, out, status);
						lx.seek(static_cast<uint32_t>(text.size()));
					}
				}
			} break;

			case token_kind::seg_parameter: {
				const std::string_view pbody =
					parameter_body(without_continuations(body));
				if (_options.on(zsh_opt::opt::rcexpandparam)) [[unlikely]] {
					if (expand_rc_option(text, seg.offset, seg.length, body, pbody, ctx, out,
					                     status)) {
						lx.seek(static_cast<uint32_t>(text.size()));
						segment_is_content = false;
						if (ctx.double_quoted) {
							saw_empty_at();
							_saw_other_content = 0;  // each field is finished
						}
						break;
					}
				}
				parsed_parameter p = parse_parameter(pbody);
				if ((p.op == param_op::modify || p.op == param_op::substring ||
				     p.op == param_op::replace) &&
				    _options.on(zsh_opt::opt::basharrays)) [[unlikely]] {
					if (p.op == param_op::replace)
						parse_bash_replacement(pbody, p);
					else
						parse_bash_slice(pbody, p);
				}

				if (p.op == param_op::invalid) [[unlikely]] {
					const refused_step step =
						expand_refused_body(text, seg.offset + seg.length, body, pbody, ctx, out, status);
					segment_is_content = step == refused_step::content;
					if (step == refused_step::took_the_rest)
						lx.seek(static_cast<uint32_t>(text.size()));
					break;
				}

				// `${x:offset:length}` evaluates its operands whatever x holds and
				// whether or not it is set: zsh does, so `${unset:(i+=1)}` still
				// increments i.
				// A slice followed by modifiers (`${x:1:2:h}`, #372) is evaluated
				// whole where the modifiers are, once.
				substring_bounds bounds;
				if (p.op == param_op::substring && p.replacement.empty()) {
					const expansion_status evaluated =
						evaluate_substring(p.argument, p.length, p.has_length, p.name, p.subscripts,
						                   bounds);
					if (evaluated != expansion_status::ok) {
						status = evaluated;
						break;
					}
				}

				// $@ and $* are the only expansions whose FIELD COUNT depends on
				// quoting: "$@" produces one field per positional parameter, while
				// "$*" produces exactly one, joined by the first character of IFS.
				// Getting this wrong breaks every argument-forwarding script ever
				// written, which is why it is handled before anything else.
				//
				// `${@:2:3}` is the same, over a run of the arguments rather than all
				// of them - and only there can the run include `$0`, at index zero.
				if ((p.op == param_op::use_default || p.op == param_op::assign_default ||
				     p.op == param_op::error_if_unset || p.op == param_op::use_alternate) &&
				    (p.name == "@" || p.name == "*")) [[unlikely]]
					settle_arguments_operator(p.name, p.op, p.colon, ctx);
				if ((p.op == param_op::none ||
				     (p.op == param_op::substring && p.replacement.empty())) &&
				    (p.name == "@" || p.name == "*")) {
					// zsh's unbraced `$@:h` (#372) and `$@[2]` (#347).
					if (const size_t end = seg.offset + seg.length;
					    body.size() == 2 && end < text.size() &&
					    (text[end] == ':' || text[end] == '[')) [[unlikely]] {
						if (const size_t e =
						        expand_unbraced_special(text, end, p.name, ctx, out, status);
						    e != 0) {
							segment_is_content = text[end] == ':' || _saw_other_content;
							lx.seek(static_cast<uint32_t>(e));
							break;
						}
					}
					size_t first = 1;
					size_t last = _params.positional_count() + 1;
					if (p.op == param_op::substring && !slice_arguments(bounds, first, last)) {
						status = expansion_status::expansion_error;
						break;
					}
					const auto argument = [this](size_t i, std::string_view& arg) {
						if (i == 0) {
							arg = _params.script_name_value();
							return true;
						}
						return _params.positional_at(i, arg);
					};
					if (_keep_elements && ctx.fields && (p.name == "@" || !ctx.double_quoted)) [[unlikely]] {
						// A nested level being collected: a word per argument.
						emit_positional_elements(first, last, ctx, out);
						if (first >= last)
							segment_is_content = false;
						break;
					}
					if (ctx.double_quoted && ctx.fields && p.name == "@" && first == last) {
						// Nothing at all - not even the field the quotes would start.
						// The enclosing seg_double_quoted reads this.
						segment_is_content = false;
						saw_empty_at();
						break;
					}
					if (ctx.double_quoted && ctx.fields && p.name == "@") {
						for (size_t i = first; i < last; ++i) {
							std::string_view arg;
							if (!argument(i, arg))
								continue;
							if (i > first)
								finish_field(out);   // one field each
							append_value(arg, ctx);   // data: see each_argument
						}
					} else if (!ctx.split) {
						// One value: `"$*"`, and also `x=$@` and `x="$@"`, which dash
						// joins - the field list `"$@"` would make has nowhere to go, and
						// keeping only the last field is what the old flag did (`x=$@`
						// assigned `c`).
						const std::optional<char> joiner = arguments_joiner(p.name, p.op, ctx);
						for (size_t i = first; i < last; ++i) {
							std::string_view arg;
							if (!argument(i, arg))
								continue;
							if (i > first && joiner)
								append_value(std::string_view(&*joiner, 1), ctx);
							append_value(arg, ctx);
						}
						_field_started = true;
					} else {
						// Unquoted, both behave alike: split like any other expansion.
						// So `${@:1:2}` on `'a b' c` is three fields, as in bash; zsh,
						// which does not split unquoted expansions at all, gives two.
						// And glob-eligible, as `$1` is (#213, #245): bash and dash
						// expand `c*.py` from `$@` too.
						//
						// Without shwordsplit each is one field and an empty one is
						// none, as zsh lays out an Array (#336).
						const bool split = _options.on(zsh_opt::opt::shwordsplit);
						for (size_t i = first; i < last; ++i) {
							std::string_view arg;
							if (!argument(i, arg))
								continue;
							if (i > first) {
								if (split)
									next_split_element(out);
								else
									finish_field(out);
							}
							append_unquoted(arg, ctx, split, out, false);
						}
						end_split();
					}
					break;
				}

				// A plain `$x` or `${x...}` takes the lookup and nothing else (#283).
				// Everything an Array or a subscript adds is out of line, and leaves
				// the code below a scalar's result: kept here, the elements, bounds
				// and lexer seeks it needs stay live across the switch and cost every
				// scalar expansion in spills.
				//
				// The slow path is also where an unbraced `$f[...]` or `$#f` is
				// recognised: the lexer ended the parameter at the name, so what
				// follows is in `text`. What that costs a plain `$x` is the test of
				// the one byte after it.
				std::string_view value;
				bool found = false;
				const size_t end = seg.offset + seg.length;
				bool slow = !p.subscripts.empty() ||
				            (end < text.size() &&
				             (text[end] == '[' || text[end] == ':' || p.name == "#"));
				if (!slow) [[likely]] {
					bool is_array = false;
					found = lookup_parameter(p.name, value, is_array);
					slow = is_array;
				}
				if (slow) [[unlikely]] {
					// zsh's unbraced `$x:h` and `$a[1]:t` (#372).
					if (end < text.size() && p.op == param_op::none && p.name != "#" &&
					    body.size() >= 2 && body[1] != '{') {
						const size_t e = expand_unbraced_modified(text, end, p.name, ctx, out, status);
						if (e != 0) {
							lx.seek(static_cast<uint32_t>(e));
							break;
						}
					}
					const array_step step = expand_array_parameter(
						p.name, p.op, p.colon, p.argument, p.subscripts, text, end, body, bounds, ctx, out,
						p.replacement);
					if (step.resume != 0)
						lx.seek(step.resume);
					if (step.handled) {
						if (step.status != expansion_status::ok)
							status = step.status;
						if (step.no_content)
							segment_is_content = false;
						break;
					}
					found = step.found;
					value = step.value;
					p.name = step.name;
					p.op = step.op;
				}

				if (p.op == param_op::length) {
					// ${#x} is the length in characters - code points, as bash
					// and zsh count under UTF-8 (#235); ${#@} and ${#*} the count.
					size_t n = 0;
					if (p.name == "@" || p.name == "*") {
						n = _params.positional_count();
					} else if (found) {
						n = grapheme::characters(value);
					} else if (report_unset(p.name)) {
						// `set -u` covers ${#x} as much as $x: dash exits 2 for
						// `dash -u -c 'echo "${#x}"'`, and option-p.tst's
						// 'nounset on: unset variable ${#foo}' requires it.
						status = expansion_status::parameter_unset;
						break;
					}
					append_length(n, ctx, out);
					break;
				}

				// The colon variants treat an EMPTY value as unset. Without the
				// colon only a genuinely unset parameter qualifies - a real
				// difference that `${x:-d}` versus `${x-d}` turns on.
				const bool absent = !found || (p.colon && value.empty());

				switch (p.op) {
					// The argument of `-` and `+` is expanded IN PLACE, in the context
					// of the expansion itself, rather than expanded to a value that is
					// then appended. POSIX 2.6.2 makes the argument part of the word, so
					// its backslashes and quotes read the way the surrounding text does
					// and field splitting sees its STRUCTURE: `${a+\ x y}` is two fields
					// `[ x]` and `[y]`, because the escaped blank is not a separator and
					// the bare one is. Expanding to a value first flattened both into
					// bytes and then split on the bytes, which is quote-p.tst's eleven
					// 'backslashes/quotes in substitution of expansion' cases.
					case param_op::use_default:
						if (absent) {
							expand_context arg = brace_ctx(ctx);
							arg.substituted = _options.on(zsh_opt::opt::shwordsplit);
							if (p.argument.find('{') != std::string_view::npos &&
							    expand_operand_braces(p.argument, arg, out, status)) [[unlikely]]
								break;
							const expansion_status inner = expand_text(p.argument, arg, out);
							if (inner != expansion_status::ok)
								status = inner;
							break;
						}
						goto substitute_value;

					case param_op::assign_default:
						if (absent && !is_assignable_name(p.name)) [[unlikely]] {
							// An element (#394): expand_array_parameter names it
							// with its subscript, `a[3]`, and zsh and bash both
							// assign it - `${a[3]=x}`, `${h[k]:=v}`.
							const size_t bracket = p.name.find('[');
							if (bracket != std::string_view::npos && bracket != 0 &&
							    is_assignable_name(p.name.substr(0, bracket))) {
								p.subscripts = p.name.substr(bracket);
								p.name = p.name.substr(0, bracket);
							}
						}
						if (absent && !is_assignable_name(p.name) && !assigns_positional(p.name)) {
							// POSIX: only a VARIABLE can be assigned to; zsh takes a
							// positional parameter too. `${1:=x}` and
							// `${*:=x}` reported nothing and quietly substituted the
							// default - a stub that succeeded, which param-p.tst:198 and
							// :202 both assert against. dash says `1: bad variable name`
							// and exits 2.
							//
							// Checked only when the assignment would actually HAPPEN,
							// which is dash's rule and not an approximation of it:
							// `set a; echo ${1=x}` substitutes `a` at status zero, and
							// `${#=y}` substitutes the count, because neither needs to
							// assign anything.
							report("%.*s: bad variable name",
							       static_cast<int>(p.name.size()), p.name.data());
							// An expansion error, not an unsupported construct. It was the
							// latter, alongside a genuinely-unbuilt construct and alongside
							// `$((1/0))`, which is how one value came to mean both "fatal" and
							// "harmless" (#39). Nothing read it here - `_fatal_error` carried
							// the decision - but the value said the wrong thing.
							status = expansion_status::expansion_error;
							_fatal_error = true;
							break;
						}
						if (absent) {
							// `=` is the one that needs a value as well as a substitution,
							// and the two are NOT the same string: quote removal happens
							// before the assignment, so the value holds a literal blank
							// where the word held `\ ` - and the substitution then splits
							// the VALUE, leading blank and all. quote-p.tst's 'quotes in
							// substitution of expansion ${a=b}' turns on exactly that:
							// `${a=\ x}` substitutes `[x]` while `${a+\ x}` gives `[ x]`.
							const std::string_view d =
								p.argument.find('{') != std::string_view::npos
									? value_with_braces(p.argument, brace_ctx(ctx))
									: expand_to_value(p.argument, brace_ctx(ctx));
							// A REFUSED assignment - `readonly x; : ${x=1}` - is a variable
							// assignment error, which POSIX makes fatal to a non-interactive
							// shell. The assigner has already reported it by name; what it
							// cannot do is stop the command, so the flag is set here.
							if (!p.subscripts.empty()) [[unlikely]] {
								if (!assign_subscripted(p.name, p.subscripts, d, ctx.double_quoted))
									refuse_assignment();
							} else if (_assign != nullptr && !_assign->assign_parameter(p.name, d)) {
								refuse_assignment();
							}
							// The value like any other: glob-eligible unquoted, data quoted
							// (#273) - `"${u=*x}"*` matched every file, `${u=*1}` none.
							if (ctx.split) {
								append_unquoted(d, ctx, _options.on(zsh_opt::opt::shwordsplit), out);
							} else {
								append_value(d, ctx);
							}
							break;
						}
						goto substitute_value;

					case param_op::use_alternate:
						if (!absent) {
							expand_context arg = brace_ctx(ctx);
							arg.substituted = _options.on(zsh_opt::opt::shwordsplit);
							if (p.argument.find('{') != std::string_view::npos &&
							    expand_operand_braces(p.argument, arg, out, status)) [[unlikely]]
								break;
							const expansion_status inner = expand_text(p.argument, arg, out);
							if (inner != expansion_status::ok)
								status = inner;
						}
						break;

					case param_op::error_if_unset:
						if (absent) {
							const std::string_view message =
								p.argument.empty() ? unset_words(_options, p.colon)
								                   : expand_to_value(p.argument, brace_ctx(ctx));
							report_unset_message(p.name, message);
							// Fatal to a non-interactive shell, whatever `set -u` says:
							// `${x?}` is the caller ASKING for the shell to stop. Until
							// this was recorded the message was printed and the command
							// ran anyway, so `echo "${x?}"` printed a blank line and
							// reported success.
							status = expansion_status::parameter_unset;
							_fatal_error = true;
							break;
						}
						goto substitute_value;

					case param_op::trim_prefix_short:
					case param_op::trim_prefix_long:
					case param_op::trim_suffix_short:
					case param_op::trim_suffix_long: {
						// Each positional parameter trimmed on its own (#244), as bash
						// and zsh do - except "${*#pat}", the joined value trimmed once
						// below: zsh's reading, where bash trims each and joins after.
						const bool joins = p.name == "*" && ctx.double_quoted;
						if (p.name == "@" || (p.name == "*" && (!joins || _options.on(zsh_opt::opt::basharrays)))) {
							bool nothing = false;
							const expansion_status trimmed =
								expand_trim_arguments(p.name[0], p.op, p.argument, ctx, out, nothing);
							if (trimmed != expansion_status::ok)
								status = trimmed;
							if (nothing)
								segment_is_content = false;
							break;
						}
						if (!found) {
							if (report_unset(p.name)) {
								status = expansion_status::parameter_unset;
								break;
							}
							if (!may_be_open(p.argument) || !_options.on(zsh_opt::opt::zshexpansion))
								break;
							value = {};  // zsh looks at the pattern all the same (#511)
						}
						// Before the pattern, which may assign this variable.
						value = pin_value(value, p.argument);
						// The pattern is expanded but NOT globbed - it is a pattern,
						// not a filename. The matcher is #23's, shared with `case`.
						//
						// `pattern` rather than `double_quoted`, which is what this used
						// to say. Both keep a backslash through expansion, but only
						// `pattern` also keeps the quoting that had no backslash:
						// `${s#'*'}` on `***` must trim ONE asterisk, and reading those
						// quotes as nothing left the matcher a bare `*` that swallowed all
						// three. Not double-quoted, because the outer quotes of
						// `"${a#*1}"` do not quote the pattern - it still wildcards.
						//
						// Lexed as a WORD interior whatever the enclosing mode, because a
						// quote inside `${...}` is a quote even where the surrounding text
						// has none: `cat <<END` holding `${foo%"oo"}` trims `oo`, while a
						// here-document body's own `"` is an ordinary byte (redir-p.tst's
						// 'parameter expansion with unquoted here-document delimiter').
						const std::string_view pat = expand_to_value(
							p.argument, expand_context{.split = false,
							                           .fields = false,
							                           .double_quoted = false,
							                           .pattern = true,
							                           .literal_values = !_options.on(zsh_opt::opt::globsubst),
							                           .mode = lex_mode::word_interior});
						std::string_view result = value;
						const bool prefix = p.op == param_op::trim_prefix_short ||
						                    p.op == param_op::trim_prefix_long;
						const bool longest = p.op == param_op::trim_prefix_long ||
						                     p.op == param_op::trim_suffix_long;
						const size_t n = trim_match(pat, value, prefix, longest);
						if (n != no_match && n > 0) {
							result = prefix ? value.substr(n)
							                : value.substr(0, value.size() - n);
						}
						if (ctx.split) {
							// The result is glob-eligible like any value (#213): `${s#'*'}`
							// on `***` leaves `**`, which dash and bash expand.
							append_unquoted(result, ctx, _options.on(zsh_opt::opt::shwordsplit),
							                out);
						} else {
							append_value(result, ctx);
						}
						break;
					}

					case param_op::substring: {
						if (!p.replacement.empty()) [[unlikely]] {
							// `${x:1:2:h}` (#372): the slice, modified - bounds and all
							// evaluated there.
							bool nothing = false;
							const expansion_status modified =
								expand_modifier_operator(p.name, found, body, ctx, out, nothing);
							if (modified != expansion_status::ok)
								status = modified;
							if (nothing)
								segment_is_content = false;
							break;
						}
						if (!found) {
							// zsh slices the empty text, which `${x::-1}` cannot.
							std::string_view none;
							if (report_unset(p.name))
								status = expansion_status::parameter_unset;
							else if (_options.on(zsh_opt::opt::zshdiagnostics) &&
							         !slice_characters({}, bounds, none))
								status = expansion_status::expansion_error;
							break;
						}
						std::string_view slice;
						if (!slice_characters(value, bounds, slice)) {
							status = expansion_status::expansion_error;
							break;
						}
						// A value like any other from here: split and glob-eligible
						// unquoted, one piece of data inside double quotes.
						if (ctx.split) {
							append_unquoted(slice, ctx, _options.on(zsh_opt::opt::shwordsplit),
							                out);
						} else {
							append_value(slice, ctx);
						}
						break;
					}

					// Out of line, all of it, and reached through this switch rather than
					// a test of its own: measured (#240), a test and a call on the path
					// every `$x` takes cost a plain `${x}` thirty instructions, through
					// what they did to the code around them.
					case param_op::replace: {
						bool nothing = false;
						const expansion_status replaced = expand_replacement(
							p.name, found, value, p.argument, p.replacement, p.kind, ctx, out, nothing);
						if (replaced != expansion_status::ok)
							status = replaced;
						if (nothing)
							segment_is_content = false;
						break;
					}

					case param_op::filter:
						if ((p.name == "@" || p.name == "*") &&
						    (!_options.on(zsh_opt::opt::ksharrays) ||
						     _options.on(zsh_opt::opt::zshdiagnostics))) [[unlikely]] {
							const expansion_status s =
								expand_arguments_as(p.name == "@" ? "${argv[@]:#" : "${argv[*]:#",
							                        p.argument, ctx, out, "}");
							if (s != expansion_status::ok)
								status = s;
							segment_is_content = _saw_other_content;
							break;
						}
						if (!found) {
							if (report_unset(p.name))
								status = expansion_status::parameter_unset;
							break;
						}
						expand_filter(pin_value(value, p.argument), p.argument, ctx, out);
						break;

					case param_op::modify: {
						bool nothing = false;
						const expansion_status modified = expand_modifier_operator(
							p.name, found, body, ctx, out, nothing);
						if (modified != expansion_status::ok)
							status = modified;
						if (nothing)
							segment_is_content = false;
						break;
					}

					case param_op::change_case: {
						bool nothing = false;
						const expansion_status changed = expand_case_operator(
							p.name, found, value, p.replacement, p.argument, body, ctx, out, nothing);
						if (changed != expansion_status::ok)
							status = changed;
						if (nothing)
							segment_is_content = false;
						break;
					}

					case param_op::none:
					substitute_value:
						if (!found && report_unset(p.name)) {
							status = expansion_status::parameter_unset;
							break;
						}
						if (found) {
							if (ctx.split) {
								append_unquoted(value, ctx, _options.on(zsh_opt::opt::shwordsplit),
								                out);
							} else {
								append_value(value, ctx);
							}
						}
						break;

					default:
						break;
				}
			} break;

			case token_kind::seg_tilde: {
				// The prefix arrives whole and unquoted: the lexer declines to claim a
				// tilde-prefix that contains quoting, so this is `~` or `~name` and
				// nothing else. It is appended rather than split - POSIX 2.6.1 puts
				// tilde expansion before field splitting, but the RESULT is not split
				// (tilde-p.tst's 'result of tilde expansion is not subject to field
				// splitting'), and a `*` in a home directory is not a pattern either.
				//
				// QUOTED, so a `*` in $HOME is data even in a case pattern or beside a
				// live glob: bash and dash do not match `hxd` against `~` with
				// HOME='h*d' (#273 B-10).
				if (body == "~") {
					append_quoted(_params.home_directory(), ctx);
					break;
				}
				std::string_view home;
				if (_params.home_directory_of(body.substr(1), home))
					append_quoted(home, ctx);
				else if (body.size() > 3 && body[1] == '[' && body.back() == ']' && _runner != nullptr &&
				         zsh_expansion()) [[unlikely]]
					status = append_named_by_function(body, ctx);
				else if (refuses_tilde(body.substr(1))) [[unlikely]]
					status = expansion_status::expansion_error;
				else
					// No such user. dash and bash leave the word alone at status zero
					// rather than reporting anything, and POSIX leaves it unspecified.
					append(body);
			} break;

			case token_kind::seg_command_sub: {
				if (_runner == nullptr) {
					// Completion's mode: expand everything else, refuse to execute.
					status = expansion_status::command_substitution_unavailable;
					break;
				}
				// `${x?}$(cmd)`: the word failed, and nothing after it runs.
				if (_fatal_error) [[unlikely]] {
					status = expansion_status::expansion_error;
					break;
				}
				tl::arena_array<char> captured{_pool, 256};
				// The backquoted form escapes; `$(...)` does not, which is the whole
				// reason POSIX prefers it.
				// The interior is SHELL INPUT, and its own parse removes the line
				// continuations POSIX means - and only those: stripping them here
				// first turned `$(echo a\\<newline>echo b)` into `aecho b` (#272
				// B-11). Backquotes unescape first, as POSIX 2.6.3 says, and the
				// parse sees what is left.
				std::string_view code = substitution_body(body);
				if (!body.empty() && body[0] == '`')
					code = unescape_backquotes(code, ctx.double_quoted);
				switch (_runner->run_and_capture(code, captured)) {
					case substitution_result::malformed:
						// The body is not shell input. Fatal to a non-interactive shell,
						// exactly as an unterminated construct inside an expansion is (#48)
						// and as a syntax error at the top level is - the fault is in the
						// input either way, and the runner has already reported it. This is
						// the whole of #57: the answer was a bool, `false` meant only "the
						// fork failed", and the refusal had nowhere to go.
						_fatal_error = true;
						status = expansion_status::malformed_expansion;
						break;

					case substitution_result::interrupted:
						// Stops the command without a diagnostic. Not fatal in the sense
						// of exiting: only an interactive shell's top level answers
						// `interrupted`, and an interactive shell never exits on an
						// expansion error. The rest of the line is abandoned at the
						// boundary, by the SIGINT the runner left pending.
						_fatal_error = true;
						status = expansion_status::expansion_error;
						break;

					case substitution_result::too_large:
						too_large("command substitution");
						status = expansion_status::expansion_error;
						break;

					case substitution_result::unavailable:
						// No pipe or no process. The shell is out of resources rather than
						// the input being wrong, so this is not the input's fault - but it is
						// still not a substitution that produced nothing, which is what
						// discarding the old `false` made it look like. The runner has
						// reported the errno; a non-interactive shell stops rather than
						// running a command with a word that silently lost its middle.
						_fatal_error = true;
						status = expansion_status::expansion_error;
						break;

					case substitution_result::ok: {
						std::string_view result{captured.data(), captured.size()};
						// bash and dash drop a NUL and keep the rest (#273 B-17), before
						// the newline strip, so `a\n\0` loses its newline too. Compacted
						// in place: the capture is this frame's own.
						// zsh keeps it, and splits at it (#471).
						if (!holds_nul(result)) [[likely]] {
						} else if (zsh_expansion()) {
							nul_in_values = true;
						} else {
							char* const bytes = captured.data();
							size_t kept = 0;
							for (size_t at = 0; at < result.size(); ++at)
								if (bytes[at] != '\0')
									bytes[kept++] = bytes[at];
							result = std::string_view{bytes, kept};
						}
						// POSIX: trailing newlines are removed from the result.
						while (!result.empty() && result.back() == '\n')
							result.remove_suffix(1);
						if (ctx.split) {
							// The result is glob-eligible: cmdsub-p.tst's 'pathname expansion
							// on result of command substitution' requires `$(echo 'dumm*ile')`
							// to become the matching filename. Missing here while the same
							// rule was applied to a variable's value two branches up.
							//
							// Under globsubst only, and split whatever shwordsplit says:
							// zsh splits a command substitution in every emulation (#336).
							append_unquoted(result, ctx, /*split=*/true, out);
						} else {
							append_value(result, ctx);
						}
					} break;
				}
			} break;

			case token_kind::seg_process_sub: {
				// `<(...)`, `>(...)`, `=(...)` (#400): the runner starts it and keeps
				// it until the command is over, and the word gets its pathname. One
				// value, as zsh and bash give it: never split, never a pattern.
				if (_runner == nullptr) {
					status = expansion_status::command_substitution_unavailable;
					break;
				}
				tl::string path;
				switch (_runner->process_substitution(body, path)) {
					case substitution_result::ok:
						append_quoted(path.view(), ctx);
						break;
					case substitution_result::malformed:
						_fatal_error = true;
						status = expansion_status::malformed_expansion;
						break;
					case substitution_result::interrupted:
					case substitution_result::too_large:
					case substitution_result::unavailable:
						// Both reported or silent as their `$( )` twins are above.
						_fatal_error = true;
						status = expansion_status::expansion_error;
						break;
				}
			} break;

			case token_kind::seg_arithmetic: {
				// The lexer spans `$((...))`; strip the delimiters and evaluate. The
				// delimiters are at fixed offsets only once the line continuations
				// between their characters are gone - `$\<newline>(\<newline>(1+2))`
				// has a five-byte opener.
				std::string_view inner = without_continuations(body);
				if (inner.size() >= 5)
					inner = inner.substr(3, inner.size() - 5);

				int64_t value = 0;
				std::string_view shown;
				const expansion_status evaluated = evaluate_arithmetic_segment(inner, value, shown);
				if (evaluated != expansion_status::ok) {
					status = evaluated;
					break;
				}
				char digits[24];
				if (shown.data() == nullptr) [[likely]]
					shown = {digits, static_cast<size_t>(
										 std::to_chars(digits, digits + sizeof digits, value).ptr - digits)};
				// Split like any other expansion result. Digits look unsplittable
				// until IFS holds one: fsplit-p.tst's 'field splitting applies to
				// results of expansions' sets `IFS=' 0'` and requires `$((708))` to
				// become two fields. Under shwordsplit only: zsh leaves `$((101))`
				// whole with IFS=0 (#336).
				if (ctx.split && _options.on(zsh_opt::opt::shwordsplit))
					append_unquoted(shown, ctx, true, out);
				else
					append_value(shown, ctx);
			} break;

			default:
				append(body);
				break;
		}
		if (segment_is_content)
			_saw_other_content |= kContentLast;
	}
	--_depth;
	return status;
}

// POSIX 2.9.1's declaration utility. The header argues why this is a scan the
// caller drives rather than a role the parser marks.

bool declaration_scan::assigns(std::string_view word) noexcept {
	// The word AS WRITTEN, so an `=` that only appears after an expansion does not
	// count: `a='A=1'; export $a` sets A through field splitting, not through this.
	const size_t eq = word.find('=');
	if (eq == std::string_view::npos)
		return false;
	// bash's `export a+=$x` too, which the other presets' builtins refuse.
	std::string_view name = word.substr(0, eq);
	if (name.ends_with('+'))
		name.remove_suffix(1);
	return is_assignable_name(name);
}

bool declaration_scan::note_expanded_word(std::string_view field, bool literal) noexcept {
	// The utility is settled by the first word that names one, and a later operand
	// does not unname it: `export B A=$a` assigns `x y` in dash.
	if (_state != state::searching)
		return false;
	// zsh's and bash's declaration builtins are declaration utilities too (#285):
	// `local x=$y` assigns `$y` whole.
	if (syntax::posix_declaration(field) || syntax::declares_arrays(field)) {
		_state = state::declaring;
		return !literal || _after_command || _after_builtin || _after_noglob;
	}
	switch (field.size()) {
		case 1:
			// zsh's `-`, which lets go of a `builtin`; the others have no such word.
			if (field == "-" && !_after_command) {
				_after_builtin = true;
				return true;
			}
			break;
		case 5:
			if (field == "alias") {
				_state = state::defining;
				return true;
			}
			break;
		case 6:
			// zsh's `noglob` precommand modifier names no utility either; the
			// executor drops it from argv.
			if (field == "noglob") {
				_after_noglob = true;
				return true;
			}
			break;
		case 7:
			// `command` bypasses function lookup; it does not change what the
			// utility it runs IS. declutil-p.tst requires the rule to survive TWO of
			// them, which is the assertion zsh fails and dash passes.
			if (field == "command") {
				_after_command = true;
				return true;
			}
			if (field == "builtin" && !_after_command) {
				_after_builtin = true;
				return true;
			}
			break;
		default:
			break;
	}
	if (_after_command && !field.empty() && field[0] == '-')
		return false;  // an option of that `command`, not the utility's name
	_state = state::other;
	return false;
}

// One VALUE rather than a field list, in the caller's own quoting rules.
std::string_view expander::expand_assignment_with_process_subs(std::string_view text) noexcept {
	expand_context ctx;
	ctx.split = false;
	ctx.fields = false;
	ctx.process_subs = true;
	ctx.mode = lex_mode::assignment_interior;
	return expand_to_value(text, ctx);
}

std::string_view expander::expand_value(std::string_view text,
                                        value_context context) noexcept {
	expand_context ctx;
	ctx.split = false;   // no field splitting and no pathname expansion, in all three
	ctx.fields = false;  // and so `"$@"` joins rather than making fields nobody reads
	switch (context) {
		case value_context::assignment:
			// Unquoted backslash rules, plus the one lexical difference an
			// assignment has: a tilde after an unquoted colon is eligible, so
			// `PATH=~/bin:~/sbin` expands both.
			ctx.double_quoted = false;
			ctx.mode = lex_mode::assignment_interior;
			// And zsh's `=cmd` in the same places (#342).
			// Looked for first: most values hold no `=` at all.
			if (tl::find_byte(text, '=') != std::string_view::npos &&
			    _runner != nullptr && _options.on(zsh_opt::opt::equals) &&
			    (text[0] == '=' || text.find(":=") != std::string_view::npos)) [[unlikely]]
				return equals_value(text);
			break;
		case value_context::redirection_operand:
			// UNQUOTED backslash rules. This is the half the old single flag got
			// wrong: `x=\!` assigned `\!` and `cat <\i'n'"0"` looked for a file
			// called `\in0`, because suppressing field splitting also switched the
			// backslash rules to the double-quoted ones (#42). No after-colon tilde:
			// POSIX confines that to assignments, and dash does not do it here.
			ctx.double_quoted = false;
			ctx.mode = lex_mode::word_interior;
			break;
		case value_context::here_document_body:
			// As if double-quoted, except that `"` is not special - so the quotes in
			// the body survive. Lexed as a word interior, they did not: `it's` in a
			// body came out as `its` and `a"b` as `ab`.
			ctx.double_quoted = true;
			ctx.mode = lex_mode::here_doc_body;
			break;
	}
	return expand_to_value(text, ctx);
}

// `"${(@)^a}"`, where `pbody` is one.
bool expander::expand_flagged_rc(std::string_view text, size_t end, std::string_view pbody,
                                 expand_context ctx, tl::arena_array<std::string_view>& out,
                                 expansion_status& status) noexcept {
	if (pbody.find('^') == std::string_view::npos)
		return false;
	// The parenthesis that closes the flags, past their arguments, which may
	// hold one.
	size_t close = 1;
	bool at_flag = false;
	for (; close < pbody.size() && pbody[close] != ')'; ++close) {
		const char c = pbody[close];
		at_flag = at_flag || c == '@';
		if (std::string_view{"gjsZ_Ilr"}.find(c) == std::string_view::npos)
			continue;
		size_t next = close + 1;
		std::string_view argument;
		if (!flag_argument(pbody, next, false, false, argument))
			return false;
		if (c == 'l' || c == 'r')
			for (int more = 0; more < 2 && next < pbody.size() && pbody[next] == pbody[close + 1]; ++more)
				if (!flag_argument(pbody, next, false, false, argument))
					return false;
		close = next - 1;
	}
	// `^` among the switches behind them; `^^` turns it off, and `~` needs the
	// words as patterns.
	size_t caret = close + 1;
	while (caret < pbody.size() && pbody[caret] == '=')
		++caret;
	if (caret >= pbody.size() || pbody[caret] != '^' || pbody.substr(caret + 1, 1) == "^" ||
	    pbody.substr(caret + 1, 1) == "~" || (ctx.double_quoted && !at_flag))
		return false;
	tl::string spec{pbody.substr(0, caret)};
	spec.append(pbody.substr(caret + 1));
	expand_rc(text, end, spec.view(), ctx, out, status);
	return true;
}

// magicequalsubst: the value of an argument `anything=value` has an
// assignment's tildes, at its start and after a colon.
expansion_status expander::expand_magic_equal(std::string_view text, expand_context ctx,
                                              tl::arena_array<std::string_view>& out) noexcept {
	// The bit that brought the word here is `disable -p`'s too.
	static constexpr auto magic = static_cast<size_t>(zsh_opt::row("magicequalsubst"));
	if (!_values_read && !_params.option_flipped(magic))
		return expand_text(text, ctx, out);
	// The first `=` that is not quoted, past `'a b'` and `"q r"`.
	size_t equals = 0;
	for (char quote = 0; equals < text.size() && (quote != 0 || text[equals] != '='); ++equals) {
		const char c = text[equals];
		if (c == '\\' && quote != '\'')
			++equals;
		else if (c == quote)
			quote = 0;
		else if (quote == 0 && (c == '\'' || c == '"'))
			quote = c;
		else if (quote != '\'' && (c == '`' || c == '$'))
			equals = text.size() - 1;
	}
	if (equals >= text.size() || _options.on(zsh_opt::opt::basharrays))
		return expand_text(text, ctx, out);
	const expansion_status head = expand_text(text.substr(0, equals + 1), ctx, out);
	if (head != expansion_status::ok)
		return head;
	ctx.mode = lex_mode::assignment_interior;
	static constexpr auto whole = static_cast<size_t>(zsh_opt::row("kshtypeset"));
	if (_params.option_flipped(whole)) {
		ctx.split = false;
		ctx.fields = false;
	}
	// The word's fields, not a value: nothing would settle a late `~`.
	ctx.aside = true;
	return expand_text(text.substr(equals + 1), ctx, out);
}

// Under rcexpandparam, a named parameter, braced or not and with its
// subscripts, goes to expand_rc. False for anything else - `$1`, `${#x}`,
// `${^x}`, a quoted one - which goes its usual way.
bool expander::expand_rc_option(std::string_view text, size_t at, size_t length,
                                std::string_view body, std::string_view pbody, expand_context ctx,
                                tl::arena_array<std::string_view>& out,
                                expansion_status& status) noexcept {
	if (!ctx.fields || _rc_off || (ctx.double_quoted && !quoted_list(body, pbody, text.substr(at + length))))
		return false;
	std::string_view spec;
	size_t end = at + length;
	if (body.size() > 1 && body[1] == '{') {
		const size_t name = pbody.starts_with('~') ? 1 : 0;  // `${~a}`: patterns too
		if (pbody.size() <= name || (pbody[name] != '(' && !(ctx.double_quoted && pbody == "@") &&
		                             !pbody.substr(name).starts_with("${") &&
		                             !shell_name::starts(pbody, name)))
			return false;
		// `${(q)^^a}` turns it off.
		if (const size_t flags = pbody[0] == '(' ? pbody.find(')') : std::string_view::npos;
		    flags != std::string_view::npos && pbody.substr(flags + 1, 2) == "^^")
			return false;
		spec = pbody;
	} else if (ctx.double_quoted && body.size() == 2 && body[1] == '@') {
		spec = body.substr(1);
	} else {
		if (!shell_name::starts(body, 1))
			return false;
		// Unbraced, the spec runs on past the segment: `$a[2,3]`.
		end = switched_unbraced_end(text, at + 1, false);
		if (end <= at + 1)
			return false;
		spec = text.substr(at + 1, end - at - 1);
	}
	expand_rc(text, end, spec, ctx, out, status);
	return true;
}

void expander::expand_isolated(std::string_view text, expand_context ctx,
                               tl::arena_array<std::string_view>& out,
                               tl::arena_array<std::string_view>& patterns,
                               expansion_status& status) noexcept {
	tl::arena_array<char>* const outer_current = _current;
	const bool outer_started = _field_started;
	tl::arena_array<char>* const outer_pattern = _pattern;
	tl::arena_array<std::string_view>* const outer_pattern_fields = _pattern_fields;
	const size_t outer_first_field = _pattern_first_field;
	const bool outer_escaped = _field_escaped;
	const split_run outer_run = _run;
	const bool outer_run_closed = _run_closed_a_field;

	tl::arena_array<char> accumulator{_pool, 64};
	tl::arena_array<char> pattern_accumulator{_pool, 0};
	_current = &accumulator;
	_field_started = false;
	// _field_globbable stays: what is read here is told that the word is a pattern
	// already, so that a `${^b}` in it keeps the pattern forms (#347).
	_pattern_fields = nullptr;
	if (outer_pattern != nullptr) {
		_pattern = &pattern_accumulator;
		_pattern_fields = &patterns;
		_pattern_first_field = out.size();
	}
	_field_escaped = false;
	_run = split_run::none;
	_run_closed_a_field = false;

	ctx.aside = true;
	const expansion_status s = expand_text(text, ctx, out);
	if (s != expansion_status::ok)
		status = s;
	std::ignore = finish_field(out);

	_current = outer_current;
	_field_started = outer_started;
	_pattern = outer_pattern;
	_pattern_fields = outer_pattern_fields;
	_pattern_first_field = outer_first_field;
	_field_escaped = outer_escaped;
	_run = outer_run;
	_run_closed_a_field = outer_run_closed;
}

// zsh's rule: every element takes the field being built before it and the
// first field of what follows, and the rest of what follows stands alone -
// unless what follows is itself rc-expanded, and then the two multiply.
// An empty element list takes that field with it.
void expander::expand_rc(std::string_view text, size_t end, std::string_view elements,
                         expand_context ctx, tl::arena_array<std::string_view>& out,
                         expansion_status& status) noexcept {
	// The elements, empty ones kept: `"${(@)spec}"`, the flags joined. Flags and
	// a nested `$` outside quotes are evaluated there, as a list.
	const bool live = !ctx.double_quoted && elements.starts_with('~') && !elements.starts_with("~~");
	if (live)  // `${^~a}`: the elements are patterns
		elements = elements.substr(1);
	const bool flagged = !elements.empty() && elements[0] == '(';
	const bool nested = elements.starts_with('$');
	const bool as_list = !ctx.double_quoted && (flagged || nested || elements.starts_with('"'));
	const std::string_view open = as_list ? "${" : flagged ? "\"${(@" : "\"${(@)";
	const std::string_view close = as_list ? "}" : "}\"";
	const std::string_view spec = flagged && !as_list ? elements.substr(1) : elements;
	const size_t n = open.size() + spec.size() + close.size();
	char* const written = _blocks.take(n, 1);
	copy_bytes(written, open.data(), open.size());
	copy_bytes(written + open.size(), spec.data(), spec.size());
	copy_bytes(written + open.size() + spec.size(), close.data(), close.size());
	tl::arena_array<std::string_view> values{_pool, 8};
	const bool outer_globbable = std::exchange(_field_globbable, false);
	const bool outer_off = std::exchange(_rc_off, true);  // the option asks once
	const bool outer_inside = std::exchange(_rc_inside, false);
	if (as_list) {
		bool is_array = false;
		_rc_elements = flagged || nested;  // `x${(o)^a}` keeps an empty element
		const expansion_status s = expand_to_list(std::string_view{written, n}, ctx, values, is_array);
		_rc_elements = false;
		if (s != expansion_status::ok)
			status = s;
	} else {
		tl::arena_array<std::string_view> none{_pool, 0};
		tl::arena_array<char>* const outer_pattern = std::exchange(_pattern, nullptr);
		expand_isolated(std::string_view{written, n}, ctx, values, none, status);
		_pattern = outer_pattern;
	}
	_rc_off = outer_off;
	_rc_inside = outer_inside;
	const bool patterns = live || _field_globbable ||  // `${^${~a}}`
	                      (!ctx.double_quoted && _options.on(zsh_opt::opt::globsubst));
	_field_globbable = outer_globbable || patterns;
	if (_fatal_error)
		return;

	if (values.empty() && !ctx.double_quoted && _options.on(zsh_opt::opt::shwordsplit))
		values.push({});  // where words are split, an empty list is an empty value
	std::string_view rest = text.substr(end);
	if (rest.starts_with('~') && !ctx.double_quoted) {  // `${^a}~`: no word begins here
		char* const literal = _blocks.take(rest.size() + 2, 1);
		literal[0] = literal[1] = '\'';
		copy_bytes(literal + 2, rest.data(), rest.size());
		rest = {literal, rest.size() + 2};
	}
	tl::arena_array<std::string_view> after{_pool, 4};
	tl::arena_array<std::string_view> after_patterns{_pool, 0};
	const size_t outer_heads = std::exchange(_rc_heads, kNoRc);
	// An empty element of a `${^b}` that follows is an end to put on each of ours.
	const bool keep_empty = std::exchange(_rc_inside, true) && out.size() == 0;
	if (!rest.empty())
		expand_isolated(rest, ctx, after, after_patterns, status);
	_rc_inside = false;
	// The fields of what follows that each element takes: one, or all that a
	// `${^b}` in the first of them made.
	const size_t heads = _rc_heads != kNoRc ? _rc_heads : 1;
	const size_t before_fields = out.size();
	const size_t p = _current->size();
	char* const prefix = _blocks.take(p == 0 ? 1 : p, 1);
	copy_bytes(prefix, _current->data(), p);
	const std::string_view before{prefix, p};
	// The pattern form beside each piece, so that what an element or a quoted
	// byte brought is data to a glob elsewhere in the word (#347).
	std::string_view before_pattern = before;
	if (_field_escaped)
		before_pattern = pin({_pattern->data(), _pattern->size()});
	if (_pattern != nullptr)
		_pattern->truncate(0);
	_field_escaped = false;
	const bool globs = _pattern != nullptr && _field_globbable;  // all of the word is read by now
	const auto add = [&](std::string_view bytes, std::string_view pattern) {
		if (_field_escaped || pattern.data() != bytes.data()) {
			if (!_field_escaped)
				copy_bytes(_pattern->extend(_current->size()), _current->data(), _current->size());
			_field_escaped = true;
			copy_bytes(_pattern->extend(pattern.size()), pattern.data(), pattern.size());
		}
		copy_bytes(_current->extend(bytes.size()), bytes.data(), bytes.size());
	};
	const auto emit = [&](bool head, size_t v, size_t a) {
		if (!globs) {  // no pattern form will be read: the field, made once
			const std::string_view h = head ? before : std::string_view{};
			const std::string_view m = v < values.size() ? values[v] : std::string_view{};
			const std::string_view t = a < after.size() ? after[a] : std::string_view{};
			const size_t n = h.size() + m.size() + t.size();
			if (n == 0 && !ctx.double_quoted && !keep_empty)
				return;
			char* const field = _blocks.take(n + 1, 1);
			copy_bytes(field, h.data(), h.size());
			copy_bytes(field + h.size(), m.data(), m.size());
			copy_bytes(field + h.size() + m.size(), t.data(), t.size());
			field[n] = '\0';
			out.push({field, n});
			return;
		}
		_current->truncate(0);
		if (head)
			add(before, before_pattern);
		if (v < values.size()) {
			if (patterns)
				add(values[v], values[v]);
			else
				append_quoted(values[v], ctx);  // data to the glob elsewhere in the word
		}
		if (a < after.size())
			add(after[a], a < after_patterns.size() ? after_patterns[a] : after[a]);
		if (_current->empty() && !ctx.double_quoted && !keep_empty)
			return;
		_field_started = true;
		std::ignore = finish_field(out);
	};
	for (size_t v = 0; v < values.size(); ++v)
		for (size_t a = 0; a < heads; ++a)
			emit(true, v, a);
	_rc_heads = before_fields == 0 ? out.size() : outer_heads;
	for (size_t a = heads; a < after.size(); ++a)
		emit(false, values.size(), a);
	if (ctx.double_quoted)
		_rc_quoted = after.size() > heads ? 1 : out.size() - before_fields;
	_current->truncate(0);
	_field_started = false;
}

// The fields a `"${^a[@]}"` made take the text after the quotes as elements do:
// each its first field, or all that a `${^b}` there made.
void expander::join_after_quotes(std::string_view rest, expand_context ctx,
                                 tl::arena_array<std::string_view>& out,
                                 expansion_status& status) noexcept {
	const size_t count = std::exchange(_rc_quoted, kNoRc);
	if (rest.empty() || _fatal_error)
		return;
	const size_t base = out.size() - count;
	tl::arena_array<std::string_view> fields{_pool, 8};
	tl::arena_array<std::string_view> patterns{_pool, 8};
	for (size_t i = base; i < out.size(); ++i) {
		const size_t k = i - _pattern_first_field;
		fields.push(out[i]);
		// Without a pattern form of its own all of it was quoted, so data.
		patterns.push(_pattern_fields != nullptr && k < _pattern_fields->size()
		                  ? (*_pattern_fields)[k]
		                  : std::string_view{});
	}
	out.truncate(base);
	if (_pattern_fields != nullptr && _pattern_fields->size() > base - _pattern_first_field)
		_pattern_fields->truncate(base - _pattern_first_field);

	tl::arena_array<std::string_view> after{_pool, 4};
	tl::arena_array<std::string_view> after_patterns{_pool, 0};
	const size_t outer_heads = std::exchange(_rc_heads, kNoRc);
	const bool outer_inside = std::exchange(_rc_inside, true);
	expand_isolated(rest, ctx, after, after_patterns, status);
	_rc_inside = outer_inside;
	const size_t heads = _rc_heads != kNoRc ? _rc_heads : 1;
	const auto emit = [&](size_t f, size_t a) {
		_current->truncate(0);
		if (f < fields.size()) {
			if (patterns[f].data() == nullptr || _pattern == nullptr) {
				append_quoted(fields[f], ctx);
			} else {
				copy_bytes(_current->extend(fields[f].size()), fields[f].data(), fields[f].size());
				_pattern->truncate(0);
				copy_bytes(_pattern->extend(patterns[f].size()), patterns[f].data(), patterns[f].size());
				_field_escaped = true;
			}
		}
		if (a < after.size()) {
			const std::string_view tail = after[a];
			const std::string_view form = a < after_patterns.size() ? after_patterns[a] : tail;
			if (_pattern != nullptr && (_field_escaped || form.data() != tail.data())) {
				if (!_field_escaped)
					copy_bytes(_pattern->extend(_current->size()), _current->data(), _current->size());
				_field_escaped = true;
				copy_bytes(_pattern->extend(form.size()), form.data(), form.size());
			}
			copy_bytes(_current->extend(tail.size()), tail.data(), tail.size());
		}
		_field_started = true;
		std::ignore = finish_field(out);
	};
	for (size_t f = 0; f < fields.size(); ++f)
		for (size_t a = 0; a < heads; ++a)
			emit(f, a);
	_rc_heads = base == 0 ? out.size() : outer_heads;
	for (size_t a = heads; a < after.size(); ++a)
		emit(fields.size(), a);
	_current->truncate(0);
	_field_started = false;
}

std::string_view expander::expand_to_value(std::string_view text,
                                           expand_context ctx) noexcept {
	// A value is one string, so field splitting and `"$@"`'s field list are both
	// off however the caller's context reads.
	ctx.split = false;
	ctx.fields = false;

	// RE-ENTRANT. Arithmetic expansion calls this from inside expand_text to
	// resolve its own inner text, so the caller's accumulator must survive.
	// Nulling _current on exit unconditionally clobbered it - UBSan caught the
	// null dereference on the very first `$((1 + 2))`.
	tl::arena_array<char>* const outer_current = _current;
	const bool outer_started = _field_started;
	const bool outer_globbable = _field_globbable;
	// A VALUE is not pathname-expanded, so it needs no pattern form - and the
	// enclosing word's must be put aside rather than written into: the fields this
	// produces go to `discard`, so a pattern form pushed here would leave
	// _pattern_fields one entry ahead of the `out` it is indexed against.
	tl::arena_array<char>* const outer_pattern = _pattern;
	tl::arena_array<std::string_view>* const outer_pattern_fields = _pattern_fields;
	const bool outer_escaped = _field_escaped;

	tl::arena_array<char> accumulator{_pool, 64};
	tl::arena_array<std::string_view> discard{_pool, 4};
	_current = &accumulator;
	_field_started = false;
	_field_globbable = false;
	_pattern = nullptr;
	_pattern_fields = nullptr;
	_field_escaped = false;
	const split_run outer_run = _run;
	const bool outer_run_closed = _run_closed_a_field;
	_run = split_run::none;
	_run_closed_a_field = false;

	const uint8_t outer_notes = std::exchange(_value_notes, uint8_t{0});
	std::ignore = expand_text(text, ctx, discard);
	if (_value_notes != 0) [[unlikely]] {
		if ((_value_notes & value_late_prefix) != 0)
			settle_late_values(accumulator);
		settle_pattern(accumulator);
	}
	_value_notes = outer_notes;

	const size_t n = accumulator.size();
	char* block = _blocks.take(n == 0 ? 1 : n, 1);
	if (n > 0)
		copy_bytes(block, accumulator.data(), n);

	_current = outer_current;
	_field_started = outer_started;
	_field_globbable = outer_globbable;
	_pattern = outer_pattern;
	_pattern_fields = outer_pattern_fields;
	_field_escaped = outer_escaped;
	_run = outer_run;
	_run_closed_a_field = outer_run_closed;
	return {block, n};
}

// Where the value of `name=value`, `name+=value` or `name[i]=value` starts when
// it has a `~` bash expands; zero for any other word.
// `${@:-x}` with arguments is `$@`, and `"${@:-x}"` a field each: the operator
// goes. In bash no argument at all is unset to one.
[[gnu::cold, gnu::noinline]] void expander::settle_arguments_operator(
	std::string_view name, param_op& op, bool& colon, expand_context ctx) noexcept {
	const bool bash = _options.on(zsh_opt::opt::basharrays);
	if (_params.positional_count() == 0) {
		if (!bash) {
			// Set, and empty: `"${@-x}"` is no field in zsh and one in dash.
			if (zsh_expansion() && !colon && op != param_op::use_alternate)
				op = param_op::none;
			return;
		}
		if (op == param_op::use_alternate)
			op = param_op::none;
		colon = true;
		return;
	}
	// A colon operator takes `$@` for unset only without arguments in zsh.
	if (!bash && _options.on(zsh_opt::opt::zshdiagnostics) &&
	    (name == "@" || !ctx.double_quoted))
		colon = false;
	std::string_view value;
	bool is_array = false;
	if (op != param_op::use_alternate && lookup_parameter(name, value, is_array) &&
	    !(colon && value.empty()))
		op = param_op::none;
}

[[gnu::noinline]] std::optional<char> expander::arguments_joiner(std::string_view name, param_op op,
                                                  expand_context ctx) const noexcept {
	return value_joiner(name == "@" && (op == param_op::none || !ctx.double_quoted));
}

// zsh's and bash's `$[...]`, the old spelling of `$((...))`, at `at`: the place
// after it, or 0 where it is text - unclosed, or in the sh preset.
[[gnu::cold, gnu::noinline]] size_t expander::square_arithmetic(
	std::string_view text, size_t at, expand_context ctx, tl::arena_array<std::string_view>& out,
	expansion_status& status) noexcept {
	const size_t end = syntax::subscript_end(text, static_cast<uint32_t>(at), ctx.double_quoted);
	if (end == at || (!zsh_expansion() && !_options.on(zsh_opt::opt::basharrays)))
		return 0;
	int64_t value = 0;
	std::string_view shown;
	const expansion_status evaluated = evaluate_arithmetic_segment(
		without_continuations(text.substr(at + 1, end - at - 2)), value, shown);
	if (evaluated != expansion_status::ok) {
		status = evaluated;
		return end;
	}
	const tl::decimal digits{value};
	if (shown.data() == nullptr)
		shown = pin(digits.view());
	if (ctx.split)
		append_unquoted(shown, ctx, _options.on(zsh_opt::opt::shwordsplit), out);
	else
		append_value(shown, ctx);
	return end;
}

[[gnu::cold, gnu::noinline]] size_t expander::argument_value(std::string_view text) const noexcept {
	size_t at = shell_name::end(text);
	if (at == 0 || !is_assignable_name(text.substr(0, at)))
		return 0;
	if (at < text.size() && text[at] == '[')
		at = syntax::subscript_end(text, static_cast<uint32_t>(at), false);
	if (at < text.size() && text[at] == '+')
		++at;
	if (at >= text.size() || text[at] != '=')
		return 0;
	const std::string_view value = text.substr(at + 1);
	return (value.starts_with('~') || value.find(":~") != std::string_view::npos) &&
	               _params.tilde_in_arguments()
	           ? at + 1
	           : 0;
}

namespace {

// Bytes that stand for themselves in a pattern word, `*` and `?` among them: 1.
// Inside a bracket expression `!` and `^` too: 2.
constexpr auto kPatternWordBytes = [] {
	struct table {
		uint8_t at[256] = {};
	} t;
	for (int c = '0'; c <= '9'; ++c)
		t.at[c] = 3;
	for (int c = 'a'; c <= 'z'; ++c)
		t.at[c] = t.at[c - 'a' + 'A'] = 3;
	for (const char c : {'_', '-', '.', '/', ':', ',', '=', '+', '@', '%', '*', '?'})
		t.at[static_cast<uint8_t>(c)] = 3;
	t.at[static_cast<uint8_t>('!')] = t.at[static_cast<uint8_t>('^')] = 2;
	return t;
}();

// Whether expand_bare_pattern is worth a call, by the first byte, and of one
// variable by the last: `"$dir"*` is not.
[[gnu::always_inline]] inline bool may_be_bare(std::string_view text) noexcept {
	if (text.size() < 2)
		return !text.empty() && (kPatternWordBytes.at[static_cast<uint8_t>(text[0])] & 1) != 0;
	const char last = text.back();
	if (text[0] == '$')
		return last != '*' && last != '"';
	if (text[0] == '"')
		return text[1] != '$' || last == '"';
	return (kPatternWordBytes.at[static_cast<uint8_t>(text[0])] & 1) != 0 || text[0] == '[' ||
	       text[0] == '\'';
}

// How much of a pattern word is its own expansion: all of `*.gz`, `--file=*` and
// `[yY]*`. Nothing quoted or expanded in it and no byte that an option gives a
// meaning. A `[` counts only when it closes and holds no class.
size_t own_pattern(std::string_view text) noexcept {
	uint8_t want = 1;
	size_t opened = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if ((kPatternWordBytes.at[static_cast<uint8_t>(c)] & want) != 0)
			continue;
		if (c == '[' && want == 1) {
			want = 2;
			opened = i;
		} else if (c == ']' && want == 2 && i > opened + 1 && text[i - 1] != '!' &&
		           text[i - 1] != '^') {
			want = 1;
		} else {
			return want == 1 ? i : opened;
		}
	}
	return want == 1 ? text.size() : opened;
}

// `"$dir/"*` is not one, `"--file="*` is: `text` written to `out` without its
// quotes, whose `*` and `?` get a backslash. `out` holds twice the text. False when
// there is more to it.
bool unquote_pattern(std::string_view text, char* out, size_t& size) noexcept {
	char quote = '\0';
	size = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c == quote) {
			// Two of them are a quote under rcquotes.
			if (i + 1 < text.size() && text[i + 1] == quote)
				return false;
			quote = '\0';
		} else if (quote == '\0' && (c == '"' || c == '\'')) {
			quote = c;
		} else if ((kPatternWordBytes.at[static_cast<uint8_t>(c)] & 1) != 0 ||
		           (c == ' ' && quote != '\0')) {
			if (quote != '\0' && (c == '*' || c == '?'))
				out[size++] = '\\';
			out[size++] = c;
		} else {
			return false;
		}
	}
	out[size] = '\0';
	return quote == '\0';
}

} // namespace

expansion_status expander::expand_word(const syntax::tree& t, syntax::node_index word,
                                       tl::arena_array<std::string_view>& out) noexcept {
	const syntax::node& n = t[word];
	const std::string_view text = t.text_of(n);
	const token& tok = t.token_at(n.first_token);

	// zsh's `=cmd` (#342), on any word but a pattern: an unquoted `=` first and
	// something after it. A word with a brace group gets it per word, in
	// expand_braces, unless ignorebraces leaves the braces as text.
	// Not `=(cmd)`, a process substitution (#400).
	// With an expansion in it the word is split first: see note_late_prefix.
	if (text.size() > 1 && text[0] == '=' && (tok.flags & syntax::flag_process_sub) == 0 &&
	    text.find_first_of("$`") == std::string_view::npos) [[unlikely]] {
		const auto role = n.kind == syntax::node_kind::word ? static_cast<syntax::word_role>(n.aux)
		                                                     : syntax::word_role::ordinary;
		if (_options.on(zsh_opt::opt::equals) && _runner != nullptr &&
		    ((tok.flags & syntax::flag_brace) == 0 || _options.on(zsh_opt::opt::ignorebraces)) &&
		    role != syntax::word_role::pattern &&
		    role != syntax::word_role::cond_pattern && role != syntax::word_role::cond_regex &&
		    expand_equals(text.substr(1), out))
			return _fatal_error ? expansion_status::expansion_error : expansion_status::ok;
	}

	// The fast path the lexer's flag_literal exists for. A word with no quoting,
	// no expansion and no glob characters expands to itself - so the field is a
	// view into the original source and costs no allocation and no copy at all.
	// Most words in most command lines take this path.
	// The fast path flag_literal exists for: no quoting, no expansion, no glob
	// characters, so the field is a view into the source at no cost. The lexer
	// already excludes glob characters from flag_literal, so this cannot skip
	// pathname expansion.
	//
	// A case pattern may take it too: the same absence that makes the word its own
	// field makes it its own pattern, since the bytes flag_literal rules out are
	// exactly the quoting a pattern would have to escape and the metacharacters it
	// would have to keep.
	//
	// A `{` takes a literal word off it (#283): `{a,b}` holds no byte the rest
	// of expansion cares about, and is still two words.
	//
	// A literal word with an unclosed `[` or a `#` or `^` leaves it in one test,
	// and zsh's options decide below whether it is literal after all.
	constexpr uint8_t kLiteralTest = syntax::flag_literal | syntax::flag_brace |
	                                 syntax::flag_open_bracket | syntax::flag_extended;
	if ((tok.flags & kLiteralTest) == syntax::flag_literal) {
		out.push(_terminate_fields ? own_field(text) : text);
		return expansion_status::ok;
	}
	if ((tok.flags & (syntax::flag_literal | syntax::flag_brace)) == syntax::flag_literal)
		[[unlikely]] {
		const int globbed = literal_word_globs(n, text, tok.flags);
		if (globbed < 0)
			return expansion_status::expansion_error;
		if (globbed == 0) {
			out.push(_terminate_fields ? own_field(text) : text);
			return expansion_status::ok;
		}
	}

	// The role the parser recorded, because only the parser can see it: `*)` and
	// the `*` in `echo *` are the same node otherwise.
	//
	// Both `case` roles are ONE result rather than a field list. POSIX subjects
	// both to the expansions and neither to field splitting - so neither is
	// pathname-expanded either, the two applying to exactly the same text - and a
	// second field would have nowhere to go: the executor reads pattern[0] and
	// subject[0]. It follows that a word expanding to nothing is the EMPTY pattern
	// or the empty subject rather than none, where a command argument that expands
	// to nothing is no argument at all.
	//
	// Only the pattern is a PATTERN. A subject is text: `case "$x"` has its quotes
	// removed and nothing escaped, or every backslash a variable holds would start
	// escaping the byte after it.
	const syntax::word_role role = n.kind == syntax::node_kind::word
		? static_cast<syntax::word_role>(n.aux)
		: syntax::word_role::ordinary;
	// ENUMERATED, not "anything unusual": command_name expands exactly as an
	// ordinary word - field splitting applies, `$cmd` carrying arguments works -
	// so a role test that lumped every non-ordinary role into one-value would
	// silently stop splitting command names the day the role was recorded (#103).
	// `[[`'s three roles are one value each too (#320): its operands are a
	// case subject's, the right side of `==` a case pattern's - in both of
	// which an expansion's value is text without globsubst, as zsh reads it
	// (#320, #337) - and the right side of `=~` is text whose QUOTED bytes are
	// literal under rematchquoteliteral, as bash reads it (ADR-0017, ADR-0018).
	const bool cond_pattern = role == syntax::word_role::cond_pattern;
	const bool one_value = role == syntax::word_role::pattern ||
	                       role == syntax::word_role::case_subject ||
	                       role == syntax::word_role::redirect_target ||
	                       role == syntax::word_role::cond_operand || cond_pattern ||
	                       role == syntax::word_role::cond_regex;
	// A word with a process substitution in it (#400): the lexer that splits
	// it is told, and only then looks for one.
	const bool process_subs = (tok.flags & syntax::flag_process_sub) != 0;
	const expand_context ctx = one_value
		? expand_context{.split = false, .fields = false,
		                 .pattern = role == syntax::word_role::pattern || cond_pattern,
		                 .literal_values = (role == syntax::word_role::pattern || cond_pattern) &&
		                                   !_options.on(zsh_opt::opt::globsubst),
		                 .quoted = role == syntax::word_role::cond_regex &&
		                                   _options.on(zsh_opt::opt::rematchquoteliteral)
		                               ? expand_context::quoted_form::regex
		                               : expand_context::quoted_form::plain,
		                 .process_subs = process_subs}
		: expand_context{.process_subs = process_subs};

	if (ctx.pattern && may_be_bare(text) && expand_bare_pattern(text, out))
		return expansion_status::ok;

	// One variable and nothing else (#326), in every role whose value is the
	// value: a pattern escapes its quoted bytes and a regex escapes them for
	// regcomp, so those three keep the general path.
	if (text.size() >= 2 && (text[0] == '$' || text[0] == '"') && !ctx.pattern &&
	    ctx.quoted == expand_context::quoted_form::plain &&
	    expand_bare_variable(text, one_value, out))
		return expansion_status::ok;

	// Brace expansion, on the words that are argument lists: a command's words,
	// a `for` list's and an array literal's - never a pattern or a case subject,
	// which is where zsh and bash leave it too. A redirection target too (#347):
	// zsh expands `>{a,b}` into two targets, and the executor asks for the
	// fields only then. Not at all under ignorebraces (#329: the sh preset, as
	// zsh's sh emulation and dash have it).
	if ((tok.flags & syntax::flag_brace) != 0 &&
	    (!one_value || role == syntax::word_role::redirect_target) &&
	    !_options.on(zsh_opt::opt::ignorebraces)) [[unlikely]] {
		_brace_words = 0;
		return expand_braces(text, ctx, out, 0);
	}
	if (!one_value && _options.on(zsh_opt::opt::basharrays) && !_list_words) [[unlikely]]
		_value_at = static_cast<uint32_t>(argument_value(text));
	return expand_one(text, ctx, one_value, out);
}

expansion_status expander::expand_name_word(const token& word, std::string_view text,
                                            tl::arena_array<std::string_view>& out) noexcept {
	if ((word.flags & syntax::flag_brace) != 0 && !_options.on(zsh_opt::opt::ignorebraces)) {
		_brace_words = 0;
		return expand_braces(text, expand_context{}, out, 0);
	}
	return expand_one(text, expand_context{}, false, out);
}

std::string_view expander::own_field(std::string_view bytes) noexcept {
	char* block = _blocks.take(bytes.size() + 1, 1);
	if (!bytes.empty())
		copy_bytes(block, bytes.data(), bytes.size());
	block[bytes.size()] = '\0';
	return {block, bytes.size()};
}

namespace {

// The NAME of a word that is `$name`, `${name}`, `"$name"` or `"${name}"` and
// nothing else, or empty. An ASCII name - a letter or `_`, then letters, digits
// and `_` - so `$größe`, a special parameter, a positional one, an operator and
// a subscript all answer empty and take the general path.
std::string_view bare_variable_name(std::string_view text, bool& quoted) noexcept {
	quoted = text[0] == '"';
	if (quoted) {
		if (text.size() < 4 || text.back() != '"')
			return {};
		text = text.substr(1, text.size() - 2);
		if (text[0] != '$')
			return {};
	}
	std::string_view name = text.substr(1);
	if (!name.empty() && name[0] == '{') {
		if (name.size() < 3 || name.back() != '}')
			return {};
		name = name.substr(1, name.size() - 2);
	}
	return shell_name::is_ascii(name) ? name : std::string_view{};
}

} // namespace

bool expander::expand_bare_variable(std::string_view text, bool one_value,
                                    tl::arena_array<std::string_view>& out) noexcept {
	bool quoted = false;
	const std::string_view name = bare_variable_name(text, quoted);
	if (name.empty())
		return false;
	// The same lookup the general path makes for a name (lookup_parameter).
	parameter_value v;
	const bool found = _params.peek_value(name, v);
	if (v.is_array || (!found && _unset_is_error))
		return false;
	// Unquoted in a field list, the value is split under shwordsplit and globbed
	// under globsubst (#336, #337): one that holds none of the bytes those steps
	// act on is one field, or none when empty. With both off, as in the lesh
	// and zsh presets, every value is, and nothing is scanned.
	if (!quoted && !one_value) {
		const bool split = _options.on(zsh_opt::opt::shwordsplit);
		const bool glob = _glob_enabled && _options.on(zsh_opt::opt::globsubst);
		if (split || glob) {
			// zsh's `$x` holding `~name` (append_value_tilde).
			if (glob && !v.scalar.empty() && v.scalar[0] == '~')
				return false;
			if (_options.on(zsh_opt::opt::kshglob)) [[unlikely]]
				return false;
			const std::string_view ifs = split ? _params.ifs() : std::string_view{};
			if (glob && has_pattern_characters(v.scalar, glob_characters())) [[unlikely]]
				return false;
			for (const char c : v.scalar)
				if (is_ifs(c, ifs))
					return false;
		}
		if (found && !v.scalar.empty())
			out.push(own_field(v.scalar));
		return true;
	}
	// bash's nameref to `a[@]` is a list there (expand_listed_reference).
	// Quoted, or in a role that takes one value: the value, and an empty one
	// when unset - `"$unset"` is one empty field where `$unset` above is none.
	out.push(own_field(found ? v.scalar : std::string_view{}));
	return true;
}

bool expander::expand_bare_pattern(std::string_view text,
                                   tl::arena_array<std::string_view>& out) noexcept {
	if (text.size() >= 2 && (text[0] == '$' || (text[0] == '"' && text[1] == '$'))) {
		bool quoted = false;
		const std::string_view name = bare_variable_name(text, quoted);
		if (name.empty())
			return false;
		parameter_value v;
		const bool found = _params.peek_value(name, v);
		if (v.is_array || (!found && _unset_is_error))
			return false;
		const std::string_view value = found ? v.scalar : std::string_view{};
		size_t syntax = 0;
		bool special = false;
		for (const char c : value)
			if (is_pattern_syntax(c)) {
				++syntax;
				special = special || (c != '*' && c != '?' && c != '-' && c != '!');
			}
		if (!quoted && _options.on(zsh_opt::opt::globsubst)) {
			if (special)
				return false;
			out.push(own_field(value));
			return true;
		}
		// Data: escaped as append_quoted does.
		char* const block = _blocks.take(value.size() + syntax + 1, 1);
		size_t n = 0;
		for (const char c : value) {
			if (syntax != 0 && is_pattern_syntax(c))
				block[n++] = '\\';
			block[n++] = c;
		}
		block[n] = '\0';
		out.push({block, n});
		return true;
	}
	if (zsh_opt::patterns_off != 0)
		return false;
	const size_t own = own_pattern(text);
	if (own == text.size()) {
		out.push(_terminate_fields ? own_field(text) : text);
		return true;
	}
	if (text[own] != '"' && text[own] != '\'')
		return false;
	char* const block = _blocks.take(own + 2 * (text.size() - own) + 1, 1);
	copy_bytes(block, text.data(), own);
	size_t size = 0;
	if (!unquote_pattern(text.substr(own), block + own, size))
		return false;
	out.push({block, own + size});
	return true;
}

expansion_status expander::expand_one(std::string_view text, expand_context ctx, bool one_value,
                                      tl::arena_array<std::string_view>& out) noexcept {
	tl::arena_array<char> accumulator{_pool, 64};
	_current = &accumulator;
	_field_started = false;
	// The escaped form of each field, for the walk to read. Built only where it
	// could be read: a one_value role is not pathname-expanded, and `set -f`
	// switches pathname expansion off entirely - in both cases the field is the
	// only answer anyone wants. Both start EMPTY and take arena bytes only once
	// a quoted metacharacter makes a field's pattern differ from it (#326).
	const bool build_pattern = _glob_enabled && !one_value;
	tl::arena_array<char> pattern_accumulator{_pool, 0};
	tl::arena_array<std::string_view> pattern_fields{_pool, 0};
	if (build_pattern) {
		_pattern = &pattern_accumulator;
		_pattern_fields = &pattern_fields;
		_pattern_first_field = out.size();
	}
	_field_escaped = false;
	// One word, one separator state: a run left over from the previous word would
	// swallow the first byte of this one.
	_run = split_run::none;
	_run_closed_a_field = false;

	// Pathname expansion runs AFTER field splitting, on each resulting field, and
	// only on unquoted text - which is why it happens here rather than inside
	// expand_text, where quoting context is still being tracked.
	const size_t before_fields = out.size();
	_field_globbable = false;
	static_assert(zsh_opt::kMagicEqualNote == uint64_t{1} << 63);  // the sign bit
	expansion_status status = expansion_status::ok;
	if (_value_at != 0) [[unlikely]] {
		const size_t at = std::exchange(_value_at, 0);
		status = expand_text(text.substr(0, at), ctx, out);
		ctx.mode = lex_mode::assignment_interior;
		text = text.substr(at);
	}
	if (status == expansion_status::ok)
		status = static_cast<int64_t>(_options.bits) >= 0 || one_value
		             ? expand_text(text, ctx, out)
		             : expand_magic_equal(text, ctx, out);
	if (_value_notes != 0) [[unlikely]] {
		if (const expansion_status late =
		        settle_word(text, accumulator, one_value, out, pattern_fields, before_fields);
		    late != expansion_status::ok)
			return late;
	} else {
		finish_field(out, /*even_if_empty=*/one_value);
	}

	// `build_pattern` rather than `_glob_enabled` alone, which is the same test:
	// every site that sets _field_globbable is guarded by ctx.split, and a
	// one_value role has it off - so a word with no pattern form could not have
	// been glob-eligible either, and saying so keeps the indexing below in range
	// however that changes.
	if (build_pattern && _field_globbable) {
		// finish_field pushed one pattern form per field, in the same order, so the
		// two arrays are indexed together. A field past the end of the patterns is
		// its own pattern, and so are all of them when there are none.
		const size_t escaped_fields = pattern_fields.size();
		tl::arena_array<std::string_view> globbed{_pool, out.size() - before_fields + 4};
		bool any = false;
		// zsh's nullglob drops an unmatched pattern and its nomatch reports one
		// (#338); nullglob wins. Only for an expander that runs things, so
		// completion and the highlighter never report.
		// cshnullglob drops them too, and the executor fails the command when
		// none of its patterns matched.
		const bool null_glob = _options.on(zsh_opt::opt::nullglob) ||
		                       _options.on(zsh_opt::opt::cshnullglob);
		const bool report_unmatched =
			!null_glob && _vars != nullptr && _options.on(zsh_opt::opt::nomatch);
		// zsh's options that change the walk, as glob.h's flags.
		const auto glob_walk = static_cast<uint8_t>(
			(_options.on(zsh_opt::opt::globdots) ? glob_dots : 0) |
			(_options.on(zsh_opt::opt::markdirs) ? glob_mark_dirs : 0) |
			(_options.on(zsh_opt::opt::numericglobsort) ? glob_numeric_sort : 0) |
			(_options.on(zsh_opt::opt::zshexpansion) ? glob_whole_sets : 0));
		for (size_t i = before_fields; i < out.size(); ++i) {
			// The walk reads the escaped form and falls back to the field: `a\*b*`
			// matches the file literally called `a*b` and nothing else, and `echo
			// a\*b*` with no such file prints `a*b` (#210).
			const std::string_view pattern =
				i - before_fields < escaped_fields ? pattern_fields[i - before_fields] : out[i];
			const size_t mark = globbed.size();
			// zsh's patterns past POSIX's: groups, `<N-M>`, `**/`, qualifiers and
			// extendedglob - out of line, so the walk below is the plain one.
			if ((_options.bits & zsh_opt::kZshGlobOptions) != zsh_opt::kZshGlobOff) [[unlikely]] {
				const int r = glob_zsh(pattern, out[i], globbed, null_glob, report_unmatched,
				                       glob_walk);
				if (r < 0)
					return expansion_status::expansion_error;
				if (r > 0)
					any = true;
				continue;
			}
			if (expand_pathnames(_blocks, pattern, out[i], globbed,
			                     !(null_glob || report_unmatched), glob_walk)) {
				any = true;
				++_patterns;
				if (globbed.size() != mark)
					++_patterns_matched;
				else if (report_unmatched) [[unlikely]] {
					report_no_match(out[i]);
					globbed.push(out[i]);
				}
			} else {
				globbed.push(out[i]);
			}
		}
		if (any) {
			out.truncate(before_fields);
			for (const auto& g : globbed)
				out.push(g);
		}
	}

	_current = nullptr;
	_pattern = nullptr;
	_pattern_fields = nullptr;
	return status;
}

// --- brace expansion (#283) ----------------------------------------------------
//
// Textual and first, as in bash and zsh: the structure is read from the word AS
// WRITTEN - an unquoted, unescaped `{`, `,`, `..` or `}` outside every
// expansion - so braces arriving in a value are never structure. Each word it
// makes is prefix + alternative + suffix, expanded on from the start, which is
// bash's order. zsh expands first and then reads the braces of each field: it
// shows with an array - `${^a}.{h,c}` is a.h a.c b.h b.c - and with a `$(cmd)`,
// which runs once. Such a word takes expand_fields_then_braces (#347); the rest,
// where both orders say the same, stays here.
//
// A range's endpoints are expanded, lazily, when the group is read: that is what
// makes `{1..$#f}` and `{1..$n}` work.

namespace {

// Past this many words from one word, brace expansion refuses: `{1..9999999}`
// is a typo far more often than a request for ten million arguments.
constexpr size_t kMaxBraceWords = size_t{1} << 20;
// Groups taken out of one word, one inside the next.
constexpr uint32_t kMaxBraceDepth = 256;

// A decimal endpoint: an optional `-`, then digits. A `+` is not one, as in zsh.
bool brace_integer(std::string_view text, int64_t& out) noexcept {
	if (!text.empty() && text[0] == '+')
		return false;
	const numeric_result r = parse_integer(text, numeric_site::brace_range_endpoint);
	if (r.status != numeric_parse::ok)
		return false;
	out = r.value;
	return true;
}

// The width a zero-padded endpoint asks for, or zero: `{001..3}` pads to three.
size_t brace_padding(std::string_view text) noexcept {
	const size_t digits_at = !text.empty() && text[0] == '-' ? 1 : 0;
	return text.size() > digits_at + 1 && text[digits_at] == '0' ? text.size() : 0;
}

// The one character `text` is, or -1: zsh's `{a..e}` takes any, `{Z..a}` and
// `{[..]}` too.
int64_t single_character(std::string_view text) noexcept {
	if (text.empty() || text.size() > 4)
		return -1;
	const grapheme::decoded d = grapheme::decode(text, 0);
	return d.valid && d.length == text.size() ? static_cast<int64_t>(d.cp) : -1;
}

// Text no expansion reads anything into, wherever in a word it stands.
bool means_itself(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '-' && c <= '9') || c == '_';
}

bool means_itself(std::string_view text) noexcept {
	for (const char c : text)
		if (!means_itself(c))
			return false;
	return true;
}

bool single_letter(std::string_view text) noexcept {
	return text.size() == 1 && ((text[0] >= 'a' && text[0] <= 'z') ||
	                            (text[0] >= 'A' && text[0] <= 'Z'));
}

} // namespace

expansion_status expander::brace_word(std::string_view prefix, std::string_view middle,
                                      std::string_view suffix, expand_context ctx,
                                      tl::arena_array<std::string_view>& out,
                                      uint32_t depth, bool last) noexcept {
	if (const size_t made = ++_brace_words & (kNoBraceGroup - 1); made > kMaxBraceWords) {
		if (made == kMaxBraceWords + 1)
			report("brace expansion: more than %zu words", kMaxBraceWords);
		_fatal_error = true;
		return expansion_status::expansion_error;
	}
	// `{1..1000}` and `file{a,b}.txt`: nothing left to expand, so the word is made
	// once and not read again twice (#334).
	if (const size_t n = prefix.size() + middle.size() + suffix.size();
	    n != 0 && (_brace_words & kOperandBraces) == 0 && means_itself(middle) && means_itself(prefix) &&
	    means_itself(suffix)) {
		char* const word = _blocks.take(n + 1, 1);
		copy_bytes(word, prefix.data(), prefix.size());
		copy_bytes(word + prefix.size(), middle.data(), middle.size());
		copy_bytes(word + prefix.size() + middle.size(), suffix.data(), suffix.size());
		word[n] = '\0';
		out.push({word, n});
		return expansion_status::ok;
	}
	// zsh ends a `$name` where the group began or the alternative ended: it is
	// `${a}_x` for `{$a,b}_x` and `$a{_x,b}`, where bash reads `$a_x`.
	const auto open_name = [this](std::string_view before, std::string_view after)
	                           __attribute__((always_inline)) -> size_t {
		if (after.empty() || !(shell_name::goes_on(after) ||
		                       after[0] == '[' || after[0] == ':') ||
		    _options.on(zsh_opt::opt::basharrays))
			return std::string_view::npos;
		size_t at = shell_name::begin(before, before.size());
		if (at > 1 && (before[at - 1] == '#' || (before[at - 1] == '+' && at < before.size())) &&
		    !_options.on(zsh_opt::opt::posixidentifiers))
			--at;  // `$#a{h,c}`, and `$#{h,c}`
		size_t dollars = 0;  // `$$a` is the process id and an `a`
		while (dollars < at && before[at - 1 - dollars] == '$')
			++dollars;
		size_t escapes = 0;
		while (escapes + dollars < at && before[at - 1 - dollars - escapes] == '\\')
			++escapes;
		return at < before.size() && dollars != 0 && (dollars - escapes % 2) % 2 == 1
		           ? at
		           : std::string_view::npos;
	};
	const auto wrapped = [this](std::string_view before, size_t at) {
		char* const block = _blocks.take(before.size() + 2, 1);
		copy_bytes(block, before.data(), at);
		block[at] = '{';
		copy_bytes(block + at + 1, before.data() + at, before.size() - at);
		block[before.size() + 1] = '}';
		return std::string_view{block, before.size() + 2};
	};
	if (const size_t at = open_name(prefix, middle.empty() ? suffix : middle);
	    at != std::string_view::npos) [[unlikely]]
		prefix = wrapped(prefix, at);
	if (const size_t at = open_name(middle, suffix); at != std::string_view::npos) [[unlikely]]
		middle = wrapped(middle, at);
	const size_t n = prefix.size() + middle.size() + suffix.size();
	if (n == 0) {
		if (_options.on(zsh_opt::opt::basharrays))
			return expansion_status::ok;  // bash: an unquoted empty word is none
		// `{a,}`'s empty alternative is an empty word, as in zsh - not no word.
		// A NUL-terminated one, as every field is (see terminate_fields).
		out.push(std::string_view{"", 0});
		return expansion_status::ok;
	}
	char* block = _blocks.take(n, 1);
	copy_bytes(block, prefix.data(), prefix.size());
	copy_bytes(block + prefix.size(), middle.data(), middle.size());
	copy_bytes(block + prefix.size() + middle.size(), suffix.data(), suffix.size());
	// No other group in the word: what expand_braces would do without one.
	if (last && block[0] != '=' && (_brace_words & kOperandBraces) == 0)
		return expand_one(std::string_view{block, n}, ctx, false, out);
	return expand_braces(std::string_view{block, n}, ctx, out, depth + 1);
}

namespace {

// How a structural byte crosses the expansions: a 0xff, ten bytes drawn at
// random when a process first needs them, then the byte. A value may hold any
// bytes and must stay as it is, so no fixed text would do; the marks stand
// outside every expansion, so nothing in the word can learn them either. The ten
// are never 0xff: a value that ends in one does not hide the mark after it.
// `{ , } .` are the braces', `~` and `=` an unquoted one that may begin a word
// once the braces are gone.
constexpr size_t kMarkSize = 11;
constinit char brace_mark_text[kMarkSize] = {};

void make_brace_mark() noexcept {
	if (brace_mark_text[0] != '\0')
		return;
	unsigned char random[kMarkSize];
	if (::getentropy(random, sizeof random) != 0) {
		uint64_t x = static_cast<uint64_t>(::getpid()) ^ reinterpret_cast<uintptr_t>(&random);
		for (unsigned char& byte : random)
			byte = static_cast<unsigned char>((x = x * 6364136223846793005u + 1442695040888963407u) >> 56);
	}
	for (size_t i = 1; i < kMarkSize; ++i)
		brace_mark_text[i] = static_cast<char>(0x80 | (random[i] % 127));
	brace_mark_text[0] = '\xff';
}

bool at_brace_mark(std::string_view text, size_t at) noexcept {
	return at + kMarkSize < text.size() && text[at] == '\xff' &&
	       std::memcmp(text.data() + at, brace_mark_text, kMarkSize) == 0;
}

} // namespace

// Whether zsh's order shows in a word with this unquoted segment: a list, a word
// that is split, or something that must happen once.
bool expander::braces_after_values(token_kind kind, std::string_view segment) const noexcept {
	switch (kind) {
	case token_kind::seg_command_sub:
	case token_kind::seg_process_sub:
		return true;
	case token_kind::seg_arithmetic:
	case token_kind::seg_double_quoted:
		for (size_t i = 0; i < segment.size(); ++i)
			if (kind == token_kind::seg_arithmetic
			        ? segment[i] == '=' || (segment[i] == '+' && segment[i - 1] == '+') ||
			              (segment[i] == '-' && segment[i - 1] == '-')
			        : segment[i] == '`' || segment[i] == '@' ||
			              (segment[i] == '(' && segment[i - 1] == '$'))
				return true;
		return false;
	case token_kind::seg_parameter: {
		if (_options.on(zsh_opt::opt::shwordsplit))
			return true;
		std::string_view name = segment.substr(1);
		const bool braced = name.starts_with('{');
		if (braced)
			name = name.substr(1);
		const size_t n = shell_name::end(name);
		if (n == 0)  // `$#`, `$?`; `$@`, `$*`, `${^a}`, `${(f)x}`, `${${x}}`
			return braced ? name.empty() || name[0] != '#'
			              : name.empty() || name[0] == '@' || name[0] == '*';
		parameter_value v;
		if (!(name[0] >= '0' && name[0] <= '9') && _params.peek_value(name.substr(0, n), v) &&
		    v.is_array)
			return true;
		return braced && name.find('=', n) != std::string_view::npos;  // `${x:=y}`
	}
	default:
		return false;
	}
}

expansion_status expander::expand_fields_then_braces(std::string_view text,
                                                     const tl::arena_array<brace_mark>& marks,
                                                     expand_context ctx,
                                                     tl::arena_array<std::string_view>& out) noexcept {
	tl::arena_array<char> marked{_pool, static_cast<uint32_t>(text.size() + (marks.size() * 2 + 1) * (kMarkSize + 1))};
	make_brace_mark();
	const auto put_mark = [&](char c) {
		copy_bytes(marked.extend(kMarkSize), brace_mark_text, kMarkSize);
		marked.push(c);
	};
	const auto word_start = [&](size_t at) {
		if (at < text.size() && (text[at] == '~' || text[at] == '=') &&
		    (at == 0 ? text[at] == '=' : true)) {
			put_mark(text[at]);
			return at + 1;
		}
		return at;
	};
	size_t from = word_start(0);
	for (size_t k = 0; k < marks.size(); ++k) {
		const uint32_t at = marks[k].at;
		for (; from < at; ++from)
			marked.push(text[from]);
		put_mark(marks[k].c);
		from = at + (marks[k].c == '.' ? 2 : 1);
		if (marks[k].c != '.')
			from = word_start(from);
	}
	for (; from < text.size(); ++from)
		marked.push(text[from]);

	// expand_one's first half: the fields and their pattern forms, no glob yet.
	tl::arena_array<char> accumulator{_pool, 64};
	tl::arena_array<char> pattern_accumulator{_pool, 0};
	tl::arena_array<std::string_view> fields{_pool, 8};
	tl::arena_array<std::string_view> patterns{_pool, 0};
	_current = &accumulator;
	_field_started = false;
	if (_glob_enabled) {
		_pattern = &pattern_accumulator;
		_pattern_fields = &patterns;
		_pattern_first_field = 0;
	}
	_field_escaped = false;
	_run = split_run::none;
	_run_closed_a_field = false;
	_field_globbable = false;
	expansion_status status = expand_text({marked.data(), marked.size()}, ctx, fields);
	if (_value_notes != 0) [[unlikely]] {
		settle_pattern(accumulator);
		_value_notes = 0;
	}
	finish_field(fields, false);
	_current = nullptr;
	_pattern = nullptr;
	_pattern_fields = nullptr;
	if (_fatal_error)
		return expansion_status::expansion_error;

	// Each field back as word text: the marks are braces again, a glob character
	// stays one, and every other byte that means something is quoted.
	const bool globs = _field_globbable;
	ctx.process_subs = false;
	for (size_t i = 0; i < fields.size() && !_fatal_error; ++i) {
		const std::string_view field = globs && i < patterns.size() ? patterns[i] : fields[i];
		if (field.empty()) {
			out.push(fields[i]);
			continue;
		}
		tl::arena_array<char> word{_pool, static_cast<uint32_t>(field.size() + 16)};
		size_t quoting = 0;  // backslashes of `field` that are not in fields[i]
		for (size_t at = 0; at < field.size(); ++at) {
			const char c = field[at];
			if (at_brace_mark(field, at)) {
				at += kMarkSize;
				word.push(field[at]);
				if (field[at] == '.')
					word.push('.');
				continue;
			}
			if (shell_name::is_ascii_rest(c) || c == '/' || c == '-' || static_cast<unsigned char>(c) >= 0x80 ||
			    (c == '.' && (at + 1 == field.size() || field[at + 1] != '.')) ||
			    (globs && c != '\\' && std::string_view{"*?[]()|<>^#!:"}.find(c) != std::string_view::npos) ||
			    (globs && c == '~' && at != 0 && !at_brace_mark(field, at - std::min(at, kMarkSize + 1)))) {
				word.push(c);
				continue;
			}
			char byte = c;
			if (globs && c == '\\' && at + 1 < field.size() && !at_brace_mark(field, at + 1)) {
				// Put there by quoting, or a value's own byte? The field has only the
				// second: as many in a row there as here.
				const std::string_view shown = fields[i].substr(std::min(at - quoting, fields[i].size()));
				const auto run = [](std::string_view t) { return std::min(t.find_first_not_of('\\'), t.size()); };
				if (run(shown) == run(field.substr(at))) {
					word.push('\\');
					word.push('\\');
				} else {
					++quoting;
				}
				byte = field[++at];
			}
			if (byte == '\n' || byte == '\0') {
				for (const char q : byte == '\n' ? std::string_view{"$'\\n'"} : std::string_view{"$'\\0'"})
					word.push(q);
				continue;
			}
			word.push('\\');
			word.push(byte);
		}
		if (const expansion_status s = expand_braces(pin({word.data(), word.size()}), ctx, out, 1);
		    s != expansion_status::ok)
			status = s;
	}
	return _fatal_error ? expansion_status::expansion_error : status;
}

expansion_status expander::expand_braces(std::string_view text, expand_context ctx,
                                         tl::arena_array<std::string_view>& out,
                                         uint32_t depth) noexcept {
	if (depth >= kMaxBraceDepth || stack_room::ended()) [[unlikely]] {
		report("brace expansion nested too deeply");
		_fatal_error = true;
		return expansion_status::malformed_expansion;
	}

	// The structural bytes, read off the word's unquoted literal runs: a quoted
	// run or an expansion is a segment of its own and holds none.
	tl::arena_array<brace_mark> marks{_pool, 16};
	// A word of names, dots and commas beside its braces needs no lexer.
	uint32_t plain = 0;
	for (; plain < text.size(); ++plain) {
		const char c = text[plain];
		if (c == '{' || c == ',' || c == '}') {
			marks.push({plain, c});
		} else if (c == '.' && plain + 1 < text.size() && text[plain + 1] == '.') {
			marks.push({plain, '.'});
			++plain;
		} else if (!means_itself(c)) {
			break;
		}
	}
	if (plain < text.size()) {
		marks.truncate(0);
		bool values_first = false;
		const bool asks = depth == 0 && _brace_words == 0 && _options.on(zsh_opt::opt::zsharithmetic);
		lexer lx = word_lexer(text);
		for (;;) {
			const token seg = lx.next(lex_mode::word_interior);
			if (seg.kind == token_kind::end)
				break;
			// A tilde runs to the slash, over a brace: `~{/src,root}`.
			if (seg.kind != token_kind::seg_literal && seg.kind != token_kind::seg_tilde) {
				if (asks && !values_first)
					values_first = braces_after_values(seg.kind, text.substr(seg.offset, seg.length));
				continue;
			}
			const uint32_t end = seg.offset + seg.length;
			if (seg.length == 1 && text[seg.offset] == '$') [[unlikely]]
				values_first = values_first || asks;  // `$^a` and its kin, which the lexer leaves
			for (uint32_t i = seg.offset; i < end; ++i) {
				const char c = text[i];
				if (c == '\\') {
					++i;
				} else if (c == '{' || c == ',' || c == '}') {
					marks.push({i, c});
				} else if (c == '.' && i + 1 < end && text[i + 1] == '.') {
					marks.push({i, '.'});
					++i;
				}
			}
		}
		if (values_first && marks.size() > 1) [[unlikely]]
			return expand_fields_then_braces(text, marks, ctx, out);
	}

	// The first `{` that opens a valid group, scanning left to right: a `{`
	// that is not one - unbalanced, `{a}`, `{}`, `{1..}` - is text, and a later
	// one may still be (`{a}{b,c}` is `{a}b {a}c`).
	for (size_t k = 0; k < marks.size(); ++k) {
		if (marks[k].c != '{')
			continue;
		int nest = 0;
		size_t close = 0;
		bool comma = false;
		bool inner_braces = false;
		size_t dots[3] = {0, 0, 0};
		size_t dot_count = 0;
		for (size_t j = k; j < marks.size(); ++j) {
			const char c = marks[j].c;
			if (c == '{') {
				inner_braces = inner_braces || nest > 0;
				++nest;
			} else if (c == '}') {
				if (--nest == 0) {
					close = j;
					break;
				}
			} else if (nest == 1 && c == ',') {
				comma = true;
			} else if (nest == 1 && c == '.') {
				if (dot_count < 3)
					dots[dot_count] = j;
				++dot_count;
			}
		}
		if (close == 0)
			continue;  // unbalanced: this `{` is text

		const uint32_t open_at = marks[k].at;
		const uint32_t close_at = marks[close].at;
		const std::string_view prefix = text.substr(0, open_at);
		const std::string_view suffix = text.substr(close_at + 1);
		const bool last = k == 0 && close + 1 == marks.size() && !inner_braces;

		if (comma) {
			// The alternatives, split at the group's own commas.
			uint32_t from = open_at + 1;
			int level = 0;
			for (size_t j = k + 1; j <= close; ++j) {
				const char c = marks[j].c;
				if (c == '{') {
					++level;
					continue;
				}
				if (c == '}' && level > 0) {
					--level;
					continue;
				}
				if (level == 0 && (c == ',' || j == close)) {
					const expansion_status s = brace_word(
						prefix, text.substr(from, marks[j].at - from), suffix, ctx, out, depth, last);
					if (s != expansion_status::ok && _fatal_error)
						return s;
					from = marks[j].at + 1;
				}
			}
			return expansion_status::ok;
		}

		// zsh's braceccl: a group with no comma and no range is its characters,
		// each once, in byte order, `a-e` a run of them.
		if (dot_count == 0 && !inner_braces && close_at > open_at + 1 &&
		    _options.on(zsh_opt::opt::braceccl)) [[unlikely]] {
			const expand_context value_ctx{.split = false,
			                               .fields = false,
			                               .double_quoted = false,
			                               .mode = lex_mode::word_interior};
			const std::string_view inside =
				expand_to_value(text.substr(open_at + 1, close_at - open_at - 1), value_ctx);
			if (_fatal_error)
				return expansion_status::expansion_error;
			bool present[256] = {};
			for (size_t i = 0; i < inside.size(); ++i) {
				const auto from = static_cast<unsigned char>(inside[i]);
				if (i + 2 < inside.size() && inside[i + 1] == '-') {
					const auto to = static_cast<unsigned char>(inside[i + 2]);
					for (unsigned c = std::min(from, to); c <= std::max(from, to); ++c)
						present[c] = true;
					i += 2;
					continue;
				}
				present[from] = true;
			}
			for (unsigned c = 0; c < 256; ++c) {
				if (!present[c])
					continue;
				// Re-read as word text, so anything but a letter or digit is
				// escaped to stay itself.
				const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
				                   (c >= '0' && c <= '9');
				const char escaped[2] = {'\\', static_cast<char>(c)};
				const std::string_view middle =
					plain ? std::string_view{escaped + 1, 1} : std::string_view{escaped, 2};
				const expansion_status s = brace_word(prefix, middle, suffix, ctx, out, depth, last);
				if (s != expansion_status::ok && _fatal_error)
					return s;
			}
			return expansion_status::ok;
		}

		// A range: `{A..B}` or `{A..B..C}`, nothing else inside the braces.
		if (inner_braces || dot_count == 0 || dot_count > 2)
			continue;
		const uint32_t first_dots = marks[dots[0]].at;
		const uint32_t second_dots = dot_count == 2 ? marks[dots[1]].at : close_at;
		const expand_context value_ctx{.split = false,
		                               .fields = false,
		                               .double_quoted = false,
		                               .mode = lex_mode::word_interior};
		// bash reads the range as written, before any `$n` in it, takes no step
		// from a zero one and ignores a step's sign.
		const bool bash = _options.on(zsh_opt::opt::basharrays);
		const auto side = [&](uint32_t from, uint32_t to) {
			const std::string_view written = text.substr(from, to - from);
			return bash || means_itself(written) ? written : expand_to_value(written, value_ctx);
		};
		const std::string_view a_text = side(open_at + 1, first_dots);
		const std::string_view b_text = side(first_dots + 2, second_dots);
		int64_t step = 1;
		size_t step_padding = 0;
		if (dot_count == 2) {
			const std::string_view c_text = side(second_dots + 2, close_at);
			if (!brace_integer(c_text, step) || (step == 0 && !bash))
				continue;
			if (bash)
				step = step == 0 ? 1 : step == INT64_MIN ? INT64_MAX : std::abs(step);
			step_padding = brace_padding(c_text);
		}
		if (_fatal_error)
			return expansion_status::expansion_error;

		int64_t a = 0;
		int64_t b = 0;
		bool letters = bash && single_letter(a_text) && single_letter(b_text);
		if (letters) {
			a = a_text[0];
			b = b_text[0];
		} else if (!brace_integer(a_text, a) || !brace_integer(b_text, b)) {
			if (bash || dot_count != 1)
				continue;
			a = single_character(a_text);
			b = single_character(b_text);
			// `{1..a}` stays text, as in bash.
			const auto digit = [](int64_t c) { return c >= '0' && c <= '9'; };
			if (a < 0 || b < 0 || digit(a) != digit(b))
				continue;
			letters = true;
		}
		const uint64_t stride = step < 0 ? static_cast<uint64_t>(-step) : static_cast<uint64_t>(step);
		const uint64_t span = a <= b ? static_cast<uint64_t>(b - a) : static_cast<uint64_t>(a - b);
		const uint64_t count = span / stride + 1;
		if (count > kMaxBraceWords - (_brace_words & (kNoBraceGroup - 1))) {
			report("brace expansion: more than %zu words", kMaxBraceWords);
			_fatal_error = true;
			return expansion_status::expansion_error;
		}
		const size_t width =
			letters                      ? 0
			: bash                       ? std::max(brace_padding(a_text), brace_padding(b_text))
			// zsh: the first of the three that has one, `{01..003}`.
			: brace_padding(a_text) != 0 ? brace_padding(a_text)
			: brace_padding(b_text) != 0 ? brace_padding(b_text)
			                             : step_padding;
		const int64_t direction = a <= b ? 1 : -1;
		for (uint64_t i = 0; i < count; ++i) {
			// A negative step walks the same values backwards: `{1..3..-1}` is
			// `3 2 1` in zsh.
			const uint64_t nth = step < 0 ? count - 1 - i : i;
			const int64_t v = a + direction * static_cast<int64_t>(nth * stride);
			char digits[32];
			const tl::decimal number{v};
			std::string_view middle{number};
			if (letters) {
				// Text the word is read from again, so a byte that means
				// something there is quoted.
				const char byte = static_cast<char>(v);
				size_t written = 0;
				if (v < 0x80 && !single_letter({&byte, 1}))
					digits[written++] = '\\';
				written += static_cast<size_t>(
					unicode::encode_utf8(static_cast<char32_t>(v), digits + written));
				middle = {digits, written};
			} else if (middle.size() < width) {
				// As wide as the endpoint was written, which has no limit. The sign
				// counts and stands before the zeros.
				char* const padded = width <= sizeof(digits) ? digits : _blocks.take(width, 1);
				const size_t sign = v < 0 ? 1 : 0;
				const size_t body = middle.size() - sign;
				padded[0] = '-';
				std::memset(padded + sign, '0', width - sign - body);
				copy_bytes(padded + width - body, middle.data() + sign, body);
				middle = {padded, width};
			}
			const expansion_status s = brace_word(prefix, middle, suffix, ctx, out, depth, last);
			if (s != expansion_status::ok && _fatal_error)
				return s;
		}
		return expansion_status::ok;
	}

	if ((_brace_words & kOperandBraces) != 0) [[unlikely]] {
		if (depth == 0) {
			_brace_words = kNoBraceGroup;
			return expansion_status::ok;
		}
		out.push(text);  // in a block of its own since brace_word
		return expansion_status::ok;
	}

	// No group: the word is itself, and an `=cmd` once the braces are gone
	// (#342): `{=ls,b}` is `/bin/ls b`.
	if (text.size() > 1 && text[0] == '=' && _runner != nullptr &&
	    text.find_first_of("$`") == std::string_view::npos &&
	    _options.on(zsh_opt::opt::equals) && expand_equals(text.substr(1), out)) [[unlikely]]
		return _fatal_error ? expansion_status::expansion_error : expansion_status::ok;
	return expand_one(text, ctx, false, out);
}

bool expander::operand_brace_words(std::string_view word, expand_context ctx,
                                   word_list& texts) noexcept {
	if (word.find('{') == std::string_view::npos || ctx.double_quoted ||
	    !_options.on(zsh_opt::opt::zsharithmetic) || _options.on(zsh_opt::opt::ignorebraces) ||
	    // Under shwordsplit zsh splits first: `${u:-{a,b} c}` stays as it is.
	    (ctx.substituted && word.find_first_of(" \t\n") != std::string_view::npos))
		return false;
	const size_t outer = std::exchange(_brace_words, kOperandBraces);
	std::ignore = expand_braces(word, ctx, texts, 0);  // a failure is _fatal_error
	const bool any = _brace_words != kNoBraceGroup;
	_brace_words = outer;
	return any;
}

// In place, like the word without braces: each keeps its quoting, its glob
// characters and what stands beside the `${`.
bool expander::expand_operand_braces(std::string_view word, expand_context ctx,
                                     tl::arena_array<std::string_view>& out,
                                     expansion_status& status) noexcept {
	word_list texts{_pool, 8};
	if (!operand_brace_words(word, ctx, texts))
		return false;
	if (_fatal_error)
		status = expansion_status::expansion_error;
	for (size_t i = 0; i < texts.size() && !_fatal_error; ++i) {
		if (i != 0 && ctx.fields)
			finish_field(out);
		else if (i != 0)
			append_value(" ", ctx);
		if (const expansion_status s = expand_text(texts[i], ctx, out); s != expansion_status::ok)
			status = s;
	}
	return true;
}

// `${u:={a,b}}` assigns the words with a space between them.
std::string_view expander::value_with_braces(std::string_view word, expand_context ctx) noexcept {
	word_list texts{_pool, 8};
	if (!operand_brace_words(word, ctx, texts))
		return expand_to_value(word, ctx);
	word_list values{_pool, 8};
	for (size_t i = 0; i < texts.size() && !_fatal_error; ++i)
		values.push(pin(expand_to_value(texts[i], ctx)));
	return join_words(values, " ");
}

void each_line_word(std::string_view text, tl::function_ref<void(std::string_view)> fn) {
	// Pieces of `text` itself, for the callers that take their place in it.
	const auto written = [](std::string_view one, size_t, std::string_view) { return one; };
	lex_words(text, false, false, false, written, [&](std::string_view word) { fn(word); });
}

} // namespace lesh::runtime
