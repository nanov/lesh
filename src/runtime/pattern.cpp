#include "runtime/pattern.h"

#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "runtime/zpattern.h"
#include "runtime/zsh_options.h"

#include "substrate/numeric.h"

#include "substrate/grapheme.h"
#include "substrate/shell_name.h"
#include "substrate/unicode_ctype.h"

#include "leshtl/string.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <tuple>

namespace lesh::runtime {

namespace {

// zsh's group, `(a|b)`, in a pattern: see match_groups below. Reached only
// where a matcher meets an unescaped `(` it cannot take as a literal, so a
// pattern without one pays a compare on a mismatch and nothing else.
[[gnu::cold, gnu::noinline]] bool match_groups(std::string_view pattern, std::string_view text,
                                               bool period_is_special) noexcept;

// CHARACTERS, NOT BYTES (#238). `?` takes one character, a bracket expression
// matches one, and `*` and the trims stop only between two. A character is
// grapheme::character_length's - the one definition `${#x}` and `$CURSOR` use -
// read as UTF-8 whatever the locale, as everything in lesh is (#235).
//
// TWO LOOPS FOR ONE GRAMMAR, chosen once per call by is_ascii below. When the
// pattern and the subject are both pure ASCII a byte IS a character, so the byte
// matcher gives the same answer without a decode; anything else takes the
// character matcher. A trim asks once, not once per split point.
//
// Why two loops and not one template over "byte" and "character": that was tried,
// and the byte instantiation came out 25-50 instructions a call slower than the
// loop it replaced (clang 21, -O3, measured with instructions retired) - the
// extra parameter and the shared element type cost it the loop unswitching the
// old code got. So the byte half below is the pre-#238 matcher, unchanged but
// for names, and the character half follows it line for line. A grammar change
// lands in both; the PatternUtf8 tests are written to catch one that does not.

// One of POSIX's twelve character classes, for an ASCII character.
//
// Spelled out rather than delegated to <ctype.h>, because those functions read
// the process locale and this matcher must not: it is a pure function of two
// strings, and the same pattern has to mean the same thing in `case`, in a glob
// and in `${x#pat}` whichever locale the caller happens to be running under.
//
// The byte matcher calls this one directly - every byte it sees is ASCII - so
// the pure-ASCII path reads no table and tests nothing it did not test before
// #397. The character matcher calls in_class below, which answers a wider
// character from the substrate's General_Category table: `é` is [:alpha:] and
// [:lower:], `漢` [:alpha:], U+3000 [:space:]. unicode_ctype.h has the whole
// mapping. Forced inline into both: measured, that is 1% fewer instructions on
// a class-heavy match than the one shared out-of-line copy before #397.
//
// An unknown name matches NOTHING rather than being an error. POSIX leaves it
// undefined; dash matches nothing, including the bytes the construct is spelled
// with, so `[[:nosuch:]]` matches neither `a` nor `[` nor `:`.
//
// zsh's classes that depend on the shell: [:IFS:], [:IFSSPACE:] and [:WORD:].
// `pure` is what keeps the matcher fast: with a call the compiler must take for
// a write, every byte of every match reads the pattern again (## cost 23% more).
[[nodiscard, gnu::cold, gnu::noinline, gnu::pure]] bool in_shell_class(std::string_view name,
                                                                        char c) noexcept {
	const shell_state* const state = g_diagnostic_state;
	if (state == nullptr)
		return false;
	if (name == "WORD") {
		std::string_view others = "*?_-.[]~=/&;!#$%^(){}<>";
		(void)state->lookup("WORDCHARS", others);
		return (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') ||
		       others.find(c) != std::string_view::npos;
	}
	return state->ifs().find(c) != std::string_view::npos &&
	       (name == "IFS" || c == ' ' || c == '\t' || c == '\n');
}

[[gnu::always_inline]] inline bool in_ascii_class(std::string_view name, char32_t c) {
	const bool lower = c >= 'a' && c <= 'z';
	const bool upper = c >= 'A' && c <= 'Z';
	const bool digit = c >= '0' && c <= '9';
	if (name == "lower")  return lower;
	if (name == "upper")  return upper;
	if (name == "alpha")  return lower || upper;
	if (name == "digit")  return digit;
	if (name == "alnum")  return lower || upper || digit;
	if (name == "xdigit") return digit || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
	if (name == "blank")  return c == ' ' || c == '\t';
	if (name == "space")
		return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
	if (name == "cntrl")  return c < 0x20 || c == 0x7f;
	if (name == "print")  return c >= 0x20 && c < 0x7f;
	if (name == "graph")  return c > 0x20 && c < 0x7f;
	if (name == "punct")  return c > 0x20 && c < 0x7f && !(lower || upper || digit);
	// zsh's own (#347): a character of a parameter's name.
	if (name == "IDENT")  return lower || upper || digit || c == '_';
	if (name == "IFS" || name == "IFSSPACE" || name == "WORD") [[unlikely]]
		return in_shell_class(name, static_cast<char>(c));
	return false;
}

// The same for any character the character matcher reads. A byte that starts
// no character comes here packed above the codespace (read_character) and is
// in no class.
[[gnu::noinline]] bool in_wide_class(std::string_view name, char32_t c) {
	unicode::posix_class k{};
	if (c > 0x10FFFF)
		return false;
	if (name == "IDENT")
		return shell_name::holds_beyond(c);
	if (!unicode::posix_class_named(name, k))
		return false;
	return unicode::in_class(k, c);
}

bool in_class(std::string_view name, char32_t c) {
	if (c >= 0x80) [[unlikely]]
		return in_wide_class(name, c);
	return in_ascii_class(name, c);
}

// ===========================================================================
// The byte matcher: pure ASCII on both sides
// ===========================================================================

// One element of a bracket expression, which is not always one character.
//
// POSIX admits three bracketed forms inside the brackets - `[:class:]`,
// `[.symbol.]` and `[=equivalent=]` - and they do not behave alike: a class is a
// SET and so can never bound a range, while the other two name a single
// character and can. Reading an element is therefore its own step, and the range
// lookahead runs on what it produced rather than on raw bytes: `[[.0.]-[.2.]]`
// is the range `0` to `2` written the long way, and stepping over the endpoints
// a character at a time cannot see that.
struct byte_element {
	bool well_formed = true;
	bool is_class = false;  // a set, so not a range endpoint
	bool matched = false;   // is_class only: the class holds the subject byte
	char value = 0;         // otherwise: the one character it denotes
};

// Reads the element at `at` and advances past it.
byte_element read_byte_element(std::string_view pattern, size_t& at, unsigned char c) {
	byte_element e;

	if (pattern[at] == '[' && at + 1 < pattern.size() &&
	    (pattern[at + 1] == ':' || pattern[at + 1] == '.' || pattern[at + 1] == '=')) {
		const char delimiter = pattern[at + 1];
		const size_t body = at + 2;
		const char closing[3] = {delimiter, ']', '\0'};
		const size_t close = pattern.find(closing, body);
		if (close == std::string_view::npos) {
			e.well_formed = false;  // `[[:` that never closes: the '[' opens nothing
			return e;
		}
		const std::string_view name = pattern.substr(body, close - body);
		if (delimiter == ':') {
			e.is_class = true;
			e.matched = in_ascii_class(name, c);
		} else if (name.size() == 1) {
			// A collating symbol and an equivalence class both name exactly one
			// character in the C locale, and in the C locale a character is
			// equivalent to itself and nothing else.
			e.value = name[0];
		} else {
			e.well_formed = false;  // no multi-character collating element in C
			return e;
		}
		at = close + 2;
		return e;
	}

	// A backslash escapes the next byte, including a `]` that would otherwise
	// close the expression. POSIX leaves a backslash inside brackets to the
	// locale, but the SHELL has already put this one there deliberately: quoting
	// a metacharacter is translated into `\` on its way to the matcher, so
	// `["*"]` has to be the set holding an asterisk rather than the set holding a
	// backslash as well.
	if (pattern[at] == '\\' && at + 1 < pattern.size())
		++at;
	e.value = pattern[at];
	++at;
	return e;
}

// A bracket that did not close, the one opening at `at`: a literal `[` - except
// for zsh's `[]` and `[!]` (#510), where a `]` right after the `[` or the `!` with
// no other one after it does close the set. That holds nothing or, negated, every
// character. Answers for match_byte_bracket and match_char_bracket.
[[gnu::cold, gnu::noinline]] bool unclosed_bracket(std::string_view pattern, size_t& at,
                                                   bool negated, bool& well_formed) noexcept {
	const size_t close = at + 1 + (negated ? 1 : 0);
	well_formed = zsh_opt::shell_flags != nullptr &&
	              (*zsh_opt::shell_flags & zsh_opt::flag(zsh_opt::opt::zshexpansion)) != 0 &&
	              pattern.substr(close, 1) == "]";
	for (size_t i = close + 1; well_formed && i < pattern.size(); ++i) {
		if (pattern[i] == '\\')
			++i;
		else if (pattern[i] == ']')
			well_formed = false;
	}
	if (well_formed)
		at = close + 1;
	return well_formed && negated;
}

// Matches a bracket expression starting at pattern[0] == '['.
//
// Returns whether it matched, and advances `pattern_at` past the closing ']'.
// An unterminated '[' is a literal '[' - POSIX's rule, and the reason this
// returns a separate "well formed" flag rather than just failing.
//
// Out of line on purpose: inlined into match_bytes' loop it crowds the loop's
// registers, and every `?` and `*` pays for the bracket nobody wrote (measured).
[[gnu::noinline]] bool match_byte_bracket(std::string_view pattern, size_t& pattern_at, char c,
                                          bool& well_formed) {
	const unsigned char subject = static_cast<unsigned char>(c);
	size_t at = pattern_at + 1;
	bool negated = false;
	if (at < pattern.size() && (pattern[at] == '!' || pattern[at] == '^')) {
		negated = true;
		++at;
	}

	bool matched = false;
	bool first = true;
	for (;;) {
		if (at >= pattern.size())
			return unclosed_bracket(pattern, pattern_at, negated, well_formed);
		// A ']' immediately after '[' or '[!' is a literal ']', not the terminator.
		if (pattern[at] == ']' && !first)
			break;
		first = false;

		const byte_element low = read_byte_element(pattern, at, subject);
		if (!low.well_formed)
			return unclosed_bracket(pattern, pattern_at, negated, well_formed);
		if (low.is_class) {
			// A class is a set, so it never bounds a range: a `-` after one is an
			// ordinary character, which is the reading POSIX's "undefined" leaves
			// open and the only one that does not need a second kind of endpoint.
			matched = matched || low.matched;
			continue;
		}

		// `a-z`. A `-` immediately before the closing `]` is an ordinary character
		// instead - `[a-]` is the two-character set - which is what the second half
		// of this lookahead is for.
		if (at + 1 < pattern.size() && pattern[at] == '-' && pattern[at + 1] != ']') {
			size_t after = at + 1;
			const byte_element high = read_byte_element(pattern, after, subject);
			if (!high.well_formed || high.is_class)
				return unclosed_bracket(pattern, pattern_at, negated, well_formed);
			at = after;
			if (c >= low.value && c <= high.value)
				matched = true;
			continue;
		}
		if (c == low.value)
			matched = true;
	}

	well_formed = true;
	pattern_at = at + 1;  // past the ']'
	return negated ? !matched : matched;
}

// The bytes that are not themselves in a pattern, so an ordinary one costs one
// test in the loop below.
constexpr std::array<bool, 256> kSpecialByte = [] {
	std::array<bool, 256> special{};
	for (const char c : {'*', '?', '[', '(', '\\'})
		special[static_cast<unsigned char>(c)] = true;
	return special;
}();

// Iterative backtracking match. Recursion on `*` would be O(2^n) on pathological
// patterns and can blow the stack on input a user can type; this remembers the
// last `*` and resumes there instead, which is linear in practice.
[[gnu::always_inline]] inline bool match_bytes(std::string_view pattern, std::string_view text,
                                              bool period_is_special, bool* grouped = nullptr) {
	size_t p = 0, t = 0;
	size_t star_p = std::string_view::npos, star_t = 0;

	// A leading period must be matched explicitly, never by a wildcard.
	if (period_is_special && !text.empty() && text[0] == '.') {
		if (pattern.empty() || (pattern[0] != '.' && pattern[0] != '\\'))
			return false;
	}

	while (t < text.size()) {
		if (p < pattern.size()) {
			const char pc = pattern[p];

			if (!kSpecialByte[static_cast<unsigned char>(pc)]) {
				if (pc == text[t]) {
					++p;
					++t;
					continue;
				}
			} else if (pc == '*') {
				if (p + 1 == pattern.size())
					return true;  // the last one takes the rest
				star_p = p++;
				star_t = t;
				continue;
			} else if (pc == '?') {
				++p;
				++t;
				continue;
			} else if (pc == '[') {
				size_t next = p;
				bool well_formed = true;
				const bool ok = match_byte_bracket(pattern, next, text[t], well_formed);
				if (!well_formed) {
					if (text[t] == '[') {  // literal '['
						++p;
						++t;
						continue;
					}
				} else if (ok) {
					p = next;
					++t;
					continue;
				}
			} else if (pc == '(') {
				if (grouped != nullptr)
					*grouped = true;
				return match_groups(pattern, text, period_is_special);
			} else if (p + 1 < pattern.size()) {  // a backslash
				if (pattern[p + 1] == text[t]) {
					p += 2;
					++t;
					continue;
				}
			} else if (text[t] == '\\') {
				++p;
				++t;
				continue;
			}
		}

		// No match at this position: back up to the last '*' and let it swallow one
		// more character.
		if (star_p != std::string_view::npos) {
			p = star_p + 1;
			t = ++star_t;
			continue;
		}
		return false;
	}

	// Trailing '*'s can match the empty string.
	while (p < pattern.size() && pattern[p] == '*')
		++p;
	if (p < pattern.size() && pattern[p] == '(') [[unlikely]] {
		if (grouped != nullptr)
			*grouped = true;
		return match_groups(pattern, text, period_is_special);
	}
	return p == pattern.size();
}

// ===========================================================================
// The character matcher: the same grammar, a character at a time
// ===========================================================================

// What one character IS, for comparison: its code point when it has one, and
// otherwise its bytes, packed above the codespace with their count so an invalid
// byte matches only itself and never a code point. Two characters are the same
// exactly when their bytes are.
struct character {
	char32_t value;
	size_t length;
};

character read_character(std::string_view s, size_t at) {
	const unsigned char lead = static_cast<unsigned char>(s[at]);
	if (lead < 0x80)
		return {lead, 1};
	const grapheme::decoded d = grapheme::decode(s, at);
	if (d.valid)
		return {d.cp, d.length};
	// An invalid byte, or an unfinished sequence that runs to the end.
	const size_t length = grapheme::character_length(s, at);
	char32_t packed = static_cast<char32_t>(length) << 24;
	for (size_t i = 0; i < length; ++i)
		packed |= static_cast<char32_t>(static_cast<unsigned char>(s[at + i])) << (16 - 8 * i);
	return {packed, length};
}

struct char_element {
	bool well_formed = true;
	bool is_class = false;
	bool matched = false;
	char32_t value = 0;
};

// read_byte_element, reading the member - and the name inside `[.x.]` and
// `[=x=]` - as one character: `[[.é.]]` is a collating symbol, not two bytes of
// one, and `[\é]` escapes all of `é`.
char_element read_char_element(std::string_view pattern, size_t& at, char32_t c) {
	char_element e;

	if (pattern[at] == '[' && at + 1 < pattern.size() &&
	    (pattern[at + 1] == ':' || pattern[at + 1] == '.' || pattern[at + 1] == '=')) {
		const char delimiter = pattern[at + 1];
		const size_t body = at + 2;
		const char closing[3] = {delimiter, ']', '\0'};
		const size_t close = pattern.find(closing, body);
		if (close == std::string_view::npos) {
			e.well_formed = false;
			return e;
		}
		const std::string_view name = pattern.substr(body, close - body);
		if (delimiter == ':') {
			e.is_class = true;
			e.matched = in_class(name, c);
		} else if (!name.empty() && read_character(name, 0).length == name.size()) {
			e.value = read_character(name, 0).value;
		} else {
			e.well_formed = false;
			return e;
		}
		at = close + 2;
		return e;
	}

	if (pattern[at] == '\\' && at + 1 < pattern.size())
		++at;
	const character member = read_character(pattern, at);
	e.value = member.value;
	at += member.length;
	return e;
}

// match_byte_bracket over characters. A range compares CODE POINTS: `[à-ÿ]`
// holds `é`, as it does in zsh and bash under a UTF-8 locale. An invalid byte's
// value lies above the codespace, so it falls in a range only between two
// invalid bytes.
bool match_char_bracket(std::string_view pattern, size_t& pattern_at, char32_t c,
                        bool& well_formed) {
	size_t at = pattern_at + 1;
	bool negated = false;
	if (at < pattern.size() && (pattern[at] == '!' || pattern[at] == '^')) {
		negated = true;
		++at;
	}

	bool matched = false;
	bool first = true;
	for (;;) {
		if (at >= pattern.size())
			return unclosed_bracket(pattern, pattern_at, negated, well_formed);
		if (pattern[at] == ']' && !first)
			break;
		first = false;

		const char_element low = read_char_element(pattern, at, c);
		if (!low.well_formed)
			return unclosed_bracket(pattern, pattern_at, negated, well_formed);
		if (low.is_class) {
			matched = matched || low.matched;
			continue;
		}
		if (at + 1 < pattern.size() && pattern[at] == '-' && pattern[at + 1] != ']') {
			size_t after = at + 1;
			const char_element high = read_char_element(pattern, after, c);
			if (!high.well_formed || high.is_class)
				return unclosed_bracket(pattern, pattern_at, negated, well_formed);
			at = after;
			if (c >= low.value && c <= high.value)
				matched = true;
			continue;
		}
		if (c == low.value)
			matched = true;
	}

	well_formed = true;
	pattern_at = at + 1;
	return negated ? !matched : matched;
}

// match_bytes a character at a time, against text[0, end).
//
// `end` rather than a shorter view, because a character is judged against the
// whole value: a trim that cut the view at a boundary would make the bytes before
// the cut "the end of the input", and two invalid bytes there an unfinished
// sequence - one character where the value has two.
bool match_characters(std::string_view pattern, std::string_view text, size_t end,
                      bool period_is_special) {
	size_t p = 0, t = 0;
	size_t star_p = std::string_view::npos, star_t = 0;

	if (period_is_special && end != 0 && text[0] == '.') {
		if (pattern.empty() || (pattern[0] != '.' && pattern[0] != '\\'))
			return false;
	}

	while (t < end) {
		const character tc = read_character(text, t);
		if (p < pattern.size()) {
			const char pc = pattern[p];

			if (pc == '\\' && p + 1 < pattern.size()) {
				const character escaped = read_character(pattern, p + 1);
				if (escaped.value == tc.value) {
					p += 1 + escaped.length;
					t += tc.length;
					continue;
				}
			} else if (pc == '?') {
				++p;
				t += tc.length;
				continue;
			} else if (pc == '[') {
				size_t next = p;
				bool well_formed = true;
				const bool ok = match_char_bracket(pattern, next, tc.value, well_formed);
				if (!well_formed) {
					if (tc.value == '[') {
						++p;
						++t;
						continue;
					}
				} else if (ok) {
					p = next;
					t += tc.length;
					continue;
				}
			} else if (pc == '*') {
				star_p = p++;
				star_t = t;
				continue;
			} else if (pc == '(') {
				// Cut here, a group being rare: it shows in bytes that are no character.
				return match_groups(pattern, text.substr(0, end), period_is_special);
			} else {
				const character literal = read_character(pattern, p);
				if (literal.value == tc.value) {
					p += literal.length;
					t += tc.length;
					continue;
				}
			}
		}

		if (star_p != std::string_view::npos) {
			p = star_p + 1;
			star_t += read_character(text, star_t).length;
			t = star_t;
			continue;
		}
		return false;
	}

	while (p < pattern.size() && pattern[p] == '*')
		++p;
	if (p < pattern.size() && pattern[p] == '(') [[unlikely]]
		return match_groups(pattern, text.substr(0, end), period_is_special);
	return p == pattern.size();
}

// ===========================================================================

// True when no byte of `s` is above 0x7F: the fast path's whole test. Words, not
// bytes, even for a short string - two overlapping loads cover any length from 2
// to 16 - because it runs on every call, and most patterns and most names are
// shorter than the eight bytes a word loop would want before it starts paying.
bool is_ascii(std::string_view s) noexcept {
	const char* const d = s.data();
	const size_t n = s.size();
	if (n >= 8) {
		std::uint64_t a, b;
		for (size_t i = 0; i + 8 < n; i += 8) {
			__builtin_memcpy(&a, d + i, 8);
			if (a & 0x8080808080808080ull)
				return false;
		}
		__builtin_memcpy(&b, d + n - 8, 8);
		return (b & 0x8080808080808080ull) == 0;
	}
	if (n >= 4) {
		std::uint32_t a, b;
		__builtin_memcpy(&a, d, 4);
		__builtin_memcpy(&b, d + n - 4, 4);
		return ((a | b) & 0x80808080u) == 0;
	}
	unsigned char any = 0;
	for (size_t i = 0; i < n; ++i)
		any |= static_cast<unsigned char>(d[i]);
	return any < 0x80;
}

bool both_ascii(std::string_view pattern, std::string_view text) noexcept {
	return is_ascii(pattern) && is_ascii(text);
}

} // namespace

bool pattern_match(std::string_view pattern, std::string_view text,
                   bool period_is_special) noexcept {
	if (both_ascii(pattern, text))
		return match_bytes(pattern, text, period_is_special);
	return match_characters(pattern, text, text.size(), period_is_special);
}

namespace {

// The bracket expression opening at `at`, skipped: where it ends, or `at` + 1
// when it is not one (a lone `[` is a literal).
size_t past_bracket(std::string_view pattern, size_t at) noexcept {
	size_t i = at + 1;
	if (i < pattern.size() && (pattern[i] == '!' || pattern[i] == '^'))
		++i;
	if (i < pattern.size() && pattern[i] == ']')
		++i;
	for (; i < pattern.size(); ++i) {
		if (pattern[i] == '[' && i + 1 < pattern.size() && pattern[i + 1] == ':') {
			const size_t close = pattern.find(":]", i + 2);
			if (close == std::string_view::npos)
				return at + 1;
			i = close + 1;
			continue;
		}
		if (pattern[i] == ']')
			return i + 1;
	}
	return at + 1;
}

// zsh's groups, matched by trying each alternative of the first one in place
// of the group and matching what that makes, which may hold more groups. A
// group that never closes is a literal `(`, as an unclosed `[` is. Bounded:
// groups nested past kMaxGroupDepth are literal.
constexpr int kMaxGroupDepth = 32;

bool match_groups_at(std::string_view pattern, std::string_view text, bool period_is_special,
                     int depth) noexcept {
	size_t open = std::string_view::npos;
	for (size_t i = 0; i < pattern.size(); ++i) {
		if (pattern[i] == '\\') {
			++i;
		} else if (pattern[i] == '[') {
			i = past_bracket(pattern, i) - 1;
		} else if (pattern[i] == '(') {
			open = i;
			break;
		}
	}
	size_t close = std::string_view::npos;
	int nesting = 0;
	for (size_t i = open == std::string_view::npos ? pattern.size() : open; i < pattern.size(); ++i) {
		if (pattern[i] == '\\') {
			++i;
		} else if (pattern[i] == '[') {
			i = past_bracket(pattern, i) - 1;
		} else if (pattern[i] == '(') {
			++nesting;
		} else if (pattern[i] == ')' && --nesting == 0) {
			close = i;
			break;
		}
	}
	if (open == std::string_view::npos)
		return pattern_match(pattern, text, period_is_special);
	if (close == std::string_view::npos || depth >= kMaxGroupDepth) {
		// No group: a `(` that never closes is literal, escaped so the matcher
		// takes it as one.
		tl::string literal;
		for (size_t i = 0; i < pattern.size(); ++i) {
			if (pattern[i] == '\\' && i + 1 < pattern.size())
				literal += pattern[i++];
			else if (pattern[i] == '(')
				literal += '\\';
			literal += pattern[i];
		}
		return literal == pattern ? false : pattern_match(literal, text, period_is_special);
	}
	const std::string_view before = pattern.substr(0, open);
	const std::string_view after = pattern.substr(close + 1);
	size_t from = open + 1;
	nesting = 0;
	tl::string candidate;
	for (size_t i = open + 1; i <= close; ++i) {
		const char c = i == close ? '|' : pattern[i];
		if (c == '\\' && i + 1 < close) {
			++i;
			continue;
		}
		if (c == '[') {
			i = past_bracket(pattern, i) - 1;
			continue;
		}
		if (c == '(')
			++nesting;
		else if (c == ')')
			--nesting;
		if (c != '|' || (nesting != 0 && i != close))
			continue;
		candidate.assign(before);
		candidate.append(pattern.substr(from, i - from));
		candidate.append(after);
		if (match_groups_at(candidate, text, period_is_special, depth + 1))
			return true;
		from = i + 1;
	}
	return false;
}

bool match_groups(std::string_view pattern, std::string_view text,
                  bool period_is_special) noexcept {
	// Under shglob a `(` can only come from a value, and is itself.
	const bool none = zsh_opt::shell_flags != nullptr &&
	                  (*zsh_opt::shell_flags & zsh_opt::flag(zsh_opt::opt::shglob)) != 0;
	return match_groups_at(pattern, text, period_is_special, none ? kMaxGroupDepth : 0);
}

} // namespace

prepared_pattern prepare_pattern(std::string_view pattern, uint8_t dialect) noexcept {
	prepared_pattern p{pattern, is_ascii(pattern)};
	if (dialect != 0 && needs_extended(pattern, dialect)) [[unlikely]] {
		p.extended = true;
		p.dialect = dialect;
	}
	return p;
}

bool pattern_match(const prepared_pattern& pattern, std::string_view text,
                   bool period_is_special) noexcept {
	if (pattern.extended) [[unlikely]] {
		const extended_pattern* e = extended_cached(pattern.text, pattern.dialect);
		return e != nullptr && e->match(text, 0, text.size(), period_is_special, nullptr);
	}
	if (pattern.ascii && is_ascii(text))
		return match_bytes(pattern.text, text, period_is_special);
	return match_characters(pattern.text, text, text.size(), period_is_special);
}

namespace {

// The first unescaped `<N-M>` outside a bracket expression: where it starts and
// ends and its bounds. False when there is none.
struct numeric_range {
	size_t begin = 0;
	size_t end = 0;
	uint64_t low = 0;
	uint64_t high = UINT64_MAX;
};

bool find_numeric_range(std::string_view pattern, numeric_range& out) noexcept {
	for (size_t i = 0; i < pattern.size(); ++i) {
		const char c = pattern[i];
		if (c == '\\') {
			++i;
			continue;
		}
		if (c == '[') {
			const size_t close = pattern.find(']', i + 2);
			if (close != std::string_view::npos)
				i = close;
			continue;
		}
		if (c != '<')
			continue;
		const uint64_t limit = static_cast<uint64_t>(
			lesh::policy_for(lesh::numeric_site::numeric_range_bound).high);
		size_t p = i + 1;
		const lesh::digit_run low = lesh::scan_digits(pattern.substr(p), 10, limit);
		p += low.consumed;
		if (p >= pattern.size() || pattern[p] != '-')
			continue;
		++p;
		const lesh::digit_run high = lesh::scan_digits(pattern.substr(p), 10, limit);
		p += high.consumed;
		if (p >= pattern.size() || pattern[p] != '>')
			continue;
		out = {i, p + 1, low.value, high.consumed != 0 ? high.value : UINT64_MAX};
		return true;
	}
	return false;
}

} // namespace

bool numeric_range_in(std::string_view pattern) noexcept {
	numeric_range r;
	return find_numeric_range(pattern, r);
}

// Split at the first range: the text before the run of digits must match the
// pattern before the range, the run must lie in it, and the rest must match the
// rest - recursively, for a second range. Cold: tried at every split point.
bool pattern_match_numeric(std::string_view pattern, std::string_view text) noexcept {
	numeric_range r;
	if (!find_numeric_range(pattern, r))
		return pattern_match(pattern, text);
	const std::string_view before = pattern.substr(0, r.begin);
	const std::string_view after = pattern.substr(r.end);
	for (size_t start = 0; start < text.size(); ++start) {
		if (text[start] < '0' || text[start] > '9')
			continue;
		if (!pattern_match(before, text.substr(0, start)))
			continue;
		// Each prefix of the run is a candidate, shortest first: `<1-5>3` on
		// `13` takes the `1`.
		const uint64_t limit = static_cast<uint64_t>(
			lesh::policy_for(lesh::numeric_site::numeric_range_bound).high);
		const size_t run = lesh::scan_digits(text.substr(start), 10, limit).consumed;
		for (size_t length = 1; length <= run; ++length) {
			const uint64_t value = lesh::scan_digits(text.substr(start, length), 10, limit).value;
			if (value >= r.low && value <= r.high &&
			    pattern_match_numeric(after, text.substr(start + length)))
				return true;
		}
	}
	return false;
}

bool has_pattern_characters(std::string_view text) noexcept {
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] == '\\') {
			++i;  // escaped: not a metacharacter
			continue;
		}
		if (text[i] == '*' || text[i] == '?' || text[i] == '[')
			return true;
	}
	return false;
}

