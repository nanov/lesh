#pragma once

#include <cstdint>
#include <string_view>

namespace lesh::runtime {

struct pattern_captures;  // zpattern.h

// Shell pattern matching. See issue #23.
//
// ONE matcher, three callers: pathname expansion (globbing), `case` patterns
// (#19), and the ${x#pat} trimming family (#22). Writing it three times is how
// mksh ended up with three decoders for one encoding, so this ticket blocks the
// other two deliberately.
//
// Shell patterns are NOT regular expressions. `*` matches any string including
// empty, `?` exactly one character, `[...]` a bracket expression - and there is
// no alternation, no repetition operator, and no anchoring. Reaching for a regex
// engine here would be both slower and wrong.

// Matches `text` against `pattern` in full - shell patterns are anchored at both
// ends, so `case abc in b) ...` does NOT match.
//
// `period_is_special` implements the rule that a leading `.` in a filename must
// be matched explicitly: `*` does not match `.hidden`. It is true for pathname
// expansion and false for `case` and parameter trimming, which is why it is a
// parameter rather than baked in - the same matcher, two rules.
[[nodiscard]] bool pattern_match(std::string_view pattern, std::string_view text,
                                 bool period_is_special = false) noexcept;

// The same, read under a DIALECT of zsh's options (zpattern.h's
// pattern_dialect bits: extendedglob, kshglob, numeric ranges). Zero is the
// call above exactly; otherwise a pattern that uses the dialect's syntax goes
// to the extended engine, and `caps`, when given, receives what its (#b) and
// (#m) recorded. Out of line and cold: a caller passes its options' bits and
// pays one compare when they are zero.
[[nodiscard]] bool pattern_match_dialect(std::string_view pattern, std::string_view text,
                                         bool period_is_special, uint8_t dialect,
                                         pattern_captures* caps) noexcept;
[[nodiscard]] inline bool pattern_match(std::string_view pattern, std::string_view text,
                                        bool period_is_special, uint8_t dialect,
                                        pattern_captures* caps = nullptr) noexcept {
	if (dialect != 0) [[unlikely]]
		return pattern_match_dialect(pattern, text, period_is_special, dialect, caps);
	return pattern_match(pattern, text, period_is_special);
}

// One pattern matched against many subjects - a directory scan (#238).
//
// pattern_match takes a byte-at-a-time path when the pattern and the subject are
// both pure ASCII, and a character-at-a-time one otherwise, and asks which on
// every call. A walk over a thousand names would ask about the same pattern a
// thousand times; this asks once, and the matching is otherwise identical.
//
// `extended` when the pattern needs zsh's extended engine under the dialect it
// was prepared with: then every subject goes there, and the program compiled
// for the first is reused for the rest.
struct prepared_pattern {
	std::string_view text;
	bool ascii;
	bool extended = false;
	uint8_t dialect = 0;
};
[[nodiscard]] prepared_pattern prepare_pattern(std::string_view pattern, uint8_t dialect = 0) noexcept;
[[nodiscard]] bool pattern_match(const prepared_pattern& pattern, std::string_view text,
                                 bool period_is_special = false) noexcept;

// zsh's numeric range `<N-M>` (#347): a run of digits whose value lies in
// [N, M], either bound optional, so `<->` is any number. NOT part of
// pattern_match: POSIX has no such syntax and zsh's own sh emulation turns it
// off (shglob), so a caller that wants it asks for it: outside shglob `[[ == ]]`,
// `case`, the expansions' patterns and globs. `numeric_range_in` finds the
// first unescaped one outside a bracket expression, so a caller can skip this
// matcher when the pattern has none.
[[nodiscard]] bool numeric_range_in(std::string_view pattern) noexcept;
[[nodiscard]] bool pattern_match_numeric(std::string_view pattern, std::string_view text) noexcept;

// True when this FRAGMENT of a word contributes an unquoted metacharacter.
//
// A cheap over-approximation, and deliberately so: the expander asks it of one
// SEGMENT at a time, to decide whether the field being assembled is eligible for
// pathname expansion at all. It cannot be the final answer, because a bracket
// expression may open in one segment and close in another - `[a$x` with x=`]` is
// a live bracket expression, and a segment test strict enough to reject `[a` on
// its own would stop globbing it. Whether the assembled word is actually a
// pattern is is_pattern's question, below.
[[nodiscard]] bool has_pattern_characters(std::string_view text) noexcept;
// The same, for the classes in `mask`: 1 is `* ? [`, 2 zsh's `(` and `<`, 4
// extendedglob's `^ ~ #`.
[[nodiscard]] bool has_pattern_characters(std::string_view text, uint8_t mask) noexcept;

// True when the whole WORD is a pattern - the gate pathname expansion consults
// before it touches the filesystem.
//
// Stricter than has_pattern_characters, and a second function rather than a
// stricter version of it, because the two are asked of different text. POSIX
// 2.13.1: a `[` with no matching `]` LATER IN THE SAME WORD is an ordinary
// character, and a `]` on its own always is. So `[`, `[abc`, `a[b` and `[]` name
// themselves and must not cost a directory scan - which is what `[ $i -lt 1 ]`
// was paying, twenty microseconds an iteration, once per loop turn (#204).
//
// Answering it needs the word entire, which is why it lives here and not at the
// segment gate above. Quoting is unchanged: `"["` was already literal, having
// never set the segment flag in the first place.
[[nodiscard]] bool is_pattern(std::string_view word) noexcept;

// Every byte this matcher reads as SYNTAX rather than as data, and therefore
// every byte that has to be escaped when it arrives QUOTED. Lives here because
// the matcher is what decides it: an expander that kept its own list of them
// would be a second opinion about one grammar, which is the thing #23 exists to
// prevent.
//
// Wider than the three metacharacters, because a bracket expression has a syntax
// of its own: `]` closes it, `-` makes a range, and `!` or `^` negates it. The
// expander cannot consult POSITION to decide which of those are live - whether a
// byte lands inside brackets depends on text that may have come from a different
// segment of the word entirely - so a quoted one is escaped wherever it goes.
// That costs nothing: the matcher reads `\x` as `x` for every x, so an escape
// that turns out to be unnecessary is merely unnecessary. `case '-' in [a\-c]`
// is the two-character set, and dropping the backslash from a quoted `-` put the
// range back.
//
// And zsh's: a group's `(`, `|` and `)`, extendedglob's `#` and `~`, and a
// numeric range's `<` and `>` - a quoted one is data under every option, so
// it is escaped whatever the options are. One table lookup for the lot.
inline constexpr uint64_t kPatternSyntaxLow = [] {
	uint64_t m = 0;
	for (const char c : {'!', '#', '(', ')', '*', '-', '<', '>', '?'})
		m |= uint64_t{1} << c;
	return m;
}();
inline constexpr uint64_t kPatternSyntaxHigh = [] {
	uint64_t m = 0;
	for (const char c : {'[', '\\', ']', '^', '|', '~'})
		m |= uint64_t{1} << (c - 64);
	return m;
}();
[[nodiscard]] constexpr bool is_pattern_syntax(char c) noexcept {
	const auto u = static_cast<unsigned char>(c);
	if (u < 64)
		return ((kPatternSyntaxLow >> u) & 1u) != 0;
	return u < 128 && ((kPatternSyntaxHigh >> (u - 64)) & 1u) != 0;
}

// Copies `pattern` with its escapes removed, writing to `out` - which must have
// room for pattern.size() bytes - and returning how many bytes it wrote.
//
// This is POSIX 2.6's quote removal, which runs LAST, after pathname expansion:
// a pattern that took part in a walk still has to lose its backslashes before it
// can name a file. The inverse of the escaping above, and it lives here rather
// than in the expander because the WALK needs it too - a LITERAL component of a
// globbed word, the `a\*b` of `a\*b/*`, is extended by name instead of scanned
// for, and the name is the unescaped one. One decoder for the one encoding,
// which is what the rest of this header is about.
//
// A trailing lone backslash is KEPT, because that is what the matcher does with
// it: with no byte left to escape, it stands for itself.
[[nodiscard]] size_t remove_pattern_escapes(std::string_view pattern, char* out) noexcept;

// Longest or shortest match anchored at one end, for ${x#pat} and friends.
// Returns the number of bytes matched, or npos when nothing matched - zero is a
// legitimate result, since `*` matches the empty string.
[[nodiscard]] size_t match_prefix(std::string_view pattern, std::string_view text,
                                  bool longest) noexcept;
[[nodiscard]] size_t match_suffix(std::string_view pattern, std::string_view text,
                                  bool longest) noexcept;
// Whether `pattern` may have a match found before its longest: with a group or a
// repeat.
[[nodiscard]] inline bool may_end_early(std::string_view pattern) noexcept {
	for (const char c : pattern)
		if (c == '(' || c == '#')
			return true;
	return false;
}
// Where the match of `pattern` at `at` ends, whose longest end is `longest`:
// there, unless the pattern has a group or a repeat and the shell is zsh's (#347).
[[nodiscard]] size_t first_end(std::string_view pattern, std::string_view text, size_t at,
                               size_t longest, uint8_t dialect = 0) noexcept;
// The two trims under a dialect, as pattern_match's overload above.
[[nodiscard]] size_t match_affix_dialect(std::string_view pattern, std::string_view text,
                                         bool prefix, bool longest, uint8_t dialect,
                                         pattern_captures* caps) noexcept;
[[nodiscard]] inline size_t match_prefix(std::string_view pattern, std::string_view text,
                                         bool longest, uint8_t dialect,
                                         pattern_captures* caps = nullptr) noexcept {
	if (dialect != 0) [[unlikely]]
		return match_affix_dialect(pattern, text, true, longest, dialect, caps);
	return match_prefix(pattern, text, longest);
}
[[nodiscard]] inline size_t match_suffix(std::string_view pattern, std::string_view text,
                                         bool longest, uint8_t dialect,
                                         pattern_captures* caps = nullptr) noexcept {
	if (dialect != 0) [[unlikely]]
		return match_affix_dialect(pattern, text, false, longest, dialect, caps);
	return match_suffix(pattern, text, longest);
}

inline constexpr size_t no_match = static_cast<size_t>(-1);

// True when no byte of `text` is above 0x7F - the test that picks the byte
// matcher over the character one. Asked once per subject by a caller that
// searches the same subject many times, rather than once per attempt.
[[nodiscard]] bool is_ascii_text(std::string_view text) noexcept;

// One pattern SEARCHED FOR inside a subject, for ${x/pat/rep} (#240).
//
// A search asks "does it match here, and how far" at many positions, so what
// can be known about the pattern alone is worked out once:
//
// - A pattern with no metacharacter is LITERAL, and is found with a byte search
//   instead of a match attempt per position. Only when its bytes are valid UTF-8:
//   then a byte hit always starts and ends on character boundaries, which is the
//   rule every other caller of this matcher keeps (#238).
// - A pattern with no `*` matches a FIXED number of characters - `?`, a bracket
//   and a literal are one each - so the longest match at a position needs one
//   attempt, not one per possible length.
// - An ASCII character every match starts with lets the search skip to its
//   occurrences rather than try every position.
struct search_pattern {
	std::string_view text;     // the pattern, escapes and all
	std::string_view literal;  // when is_literal: the bytes it matches
	size_t fixed = no_match;   // characters every match spans, or no_match
	char first = '\0';         // an ASCII byte every match starts with, or '\0'
	bool ascii = false;
	bool is_literal = false;
	// The extended engine's, when the dialect's syntax is in the pattern: the
	// three searches below then go there and none of the fields above is used.
	bool extended = false;
	uint8_t dialect = 0;
};

// `scratch` holds the unescaped literal when the pattern has escapes; it needs
// pattern.size() bytes and may be null, in which case an escaped literal is
// searched for as a pattern - the same answer, more slowly.
[[nodiscard]] search_pattern prepare_search(std::string_view pattern, char* scratch,
                                            uint8_t dialect = 0) noexcept;

// What an extended search pattern's (#b) and (#m) record for the match
// text[start, end), which a search above found. False when the pattern records
// nothing; `caps` is then untouched.
bool search_captures(const search_pattern& pattern, std::string_view text, size_t start,
                     size_t end, pattern_captures& caps) noexcept;

struct match_span {
	size_t start = no_match;
	size_t length = 0;
};

// Whether the pattern matches all of `text`.
[[nodiscard]] bool matches_whole(const search_pattern& pattern, std::string_view text) noexcept;

// The LONGEST match starting exactly at `at` - of an extended pattern the one
// extended_pattern::match_end takes - which must be a character boundary,
// or no_match. `text_ascii` is is_ascii_text(text).
[[nodiscard]] size_t match_longest_at(const search_pattern& pattern, std::string_view text,
                                      size_t at, bool text_ascii) noexcept;

// The leftmost position at or after `from` where the pattern matches, and the
// longest match there. Positions run up to and including text.size(), where only
// an empty match is possible; start is no_match when there is none.
[[nodiscard]] match_span find_longest(const search_pattern& pattern, std::string_view text,
                                      size_t from, bool text_ascii) noexcept;

// The longest suffix the pattern matches - the earliest start - as a length, or
// no_match.
[[nodiscard]] size_t match_longest_suffix(const search_pattern& pattern, std::string_view text,
                                          bool text_ascii) noexcept;

} // namespace lesh::runtime
