#include "runtime/pattern.h"

#include "substrate/grapheme.h"

#include <cstddef>
#include <tuple>

namespace lesh::runtime {

namespace {

// CHARACTERS, NOT BYTES (#238). `?` takes one character, a bracket expression
// matches one, and `*` and the trims stop only between two. A character is
// grapheme::character_length's - the one definition `${#x}` and `$CURSOR` use -
// read as UTF-8 whatever the locale, as everything in lesh is (#235).
//
// TWO INSTANTIATIONS OF ONE MATCHER, chosen once per call. `Utf8 == false` is the
// byte matcher exactly as it was, and is taken whenever the pattern and the
// subject are both pure ASCII - where a byte IS a character, so the answer is the
// same and the decode would be pure cost. The test is grapheme::ascii_prefix,
// eight bytes a step, once per call: a trim asks it once, not once per split.
// `Utf8 == true` is the same loop with every step a character long.

// What one character IS, for comparison: its code point when it has one, and
// otherwise its bytes, packed above the codespace with their count so an invalid
// byte matches only itself and never a code point. Two characters are the same
// exactly when their bytes are.
struct character {
	char32_t value;
	size_t length;
};

template <bool Utf8>
character read_character(std::string_view s, size_t at) {
	const unsigned char lead = static_cast<unsigned char>(s[at]);
	if constexpr (!Utf8)
		return {lead, 1};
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

// One of POSIX's twelve character classes.
//
// Spelled out rather than delegated to <ctype.h>, because those functions read
// the process locale and this matcher must not: it is a pure function of two
// strings, and the same pattern has to mean the same thing in `case`, in a glob
// and in `${x#pat}` whichever locale the caller happens to be running under. The
// C locale is the only one lesh has, so the two agree today - and this way they
// still agree the day lesh grows a locale.
//
// ASCII ONLY, for every character (#238): `é` is in no class here, though zsh
// and bash put it in [:alpha:]. That needs Unicode general categories, which the
// substrate's tables do not carry; until they do, a class answers for the whole
// character - `[![:alpha:]]` takes all of `é` - and answers "no".
//
// An unknown name matches NOTHING rather than being an error. POSIX leaves it
// undefined; dash matches nothing, including the bytes the construct is spelled
// with, so `[[:nosuch:]]` matches neither `a` nor `[` nor `:`.
bool in_class(std::string_view name, char32_t c) {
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
	return false;
}

// One element of a bracket expression, which is not always one character.
//
// POSIX admits three bracketed forms inside the brackets - `[:class:]`,
// `[.symbol.]` and `[=equivalent=]` - and they do not behave alike: a class is a
// SET and so can never bound a range, while the other two name a single
// character and can. Reading an element is therefore its own step, and the range
// lookahead runs on what it produced rather than on raw bytes: `[[.0.]-[.2.]]`
// is the range `0` to `2` written the long way, and stepping over the endpoints
// a character at a time cannot see that.
struct bracket_element {
	bool well_formed = true;
	bool is_class = false;  // a set, so not a range endpoint
	bool matched = false;   // is_class only: the class holds the subject
	char32_t value = 0;     // otherwise: the one character it denotes
};

// Reads the element at `at` and advances past it.
template <bool Utf8>
bracket_element read_element(std::string_view pattern, size_t& at, char32_t c) {
	bracket_element e;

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
			e.matched = in_class(name, c);
		} else if (!name.empty() && read_character<Utf8>(name, 0).length == name.size()) {
			// A collating symbol and an equivalence class both name exactly one
			// character in the C locale, and in the C locale a character is
			// equivalent to itself and nothing else.
			e.value = read_character<Utf8>(name, 0).value;
		} else {
			e.well_formed = false;  // no multi-character collating element in C
			return e;
		}
		at = close + 2;
		return e;
	}