namespace {
constexpr auto kGlobClasses = [] {
	struct table {
		uint8_t at[256] = {};
	} t;
	t.at[static_cast<uint8_t>('*')] = 1;
	t.at[static_cast<uint8_t>('?')] = 1;
	t.at[static_cast<uint8_t>('[')] = 1;
	t.at[static_cast<uint8_t>('(')] = 2;
	t.at[static_cast<uint8_t>('<')] = 2;
	t.at[static_cast<uint8_t>('^')] = 4;
	t.at[static_cast<uint8_t>('~')] = 4;
	t.at[static_cast<uint8_t>('#')] = 4;
	t.at[static_cast<uint8_t>('\\')] = 128;
	return t;
}();
} // namespace

bool has_pattern_characters(std::string_view text, uint8_t mask) noexcept {
	for (size_t i = 0; i < text.size(); ++i) {
		const uint8_t c = kGlobClasses.at[static_cast<uint8_t>(text[i])];
		if (c == 128) {
			++i;  // escaped: not a metacharacter
			continue;
		}
		if ((c & mask) != 0)
			return true;
	}
	return false;
}

bool is_pattern(std::string_view word) noexcept {
	size_t last_close = std::string_view::npos;
	bool looked_for_close = false;

	for (size_t i = 0; i < word.size(); ++i) {
		if (word[i] == '\\') {
			++i;  // escaped: not a metacharacter
			continue;
		}
		if (word[i] == '*' || word[i] == '?')
			return true;
		// A `]` is never a metacharacter on its own, so it is not tested for here
		// at all - only reached as the terminator of a `[` found below.
		if (word[i] != '[')
			continue;

		// Located once, on the first `[` and never for a word without one, so the
		// overwhelming majority of words still cost exactly the loop above. It is
		// also what keeps `[[[[[[...` linear: with no `]` anywhere to the right,
		// no bracket can close, and none of them is scanned to the end of the word
		// to find that out one at a time.
		if (!looked_for_close) {
			for (size_t j = 0; j < word.size(); ++j) {
				if (word[j] == '\\')
					++j;
				else if (word[j] == ']')
					last_close = j;
			}
			looked_for_close = true;
		}
		if (last_close == std::string_view::npos || i >= last_close)
			continue;

		// Asked of the MATCHER rather than decided here. "Does this bracket close"
		// is a question about bracket grammar - `[]a]` holds a literal `]`, and the
		// `]` inside `[[:alpha:]]` terminates the class rather than the expression -
		// and a second opinion about that grammar is exactly what #23 exists to
		// prevent. The subject cannot change the answer: the bracket reads it only
		// to decide whether the expression MATCHED. The character reading, because
		// that is the grammar a non-ASCII word is matched with - `[[.é.]]` closes -
		// and on ASCII the two read identically.
		//
		// Every `[` is tried, not just the first, because the matcher re-reads from
		// the byte after one that opened nothing: `[[:alpha:]` is a literal `[`
		// followed by a character class, and so is a pattern after all.
		size_t past = i;
		bool well_formed = true;
		std::ignore = match_char_bracket(word, past, 0, well_formed);
		if (well_formed)
			return true;
	}
	return false;
}

