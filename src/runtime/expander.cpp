#include "runtime/expander.h"

#include "substrate/numeric.h"

#include "runtime/diagnostic.h"
#include "runtime/arithmetic.h"
#include "runtime/glob.h"
#include "runtime/pattern.h"

#include "substrate/assert.h"
#include "substrate/char_utils.h"
#include "substrate/grapheme.h"

#include "syntax/lexer.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <tuple>

namespace lesh::runtime {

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
// than a silent substitution.
bool is_assignable_name(std::string_view name) noexcept {
	if (name.empty() || !lesh::string_utils::is_valid_var_name_first_char(
	                        static_cast<unsigned char>(name[0])))
		return false;
	for (const char c : name.substr(1)) {
		if (!lesh::string_utils::is_valid_var_name_non_first_char(
		        static_cast<unsigned char>(c)))
			return false;
	}
	return true;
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
	std::string_view replacement;  // `replace` only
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
	if (!lesh::string_utils::is_valid_var_name_first_char(first))
		return 0;
	while (n < body.size() && lesh::string_utils::is_valid_var_name_non_first_char(
	                              static_cast<unsigned char>(body[n])))
		++n;
	return n;
}

constexpr bool is_ascii_letter(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// The first `separator` in `text` that is not quoted and not inside a nested
// `${...}`, `$(...)` or `$((...))` - what separates a substring's offset from its
// length, and a substitution's pattern from its replacement.
//
// A bare parenthesis does NOT hide a colon, which is zsh's rule and not bash's:
// `${x:(1?2:3)}` is an error in zsh 5.9 and `cdef` in bash 5.3. The nested
// expansion is the spelling both accept, `${x:$((1?2:3))}`. Nor does a bracket
// hide a slash, in either shell: `${x/[/]/X}` is the pattern `[`.
size_t unnested(std::string_view text, char separator) noexcept {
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
		} else if (depth > 0 && (c == '{' || c == '(')) {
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
// substring form, or one of the shapes zsh refuses (#239).
//
// zsh reads a LETTER straight after the colon as a history modifier - `${x:a}` is
// an absolute path, `${x:h}` a dirname - where bash reads it as arithmetic on a
// variable. lesh has no modifiers yet, and taking bash's reading would make a zsh
// script silently wrong, so it is refused, as zsh refuses a letter it does not
// know. A blank first makes it arithmetic in both: `${x: i}`.
//
// zsh also refuses an empty length (`${x:2:}`, which bash reads as zero) and
// anything after the length (`${x:1:2:3}`). An empty OFFSET is zero in both.
void parse_substring(std::string_view rest, parsed_parameter& out) noexcept {
	if (rest.empty() || is_ascii_letter(rest[0])) {
		out.op = param_op::invalid;
		return;
	}
	out.op = param_op::substring;
	const size_t colon = unnested(rest, ':');
	if (colon == std::string_view::npos) {
		out.argument = rest;
		return;
	}
	out.argument = rest.substr(0, colon);
	out.length = rest.substr(colon + 1);
	out.has_length = true;
	if (out.length.empty() || is_ascii_letter(out.length[0]) ||
	    unnested(out.length, ':') != std::string_view::npos)
		out.op = param_op::invalid;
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
		case '#': out.op = doubled ? param_op::trim_prefix_long : param_op::trim_prefix_short; break;
		case '%': out.op = doubled ? param_op::trim_suffix_long : param_op::trim_suffix_short; break;
		default: out.op = param_op::invalid; return out;  // `${x^^}`, `${x,}`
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
// At each position the LONGEST match wins, and the search resumes after it: the
// replacement is never rescanned, so `${x//a/aa}` terminates. An empty match
// (`${x///X}`, `${x//$empty/X}`) inserts the replacement and steps over one
// character, and the end of a non-empty value is never a match position - so
// zsh's `XaXbXc` for `abc`, and its `X` for an empty value. bash substitutes
// nothing for an empty pattern; zsh is the parity target.
template <class Sink>
void substitute(std::string_view value, const search_pattern& pattern, replace_kind kind,
                std::string_view replacement, Sink&& sink) {
	const bool ascii = pattern.is_literal || is_ascii_text(value);
	switch (kind) {
		case replace_kind::whole:
			sink(pattern_match(pattern.text, value) ? replacement : value);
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
	if (!bytes.empty()) {
		if (_field_escaped)
			std::memcpy(_pattern->extend(bytes.size()), bytes.data(), bytes.size());
		std::memcpy(_current->extend(bytes.size()), bytes.data(), bytes.size());
	}
	// Content, so any separator run is over even when `bytes` is empty: `''` after
	// a separator starts a field, which is what makes `bracket ''$b''` two fields
	// rather than one (fsplit-p.tst 'empty field removal').
	_run = split_run::none;
	_run_closed_a_field = false;
	_field_started = true;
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
	const std::string_view ifs = _params.ifs();
	for (const char c : bytes) {
		if (!is_ifs(c, ifs)) {
			if constexpr (Literal)
				if (_pattern != nullptr && is_pattern_syntax(c))
					escape_in_pattern();
			push_byte(c);
			continue;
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

// What zsh does with an unquoted expansion's value (#336, #337), as two
// options: shwordsplit splits it - a command substitution always splits, so
// its caller passes `split` - and globsubst makes its bytes a pattern. Without
// globsubst a metacharacter in it is DATA to a glob the rest of the word may
// still be: `q='*'; echo f$q*` matches names that begin `f*`.
void expander::append_unquoted(std::string_view value, expand_context ctx, bool split,
                               tl::arena_array<std::string_view>& out) noexcept {
	if (_options.on(zsh_opt::opt::globsubst)) {
		if (has_pattern_characters(value))
			_field_globbable = true;
		if (split)
			append_split(value, out);
		else if (!value.empty())
			append(value);
		return;
	}
	if (split)
		append_split<true>(value, out);
	else if (!value.empty())
		append_quoted(value, ctx);
}

// Bytes a pattern matcher must read as DATA. Escaping rather than removing the
// quotes is how the quoting survives expansion: `\*` is the only channel there is
// for telling the matcher that an asterisk is an asterisk.
void expander::append_quoted(std::string_view bytes, expand_context ctx) noexcept {
	// A quoted byte of a bash `=~` is matched as itself (#320): escaped for
	// regcomp, which a one-value role reads straight out of the field.
	if (ctx.regex) [[unlikely]] {
		for (const char c : bytes) {
			if (std::string_view{"\\.[]()*+?{}|^$"}.find(c) != std::string_view::npos)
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
	append(bytes);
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
	if (body.find('\\') == std::string_view::npos)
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
		std::memcpy(block, _current->data(), n);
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
			std::memcpy(escaped, _pattern->data(), m);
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
			std::memcpy(block, joined.data(), joined.size());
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
	if (!_params.lookup_value(name, v))
		return false;
	is_array = v.is_array;
	out = v.scalar;
	return true;
}

bool expander::emit_elements(array_view elements, uint32_t first, uint32_t last, bool as_fields,
                             expand_context ctx, tl::arena_array<std::string_view>& out) noexcept {
	if (ctx.double_quoted && ctx.fields && as_fields) {
		// "$f[@]": "$@"'s layout. No elements is no field at all, not even the
		// one the quotes would start - the enclosing seg_double_quoted reads this.
		if (first >= last) {
			_saw_empty_at = true;
			return false;
		}
		for (uint32_t i = first; i < last; ++i) {
			if (i > first)
				finish_field(out);
			append_value(elements[i], ctx);  // data: an element's `*` is a byte
		}
		return true;
	}
	if (!ctx.split) {
		// One value: "$f", x=$f, x="$f[@]" - joined by IFS's first character, as
		// "$*" is, so `IFS=:; echo "$f"` prints `a:b`.
		const std::string_view sep = _params.ifs();
		const char joiner = sep.empty() ? '\0' : sep[0];
		for (uint32_t i = first; i < last; ++i) {
			if (i > first && joiner != '\0')
				append_value(std::string_view(&joiner, 1), ctx);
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
				if (has_pattern_characters(e))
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
			finish_field(out);
		if (glob_subst && has_pattern_characters(e))
			_field_globbable = true;
		append_split(e, out);
	}
	return true;
}

// zsh's subscript flags (#368): `(r)`, `(R)`, `(i)` and `(I)` search, `(e)`
// compares instead of matching, and `(n:N:)` takes the Nth match - a negative
// N counting from the other end. `how` stays 0 when the parenthesis does not
// hold flags, and the group is then arithmetic, as `$a[(1+1)]` is.
//
// The pattern is expanded here, with every other group, before the name is
// read. A parameter's value in it is a pattern whatever globsubst says: zsh's
// `a=(x '*'); f='*'; ${a[(i)$f]}` is 1.
expansion_status expander::parse_subscript_flags(std::string_view inner, char& how, bool& exact,
                                                 int64_t& nth, std::string_view& pattern) noexcept {
	how = 0;
	exact = false;
	nth = 1;
	char found = 0;
	size_t at = 1;
	for (; at < inner.size() && inner[at] != ')'; ++at) {
		const char c = inner[at];
		if (c == 'r' || c == 'R' || c == 'i' || c == 'I') {
			found = c;
		} else if (c == 'e') {
			exact = true;
		} else if (c == 'n' && at + 1 < inner.size()) {
			const char delimiter = inner[at + 1];
			const size_t close = inner.find(delimiter, at + 2);
			if (close == std::string_view::npos)
				return expansion_status::ok;
			int64_t count = 0;
			const std::string_view digits = inner.substr(at + 2, close - at - 2);
			const auto parsed =
				std::from_chars(digits.data(), digits.data() + digits.size(), count);
			if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size())
				return expansion_status::ok;
			nth = count == 0 ? 1 : count;
			at = close;
		} else {
			return expansion_status::ok;
		}
	}
	if (found == 0 || at >= inner.size())
		return expansion_status::ok;
	if (nth < 0) {
		nth = -nth;
		found = found == 'r' ? 'R' : found == 'R' ? 'r' : found == 'i' ? 'I' : 'i';
	}
	const bool was_fatal = _fatal_error;
	pattern = expand_to_value(inner.substr(at + 1),
	                          expand_context{.split = false,
	                                         .fields = false,
	                                         .double_quoted = false,
	                                         .pattern = !exact,
	                                         .literal_values = false,
	                                         .mode = lex_mode::word_interior});
	if (_fatal_error && !was_fatal)
		return expansion_status::expansion_error;
	how = found;
	return expansion_status::ok;
}

// The selection model of #283. Every group is evaluated first - `$f[i++]`
// assigns, and an array_view held across that would point at storage the
// assignment may have moved - and the name is read after, once.
//
// zsh's rules: an Array's element index is 1-based, a negative one counts from
// the end, and one outside 1..count is UNSET; a range clamps to the elements
// there are and is empty when it runs backwards. A scalar's subscripts select
// characters, and one out of range is empty but SET.
expansion_status expander::select_subscripts(std::string_view name, std::string_view subscripts,
                                             bool inside_double_quotes,
                                             selection& out) noexcept {
	enum class group_kind : uint8_t { all_fields, all_joined, index, range, search };
	struct group {
		group_kind kind;
		int64_t a;  // `search`: which match, 1 for the first (zsh's `n:N:`)
		int64_t b;
		std::string_view pattern;  // `search` only
		char how = 0;              // `search`: r, R, i or I
		bool exact = false;        // `search`: (e), compared rather than matched
	};
	// Bounded so a chain costs no allocation. Sixteen is more than any chain
	// anyone writes; zsh has no limit, and past this lesh refuses rather than
	// guessing.
	constexpr size_t kMaxGroups = 16;
	group groups[kMaxGroups];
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
		if (inner == "@") {
			g.kind = group_kind::all_fields;
			continue;
		}
		if (inner == "*") {
			g.kind = group_kind::all_joined;
			continue;
		}
		if (!inner.empty() && inner[0] == '(') [[unlikely]] {
			const expansion_status flagged = parse_subscript_flags(inner, g.how, g.exact, g.a,
			                                                       g.pattern);
			if (flagged != expansion_status::ok)
				return flagged;
			if (g.how != 0) {
				g.kind = group_kind::search;
				continue;
			}
		}
		const size_t comma = unnested(inner, ',');
		g.kind = comma == std::string_view::npos ? group_kind::index : group_kind::range;
		const expansion_status first = evaluate_arithmetic(inner.substr(0, comma), g.a);
		if (first != expansion_status::ok)
			return first;
		g.a = zsh_opt::subscript_index(g.a, _options.on(zsh_opt::opt::ksharrays));
		if (g.kind == group_kind::range) {
			const expansion_status second = evaluate_arithmetic(inner.substr(comma + 1), g.b);
			if (second != expansion_status::ok)
				return second;
			g.b = zsh_opt::subscript_index(g.b, _options.on(zsh_opt::opt::ksharrays));
		}
	}

	// `name` is a variable name, never a special parameter, so the port answers
	// directly.
	out = selection{};
	parameter_value v;
	if (!_params.lookup_value(name, v))
		return expansion_status::ok;  // unset, and every subscript of it too
	std::string_view value = v.scalar;
	const array_view elements = v.elements;
	const bool is_array = v.is_array;

	// A 1-based position from a subscript, negatives counted back from `n`.
	const auto from_end = [](int64_t i, int64_t n) { return i < 0 ? n + 1 + i : i; };
	enum class state : uint8_t { unset, scalar, list };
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
		if (g.kind == group_kind::search) [[unlikely]] {
			// zsh's subscript flags (#368). An index answer is a number, which
			// a later group reads as a scalar's characters, as zsh's does.
			const bool list = now == state::list;
			const bool backwards = g.how == 'R' || g.how == 'I';
			const bool wants_index = g.how == 'i' || g.how == 'I';
			const int64_t base = _options.on(zsh_opt::opt::ksharrays) ? 1 : 0;
			const int64_t n = list ? last - first
			                       : static_cast<int64_t>(grapheme::characters(value));
			// A scalar has one more position than characters: the empty end.
			const int64_t positions = list ? n : n + 1;
			const auto matches = [&](int64_t at) {
				if (list) {
					const std::string_view e = elements[first + static_cast<uint32_t>(at) - 1];
					return g.exact ? e == g.pattern : pattern_match(g.pattern, e);
				}
				const size_t off =
					grapheme::advance_characters(value, 0, static_cast<size_t>(at - 1));
				const std::string_view rest = value.substr(off);
				return g.exact ? rest.starts_with(g.pattern)
				               : match_prefix(g.pattern, rest, false) != no_match;
			};
			int64_t found = 0;
			int64_t wanted = g.a;
			for (int64_t step = 0; step < positions && found == 0; ++step) {
				const int64_t at = backwards ? positions - step : step + 1;
				if (matches(at) && --wanted == 0)
					found = at;
			}
			if (wants_index) {
				// Not found is one past the end for `i` and 0 for `I`, which
				// ksharrays does not shift: zsh's `(I)` is 0 there too.
				const int64_t answer = found != 0   ? found - base
				                       : g.how == 'i' ? n + 1 - base
				                                      : 0;
				value = int_to_scratch(static_cast<int>(answer));
				now = state::scalar;
			} else if (found == 0) {
				if (list)
					now = state::unset;
				else
					value = {};
			} else if (list) {
				value = elements[first + static_cast<uint32_t>(found) - 1];
				now = state::scalar;
			} else {
				const size_t off =
					grapheme::advance_characters(value, 0, static_cast<size_t>(found - 1));
				value = value.substr(off, grapheme::advance_characters(value, off, 1) - off);
			}
			continue;
		}
		if (now == state::list) {
			const int64_t n = last - first;
			if (g.kind == group_kind::index) {
				const int64_t i = from_end(g.a, n);
				if (i < 1 || i > n) {
					now = state::unset;
				} else {
					value = elements[first + static_cast<uint32_t>(i) - 1];
					now = state::scalar;
				}
				continue;
			}
			int64_t a = from_end(g.a, n);
			int64_t b = from_end(g.b, n);
			a = a < 1 ? 1 : a;
			b = b > n ? n : b;
			if (a > b) {
				last = first;
			} else {
				last = first + static_cast<uint32_t>(b);
				first = first + static_cast<uint32_t>(a) - 1;
			}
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
			value = {};  // `$s[0]` and before the start: empty, still set
			continue;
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

expansion_status expander::evaluate_subscript(std::string_view interior, int64_t& first,
                                              int64_t& last, bool& range) noexcept {
	const size_t comma = unnested(interior, ',');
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
                                                     bool double_quoted) const noexcept {
	unbraced_tail out;
	if (text[end] == '[') {
		const uint32_t close =
			syntax::subscript_end(text, static_cast<uint32_t>(end), double_quoted);
		if (close > end && is_assignable_name(name) && !_options.on(zsh_opt::opt::ksharrays))
			out.resume = close;
		return out;
	}
	if (!lesh::string_utils::is_valid_var_name_first_char(static_cast<unsigned char>(text[end])))
		return out;
	size_t e = end + 1;
	while (e < text.size() &&
	       lesh::string_utils::is_valid_var_name_non_first_char(static_cast<unsigned char>(text[e])))
		++e;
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
	tl::arena_array<std::string_view>& out) noexcept {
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
		const unbraced_tail tail = take_unbraced_tail(text, end, name, ctx.double_quoted);
		if (tail.resume != 0) {
			step.resume = tail.resume;
			if (tail.counted.empty()) {
				subscripts = text.substr(end, tail.resume - end);
				subscripts_quoted = ctx.double_quoted;
			} else {
				name = step.name = tail.counted;
				op = step.op = param_op::length;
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
		step.found = false;
		step.value = {};
		// Under ksharrays (#345) an Array without a subscript is its first
		// element, for every operator: `$a` and `${#a}` read `${a[0]}`.
		if (_options.on(zsh_opt::opt::ksharrays))
			subscripts = "[0]";
	}
	selection sel;
	const expansion_status selected = select_subscripts(name, subscripts, subscripts_quoted, sel);
	if (selected != expansion_status::ok) {
		step.status = selected;
		step.handled = true;
		return step;
	}
	// Every message from here names the selection as written, `f[5]: parameter
	// not set`, and `${f[9]=x}` is refused as a name that cannot be assigned.
	// Contiguous unless a line continuation was taken out of the body.
	if (!subscripts.empty() && subscripts.data() == name.data() + name.size())
		step.name = std::string_view(name.data(), name.size() + subscripts.size());

	if (!sel.is_array) {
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
					if (has_pattern_characters(sel.scalar))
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
		char digits[24];
		const int written = std::snprintf(digits, sizeof(digits), "%u", sel.last - sel.first);
		append(std::string_view(digits, written > 0 ? static_cast<size_t>(written) : 0));
		return step;
	}
	if (op == param_op::substring) {
		// A slice of the elements (#348): `${a[@]:1:2}`, `${a:1:2}` without
		// ksharrays, `${a[2,4]:1}`. The offset counts from 0 whatever ksharrays
		// says, in zsh and bash alike; the bounds follow slice_characters.
		uint32_t first = 0;
		uint32_t last = 0;
		if (!slice_elements(sel.last - sel.first, bounds, first, last)) {
			step.status = expansion_status::expansion_error;
			return step;
		}
		step.no_content =
			!emit_elements(sel.elements, sel.first + first, sel.first + last, sel.as_fields, ctx, out);
		return step;
	}
	if (op == param_op::filter) {
		step.no_content = !filter_elements(sel, argument, ctx, out);
		return step;
	}
	if (op != param_op::use_default && op != param_op::assign_default &&
	    op != param_op::error_if_unset && op != param_op::use_alternate) {
		// The pattern operators and the replacement are not
		// built for a whole Array: a refusal, never a guessed value.
		report("%.*s: bad substitution", static_cast<int>(body.size()), body.data());
		step.status = expansion_status::expansion_error;
		_fatal_error = true;
		return step;
	}
	// What the colon forms make of an Array: absent when its elements join to
	// nothing, which is zsh's reading - `()` and `("")` are both "empty" to
	// `${f:-d}`, `("" "")` is not. Absent goes on as an unset scalar would.
	if (colon) {
		const std::string_view sep = _params.ifs();
		bool absent = true;
		for (uint32_t i = sel.first; i < sel.last && absent; ++i)
			absent = sel.elements[i].empty() && (i == sel.first || sep.empty());
		if (absent) {
			step.handled = false;
			return step;
		}
	}
	if (op == param_op::use_alternate) {
		expand_context arg = brace_ctx(ctx);
		arg.substituted = _options.on(zsh_opt::opt::shwordsplit);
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
	return expand_to_value(argument,
	                       expand_context{.split = false,
	                                      .fields = false,
	                                      .double_quoted = false,
	                                      .pattern = true,
	                                      .literal_values = !_options.on(zsh_opt::opt::globsubst),
	                                      .mode = lex_mode::word_interior});
}

// `${s:#pat}` on a scalar: nothing when the whole value matches, the value
// when it does not.
void expander::expand_filter(std::string_view value, std::string_view argument,
                             expand_context ctx, tl::arena_array<std::string_view>& out) noexcept {
	if (pattern_match(filter_pattern(argument), value))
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
		std::memcpy(bytes + at, e.data(), e.size());
		at += e.size();
		ends[i] = static_cast<uint32_t>(at);
	}
	const std::string_view pat = filter_pattern(argument);
	if (join) {
		const std::string_view joined{bytes, at};
		if (!pattern_match(pat, joined))
			append_value(joined, ctx);
		_field_started = true;
		return true;
	}
	// The kept ones compacted in place: each moves down or stays.
	uint32_t kept = 0;
	uint32_t begin = 0;
	size_t write = 0;
	for (uint32_t i = 0; i < n; ++i) {
		const uint32_t end = ends[i];
		const std::string_view e{bytes + begin, end - begin};
		begin = end;
		if (pattern_match(pat, e))
			continue;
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
bool expander::report_unset(std::string_view name) noexcept {
	if (!_unset_is_error)
		return false;
	report("%.*s: parameter not set",
	       static_cast<int>(name.size()), name.data());
	_fatal_error = true;
	return true;
}

// The word scan could not see this one, so the expander is where it is reported.
// Worded as the parser words it, from the same table, so `echo $((1` and
// `echo ${x-$((1}` - the same defect one nesting level apart - do not answer
// differently depending on which layer noticed.
void expander::report_malformed(token_error error) noexcept {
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
	tl::string path;
	if (!_runner->command_path(name, path)) {
		if (_options.on(zsh_opt::opt::zshdiagnostics))
			report_zsh({}, "%.*s not found", static_cast<int>(name.size()), name.data());
		else
			report("%.*s not found", static_cast<int>(name.size()), name.data());
		_zsh_error = true;
		_fatal_error = true;
		return true;
	}
	out.push(own_field(path));
	return true;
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
void expander::report_no_match(std::string_view pattern) noexcept {
	if (!_unmatched_glob) {
		if (_options.on(zsh_opt::opt::zshdiagnostics))
			report_zsh({}, "no matches found: %.*s", static_cast<int>(pattern.size()),
			           pattern.data());
		else
			report("no matches found: %.*s", static_cast<int>(pattern.size()), pattern.data());
	}
	_unmatched_glob = true;
	_zsh_error = true;
	_fatal_error = true;
}

void expander::report_csh_no_match() noexcept {
	if (_options.on(zsh_opt::opt::zshdiagnostics))
		report_zsh({}, "no match");
	else
		report("no match");
	_unmatched_glob = true;
	_zsh_error = true;
	_fatal_error = true;
}

// Arithmetic that would not evaluate. POSIX 2.8.1 makes it an EXPANSION ERROR,
// which is fatal to a non-interactive shell - and until this existed there was no
// message at all: `echo $((1/0))` printed an empty line and reported success.
//
// dash's shape, minus the line number lesh does not track:
// `dash: 1: arithmetic expression: division by zero: "1/0"`. The expression is
// quoted back because the evaluator's `why` alone cannot say which of several
// `$(( ))` on a line is the one that failed.
void expander::report_arithmetic(const char* why, std::string_view expression) noexcept {
	report("arithmetic expression: %s: \"%.*s\"",
	       why != nullptr ? why : "invalid expression",
	       static_cast<int>(expression.size()), expression.data());
	_fatal_error = true;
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

} // namespace

expansion_status expander::evaluate_arithmetic(std::string_view text, int64_t& value,
                                               bool blank_is_zero) noexcept {
	// The text is expanded first: `$((x + $y))` is legal, and the evaluator sees
	// only arithmetic. Double-quoted rules, because the evaluator wants the bytes
	// the user wrote rather than a shell-quoted version of them.
	//
	// Text with nothing double-quoted rules would act on - no `$`, backquote,
	// quote or backslash - expands to itself, so it goes to the evaluator as it
	// is rather than through a second lex (#325). That is nearly every `$(( ))`:
	// its names are read as variables by the evaluator, not here.
	const std::string_view resolved = has_arithmetic_expansions(text)
		? expand_to_value(text, expand_context{.split = false,
		                                       .fields = false,
		                                       .double_quoted = true,
		                                       .mode = lex_mode::word_interior})
		: text;

	// A substring operand that EXPANDED to nothing is zero in zsh and bash alike:
	// `${x:1:$unset}` is empty. `$(( ))` is not an operand, and keeps its refusal.
	if (blank_is_zero && plain_integer(resolved, value))
		return expansion_status::ok;

	if (_vars == nullptr) {
		// No mutable state - completion's mode. Evaluating would still be safe for
		// reads, but an assignment would mutate the shell as a side effect of
		// drawing a suggestion.
		return expansion_status::unsupported_construct;
	}
	// The mode from the snapshot, not through a virtual call per evaluation.
	const auto mode = static_cast<uint8_t>(
		(_options.on(zsh_opt::opt::octalzeroes) ? arith_octal_zeroes : 0) |
		(_options.on(zsh_opt::opt::cprecedences) ? arith_c_precedences : 0));
	const arithmetic_result r = evaluate(resolved, *_vars, mode);
	if (!r.ok) {
		// A refused assignment - `readonly x; echo $((x=1))` - is a variable
		// assignment error rather than a malformed expression, and POSIX makes it
		// fatal to a non-interactive shell. shell_state has already named the
		// variable, the way dash does, so there is nothing to add here.
		if (r.assignment_refused) {
			_fatal_error = true;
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
		report_arithmetic(r.error, resolved);
		return expansion_status::expansion_error;
	}
	// POSIX applies `set -u` inside arithmetic too, so `$((x))` on an unset x is an
	// error rather than zero. dash does NOT do this and fails option-p.tst's
	// 'nounset on: unset variable $((foo))'; divergence in lesh's favour, recorded
	// rather than copied.
	if (!r.unset_name.empty() && report_unset(r.unset_name))
		return expansion_status::parameter_unset;
	value = r.value;
	return expansion_status::ok;
}


expansion_status expander::evaluate_substring(std::string_view offset,
                                              std::string_view length, bool has_length,
                                              substring_bounds& out) noexcept {
	out.has_length = has_length;
	if (!plain_integer(offset, out.offset)) {
		const expansion_status s = evaluate_arithmetic(offset, out.offset, true);
		if (s != expansion_status::ok)
			return s;
	}
	if (has_length && !plain_integer(length, out.length))
		return evaluate_arithmetic(length, out.length, true);
	return expansion_status::ok;
}

// zsh's words, which say which two positions crossed: `${x:4:-3}` on `abcdef` is
// "substring expression: 3 < 4". bash's "-3: substring expression < 0" names
// only the operand.
void expander::report_substring_order(int64_t end, int64_t start) noexcept {
	report("substring expression: %lld < %lld", static_cast<long long>(end),
	       static_cast<long long>(start));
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
	const int64_t base = b.offset == 0 ? 0 : 1;
	const int64_t size = b.offset == 0 ? count + 1 : count;
	int64_t start = 0;
	if (b.offset > 0)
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
template <class Each>
void expander::each_argument(expand_context ctx, tl::arena_array<std::string_view>& out,
                             bool& nothing, Each&& each) noexcept {
	const size_t count = _params.positional_count();
	if (ctx.double_quoted && ctx.fields && count == 0) {
		nothing = true;
		_saw_empty_at = true;
		return;
	}
	// A value, so quoted it is DATA: `"${@#q}"*` must not let the parameter's own
	// `*` wildcard beside the live one (#273 B-10).
	const auto into_field = [this, ctx](std::string_view piece) { append_value(piece, ctx); };
	const bool split = _options.on(zsh_opt::opt::shwordsplit);
	const auto into_split = [&](std::string_view piece) {
		append_unquoted(piece, ctx, split, out);
	};
	const std::string_view sep = _params.ifs();
	const char joiner = sep.empty() ? '\0' : sep[0];
	for (size_t i = 1; i <= count; ++i) {
		std::string_view arg;
		if (!_params.positional_at(i, arg))
			continue;
		if (ctx.double_quoted && ctx.fields) {
			if (i > 1)
				finish_field(out);  // one field each
			each(arg, into_field);
		} else if (!ctx.split) {
			if (i > 1 && joiner != '\0')
				append_value(std::string_view(&joiner, 1), ctx);
			each(arg, into_field);
		} else {
			if (i > 1)
				finish_field(out);
			each(arg, into_split);
		}
	}
	if (!ctx.split && !(ctx.double_quoted && ctx.fields))
		_field_started = true;
}

// ${@#pat} and its kin (#244), out of line for the reason expand_replacement is:
// the trim on one parameter keeps the code it had. The pattern is expanded once,
// as ${x#pat}'s is, and shared by every parameter; what it expands is not content
// of the word, so "${@#$u}" with no parameters is still zero fields.
[[gnu::noinline]] expansion_status expander::expand_trim_arguments(
	bool prefix, bool longest, std::string_view pattern, expand_context ctx,
	tl::arena_array<std::string_view>& out, bool& nothing) noexcept {
	const bool outer_empty_at = _saw_empty_at;
	const bool outer_other = _saw_other_content;
	const std::string_view pat = expand_to_value(
		pattern, expand_context{.split = false,
		                        .fields = false,
		                        .double_quoted = false,
		                        .pattern = true,
		                        .literal_values = !_options.on(zsh_opt::opt::globsubst),
		                        .mode = lex_mode::word_interior});
	_saw_empty_at = outer_empty_at;
	_saw_other_content = outer_other;
	each_argument(ctx, out, nothing, [&](std::string_view arg, const auto& into) {
		const size_t n = prefix ? match_prefix(pat, arg, longest)
		                        : match_suffix(pat, arg, longest);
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
	const bool outer_other = _saw_other_content;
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
	expand_context word = brace_ctx(ctx);
	word.pattern = false;
	const std::string_view with =
		is_plain_text(replacement) ? replacement : expand_to_value(replacement, word);
	_saw_empty_at = outer_empty_at;
	_saw_other_content = outer_other;
	char* const scratch =
		pat.find('\\') != std::string_view::npos ? _blocks.take(pat.size(), 1) : nullptr;
	const search_pattern search = prepare_search(pat, scratch);

	// Each positional parameter on its own - except "${*/...}", which zsh joins
	// FIRST and substitutes into once, as lesh does for "${*#pat}" too; bash
	// substitutes element by element.
	if ((name == "@" || name == "*") && !(name == "*" && ctx.double_quoted)) {
		each_argument(ctx, out, nothing, [&](std::string_view arg, const auto& into) {
			substitute(arg, search, kind, with, into);
		});
		return expansion_status::ok;
	}

	// Unset is EMPTY, and substituted into: `${u/#/b}` is `b` in zsh and nothing
	// in bash.
	if (!found) {
		if (report_unset(name))
			return expansion_status::parameter_unset;
		value = {};
	}
	// A value like any other from here: split and glob-eligible unquoted, one
	// piece of data inside double quotes.
	if (ctx.split) {
		const bool split = _options.on(zsh_opt::opt::shwordsplit);
		substitute(value, search, kind, with, [&](std::string_view piece) {
			append_unquoted(piece, ctx, split, out);
		});
	} else {
		substitute(value, search, kind, with,
		           [&](std::string_view piece) { append_value(piece, ctx); });
	}
	return expansion_status::ok;
}

bool expander::expand_unnamed(std::string_view pbody, expand_context ctx,
                              tl::arena_array<std::string_view>& out, expansion_status& status,
                              bool& no_content) noexcept {
	// `${=x}`, `${~x}` and their doubles (#351); the inner expansion says
	// whether there was content.
	if (pbody.size() > 1 && (pbody[0] == '=' || pbody[0] == '~') &&
	    pbody.find_first_not_of("=~") != std::string_view::npos) {
		const expansion_status switched = expand_switched(pbody, true, ctx, out);
		if (switched != expansion_status::ok)
			status = switched;
		no_content = true;
		return true;
	}
	// bash's `${!a[@]}` and `${!a[*]}` (#348), under ksharrays - ksh's array
	// model, whose ksh93 has them too; zsh refuses them.
	if (pbody.size() > 4 && pbody[0] == '!' && _options.on(zsh_opt::opt::ksharrays))
		return expand_indices(pbody.substr(1), ctx, out, no_content);
	// zsh's own (#368): flags, `${+name}`, and a nested expansion of a name.
	if (pbody.size() > 2 && pbody[0] == '(')
		return expand_flagged(pbody, ctx, out, status, no_content);
	if (pbody.size() > 1 && pbody[0] == '+') {
		if (!expand_is_set(pbody.substr(1)))
			return false;
		if (_fatal_error)
			status = expansion_status::expansion_error;
		return true;
	}
	// Braced only: zsh refuses `${$x}`.
	if (pbody.size() > 2 && pbody[0] == '$' && pbody[1] == '{')
		return expand_nested(pbody, ctx, out, status, no_content);
	return false;
}

// `${+spec}` (#368): `1` when the parameter - or the element a subscript
// selects - is set, `0` when not. False when `spec` is neither a parameter's
// name nor a variable with subscripts, which stays a bad substitution.
bool expander::expand_is_set(std::string_view spec) noexcept {
	const size_t n = parameter_name_length(spec);
	if (n == 0)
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
	if (!lookup_parameter(name, value, is_array) || is_array)
		return false;
	const size_t n = value.empty() ? 0 : parameter_name_length(value);
	if (n == 0)
		return false;
	if (n < value.size()) {
		if (!is_assignable_name(value.substr(0, n)) ||
		    subscript_run(value, n, false) != value.size() ||
		    value.find_first_of("$`") != std::string_view::npos)
			return false;
	}
	// Pinned: expanding the rebuilt text may write the variable that holds it.
	char* const copy = _blocks.take(value.size(), 1);
	std::memcpy(copy, value.data(), value.size());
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
	std::memcpy(block + w, prefix.data(), prefix.size());
	w += prefix.size();
	std::memcpy(block + w, target.data(), target.size());
	w += target.size();
	std::memcpy(block + w, rest.data(), rest.size());
	block[n - 1] = '}';
	return expand_text(std::string_view{block, n}, ctx, out);
}

// `${(flags)rest}` (#368). THE FRAME: every flag is read here, into the one
// struct below, before anything is expanded - zsh's order - and a flag lesh
// has not built is refused as a bad substitution rather than ignored. A later
// flag is a field and a case.
//
// Built: `P`, name indirection. Its name binds the subscripts written after
// it, before the indirection - `${(P)x[2]}` names whatever `${x[2]}` holds -
// and the operators after that apply to the target, as zsh applies them; the
// switches zsh reads after the flags (`#`, `+`, `=`, `~`, `^`) as well.
bool expander::expand_flagged(std::string_view pbody, expand_context ctx,
                              tl::arena_array<std::string_view>& out, expansion_status& status,
                              bool& no_content) noexcept {
	struct parameter_flags {
		bool indirect = false;  // P
	};
	parameter_flags flags;
	size_t at = 1;
	for (; at < pbody.size() && pbody[at] != ')'; ++at) {
		const char c = pbody[at];
		switch (c) {
			case 'P':
				flags.indirect = true;
				break;
			default:
				// Unbuilt: a bad substitution. A flag with a delimited argument
				// reads it here when it is built, and moves `at` past it.
				return false;
		}
	}
	if (at >= pbody.size())
		return false;
	std::string_view rest = pbody.substr(at + 1);
	no_content = true;
	if (!flags.indirect) {
		status = expand_rebuilt({}, {}, rest, ctx, out);
		return true;
	}
	// The switches, then the name and the subscripts it binds.
	size_t name_at = 0;
	while (name_at < rest.size() && std::strchr("#+=~^", rest[name_at]) != nullptr)
		++name_at;
	const std::string_view prefix = rest.substr(0, name_at);
	rest.remove_prefix(name_at);
	if (rest.empty())
		return false;
	if (rest[0] == '$' || rest[0] == '(') {
		// `${(P)${name}}` and friends: not built.
		return false;
	}
	const size_t n = parameter_name_length(rest);
	if (n == 0)
		return false;
	std::string_view name = rest.substr(0, n);
	size_t end = n;
	std::string_view target;
	bool named = false;
	if (n < rest.size() && rest[n] == '[' && is_assignable_name(name)) {
		end = subscript_run(rest, n, ctx.double_quoted);
		if (end == std::string_view::npos)
			return false;
		selection sel;
		const expansion_status selected =
			select_subscripts(name, rest.substr(n, end - n), ctx.double_quoted, sel);
		if (selected != expansion_status::ok) {
			status = selected;
			return true;
		}
		if (sel.found && !sel.is_array) {
			// The selection is the name, so it is held as a variable's value is.
			const size_t k = sel.scalar.empty() ? 0 : parameter_name_length(sel.scalar);
			if (k != 0 && (k == sel.scalar.size() ||
			               (is_assignable_name(sel.scalar.substr(0, k)) &&
			                subscript_run(sel.scalar, k, false) == sel.scalar.size() &&
			                sel.scalar.find_first_of("$`") == std::string_view::npos))) {
				char* const copy = _blocks.take(sel.scalar.size(), 1);
				std::memcpy(copy, sel.scalar.data(), sel.scalar.size());
				target = {copy, sel.scalar.size()};
				named = true;
			}
		}
	} else {
		named = indirect_target(name, target);
	}
	if (!named) {
		// Nothing to name: zsh substitutes nothing, and `${(P)+x}` and
		// `${(P)#x}` count nothing.
		if (prefix.find_first_of("#+") != std::string_view::npos)
			append("0");
		return true;
	}
	status = expand_rebuilt(prefix, target, rest.substr(end), ctx, out);
	return true;
}

// `${${name}rest}` and `${${(P)name}rest}` (#368): an inner expansion that is
// only a name - or a name's indirection - is that name, so the outer one is
// `${name rest}`. Any other inner expansion is not built.
bool expander::expand_nested(std::string_view pbody, expand_context ctx,
                             tl::arena_array<std::string_view>& out, expansion_status& status,
                             bool& no_content) noexcept {
	lexer lx{pbody};
	const token seg = lx.next(lex_mode::word_interior);
	if (seg.kind != token_kind::seg_parameter || seg.offset != 0 || seg.error != token_error::none)
		return false;
	const std::string_view inner = pbody.substr(0, seg.length);
	const std::string_view rest = pbody.substr(seg.length);
	std::string_view body = parameter_body(inner);
	std::string_view target;
	if (body.starts_with("(P)")) {
		body.remove_prefix(3);
		if (body.empty() || parameter_name_length(body) != body.size())
			return false;
		no_content = true;
		if (!indirect_target(body, target))
			return true;
	} else {
		if (body.empty() || parameter_name_length(body) != body.size())
			return false;
		target = body;
	}
	no_content = true;
	status = expand_rebuilt({}, target, rest, ctx, out);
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
	// The indices as one packed list, the shape emit_elements lays out: at most
	// ten digits each, and one byte more for the NUL snprintf writes.
	constexpr size_t kIndexDigits = 10;  // UINT32_MAX's
	char* const text = _blocks.take(size_t{count} * kIndexDigits + 1, 1);
	auto* const ends = reinterpret_cast<uint32_t*>(
		_blocks.take((count == 0 ? 1 : count) * sizeof(uint32_t), alignof(uint32_t)));
	size_t at = 0;
	for (uint32_t i = 0; i < count; ++i) {
		at += static_cast<size_t>(std::snprintf(text + at, kIndexDigits + 1, "%u", i));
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
	const std::string_view rest = spec.substr(at);
	const size_t n = rest.size() + (braced ? 3 : 1);
	char* const block = _blocks.take(n, 1);
	block[0] = '$';
	size_t w = 1;
	if (braced)
		block[w++] = '{';
	std::memcpy(block + w, rest.data(), rest.size());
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
		_saw_other_content = true;
	} else {
		status = expand_text(inner, ctx, out);
	}
	_options = outer;
	return status;
}

size_t expander::expand_unbraced_switch(std::string_view text, size_t at, expand_context ctx,
                                        tl::arena_array<std::string_view>& out,
                                        expansion_status& status) noexcept {
	if (_options.on(zsh_opt::opt::posixidentifiers))
		return 0;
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
	const auto c = static_cast<unsigned char>(text[at]);
	if (lesh::string_utils::is_valid_var_name_first_char(c)) {
		++at;
		while (at < text.size() && lesh::string_utils::is_valid_var_name_non_first_char(
		                               static_cast<unsigned char>(text[at])))
			++at;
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
	} else if (name == "#" && at < text.size() &&
	           lesh::string_utils::is_valid_var_name_first_char(
	               static_cast<unsigned char>(text[at]))) {
		++at;
		while (at < text.size() && lesh::string_utils::is_valid_var_name_non_first_char(
		                               static_cast<unsigned char>(text[at])))
			++at;
	}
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
	std::memcpy(block, digits, len);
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
	std::memcpy(block, value.data(), value.size());
	return {block, value.size()};
}

expansion_status expander::expand_text(std::string_view text, expand_context ctx,
                                       tl::arena_array<std::string_view>& out) noexcept {
	// BOUNDED. Every nesting level in the input is a frame on this stack: a
	// parameter default and arithmetic's inner text both come back here through
	// expand_to_value. 2000 levels of the WELL-FORMED `${x-${x-...}}`
	// exhausted the stack on the debug build, so refusing malformed input is not
	// enough on its own - see kMaxExpansionDepth (#48).
	if (_depth >= kMaxExpansionDepth) {
		report("expansion nested too deeply");
		_fatal_error = true;
		return expansion_status::malformed_expansion;
	}
	++_depth;

	expansion_status status = expansion_status::ok;
	lexer lx{text};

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
				// switch (#351): `$=x`, `$~x`. Not under posixidentifiers, the
				// option that keeps `$#x` POSIX's, so the sh, ksh and bash presets
				// print `$=x` as dash and bash do.
				if (body.size() == 1 && body[0] == '$' && seg.offset + 1 < text.size() &&
				    (text[seg.offset + 1] == '=' || text[seg.offset + 1] == '~')) [[unlikely]] {
					const size_t e = expand_unbraced_switch(text, seg.offset + 1, ctx, out, status);
					if (e != 0) {
						lx.seek(static_cast<uint32_t>(e));
						segment_is_content = false;
						break;
					}
				}
				// Quoting suppresses pathname expansion: `echo "*.txt"` must print
				// *.txt, not a filename. So a field is only glob-eligible when a
				// metacharacter arrived from unquoted text.
				//
				// ELIGIBLE, not a pattern. This sees one segment, and a bracket
				// expression can open in one and close in another - `[a$x` with x=`]`
				// globs - so the segment test stays generous on purpose and
				// expand_pathnames decides on the assembled word (#204).
				if (ctx.split && has_pattern_characters(body))
					_field_globbable = true;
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
					if (ctx.double_quoted && (ctx.pattern || ctx.regex || _pattern != nullptr))
						append_quoted(body.substr(i, 1), ctx);
					else if (ctx.split && ctx.substituted)
						append_split(body.substr(i, 1), out);
					else
						push_byte(body[i]);
				}
			} break;

			case token_kind::seg_single_quoted: {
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
						const syntax::ansi_c_step step = syntax::decode_ansi_c_escape(inner, i);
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
				// content and an absent `$@` is not.
				const bool outer_empty_at = _saw_empty_at;
				const bool outer_other = _saw_other_content;
				_saw_empty_at = false;
				_saw_other_content = false;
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
						                           .regex = ctx.regex,
						                           .mode = lex_mode::double_quote_interior},
						            out);
					if (inner != expansion_status::ok)
						status = inner;
				}
				const bool quotes_hold_only_an_absent_at =
					_saw_empty_at && !_saw_other_content;
				_saw_empty_at = outer_empty_at;
				_saw_other_content = outer_other;
				if (!quotes_hold_only_an_absent_at)
					_field_started = true;
				else
					segment_is_content = false;
			} break;

			case token_kind::seg_parameter: {
				const std::string_view pbody =
					parameter_body(without_continuations(body));
				parsed_parameter p = parse_parameter(pbody);

				if (p.op == param_op::invalid) [[unlikely]] {
					// A body the parse refuses may be one of the forms that do not
					// open with a name - `${=x}`, `${~x}` (#351), `${!a[@]}` (#348) -
					// asked out of line, so they cost the common path nothing.
					bool no_content = false;
					if (expand_unnamed(pbody, ctx, out, status, no_content)) {
						if (no_content)
							segment_is_content = false;
						break;
					}
					// bash's words. Fatal, as it is in dash, bash and zsh alike: the
					// script asked for something lesh cannot give, and substituting
					// anything at all would be a guess (#239).
					report("%.*s: bad substitution", static_cast<int>(body.size()),
					       body.data());
					status = expansion_status::expansion_error;
					_fatal_error = true;
					break;
				}

				// `${x:offset:length}` evaluates its operands whatever x holds and
				// whether or not it is set: zsh does, so `${unset:(i+=1)}` still
				// increments i.
				substring_bounds bounds;
				if (p.op == param_op::substring) {
					const expansion_status evaluated =
						evaluate_substring(p.argument, p.length, p.has_length, bounds);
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
				if ((p.op == param_op::none || p.op == param_op::substring) &&
				    (p.name == "@" || p.name == "*")) {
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
					if (ctx.double_quoted && ctx.fields && p.name == "@" && first == last) {
						// Nothing at all - not even the field the quotes would start.
						// The enclosing seg_double_quoted reads this.
						segment_is_content = false;
						_saw_empty_at = true;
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
						const std::string_view sep = _params.ifs();
						const char joiner = sep.empty() ? '\0' : sep[0];
						for (size_t i = first; i < last; ++i) {
							std::string_view arg;
							if (!argument(i, arg))
								continue;
							if (i > first && joiner != '\0')
								append_value(std::string_view(&joiner, 1), ctx);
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
							if (i > first)
								finish_field(out);
							append_unquoted(arg, ctx, split, out);
						}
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
				            (end < text.size() && (text[end] == '[' || p.name == "#"));
				if (!slow) [[likely]] {
					bool is_array = false;
					found = lookup_parameter(p.name, value, is_array);
					slow = is_array;
				}
				if (slow) [[unlikely]] {
					const array_step step = expand_array_parameter(
						p.name, p.op, p.colon, p.argument, p.subscripts, text, end, body, bounds, ctx, out);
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
					char digits[24];
					const int written = std::snprintf(digits, sizeof(digits), "%zu", n);
					append(std::string_view(digits, written > 0 ? static_cast<size_t>(written) : 0));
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
							const expansion_status inner = expand_text(p.argument, arg, out);
							if (inner != expansion_status::ok)
								status = inner;
							break;
						}
						goto substitute_value;

					case param_op::assign_default:
						if (absent && !is_assignable_name(p.name)) {
							// POSIX: only a VARIABLE can be assigned to. `${1:=x}` and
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
							const std::string_view d = expand_to_value(p.argument, brace_ctx(ctx));
							// A REFUSED assignment - `readonly x; : ${x=1}` - is a variable
							// assignment error, which POSIX makes fatal to a non-interactive
							// shell. The assigner has already reported it by name; what it
							// cannot do is stop the command, so the flag is set here.
							if (_assign != nullptr && !_assign->assign_parameter(p.name, d))
								_fatal_error = true;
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
							const expansion_status inner = expand_text(p.argument, arg, out);
							if (inner != expansion_status::ok)
								status = inner;
						}
						break;

					case param_op::error_if_unset:
						if (absent) {
							// The default message is dash's, word for word: `${x?}` says
							// "parameter not set" and `${x:?}` distinguishes the null case.
							const std::string_view fallback =
								p.colon ? std::string_view{"parameter not set or null"}
								        : std::string_view{"parameter not set"};
							const std::string_view message =
								p.argument.empty() ? fallback
								                   : expand_to_value(p.argument, brace_ctx(ctx));
							report("%.*s: %.*s",
							       static_cast<int>(p.name.size()), p.name.data(),
							       static_cast<int>(message.size()), message.data());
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
						if ((p.name == "@" || p.name == "*") &&
						    !(p.name == "*" && ctx.double_quoted)) {
							bool nothing = false;
							const expansion_status trimmed = expand_trim_arguments(
								p.op == param_op::trim_prefix_short ||
									p.op == param_op::trim_prefix_long,
								p.op == param_op::trim_prefix_long ||
									p.op == param_op::trim_suffix_long,
								p.argument, ctx, out, nothing);
							if (trimmed != expansion_status::ok)
								status = trimmed;
							if (nothing)
								segment_is_content = false;
							break;
						}
						if (!found) {
							if (report_unset(p.name))
								status = expansion_status::parameter_unset;
							break;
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
						const size_t n = prefix ? match_prefix(pat, value, longest)
						                        : match_suffix(pat, value, longest);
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
						if (!found) {
							if (report_unset(p.name))
								status = expansion_status::parameter_unset;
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
						if (!found) {
							if (report_unset(p.name))
								status = expansion_status::parameter_unset;
							break;
						}
						expand_filter(pin_value(value, p.argument), p.argument, ctx, out);
						break;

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
				else
					// No such user. dash leaves the word alone at status zero rather
					// than reporting anything, and POSIX leaves it unspecified.
					append(body);
			} break;

			case token_kind::seg_command_sub: {
				if (_runner == nullptr) {
					// Completion's mode: expand everything else, refuse to execute.
					status = expansion_status::command_substitution_unavailable;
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
						// A NUL cannot live in a value that becomes a C string, and keeping
						// it truncated `$(printf 'a\0b')` to `a` downstream. bash and dash
						// drop the byte and keep the rest (#273 B-17), before the newline
						// strip, so `a\n\0` loses its newline too. Compacted in place: the
						// capture is this frame's own.
						if (std::memchr(result.data(), '\0', result.size()) != nullptr) {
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

			case token_kind::seg_arithmetic: {
				// The lexer spans `$((...))`; strip the delimiters and evaluate. The
				// delimiters are at fixed offsets only once the line continuations
				// between their characters are gone - `$\<newline>(\<newline>(1+2))`
				// has a five-byte opener.
				std::string_view inner = without_continuations(body);
				if (inner.size() >= 5)
					inner = inner.substr(3, inner.size() - 5);

				int64_t value = 0;
				const expansion_status evaluated = evaluate_arithmetic(inner, value);
				if (evaluated != expansion_status::ok) {
					status = evaluated;
					break;
				}
				char digits[24];
				const char* const end = std::to_chars(digits, digits + sizeof digits, value).ptr;
				// Split like any other expansion result. Digits look unsplittable
				// until IFS holds one: fsplit-p.tst's 'field splitting applies to
				// results of expansions' sets `IFS=' 0'` and requires `$((708))` to
				// become two fields. Under shwordsplit only: zsh leaves `$((101))`
				// whole with IFS=0 (#336).
				const std::string_view text{digits, static_cast<size_t>(end - digits)};
				if (ctx.split && _options.on(zsh_opt::opt::shwordsplit))
					append_split(text, out);
				else
					append_value(text, ctx);
			} break;

			default:
				append(body);
				break;
		}
		if (segment_is_content)
			_saw_other_content = true;
	}
	--_depth;
	return status;
}

// POSIX 2.9.1's declaration utility. The header argues why this is a scan the
// caller drives rather than a role the parser marks.

bool declaration_scan::operand_is_assignment(std::string_view word) const noexcept {
	if (_state != state::declaring)
		return false;
	// The word AS WRITTEN, so an `=` that only appears after an expansion does not
	// count: `a='A=1'; export $a` sets A through field splitting, not through this.
	const size_t eq = word.find('=');
	return eq != std::string_view::npos && is_assignable_name(word.substr(0, eq));
}

void declaration_scan::note_expanded_word(std::string_view field) noexcept {
	// The utility is settled by the first word that names one, and a later operand
	// does not unname it: `export B A=$a` assigns `x y` in dash.
	if (_state != state::searching)
		return;
	// zsh's and bash's declaration builtins are declaration utilities too (#285):
	// `local x=$y` assigns `$y` whole.
	if (field == "export" || field == "readonly" || syntax::declares_arrays(field)) {
		_state = state::declaring;
		return;
	}
	// `command` bypasses function lookup; it does not change what the utility it
	// runs IS. declutil-p.tst requires the rule to survive TWO of them, which is
	// the assertion zsh fails and dash passes.
	if (field == "command") {
		_after_command = true;
		return;
	}
	// zsh's `noglob` precommand modifier names no utility either; the
	// executor drops it from argv.
	if (field == "noglob")
		return;
	if (_after_command && !field.empty() && field[0] == '-')
		return;  // an option of that `command`, not the utility's name
	_state = state::other;
}

// One VALUE rather than a field list, in the caller's own quoting rules.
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
			// A memchr first: most values hold no `=` at all.
			if (!text.empty() && std::memchr(text.data(), '=', text.size()) != nullptr &&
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

	std::ignore = expand_text(text, ctx, discard);

	const size_t n = accumulator.size();
	char* block = _blocks.take(n == 0 ? 1 : n, 1);
	if (n > 0)
		std::memcpy(block, accumulator.data(), n);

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

expansion_status expander::expand_word(const syntax::tree& t, syntax::node_index word,
                                       tl::arena_array<std::string_view>& out) noexcept {
	const syntax::node& n = t[word];
	const std::string_view text = t.text_of(n);
	const token& tok = t.token_at(n.first_token);

	// zsh's `=cmd` (#342), on any word but a pattern: an unquoted `=` first and
	// something after it. A word with a brace group gets it per word, in
	// expand_braces, unless ignorebraces leaves the braces as text.
	if (text.size() > 1 && text[0] == '=') [[unlikely]] {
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
	if ((tok.flags & (syntax::flag_literal | syntax::flag_brace)) == syntax::flag_literal) {
		out.push(_terminate_fields ? own_field(text) : text);
		return expansion_status::ok;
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
	const expand_context ctx = one_value
		? expand_context{.split = false, .fields = false,
		                 .pattern = role == syntax::word_role::pattern || cond_pattern,
		                 .literal_values = (role == syntax::word_role::pattern || cond_pattern) &&
		                                   !_options.on(zsh_opt::opt::globsubst),
		                 .regex = role == syntax::word_role::cond_regex &&
		                          _options.on(zsh_opt::opt::rematchquoteliteral)}
		: expand_context{};

	// One variable and nothing else (#326), in every role whose value is the
	// value: a pattern escapes its quoted bytes and a regex escapes them for
	// regcomp, so those three keep the general path.
	if (text.size() >= 2 && (text[0] == '$' || text[0] == '"') && !ctx.pattern && !ctx.regex &&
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
	return expand_one(text, ctx, one_value, out);
}

std::string_view expander::own_field(std::string_view bytes) noexcept {
	char* block = _blocks.take(bytes.size() + 1, 1);
	if (!bytes.empty())
		std::memcpy(block, bytes.data(), bytes.size());
	block[bytes.size()] = '\0';
	return {block, bytes.size()};
}

namespace {

constexpr bool is_name_byte(char c) noexcept {
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (c >= '0' && c <= '9');
}

// The NAME of a word that is `$name`, `${name}`, `"$name"` or `"${name}"` and
// nothing else, or empty. A name in the shell's portable sense - a letter or
// `_`, then letters, digits and `_` - so a special parameter, a positional
// one, an operator and a subscript all answer empty and take the general path.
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
	if (name.empty() || (name[0] >= '0' && name[0] <= '9'))
		return {};
	for (const char c : name)
		if (!is_name_byte(c))
			return {};
	return name;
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
	const bool found = _params.lookup_value(name, v);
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
			const std::string_view ifs = split ? _params.ifs() : std::string_view{};
			for (const char c : v.scalar)
				if ((glob && (c == '*' || c == '?' || c == '[')) || is_ifs(c, ifs))
					return false;
		}
		if (found && !v.scalar.empty())
			out.push(own_field(v.scalar));
		return true;
	}
	// Quoted, or in a role that takes one value: the value, and an empty one
	// when unset - `"$unset"` is one empty field where `$unset` above is none.
	out.push(own_field(found ? v.scalar : std::string_view{}));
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
	const expansion_status status = expand_text(text, ctx, out);
	finish_field(out, /*even_if_empty=*/one_value);

	// `build_pattern` rather than `_glob_enabled` alone, which is the same test:
	// every site that sets _field_globbable is guarded by ctx.split, and a
	// one_value role has it off - so a word with no pattern form could not have
	// been glob-eligible either, and saying so keeps the indexing below in range
	// however that changes.
	if (build_pattern && _field_globbable) {
		// finish_field pushed one pattern form per field, in the same order, so the
		// two arrays are indexed together - or none at all, when every field is its
		// own pattern. Nothing between the two loops emits a field, which is what
		// makes that an invariant rather than a hope.
		const bool own_patterns = pattern_fields.empty();
		LESH_ASSERT(own_patterns || pattern_fields.size() == out.size() - before_fields);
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
		for (size_t i = before_fields; i < out.size(); ++i) {
			// The walk reads the escaped form and falls back to the field: `a\*b*`
			// matches the file literally called `a*b` and nothing else, and `echo
			// a\*b*` with no such file prints `a*b` (#210).
			const std::string_view pattern =
				own_patterns ? out[i] : pattern_fields[i - before_fields];
			const size_t mark = globbed.size();
			if (expand_pathnames(_blocks, pattern, out[i], globbed,
			                     !(null_glob || report_unmatched))) {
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
// bash's order and its cost: a `$(cmd)` in the prefix runs once per alternative
// where zsh runs it once. The owner accepted that rather than carrying brace
// marks through expand_text, the hottest loop in the shell.
//
// A range's endpoints are expanded, lazily, when the group is read: that is what
// makes `{1..$#f}` and `{1..$n}` work.

namespace {

// Past this many words from one word, brace expansion refuses: `{1..9999999}`
// is a typo far more often than a request for ten million arguments.
constexpr size_t kMaxBraceWords = size_t{1} << 20;
// Groups taken out of one word, one inside the next.
constexpr uint32_t kMaxBraceDepth = 256;

struct brace_mark {
	uint32_t at;
	char c;  // `{`, `,`, `}`, or `.` for the first byte of a `..`
};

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

bool single_letter(std::string_view text) noexcept {
	return text.size() == 1 && ((text[0] >= 'a' && text[0] <= 'z') ||
	                            (text[0] >= 'A' && text[0] <= 'Z'));
}

} // namespace

expansion_status expander::brace_word(std::string_view prefix, std::string_view middle,
                                      std::string_view suffix, expand_context ctx,
                                      tl::arena_array<std::string_view>& out,
                                      uint32_t depth) noexcept {
	if (++_brace_words > kMaxBraceWords) {
		if (_brace_words == kMaxBraceWords + 1)
			report("brace expansion: more than %zu words", kMaxBraceWords);
		_fatal_error = true;
		return expansion_status::expansion_error;
	}
	const size_t n = prefix.size() + middle.size() + suffix.size();
	if (n == 0) {
		// `{a,}`'s empty alternative is an empty word, as in zsh - not no word.
		// A NUL-terminated one, as every field is (see terminate_fields).
		out.push(std::string_view{"", 0});
		return expansion_status::ok;
	}
	char* block = _blocks.take(n, 1);
	std::memcpy(block, prefix.data(), prefix.size());
	std::memcpy(block + prefix.size(), middle.data(), middle.size());
	std::memcpy(block + prefix.size() + middle.size(), suffix.data(), suffix.size());
	return expand_braces(std::string_view{block, n}, ctx, out, depth + 1);
}

expansion_status expander::expand_braces(std::string_view text, expand_context ctx,
                                         tl::arena_array<std::string_view>& out,
                                         uint32_t depth) noexcept {
	if (depth >= kMaxBraceDepth) {
		report("brace expansion nested too deeply");
		_fatal_error = true;
		return expansion_status::malformed_expansion;
	}

	// The structural bytes, read off the word's unquoted literal runs: a quoted
	// run or an expansion is a segment of its own and holds none.
	tl::arena_array<brace_mark> marks{_pool, 16};
	{
		lexer lx{text};
		for (;;) {
			const token seg = lx.next(lex_mode::word_interior);
			if (seg.kind == token_kind::end)
				break;
			if (seg.kind != token_kind::seg_literal)
				continue;
			const uint32_t end = seg.offset + seg.length;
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
						prefix, text.substr(from, marks[j].at - from), suffix, ctx, out, depth);
					if (s != expansion_status::ok && _fatal_error)
						return s;
					from = marks[j].at + 1;
				}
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
		const std::string_view a_text =
			expand_to_value(text.substr(open_at + 1, first_dots - open_at - 1), value_ctx);
		const std::string_view b_text =
			expand_to_value(text.substr(first_dots + 2, second_dots - first_dots - 2), value_ctx);
		int64_t step = 1;
		if (dot_count == 2) {
			const std::string_view c_text =
				expand_to_value(text.substr(second_dots + 2, close_at - second_dots - 2), value_ctx);
			if (!brace_integer(c_text, step) || step == 0)
				continue;
		}
		if (_fatal_error)
			return expansion_status::expansion_error;

		int64_t a = 0;
		int64_t b = 0;
		const bool letters = dot_count == 1 && single_letter(a_text) && single_letter(b_text) &&
		                     ((a_text[0] >= 'a') == (b_text[0] >= 'a'));
		if (letters) {
			a = a_text[0];
			b = b_text[0];
		} else if (!brace_integer(a_text, a) || !brace_integer(b_text, b)) {
			continue;
		}
		const uint64_t stride = step < 0 ? static_cast<uint64_t>(-step) : static_cast<uint64_t>(step);
		const uint64_t span = a <= b ? static_cast<uint64_t>(b - a) : static_cast<uint64_t>(a - b);
		const uint64_t count = span / stride + 1;
		if (count > kMaxBraceWords - _brace_words) {
			report("brace expansion: more than %zu words", kMaxBraceWords);
			_fatal_error = true;
			return expansion_status::expansion_error;
		}
		const int width = static_cast<int>(
			letters ? 0 : std::max(brace_padding(a_text), brace_padding(b_text)));
		const int64_t direction = a <= b ? 1 : -1;
		for (uint64_t i = 0; i < count; ++i) {
			// A negative step walks the same values backwards: `{1..3..-1}` is
			// `3 2 1` in zsh.
			const uint64_t nth = step < 0 ? count - 1 - i : i;
			const int64_t v = a + direction * static_cast<int64_t>(nth * stride);
			char digits[32];
			int written = 0;
			if (letters) {
				digits[0] = static_cast<char>(v);
				written = 1;
			} else {
				written = std::snprintf(digits, sizeof(digits), "%0*lld", width,
				                        static_cast<long long>(v));
			}
			const expansion_status s =
				brace_word(prefix, std::string_view{digits, static_cast<size_t>(written)}, suffix,
				           ctx, out, depth);
			if (s != expansion_status::ok && _fatal_error)
				return s;
		}
		return expansion_status::ok;
	}

	// No group: the word is itself, and an `=cmd` once the braces are gone
	// (#342): `{=ls,b}` is `/bin/ls b`.
	if (text.size() > 1 && text[0] == '=' && _runner != nullptr &&
	    _options.on(zsh_opt::opt::equals) && expand_equals(text.substr(1), out)) [[unlikely]]
		return _fatal_error ? expansion_status::expansion_error : expansion_status::ok;
	return expand_one(text, ctx, false, out);
}

} // namespace lesh::runtime
