#pragma once

#include "substrate/grapheme.h"
#include "substrate/unicode_ctype_tables.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

// What a character IS, for the shell's purposes (#397): its case pair, and
// which of POSIX's twelve character classes hold it. One answer for every
// character, read from Unicode 17's UnicodeData.txt through the generated
// tables beside this file, and NOT from libc: iswalpha and towupper answer from
// the process locale and cost dyld imports (#357), and lesh reads text as UTF-8
// whatever the locale (#235), so `[[:alpha:]]` means the same thing in `case`,
// a glob and `${x#pat}` under every LC_ALL.
//
// ASCII never reaches a table. Every function here answers a character below
// U+0080 by comparison alone, so a caller that already splits ASCII off pays
// nothing it did not pay before; one that does not pays one compare.
//
// THE CLASSES, beyond ASCII, follow General_Category the way zsh does on the
// reference machine (macOS libc, which is UnicodeData.txt in all but the
// newest letters):
//
//   alpha   L* (Lu Ll Lt Lm Lo). Not marks: `é` decomposed is `e` and a
//           U+0301 that is in no letter class. Not Nl: `Ⅳ` is a number.
//   upper   Lu.          lower   Ll.   Lt (`ǅ`) is alpha and neither.
//   alnum   alpha, and Nd: `٣` is alnum.
//   digit   0-9 only, as ISO C requires of iswdigit, and as zsh answers.
//   xdigit  0-9, a-f, A-F only.
//   space   ASCII's six, and Zs Zl Zp: NBSP, U+3000, U+2028. Not U+0085.
//   blank   space and tab only.
//   punct   P*. Not S*: `€` and `×` are graph and not punct, as in zsh.
//           ASCII keeps POSIX's definition, every graph that is not alnum.
//   print   everything but Cc Cf Cs Cn Zl Zp: letters, marks, numbers,
//           punctuation, symbols, private use and Zs.
//   graph   print without Zs.
//   cntrl   Cc and Cf: U+0085, U+200B, U+00AD.
//
// zsh on macOS differs on a handful of Cf characters (it calls U+2061 print
// and U+FEFF nothing) and on letters newer than its libc; glibc differs more
// (it makes Nd digits alpha, and S* punct). These rules are the reproducible
// core both agree on.
//
// CASE is the simple mapping, one codepoint to one, as towupper: `ß` has no
// uppercase (zsh's `${(U)x}` leaves it), `ẞ` lowercases to `ß`, `İ` to `i` and
// `ı` uppercases to `I`, and `Σ` is `σ` wherever it stands - final sigma and
// the Turkish and Lithuanian rules need a locale and context, and are not here.
namespace lesh::unicode {

[[nodiscard]] constexpr category category_of(char32_t cp) noexcept {
	return static_cast<category>(ctype_tables::CATEGORY[ctype_tables::record(cp)]);
}

[[nodiscard]] constexpr char32_t to_upper(char32_t cp) noexcept {
	if (cp < 0x80)
		return cp >= U'a' && cp <= U'z' ? cp - 32 : cp;
	return static_cast<char32_t>(static_cast<std::int32_t>(cp) +
	                             ctype_tables::UPPER_DELTA[ctype_tables::record(cp)]);
}

[[nodiscard]] constexpr char32_t to_lower(char32_t cp) noexcept {
	if (cp < 0x80)
		return cp >= U'A' && cp <= U'Z' ? cp + 32 : cp;
	return static_cast<char32_t>(static_cast<std::int32_t>(cp) +
	                             ctype_tables::LOWER_DELTA[ctype_tables::record(cp)]);
}

enum class posix_class : std::uint8_t {
	alpha, upper, lower, digit, alnum, xdigit, space, blank, punct, print, graph, cntrl,
};

// The class `name` spells - `alpha` for `[:alpha:]` - or false for a name
// POSIX does not define.
[[nodiscard]] constexpr bool posix_class_named(std::string_view name, posix_class& out) noexcept {
	constexpr std::string_view NAMES[] = {"alpha", "upper", "lower", "digit", "alnum", "xdigit",
	                                      "space", "blank", "punct", "print", "graph", "cntrl"};
	for (std::size_t i = 0; i < sizeof NAMES / sizeof NAMES[0]; ++i) {
		if (NAMES[i] == name) {
			out = static_cast<posix_class>(i);
			return true;
		}
	}
	return false;
}

namespace detail {

[[nodiscard]] constexpr bool ascii_in(posix_class k, char32_t c) noexcept {
	const bool lower = c >= 'a' && c <= 'z';
	const bool upper = c >= 'A' && c <= 'Z';
	const bool digit = c >= '0' && c <= '9';
	switch (k) {
		case posix_class::alpha:  return lower || upper;
		case posix_class::upper:  return upper;
		case posix_class::lower:  return lower;
		case posix_class::digit:  return digit;
		case posix_class::alnum:  return lower || upper || digit;
		case posix_class::xdigit: return digit || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
		case posix_class::space:
			return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
		case posix_class::blank:  return c == ' ' || c == '\t';
		case posix_class::punct:  return c > 0x20 && c < 0x7f && !(lower || upper || digit);
		case posix_class::print:  return c >= 0x20 && c < 0x7f;
		case posix_class::graph:  return c > 0x20 && c < 0x7f;
		case posix_class::cntrl:  return c < 0x20 || c == 0x7f;
	}
	return false;
}

[[nodiscard]] constexpr bool is_letter(category g) noexcept {
	return g >= category::lu && g <= category::lo;
}

} // namespace detail

// Whether class `k` holds `cp`. See the table at the top of this file.
[[nodiscard]] constexpr bool in_class(posix_class k, char32_t cp) noexcept {
	if (cp < 0x80)
		return detail::ascii_in(k, cp);
	const category g = category_of(cp);
	switch (k) {
		case posix_class::alpha:  return detail::is_letter(g);
		case posix_class::upper:  return g == category::lu;
		case posix_class::lower:  return g == category::ll;
		case posix_class::digit:  return false;
		case posix_class::alnum:  return detail::is_letter(g) || g == category::nd;
		case posix_class::xdigit: return false;
		case posix_class::space:  return g == category::zs || g == category::zl || g == category::zp;
		case posix_class::blank:  return false;
		case posix_class::punct:  return g >= category::pc && g <= category::po;
		case posix_class::print:
			return g != category::cn && g != category::cc && g != category::cf &&
			       g != category::cs && g != category::zl && g != category::zp;
		case posix_class::graph:
			return g != category::cn && g != category::cc && g != category::cf &&
			       g != category::cs && g != category::zl && g != category::zp && g != category::zs;
		case posix_class::cntrl:  return g == category::cc || g == category::cf;
	}
	return false;
}

// `[[:alnum:]]`, the word test of zsh's (C): a character after one that is
// not alnum starts a word.
[[nodiscard]] constexpr bool is_alnum(char32_t cp) noexcept {
	return in_class(posix_class::alnum, cp);
}

// The UTF-8 bytes of `cp` into `out`, and how many. `cp` must be a scalar value.
constexpr std::size_t encode_utf8(char32_t cp, char out[4]) noexcept {
	if (cp < 0x80) {
		out[0] = static_cast<char>(cp);
		return 1;
	}
	if (cp < 0x800) {
		out[0] = static_cast<char>(0xC0 | (cp >> 6));
		out[1] = static_cast<char>(0x80 | (cp & 0x3F));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = static_cast<char>(0xE0 | (cp >> 12));
		out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
		out[2] = static_cast<char>(0x80 | (cp & 0x3F));
		return 3;
	}
	out[0] = static_cast<char>(0xF0 | (cp >> 18));
	out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
	out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
	out[3] = static_cast<char>(0x80 | (cp & 0x3F));
	return 4;
}

enum class case_change : std::uint8_t {
	upper,       // zsh's (U) and :u, typeset -u
	lower,       // (L) and :l, typeset -l
	capitalize,  // (C): upper after a character that is not alnum, lower elsewhere
};

// `text` with its case changed, a byte at a time into `put(char)`.
//
// ASCII is mapped in place by compare and add, as before #397; a character
// beyond it is decoded, looked up and re-encoded, and may change length (`İ`
// is two bytes, its `i` one). A byte that starts no character is copied as it
// is, and for (C) counts as no alnum.
template <typename Put>
constexpr void change_case(std::string_view text, case_change mode, Put&& put) {
	bool in_word = false;
	for (std::size_t i = 0; i < text.size();) {
		const auto byte = static_cast<unsigned char>(text[i]);
		if (byte < 0x80) {
			char c = text[i];
			const bool up = mode == case_change::upper || (mode == case_change::capitalize && !in_word);
			if (up && c >= 'a' && c <= 'z')
				c = static_cast<char>(c - 32);
			else if (!up && c >= 'A' && c <= 'Z')
				c = static_cast<char>(c + 32);
			if (mode == case_change::capitalize)
				in_word = detail::ascii_in(posix_class::alnum, byte);
			put(c);
			++i;
			continue;
		}
		const grapheme::decoded d = grapheme::decode(text, i);
		if (!d.valid) {
			put(text[i]);
			in_word = false;
			++i;
			continue;
		}
		const bool up = mode == case_change::upper || (mode == case_change::capitalize && !in_word);
		const char32_t mapped = up ? to_upper(d.cp) : to_lower(d.cp);
		if (mapped == d.cp) {
			for (std::size_t k = 0; k < d.length; ++k)
				put(text[i + k]);
		} else {
			char bytes[4];
			const std::size_t n = encode_utf8(mapped, bytes);
			for (std::size_t k = 0; k < n; ++k)
				put(bytes[k]);
		}
		if (mode == case_change::capitalize)
			in_word = is_alnum(d.cp);
		i += d.length;
	}
}

} // namespace lesh::unicode