size_t remove_pattern_escapes(std::string_view pattern, char* out) noexcept {
	size_t written = 0;
	for (size_t i = 0; i < pattern.size(); ++i) {
		// The escaped byte is kept and the backslash is not - and a backslash with
		// nothing after it is kept, exactly as match_bytes reads it: that branch
		// tests `p + 1 < pattern.size()` too, so a trailing one compares as data.
		// An escaped multibyte character loses only its backslash: the bytes after
		// its first are copied by the iterations that follow.
		if (pattern[i] == '\\' && i + 1 < pattern.size())
			++i;
		out[written++] = pattern[i];
	}
	return written;
}

bool pattern_match_dialect(std::string_view pattern, std::string_view text, bool period_is_special,
                           uint8_t dialect, pattern_captures* caps) noexcept {
	if (!needs_extended(pattern, dialect))
		return pattern_match(pattern, text, period_is_special);
	const extended_pattern* e = extended_cached(pattern, dialect);
	return e != nullptr && e->match(text, 0, text.size(), period_is_special, caps);
}

namespace {

// extendedglob's `x##` and `x#` as a whole pattern, x a bracket expression or one
// character: `${s%%[[:space:]]##}`. The match is the run of x at that end, where
// the engine tried every start (4 times the instructions on a short value).
// False when the pattern is another one.
bool trim_run(std::string_view pattern, std::string_view text, bool prefix, bool longest,
              size_t& out) noexcept {
	const bool some = pattern.size() > 1 && pattern[pattern.size() - 2] == '#';
	const std::string_view one = pattern.substr(0, pattern.size() - (some ? 2 : 1));
	if (one.empty())
		return false;
	const bool set = one[0] == '[';
	char32_t literal = 0;
	if (set) {
		size_t past = 0;
		bool well_formed = true;
		std::ignore = match_char_bracket(one, past, 0, well_formed);
		if (!well_formed || past != one.size())
			return false;
	} else {
		const size_t escape = one[0] == '\\' ? 1 : 0;
		if (one.size() != escape + 1 || static_cast<unsigned char>(one[escape]) >= 0x80 ||
		    (escape == 0 && is_pattern_syntax(one[0])))
			return false;
		literal = static_cast<unsigned char>(one[escape]);
	}
	const bool ascii = is_ascii(text);
	const size_t least = some ? 1 : 0;
	size_t length = 0;
	for (size_t count = 0; length < text.size() && (longest || count < least); ++count) {
		size_t at = length;
		if (!prefix) {
			const size_t end = text.size() - length;
			at = ascii ? end - 1 : grapheme::character_before(text, end);
		}
		const character c = read_character(text, at);
		size_t past = 0;
		bool well_formed = true;
		if (set ? !match_char_bracket(one, past, c.value, well_formed) : c.value != literal)
			break;
		length = prefix ? at + c.length : text.size() - at;
	}
	out = some && length == 0 ? no_match : length;
	return true;
}

} // namespace

