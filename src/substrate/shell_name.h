#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

// What a shell NAME is - a parameter's, a `for` loop's, `{name}>file`'s - and
// where one ends (#499). Everything that scans a name asks here: the lexer, the
// parser, the expander, arithmetic, the builtins and the completer.
//
// POSIX's rule (XBD 3.235): a letter or `_`, then letters, digits and `_`.
//
// zsh's adds every character beyond ASCII that is alphanumeric, at the start
// too: `größe`, `名`, and `٣`, a digit but not one that numbers a positional
// parameter. Not a combining mark, `²`, `Ⅷ`, `€` or a byte that is no UTF-8.
// zsh asks iswalnum, lesh its own tables (unicode_ctype.h), which hold the same
// characters and the letters newer than macOS's libc; as everywhere in lesh,
// the text is UTF-8 whatever the locale. posixidentifiers turns it off, and so
// do the sh, ksh and bash presets, which set it.
//
// An ASCII name pays nothing for this: a scan looks past ASCII only where it
// stops at a byte from 0x80 up.
namespace lesh::shell_name {

namespace detail {
inline constexpr std::uint8_t kFirst = 1;  // may begin a name
inline constexpr std::uint8_t kRest = 2;   // may go on in one
inline constexpr std::uint8_t kBeyond = 4; // part of a character beyond ASCII
inline constexpr std::array<std::uint8_t, 256> kBytes = [] {
	std::array<std::uint8_t, 256> t{};
	for (unsigned c = '0'; c <= '9'; ++c)
		t[c] = kRest;
	for (unsigned c = 'a'; c <= 'z'; ++c)
		t[c] = t[c - 'a' + 'A'] = kFirst | kRest;
	t['_'] = kFirst | kRest;
	for (unsigned c = 0x80; c < 256; ++c)
		t[c] = kBeyond;
	return t;
}();

[[nodiscard]] constexpr std::uint8_t kind(char c) noexcept {
	return kBytes[static_cast<unsigned char>(c)];
}
// How many bytes the character beyond ASCII at `at` has when a name may hold
// it, 0 when it may not.
//
// preserve_most, so that the scans that never call these save no registers for
// them.
[[nodiscard, gnu::cold, clang::preserve_most]] std::size_t letter_beyond(const char* at, const char* stop) noexcept;
// `is` for a text with such a character in it.
[[nodiscard, gnu::cold, clang::preserve_most]] bool is_beyond(std::string_view text) noexcept;
// `end` and `begin` from a byte beyond ASCII on.
[[nodiscard, gnu::cold, clang::preserve_most]] const char* end_beyond(const char* at, const char* stop) noexcept;
[[nodiscard, gnu::cold, clang::preserve_most]] std::size_t begin_beyond(std::string_view text, std::size_t at) noexcept;
} // namespace detail

// The shell's option word and posixidentifiers' bit in it, set by shell_state:
// names are ASCII while the bit is on. Null without a shell.
struct ascii_switch {
	const std::uint64_t* options = nullptr;
	std::uint64_t bit = 0;
};
inline constinit ascii_switch ascii_only{};

// Whether a name may hold `c`, a character beyond ASCII, now.
[[nodiscard]] bool holds_beyond(char32_t c) noexcept;

// One byte's part in an ASCII name. A scan wants the functions below.
[[nodiscard]] constexpr bool is_ascii_first(char c) noexcept {
	return (detail::kind(c) & detail::kFirst) != 0;
}
[[nodiscard]] constexpr bool is_ascii_rest(char c) noexcept {
	return (detail::kind(c) & detail::kRest) != 0;
}

// Whether `text` is an ASCII name: for a shortcut that may send any other text
// the general way. A call for the letters beyond ASCII, never made, costs a hot
// function registers all the same.
[[nodiscard]] constexpr bool is_ascii(std::string_view text) noexcept {
	if (text.empty() || !is_ascii_first(text[0]))
		return false;
	for (const char c : text)
		if (!is_ascii_rest(c))
			return false;
	return true;
}

// Whether a name begins at `at`; false at the end of the text.
[[nodiscard, gnu::always_inline]] inline bool starts(const char* at, const char* stop) noexcept {
	if (at >= stop)
		return false;
	const std::uint8_t kind = detail::kind(*at);
	if ((kind & detail::kFirst) != 0)
		return true;
	return (kind & detail::kBeyond) != 0 && detail::letter_beyond(at, stop) != 0;
}
[[nodiscard, gnu::always_inline]] inline bool starts(std::string_view text, std::size_t at = 0) noexcept {
	return starts(text.data() + at, text.data() + text.size());
}

// One past the characters of a name that stand from `at` on, digits included:
// `at` itself when there are none.
[[nodiscard, gnu::always_inline]] inline const char* end(const char* at, const char* stop) noexcept {
	for (; at < stop; ++at)
		if (const std::uint8_t kind = detail::kind(*at); (kind & detail::kRest) == 0) {
			if ((kind & detail::kBeyond) != 0) [[unlikely]]
				return detail::end_beyond(at, stop);
			break;
		}
	return at;
}
[[nodiscard, gnu::always_inline]] inline std::size_t end(std::string_view text, std::size_t at = 0) noexcept {
	return static_cast<std::size_t>(end(text.data() + at, text.data() + text.size()) - text.data());
}

// One past the name that begins at `at`, or `at` when none does.
[[nodiscard, gnu::always_inline]] inline const char* take(const char* at, const char* stop) noexcept {
	if (at >= stop)
		return at;
	const std::uint8_t kind = detail::kind(*at);
	if ((kind & detail::kFirst) != 0)
		++at;
	else if ((kind & detail::kBeyond) == 0)
		return at;
	return end(at, stop);
}
[[nodiscard, gnu::always_inline]] inline std::size_t take(std::string_view text, std::size_t at = 0) noexcept {
	return static_cast<std::size_t>(take(text.data() + at, text.data() + text.size()) - text.data());
}

// Whether a name that came up to `at` goes on there.
[[nodiscard, gnu::always_inline]] inline bool goes_on(std::string_view text, std::size_t at = 0) noexcept {
	return at < text.size() && (is_ascii_rest(text[at]) || starts(text, at));
}

// Where the run of a name's characters that ends at `at` begins.
[[nodiscard]] inline std::size_t begin(std::string_view text, std::size_t at) noexcept {
	while (at > 0 && is_ascii_rest(text[at - 1]))
		--at;
	if (at > 0 && (detail::kind(text[at - 1]) & detail::kBeyond) != 0) [[unlikely]]
		return detail::begin_beyond(text, at);
	return at;
}

// Whether `text` is nothing but the characters of a name; a digit may lead, and
// the empty text passes.
[[nodiscard, gnu::always_inline]] inline bool is_run(std::string_view text) noexcept {
	return end(text) == text.size();
}

// Whether `text` is a name and nothing else.
[[nodiscard, gnu::always_inline]] inline bool is(std::string_view text) noexcept {
	std::uint8_t wanted = detail::kFirst;
	for (const char c : text) {
		const std::uint8_t kind = detail::kind(c);
		if ((kind & wanted) == 0)
			return (kind & detail::kBeyond) != 0 && detail::is_beyond(text);
		wanted = detail::kRest;
	}
	return !text.empty();
}

} // namespace lesh::shell_name
