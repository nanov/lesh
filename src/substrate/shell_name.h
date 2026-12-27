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
namespace lesh::shell_name {

namespace detail {
inline constexpr std::uint8_t kFirst = 1;  // may begin a name
inline constexpr std::uint8_t kRest = 2;   // may go on in one
inline constexpr std::array<std::uint8_t, 256> kBytes = [] {
	std::array<std::uint8_t, 256> t{};
	for (unsigned c = '0'; c <= '9'; ++c)
		t[c] = kRest;
	for (unsigned c = 'a'; c <= 'z'; ++c)
		t[c] = t[c - 'a' + 'A'] = kFirst | kRest;
	t['_'] = kFirst | kRest;
	return t;
}();
} // namespace detail

// One byte's part in an ASCII name. A scan wants the functions below.
[[nodiscard]] constexpr bool is_ascii_first(char c) noexcept {
	return (detail::kBytes[static_cast<unsigned char>(c)] & detail::kFirst) != 0;
}
[[nodiscard]] constexpr bool is_ascii_rest(char c) noexcept {
	return detail::kBytes[static_cast<unsigned char>(c)] != 0;
}

// Whether a name begins at `at`; false at the end of the text.
[[nodiscard]] constexpr bool starts(const char* at, const char* stop) noexcept {
	return at < stop && is_ascii_first(*at);
}
[[nodiscard]] constexpr bool starts(std::string_view text, std::size_t at = 0) noexcept {
	return at < text.size() && is_ascii_first(text[at]);
}

// One past the characters of a name that stand from `at` on, digits included:
// `at` itself when there are none.
[[nodiscard]] constexpr const char* end(const char* at, const char* stop) noexcept {
	while (at != stop && is_ascii_rest(*at))
		++at;
	return at;
}
[[nodiscard]] constexpr std::size_t end(std::string_view text, std::size_t at = 0) noexcept {
	while (at < text.size() && is_ascii_rest(text[at]))
		++at;
	return at;
}

// Whether a name that came up to `at` goes on there.
[[nodiscard]] constexpr bool goes_on(std::string_view text, std::size_t at = 0) noexcept {
	return at < text.size() && is_ascii_rest(text[at]);
}

// Where the run of a name's characters that ends at `at` begins.
[[nodiscard]] constexpr std::size_t begin(std::string_view text, std::size_t at) noexcept {
	while (at > 0 && is_ascii_rest(text[at - 1]))
		--at;
	return at;
}

// Whether `text` is nothing but the characters of a name; a digit may lead, and
// the empty text passes.
[[nodiscard]] constexpr bool is_run(std::string_view text) noexcept {
	return end(text) == text.size();
}

// Whether `text` is a name and nothing else.
[[nodiscard]] constexpr bool is(std::string_view text) noexcept {
	return starts(text) && is_run(text);
}

} // namespace lesh::shell_name