// Up to so many bytes the extended engine is asked start by start, and past them
// once for every start (#503). Most values are short, and setting up the search
// would cost more than it saves on them.
constexpr size_t kTriedByStart = 64;

// The trims on the extended engine: a prefix is one pass from the start; a
// suffix tries each start, from the end inwards for the shortest and from the
// start for the longest.
size_t match_affix_dialect(std::string_view pattern, std::string_view text, bool prefix,
                           bool longest, uint8_t dialect, pattern_captures* caps) noexcept {
	if (!needs_extended(pattern, dialect))
		return prefix ? match_prefix(pattern, text, longest) : match_suffix(pattern, text, longest);
	constexpr uint8_t kOther = pattern_ksh | pattern_nocase | pattern_bash | pattern_off;
	if (size_t length = 0; (dialect & pattern_extended) != 0 && (dialect & kOther) == 0 &&
	                       pattern.back() == '#' && trim_run(pattern, text, prefix, longest, length))
		return length;
	const extended_pattern* e = extended_cached(pattern, dialect);
	if (e == nullptr)
		return no_match;
	if (prefix) {
		const size_t end = e->match_end(text, 0, text.size(), !longest);
		if (end == extended_pattern::no_end)
			return no_match;
		if (caps != nullptr && e->wants_captures())
			std::ignore = e->match(text, 0, end, false, caps);
		return end;
	}
	const bool ascii = is_ascii(text);
	size_t start = longest ? 0 : text.size();
	// How many starts are tried by themselves: the last ones of a long value are
	// often enough for the shortest suffix.
	size_t tries = text.size() <= kTriedByStart || !e->searches() ? extended_pattern::no_end
	               : longest                                      ? 0
	                                                              : kTriedByStart;
	for (;; --tries) {
		if (tries == 0) {
			using taking = extended_pattern::taking;
			const auto found = longest ? e->search(text, 0, text.size(), taking::to_end)
			                           : e->search(text, 0, start, taking::to_end_last);
			if (found.begin == extended_pattern::no_end)
				return no_match;
			if (caps != nullptr && e->wants_captures())
				std::ignore = e->match(text, found.begin, text.size(), false, caps);
			return text.size() - found.begin;
		}
		if (e->match(text, start, text.size(), false, caps))
			return text.size() - start;
		if (longest) {
			if (start == text.size())
				return no_match;
			start += ascii ? 1 : grapheme::character_length(text, start);
		} else {
			if (start == 0)
				return no_match;
			start = ascii ? start - 1 : grapheme::character_before(text, start);
		}
	}
}

