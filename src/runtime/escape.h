#pragma once

// The backslash escapes `printf` (#299) and `print` (#294) share.
//
// ONE DECODER, TWO READERS. printf's format and its %b read exactly this set;
// zsh's `print` reads this set and adds `\x`, `\u`, `\U`, `\c`, `\M` and `\C` on
// top, in builtin_print.cpp. The two disagree about only one thing in here: what
// an UNKNOWN escape is. printf prints the backslash and keeps the character
// (`\q` is two bytes, as dash prints it), print drops the backslash (`\q` is
// `q`, as zsh prints it). So this answers a backslash and does NOT consume the
// character, and print, which knows the difference, takes the character itself.
//
// Header-only for the reason runtime/diagnostic.h is: CMakeLists.txt lists
// sources explicitly and there is nothing here that wants a translation unit.

#include <cstdint>

namespace lesh::runtime::escape {

constexpr bool is_octal(char c) noexcept { return c >= '0' && c <= '7'; }

constexpr int hex_digit(char c) noexcept {
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

// Up to `most` hex digits from `text`, advanced past them. None is zero: zsh's
// `\x` with no digit is a NUL, in print and in printf's zsh format alike.
constexpr uint32_t read_hex(const char*& text, int most) noexcept {
	uint32_t value = 0;
	for (int d = 0; d < most; ++d) {
		const int digit = hex_digit(*text);
		if (digit < 0)
			break;
		value = (value << 4) | static_cast<uint32_t>(digit);
		++text;
	}
	return value;
}

// zsh's `ucs4tomb`: UTF-8 as RFC 2279 wrote it, up to six bytes and 31 bits,
// so every value `\U` can spell has an encoding. Returns the length written.
constexpr int encode_utf8(uint32_t code, char (&out)[6]) noexcept {
	if (code < 0x80) {
		out[0] = static_cast<char>(code);
		return 1;
	}
	constexpr uint32_t kLimit[] = {0x800, 0x10000, 0x200000, 0x4000000};
	constexpr unsigned char kLead[] = {0xc0, 0xe0, 0xf0, 0xf8, 0xfc};
	int length = 2;
	while (length - 2 < 4 && code >= kLimit[length - 2])
		++length;
	for (int i = length - 1; i > 0; --i) {
		out[i] = static_cast<char>(0x80 | (code & 0x3f));
		code >>= 6;
	}
	out[0] = static_cast<char>(kLead[length - 2] | code);
	return length;
}

// ONE ESCAPE, read from just past its backslash: dash's `conv_escape`, plus `\e`
// and `\E`. Returns where reading stopped. An unknown escape - and the NUL of a
// trailing backslash - is a backslash, and what follows it is NOT consumed, so
// `at` comes back unchanged.
//
// `\NNN` is one to three octal digits, a leading `0` among them: `\0101` is
// `\010` then `1`, in printf's format and in zsh's print alike. The value can
// reach 0777; a caller storing it in a byte keeps the low eight bits, which is
// what both shells print.
constexpr const char* read(const char* at, int& value) noexcept {
	switch (*at) {
		case '\\': value = '\\'; break;
		case 'a': value = '\a'; break;
		case 'b': value = '\b'; break;
		case 'e':
		case 'E': value = 033; break;
		case 'f': value = '\f'; break;
		case 'n': value = '\n'; break;
		case 'r': value = '\r'; break;
		case 't': value = '\t'; break;
		case 'v': value = '\v'; break;
		default: {
			if (!is_octal(*at)) {
				value = '\\';
				return at;
			}
			// Shifted rather than multiplied, as dash does: at most nine bits, so
			// nothing here can overflow.
			value = 0;
			int digits = 3;
			do
				value = (value << 3) | (*at++ - '0');
			while (is_octal(*at) && --digits != 0);
			return at;
		}
	}
	return at + 1;
}

} // namespace lesh::runtime::escape
