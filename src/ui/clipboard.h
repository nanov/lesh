#pragma once

// OSC 52, THE SYSTEM CLIPBOARD THROUGH THE TERMINAL (#410).
//
// `ESC ] 52 ; c ; <base64> ESC \` asks the terminal to put the decoded bytes
// on its clipboard. It travels the tty, so it works over ssh and inside a
// multiplexer that passes it on; the terminal decides whether to obey (most
// ask once, or have a setting). Only writing is spoken here: reading the
// clipboard back (`ESC ] 52 ; c ; ? ST`) is not asked for.
//
// THE CAP. A terminal keeps an OSC in a buffer of its own and drops what
// runs past it: xterm and tmux around 100 KB of payload, hterm the same.
// Over `kClipboardLimit` text bytes - 100,000 bytes once encoded - nothing is
// written: a clipboard cut short is worse than one left as it was.
//
// WHEN IT IS REFUSED. DA1 attribute 52 is the one way a terminal says it
// takes OSC 52, but kitty, WezTerm and iTerm2 take it without saying so, so a
// DA1 without 52 refuses only on a host not known to take it. Unknown (no
// answer yet, or none ever) tries: a terminal that does not speak OSC 52
// ignores it.
//
// ALLOCATION: the caller's one buffer, sized by `osc52_size`, encoded in
// place by `encode_osc52`.

#include "ui/terminal_caps.h"

#include <cstddef>
#include <string_view>

namespace lesh::ui {

inline constexpr std::size_t kClipboardLimit = 75'000;
inline constexpr std::string_view kOsc52Start = "\x1b]52;c;";
inline constexpr std::string_view kOsc52End = "\x1b\\";

[[nodiscard]] constexpr std::size_t base64_size(std::size_t bytes) noexcept {
	return (bytes + 2) / 3 * 4;
}

// The whole sequence's length for `text`.
[[nodiscard]] constexpr std::size_t osc52_size(std::size_t bytes) noexcept {
	return kOsc52Start.size() + base64_size(bytes) + kOsc52End.size();
}

// RFC 4648 base64, padded, into `out` (`base64_size(in.size())` bytes).
constexpr void encode_base64(std::string_view in, char* out) noexcept {
	constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	const auto byte = [&](std::size_t i) { return static_cast<unsigned>(static_cast<unsigned char>(in[i])); };
	std::size_t i = 0;
	for (; i + 3 <= in.size(); i += 3) {
		const unsigned v = byte(i) << 16 | byte(i + 1) << 8 | byte(i + 2);
		*out++ = kAlphabet[v >> 18 & 63];
		*out++ = kAlphabet[v >> 12 & 63];
		*out++ = kAlphabet[v >> 6 & 63];
		*out++ = kAlphabet[v & 63];
	}
	const std::size_t left = in.size() - i;
	if (left == 0)
		return;
	const unsigned v = byte(i) << 16 | (left == 2 ? byte(i + 1) << 8 : 0u);
	*out++ = kAlphabet[v >> 18 & 63];
	*out++ = kAlphabet[v >> 12 & 63];
	*out++ = left == 2 ? kAlphabet[v >> 6 & 63] : '=';
	*out = '=';
}

// `ESC ] 52 ; c ; base64(text) ESC \` into `out` (`osc52_size(text.size())`
// bytes).
constexpr void encode_osc52(std::string_view text, char* out) noexcept {
	for (const char c : kOsc52Start)
		*out++ = c;
	encode_base64(text, out);
	out += base64_size(text.size());
	for (const char c : kOsc52End)
		*out++ = c;
}

// The terminal said it does not take OSC 52, and is not one known to take it
// anyway.
[[nodiscard]] constexpr bool clipboard_refused(const terminal_caps& caps) noexcept {
	if (caps.clipboard != capability::no)
		return false;
	switch (caps.host) {
	case terminal_host::rex:
	case terminal_host::ghostty:
	case terminal_host::kitty:
	case terminal_host::iterm:
	case terminal_host::wezterm:
		return false;
	default:
		return true;
	}
}

} // namespace lesh::ui