namespace {

// The patterns trims are written with: text, or text with a `*` before or after
// it. They are searched for, where the loops below match the whole pattern at
// every split point - for a text that is not there, the square of the value's
// length (#334). ASCII only, whose bytes are characters wherever they stand.
struct plain_affix {
	bool star_before = false;
	bool star_after = false;
	std::string_view body;
	char bytes[64];  // written before it is read

	[[nodiscard]] bool read(std::string_view pattern) noexcept {
		if (!pattern.empty() && pattern.front() == '*') {
			star_before = true;
			pattern.remove_prefix(1);
		}
		size_t i = 0;
		while (i < pattern.size() && plain(pattern[i]))
			++i;
		body = pattern.substr(0, i);
		if (i == pattern.size())
			return true;
		if (pattern[i] == '\\') {
			if (pattern.size() > sizeof bytes)
				return false;
			size_t n = i;
			std::memcpy(bytes, pattern.data(), i);
			for (; i < pattern.size() && pattern[i] != '*'; ++i) {
				if (pattern[i] == '\\') {
					if (++i == pattern.size() || static_cast<unsigned char>(pattern[i]) >= 0x80)
						return false;
				} else if (!plain(pattern[i])) {
					return false;
				}
				bytes[n++] = pattern[i];
			}
			body = {bytes, n};
			if (i == pattern.size())
				return true;
		}
		star_after = true;
		return pattern[i] == '*' && i + 1 == pattern.size() && !body.empty();
	}
	static bool plain(char c) noexcept {
		const auto byte = static_cast<unsigned char>(c);
		return byte < 0x80 && !kSpecialByte[byte];
	}
};

} // namespace

// The groups the extended engine reads in a pattern this file's matcher reads:
// under shglob a `(` is itself.
static uint8_t group_dialect() noexcept {
	return zsh_opt::shell_flags != nullptr &&
	               (*zsh_opt::shell_flags & zsh_opt::flag(zsh_opt::opt::shglob)) != 0
	           ? 0
	           : pattern_groups;
}

// Of a pattern with a group or a repeat zsh takes the match it finds first, not
// the longest one (#347).
size_t first_end(std::string_view pattern, std::string_view text, size_t at, size_t longest,
                 uint8_t dialect) noexcept {
	dialect |= group_dialect();
	if (!needs_extended(pattern, dialect))
		return longest;
	const extended_pattern* const e = extended_cached(pattern, dialect);
	const size_t end =
		e == nullptr ? extended_pattern::no_end : e->match_end(text, at, text.size(), false);
	return end == extended_pattern::no_end ? longest : end;
}

// ===========================================================================
// Searching (#240)
// ===========================================================================

bool is_ascii_text(std::string_view text) noexcept {
	return is_ascii(text);
}