	// A backslash escapes the next character, including a `]` that would
	// otherwise close the expression. POSIX leaves a backslash inside brackets to
	// the locale, but the SHELL has already put this one there deliberately:
	// quoting a metacharacter is translated into `\` on its way to the matcher, so
	// `["*"]` has to be the set holding an asterisk rather than the set holding a
	// backslash as well.
	if (pattern[at] == '\\' && at + 1 < pattern.size())
		++at;
	const character member = read_character<Utf8>(pattern, at);
	e.value = member.value;
	at += member.length;
	return e;
}

// Matches a bracket expression starting at pattern[0] == '['.
//
// Returns whether it matched, and advances `pattern_at` past the closing ']'.
// An unterminated '[' is a literal '[' - POSIX's rule, and the reason this
// returns a separate "well formed" flag rather than just failing.
//
// A range compares CODE POINTS (#238): `[à-ÿ]` holds `é`, as it does in zsh and
// bash under a UTF-8 locale. An invalid byte's value lies above the codespace,
// so it falls in a range only between two invalid bytes.
template <bool Utf8>
bool match_bracket(std::string_view pattern, size_t& pattern_at, char32_t c, bool& well_formed) {
	size_t at = pattern_at + 1;
	bool negated = false;
	if (at < pattern.size() && (pattern[at] == '!' || pattern[at] == '^')) {
		negated = true;
		++at;
	}

	bool matched = false;
	bool first = true;
	for (;;) {
		if (at >= pattern.size()) {
			well_formed = false;  // no closing ']': the '[' was literal after all
			return false;
		}
		// A ']' immediately after '[' or '[!' is a literal ']', not the terminator.
		if (pattern[at] == ']' && !first)
			break;
		first = false;

		const bracket_element low = read_element<Utf8>(pattern, at, c);
		if (!low.well_formed) {
			well_formed = false;
			return false;
		}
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
			const bracket_element high = read_element<Utf8>(pattern, after, c);
			if (!high.well_formed || high.is_class) {
				well_formed = false;
				return false;
			}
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

// Iterative backtracking match of `pattern` against text[0, end). Recursion on
// `*` would be O(2^n) on pathological patterns and can blow the stack on input a
// user can type; this remembers the last `*` and resumes there instead, which is
// linear in practice.
//
// `end` rather than a shorter view, because a character is judged against the
// whole value: a trim that cut the view at a boundary would make the bytes before
// the cut "the end of the input", and two invalid bytes there an unfinished
// sequence - one character where the value has two.
template <bool Utf8>
bool match_here(std::string_view pattern, std::string_view text, size_t end,
                bool period_is_special) {
	size_t p = 0, t = 0;
	size_t star_p = std::string_view::npos, star_t = 0;

	// A leading period must be matched explicitly, never by a wildcard.
	if (period_is_special && end != 0 && text[0] == '.') {
		if (pattern.empty() || (pattern[0] != '.' && pattern[0] != '\\'))
			return false;
	}

	while (t < end) {
		const character tc = read_character<Utf8>(text, t);
		if (p < pattern.size()) {
			const char pc = pattern[p];

			if (pc == '\\' && p + 1 < pattern.size()) {
				const character escaped = read_character<Utf8>(pattern, p + 1);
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
				const bool ok = match_bracket<Utf8>(pattern, next, tc.value, well_formed);
				if (!well_formed) {
					if (tc.value == '[') {  // literal '['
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
			} else {
				const character literal = read_character<Utf8>(pattern, p);
				if (literal.value == tc.value) {
					p += literal.length;
					t += tc.length;
					continue;
				}
			}
		}

		// No match at this position: back up to the last '*' and let it swallow one
		// more character.
		if (star_p != std::string_view::npos) {
			p = star_p + 1;
			star_t += read_character<Utf8>(text, star_t).length;
			t = star_t;
			continue;
		}
		return false;
	}

	// Trailing '*'s can match the empty string.
	while (p < pattern.size() && pattern[p] == '*')
		++p;
	return p == pattern.size();
}

// The fast-path test: true when neither string has a byte a decode could change.
bool both_ascii(std::string_view pattern, std::string_view text) noexcept {
	return grapheme::ascii_prefix(pattern) == pattern.size() &&
	       grapheme::ascii_prefix(text) == text.size();
}

} // namespace

bool pattern_match(std::string_view pattern, std::string_view text,
                   bool period_is_special) noexcept {
	if (both_ascii(pattern, text))
		return match_here<false>(pattern, text, text.size(), period_is_special);
	return match_here<true>(pattern, text, text.size(), period_is_special);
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
		// prevent. The subject cannot change the answer: match_bracket reads it
		// only to decide whether the expression MATCHED. The character-reading
		// instantiation, because that is the grammar a non-ASCII word is matched
		// with - `[[.é.]]` is one collating symbol, not two bytes of one - and on
		// ASCII the two read identically.
		//
		// Every `[` is tried, not just the first, because the matcher re-reads from
		// the byte after one that opened nothing: `[[:alpha:]` is a literal `[`
		// followed by a character class, and so is a pattern after all.
		size_t past = i;
		bool well_formed = true;
		std::ignore = match_bracket<true>(word, past, 0, well_formed);
		if (well_formed)
			return true;
	}
	return false;
}

size_t remove_pattern_escapes(std::string_view pattern, char* out) noexcept {
	size_t written = 0;
	for (size_t i = 0; i < pattern.size(); ++i) {
		// The escaped byte is kept and the backslash is not - and a backslash with
		// nothing after it is kept, exactly as match_here reads it: that branch
		// tests `p + 1 < pattern.size()` too, so a trailing one compares as data.
		// An escaped multibyte character loses only its backslash: the bytes after
		// its first are copied by the iterations that follow.
		if (pattern[i] == '\\' && i + 1 < pattern.size())
			++i;
		out[written++] = pattern[i];
	}
	return written;
}

// Both trims try every split point - shortest wants the first hit, longest the
// last, and both must consider zero length because `*` matches empty. On ASCII
// every byte is a split point; otherwise only character boundaries are, found
// forwards with character_length and backwards with character_before, so the
// result never ends or starts inside a character.

size_t match_prefix(std::string_view pattern, std::string_view text, bool longest) noexcept {
	if (both_ascii(pattern, text)) {
		for (size_t n = 0; n <= text.size(); ++n) {
			const size_t len = longest ? text.size() - n : n;
			if (match_here<false>(pattern, text, len, false))
				return len;
		}
		return no_match;
	}

	size_t len = longest ? text.size() : 0;
	for (;;) {
		if (match_here<true>(pattern, text, len, false))
			return len;
		if (longest) {
			if (len == 0)
				return no_match;
			len = grapheme::character_before(text, len);
		} else {
			if (len == text.size())
				return no_match;
			len += grapheme::character_length(text, len);
		}
	}
}

size_t match_suffix(std::string_view pattern, std::string_view text, bool longest) noexcept {
	if (both_ascii(pattern, text)) {
		for (size_t n = 0; n <= text.size(); ++n) {
			const size_t len = longest ? text.size() - n : n;
			const std::string_view tail = text.substr(text.size() - len);
			if (match_here<false>(pattern, tail, tail.size(), false))
				return len;
		}
		return no_match;
	}

	// A suffix starting on a boundary reads exactly as it does inside the whole
	// value - its end IS the value's end - so a view is safe here.
	size_t start = longest ? 0 : text.size();
	for (;;) {
		const std::string_view tail = text.substr(start);
		if (match_here<true>(pattern, tail, tail.size(), false))
			return tail.size();
		if (longest) {
			if (start == text.size())
				return no_match;
			start += grapheme::character_length(text, start);
		} else {
			if (start == 0)
				return no_match;
			start = grapheme::character_before(text, start);
		}
	}
}

} // namespace lesh::runtime