namespace {

// True when every character of `s` is a well-formed sequence - the condition
// under which a byte search for it can only land on character boundaries.
bool is_valid_utf8(std::string_view s) noexcept {
	for (size_t i = 0; i < s.size();) {
		if (static_cast<unsigned char>(s[i]) < 0x80) {
			++i;
			continue;
		}
		const grapheme::decoded d = grapheme::decode(s, i);
		if (!d.valid)
			return false;
		i += d.length;
	}
	return true;
}

// How many characters every match of a `*`-free pattern spans, or no_match when
// it has a `*`. Reads the grammar match_characters reads: an escape is the one
// character after it, a bracket that closes is one, and one that does not is a
// literal `[`.
size_t fixed_characters(std::string_view pattern) noexcept {
	size_t count = 0;
	for (size_t i = 0; i < pattern.size(); ++count) {
		const char c = pattern[i];
		if (c == '*')
			return no_match;
		if (c == '\\' && i + 1 < pattern.size()) {
			i += 1 + grapheme::character_length(pattern, i + 1);
		} else if (c == '[') {
			size_t past = i;
			bool well_formed = true;
			std::ignore = match_char_bracket(pattern, past, 0, well_formed);
			i = well_formed ? past : i + 1;
		} else {
			i += grapheme::character_length(pattern, i);
		}
	}
	return count;
}

// --- the one-pass search (#273 B-19) -----------------------------------------
//
// The longest match at a position used to try every length, longest first, each
// a match of its own: O(n) tries of O(n) each, at each of O(n) positions. On a
// value with no match at all - `${x//a*b/c}` over 10,000 a's - that was over a
// minute where bash takes milliseconds.
//
// Now one pass reads the text once from the start position, carrying the SET of
// pattern positions still alive - a Thompson simulation of the glob, whose only
// loop is `*` - and the last length at which the set held the end is the
// longest match. Up to 63 elements, so a set is one word; a longer pattern takes
// the old path, which is still correct.
//
// And one failed start can end the whole search. Call the elements before the
// first `*` the HEAD: it has no `*`, so it spans a fixed number of characters,
// and a later start puts the `*` at a later position. If the set reached the
// `*` and the rest of the text still held no match, the tail matches no span
// starting there or anywhere after it - so no later start can match either.

struct search_token {
	enum class kind : uint8_t { literal, any, bracket, star };
	kind what = kind::literal;
	char32_t value = 0;   // a literal's character
	size_t at = 0;        // a bracket's `[` in the pattern
};

inline constexpr size_t kMaxSearchTokens = 63;

struct token_program {
	search_token tokens[kMaxSearchTokens];
	size_t count = 0;
	uint64_t stars = 0;      // bit j set: element j is a `*`
	uint64_t head = 0;       // the first `*`'s bit, or 0 when there is none
};

// The grammar match_characters reads, one element at a time. False when the
// pattern has more elements than a word has bits.
bool compile_search(std::string_view pattern, token_program& prog) noexcept {
	for (size_t i = 0; i < pattern.size(); ++prog.count) {
		if (prog.count == kMaxSearchTokens)
			return false;
		search_token& t = prog.tokens[prog.count];
		const char c = pattern[i];
		if (c == '*') {
			t.what = search_token::kind::star;
			prog.stars |= uint64_t{1} << prog.count;
			if (prog.head == 0)
				prog.head = uint64_t{1} << prog.count;
			++i;
		} else if (c == '?') {
			t.what = search_token::kind::any;
			++i;
		} else if (c == '\\' && i + 1 < pattern.size()) {
			const character escaped = read_character(pattern, i + 1);
			t.value = escaped.value;
			i += 1 + escaped.length;
		} else if (c == '[') {
			size_t past = i;
			bool well_formed = true;
			std::ignore = match_char_bracket(pattern, past, 0, well_formed);
			if (well_formed) {
				t.what = search_token::kind::bracket;
				t.at = i;
				i = past;
			} else {
				t.value = '[';   // an unclosed bracket is a literal `[`
				++i;
			}
		} else {
			const character literal = read_character(pattern, i);
			t.value = literal.value;
			i += literal.length;
		}
	}
	return true;
}

// Every position a `*` can step over without reading anything.
uint64_t through_stars(uint64_t set, uint64_t stars) noexcept {
	for (;;) {
		const uint64_t more = set | ((set & stars) << 1);
		if (more == set)
			return set;
		set = more;
	}
}

// The set after one more character of the text.
[[gnu::always_inline]] inline uint64_t read_on(const token_program& prog, std::string_view pattern,
                                               uint64_t set, uint64_t reading,
                                               char32_t value) noexcept {
	uint64_t next = set & prog.stars;
	for (uint64_t live = set & reading; live != 0; live &= live - 1) {
		const unsigned j = static_cast<unsigned>(__builtin_ctzll(live));
		const search_token& token = prog.tokens[j];
		bool hit = true;
		if (token.what == search_token::kind::literal) {
			hit = token.value == value;
		} else if (token.what == search_token::kind::bracket) {
			size_t past = token.at;
			bool well_formed = true;
			hit = match_char_bracket(pattern, past, value, well_formed);
		}
		if (hit)
			next |= uint64_t{1} << (j + 1);
	}
	return through_stars(next, prog.stars);
}

// The longest match at `at`, or no_match. `tail_dead` is set when no later start
// can match either - see the note above.
size_t longest_one_pass(const token_program& prog, std::string_view pattern,
                        std::string_view text, size_t at, bool text_ascii,
                        bool& tail_dead) noexcept {
	const uint64_t accept = uint64_t{1} << prog.count;
	const uint64_t reading = (accept - 1) & ~prog.stars;
	uint64_t set = through_stars(1, prog.stars);
	size_t best = (set & accept) != 0 ? 0 : no_match;
	bool reached_head = (set & prog.head) != 0;
	for (size_t t = at; t < text.size() && set != 0;) {
		character c{static_cast<unsigned char>(text[t]), 1};
		if (!text_ascii)
			c = read_character(text, t);
		set = read_on(prog, pattern, set, reading, c.value);
		t += c.length;
		if ((set & accept) != 0)
			best = t - at;
		reached_head = reached_head || (set & prog.head) != 0;
	}
	tail_dead = best == no_match && reached_head;
	return best;
}

// The end of `count` characters from `at`, or no_match when the text runs out.
size_t characters_on(std::string_view text, size_t at, size_t count, bool ascii) noexcept {
	if (ascii)
		return count <= text.size() - at ? at + count : no_match;
	for (; count > 0; --count) {
		if (at >= text.size())
			return no_match;
		at += grapheme::character_length(text, at);
	}
	return at;
}

// --- the trims ---------------------------------------------------------------
//
// A trim that matched the whole pattern at every split point took the square of
// the value's length. A pattern without a group is read in one of three ways:
//
// - text, with a `*` before or after it: plain_affix, above, a byte search.
// - a BODY without a `*`, with one before or after it, `*[0-9]` and `[!a-z]*`:
//   every match of the body has the same number of characters, so the first one
//   met from the right end is the answer, and each place costs one attempt.
// - a `*` between two others: one pass of the search above over the text, from
//   the end backwards for a suffix.

struct starred_body {
	bool star_before = false;
	bool star_after = false;
	bool single = false;        // no `*` inside
	std::string_view body;
	size_t characters = 0;      // what the body spans, when `single`
};

// False when the pattern has a `(`, which may open a group. `ascii` is the
// pattern's.
bool cut_at_stars(std::string_view pattern, bool ascii, starred_body& out) noexcept {
	while (!pattern.empty() && pattern.front() == '*') {
		out.star_before = true;
		pattern.remove_prefix(1);
	}
	size_t i = 0;
	for (; i < pattern.size() && pattern[i] != '*'; ++out.characters) {
		const char c = pattern[i];
		if (c == '(')
			return false;
		if (c == '[') {
			size_t past = i;
			bool well_formed = true;
			std::ignore = ascii ? match_byte_bracket(pattern, past, '\0', well_formed)
			                    : match_char_bracket(pattern, past, 0, well_formed);
			i = well_formed ? past : i + 1;
		} else {
			if (c == '\\' && i + 1 < pattern.size())
				++i;
			i += static_cast<unsigned char>(pattern[i]) < 0x80
			         ? 1
			         : grapheme::character_length(pattern, i);
		}
	}
	out.body = pattern.substr(0, i);
	const std::string_view rest = pattern.substr(i);
	out.star_after = !rest.empty();
	out.single = rest.find_first_not_of('*') == std::string_view::npos;
	return out.single || rest.find('(') == std::string_view::npos;
}

// Where the match of a body without a `*` that starts at `at` ends, or no_match.
template <bool Bytes>
size_t body_end(std::string_view body, std::string_view text, size_t at) noexcept {
	for (size_t p = 0; p < body.size();) {
		if (at == text.size())
			return no_match;
		character c{static_cast<unsigned char>(text[at]), 1};
		if constexpr (!Bytes)
			c = read_character(text, at);
		at += c.length;
		if (body[p] == '?') {
			++p;
			continue;
		}
		if (body[p] == '[') {
			size_t past = p;
			bool well_formed = true;
			bool ok = false;
			if constexpr (Bytes)
				ok = match_byte_bracket(body, past, static_cast<char>(c.value), well_formed);
			else
				ok = match_char_bracket(body, past, c.value, well_formed);
			if (well_formed ? !ok : c.value != '[')
				return no_match;
			p = well_formed ? past : p + 1;
			continue;
		}
		if (body[p] == '\\' && p + 1 < body.size())
			++p;
		character literal{static_cast<unsigned char>(body[p]), 1};
		if constexpr (!Bytes)
			literal = read_character(body, p);
		if (literal.value != c.value)
			return no_match;
		p += literal.length;
	}
	return at;
}

template <bool Bytes>
size_t match_body(const starred_body& b, std::string_view text, bool prefix, bool longest) noexcept {
	const auto before = [&](size_t at) {
		return Bytes ? at - 1 : grapheme::character_before(text, at);
	};
	const bool open_end = prefix ? b.star_after : b.star_before;  // may go on to the far end
	const bool anchored = prefix ? !b.star_before : !b.star_after;
	const auto answer = [&](size_t start, size_t end) {
		return open_end && longest ? text.size() : prefix ? end : text.size() - start;
	};
	if (prefix && anchored) {
		const size_t end = body_end<Bytes>(b.body, text, 0);
		return end == no_match ? no_match : answer(0, end);
	}
	// From the start: the shortest prefix and the longest suffix. Where the match
	// goes on to the far end any hit will do.
	if (!anchored && prefix != longest) {
		for (size_t at = 0;; at += Bytes ? 1 : grapheme::character_length(text, at)) {
			const size_t end = body_end<Bytes>(b.body, text, at);
			if (end != no_match)
				return answer(at, end);
			if (at == text.size())
				return no_match;
		}
	}
	size_t at = text.size();
	for (size_t k = 0; k < b.characters; ++k) {
		if (at == 0)
			return no_match;
		at = before(at);
	}
	for (;; at = before(at)) {
		const size_t end = body_end<Bytes>(b.body, text, at);
		if (end != no_match && (!anchored || end == text.size()))
			return answer(at, end);
		if (anchored || at == 0)
			return no_match;
	}
}

size_t match_in_one_pass(token_program& prog, std::string_view pattern, std::string_view text,
                         bool prefix, bool longest, bool ascii) noexcept {
	if (!prefix) {
		std::reverse(prog.tokens, prog.tokens + prog.count);
		prog.stars = 0;
		for (size_t j = 0; j < prog.count; ++j)
			if (prog.tokens[j].what == search_token::kind::star)
				prog.stars |= uint64_t{1} << j;
	}
	const uint64_t accept = uint64_t{1} << prog.count;
	const uint64_t reading = (accept - 1) & ~prog.stars;
	uint64_t set = through_stars(1, prog.stars);
	size_t best = no_match;
	for (size_t read = 0;;) {
		if ((set & accept) != 0) {
			if (!longest)
				return read;
			if ((prog.stars & (accept >> 1)) != 0)
				return text.size();  // its last `*` takes the rest
			best = read;
		}
		if (read == text.size() || set == 0)
			return best;
		size_t at = read;
		size_t next = 0;
		if (!prefix) {
			const size_t end = text.size() - read;
			at = ascii ? end - 1 : grapheme::character_before(text, end);
			next = text.size() - at;
		}
		const character c = ascii ? character{static_cast<unsigned char>(text[at]), 1}
		                          : read_character(text, at);
		if (prefix)
			next = at + c.length;
		set = read_on(prog, pattern, set, reading, c.value);
		read = next;
	}
}

// Whether the pattern was read in one of the two ways; `out` is then the answer.
[[gnu::noinline]] bool trim_by_search(std::string_view pattern, std::string_view text, bool prefix, bool longest,
                    bool ascii, size_t& out) noexcept {
	starred_body b;
	if (!cut_at_stars(pattern, ascii, b))
		return false;
	if (b.single) {
		out = ascii ? match_body<true>(b, text, prefix, longest)
		            : match_body<false>(b, text, prefix, longest);
		return true;
	}
	token_program prog;
	if (!compile_search(pattern, prog))
		return false;
	out = match_in_one_pass(prog, pattern, text, prefix, longest, ascii);
	return true;
}

} // namespace

namespace {

// What is left, a group in a short value and a pattern of more than 63 elements,
// tries every split point - shortest wants the first hit, longest the last, and
// both must consider zero length because `*` matches empty. On ASCII every byte is
// a split point; otherwise only character boundaries are, found forwards with
// character_length and backwards with character_before, so the result never ends or
// starts inside a character.
[[gnu::cold, gnu::noinline]] size_t trim_by_trying(std::string_view pattern, std::string_view text,
                                                   bool prefix, bool longest, bool ascii) noexcept {
	// A group in a long value: the extended engine reads it once.
	if (const uint8_t groups = group_dialect();
	    text.size() > kTriedByStart && needs_extended(pattern, groups) &&
	    extended_cached(pattern, groups) != nullptr)
		return match_affix_dialect(pattern, text, prefix, longest, groups, nullptr);
	size_t length = longest ? text.size() : 0;
	for (;;) {
		const size_t cut = text.size() - length;
		// A suffix that starts on a boundary reads exactly as it does inside the
		// whole value - its end IS the value's end - so a view is safe there.
		const std::string_view part = prefix ? text : text.substr(cut);
		if (ascii ? match_bytes(pattern, part.substr(0, length), false)
		          : match_characters(pattern, part, length, false))
			return prefix && longest && pattern.find('(') != std::string_view::npos
			           ? first_end(pattern, text, 0, length)
			           : length;
		if (length == (longest ? 0 : text.size()))
			return no_match;
		if (ascii)
			length = longest ? length - 1 : length + 1;
		else if (prefix)
			length = longest ? grapheme::character_before(text, length)
			                 : length + grapheme::character_length(text, length);
		else
			length = text.size() - (longest ? cut + grapheme::character_length(text, cut)
			                                : grapheme::character_before(text, cut));
	}
}

[[gnu::noinline]] size_t trim_by_pattern(std::string_view pattern, std::string_view text,
                                         bool prefix, bool longest, bool ascii) noexcept {
	size_t length = 0;
	return trim_by_search(pattern, text, prefix, longest, ascii, length)
	           ? length
	           : trim_by_trying(pattern, text, prefix, longest, ascii);
}

// At how many split points a pattern is tried before it is searched for: two, and
// all of a short value, when it starts with neither `*` nor a group. A try that
// fails there reads a character or two, and `${x%?}` or `${x%%[0-9]*}` is done
// before a search would have been set up. Such a pattern matches no empty text.
[[gnu::always_inline]] inline size_t tries_first(std::string_view pattern,
                                                 std::string_view text) noexcept {
	if (pattern.empty() || pattern.front() == '*' || pattern.front() == '(' ||
	    !both_ascii(pattern, text))
		return 0;
	return text.size() < 16 ? text.size() + 1 : 2;
}

} // namespace

size_t match_prefix(std::string_view pattern, std::string_view text, bool longest) noexcept {
	if (plain_affix p; p.read(pattern)) {
		size_t at = 0;
		if (!p.star_before)
			at = text.starts_with(p.body) ? 0 : no_match;
		else if (!longest || p.star_after)
			at = text.find(p.body);
		else
			at = text.rfind(p.body);
		if (at == std::string_view::npos)
			return no_match;
		return p.star_after && longest ? text.size() : at + p.body.size();
	}
	const size_t tries = tries_first(pattern, text);
	for (size_t n = longest ? 0 : 1; n < tries; ++n) {
		const size_t len = longest ? text.size() - n : n;
		bool grouped = false;
		if (match_bytes(pattern, text.substr(0, len), false, &grouped))
			return grouped && longest ? first_end(pattern, text, 0, len) : len;
	}
	return tries > text.size() ? no_match
	                           : trim_by_pattern(pattern, text, true, longest,
	                                             tries != 0 || both_ascii(pattern, text));
}

size_t match_suffix(std::string_view pattern, std::string_view text, bool longest) noexcept {
	if (plain_affix p; p.read(pattern)) {
		size_t at = 0;
		if (!p.star_after)
			at = text.ends_with(p.body) ? text.size() - p.body.size() : no_match;
		else if (!longest || p.star_before)
			at = text.rfind(p.body);
		else
			at = text.find(p.body);
		if (at == std::string_view::npos)
			return no_match;
		return p.star_before && longest ? text.size() : text.size() - at;
	}
	const size_t tries = tries_first(pattern, text);
	for (size_t n = longest ? 0 : 1; n < tries; ++n) {
		const size_t len = longest ? text.size() - n : n;
		if (match_bytes(pattern, text.substr(text.size() - len), false))
			return len;
	}
	return tries > text.size() ? no_match
	                           : trim_by_pattern(pattern, text, false, longest,
	                                             tries != 0 || both_ascii(pattern, text));
}

search_pattern prepare_search(std::string_view pattern, char* scratch, uint8_t dialect) noexcept {
	search_pattern p;
	p.text = pattern;
	if (dialect != 0 && needs_extended(pattern, dialect)) [[unlikely]] {
		p.extended = true;
		p.dialect = dialect;
		p.ascii = is_ascii(pattern);
		return p;
	}
	p.ascii = is_ascii(pattern);
	p.fixed = fixed_characters(pattern);

	if (!is_pattern(pattern)) {
		std::string_view literal = pattern;
		if (pattern.find('\\') != std::string_view::npos) {
			literal = scratch != nullptr
				? std::string_view(scratch, remove_pattern_escapes(pattern, scratch))
				: std::string_view{};
			if (scratch == nullptr)
				return p;  // searched for as a pattern instead
		}
		if (p.ascii || is_valid_utf8(literal)) {
			p.literal = literal;
			p.is_literal = true;
		}
	}

	// The first character, when every match must start with that ASCII byte.
	// An ASCII byte is always a character of its own, so a hit is a boundary.
	if (!pattern.empty()) {
		char c = pattern[0];
		if (c == '\\' && pattern.size() > 1)
			c = pattern[1];
		else if (c == '*' || c == '?' || c == '[' || c == '\\')
			c = '\0';
		if (static_cast<unsigned char>(c) >= 0x80)
			c = '\0';
		p.first = c;
	}
	return p;
}

namespace {

// The match of an extended pattern starting at `at`, as a length.
size_t extended_length_at(const search_pattern& p, std::string_view text, size_t at) noexcept {
	const extended_pattern* e = extended_cached(p.text, p.dialect);
	if (e == nullptr)
		return no_match;
	const size_t end = e->match_end(text, at, text.size(), false);
	return end == extended_pattern::no_end ? no_match : end - at;
}

} // namespace

bool search_captures(const search_pattern& p, std::string_view text, size_t start, size_t end,
                     pattern_captures& caps) noexcept {
	if (!p.extended)
		return false;
	const extended_pattern* e = extended_cached(p.text, p.dialect);
	if (e == nullptr || !e->wants_captures())
		return false;
	return e->match(text, start, end, false, &caps);
}

bool matches_whole(const search_pattern& p, std::string_view text) noexcept {
	if (!p.extended)
		return pattern_match(p.text, text);
	const extended_pattern* const e = extended_cached(p.text, p.dialect);
	return e != nullptr && e->match(text);
}

size_t match_longest_at(const search_pattern& p, std::string_view text, size_t at,
                        bool text_ascii) noexcept {
	if (p.extended) [[unlikely]]
		return extended_length_at(p, text, at);
	if (p.is_literal)
		return text.substr(at).starts_with(p.literal) ? p.literal.size() : no_match;

	const bool bytes = p.ascii && text_ascii;
	const std::string_view rest = text.substr(at);
	if (p.fixed != no_match) {
		// One attempt: no `*`, so there is one length a match can have.
		const size_t end = characters_on(text, at, p.fixed, text_ascii);
		if (end == no_match)
			return no_match;
		const bool hit = bytes ? match_bytes(p.text, rest.substr(0, end - at), false)
		                       : match_characters(p.text, rest, end - at, false);
		return hit ? end - at : no_match;
	}

	if (token_program prog; compile_search(p.text, prog)) {
		bool tail_dead = false;
		return longest_one_pass(prog, p.text, text, at, text_ascii, tail_dead);
	}

	// Too long for a word of state: longest first, so the first hit is the answer.
	if (bytes) {
		for (size_t len = rest.size();; --len) {
			if (match_bytes(p.text, rest.substr(0, len), false))
				return len;
			if (len == 0)
				return no_match;
		}
	}
	for (size_t len = rest.size();;) {
		if (match_characters(p.text, rest, len, false))
			return len;
		if (len == 0)
			return no_match;
		len = grapheme::character_before(rest, len);
	}
}

match_span find_longest(const search_pattern& p, std::string_view text, size_t from,
                        bool text_ascii) noexcept {
	if (p.extended) [[unlikely]] {
		if (text.size() - from > kTriedByStart)
			if (const extended_pattern* const e = extended_cached(p.text, p.dialect);
			    e == nullptr || e->searches()) {
				if (e == nullptr)
					return {};
				const auto found = e->search(text, from, text.size(), e->long_end());
				return found.begin == extended_pattern::no_end
				           ? match_span{}
				           : match_span{found.begin, found.end - found.begin};
			}
		for (size_t at = from; at <= text.size();) {
			const size_t len = extended_length_at(p, text, at);
			if (len != no_match)
				return {at, len};
			if (at == text.size())
				break;
			at += text_ascii ? 1 : grapheme::character_length(text, at);
		}
		return {};
	}
	if (p.is_literal) {
		const size_t at = text.find(p.literal, from);
		if (at == std::string_view::npos)
			return {};
		return {at, p.literal.size()};
	}
	// Compiled once for every start, rather than once per start as
	// match_longest_at would.
	token_program prog;
	const bool one_pass = p.fixed == no_match && compile_search(p.text, prog);
	for (size_t at = from; at <= text.size();) {
		if (p.first != '\0') {
			// Straight to the next place a match could start. Every match begins
			// with this byte, so the position at the very end cannot match either.
			const void* hit = at < text.size()
				? std::memchr(text.data() + at, p.first, text.size() - at)
				: nullptr;
			if (hit == nullptr)
				return {};
			at = static_cast<size_t>(static_cast<const char*>(hit) - text.data());
		}
		bool tail_dead = false;
		const size_t len = one_pass
			? longest_one_pass(prog, p.text, text, at, text_ascii, tail_dead)
			: match_longest_at(p, text, at, text_ascii);
		if (len != no_match)
			return {at, len};
		if (tail_dead)
			return {};
		if (at == text.size())
			break;
		at += text_ascii ? 1 : grapheme::character_length(text, at);
	}
	return {};
}

size_t match_longest_suffix(const search_pattern& p, std::string_view text,
                            bool text_ascii) noexcept {
	if (p.extended) [[unlikely]]
		return match_affix_dialect(p.text, text, false, true, p.dialect, nullptr);
	if (p.is_literal)
		return text.ends_with(p.literal) ? p.literal.size() : no_match;
	if (p.fixed != no_match) {
		// The one suffix of the right length in characters.
		size_t start = text.size();
		for (size_t k = 0; k < p.fixed; ++k) {
			if (start == 0)
				return no_match;
			start = text_ascii ? start - 1 : grapheme::character_before(text, start);
		}
		const std::string_view tail = text.substr(start);
		const bool hit = p.ascii && text_ascii ? match_bytes(p.text, tail, false)
		                                       : match_characters(p.text, tail, tail.size(), false);
		return hit ? tail.size() : no_match;
	}
	return match_suffix(p.text, text, true);
}

// The extended engine's view of the grammar it shares with this one (#zpattern):
// a bracket expression and a character are read exactly as they are here.
namespace pattern_detail {

bool bracket(std::string_view pattern, size_t& at, char32_t c, bool& well_formed) noexcept {
	return match_char_bracket(pattern, at, c, well_formed);
}

char32_t read_char(std::string_view s, size_t at, size_t& length) noexcept {
	const character c = read_character(s, at);
	length = c.length;
	return c.value;
}

bool ascii(std::string_view s) noexcept {
	return is_ascii(s);
}

} // namespace pattern_detail

} // namespace lesh::runtime
