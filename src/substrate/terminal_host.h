#pragma once

// WHICH TERMINAL EMULATOR THIS IS (#410), named once for the shell and the
// line editor alike.
//
// TWO SOURCES, one name. The ENVIRONMENT answers at once and for every shell,
// interactive or not: `REX_SERVER`, `TERM_PROGRAM`, `TERM`, `KITTY_WINDOW_ID`.
// The PROBE answers later and only for an interactive shell, from XTVERSION's
// `DCS > | text ST` - which survives ssh and sudo, where the environment does
// not. `ui::terminal_caps` combines the two; the builtin context (#433) reads
// the environment until the probe has answered.
//
// The numbers are the ABI's `LESH_HOST_*` (runtime/abi.h): appended to, never
// renumbered. `builtin_context.cpp` asserts they agree.

#include <cstdint>
#include <string_view>

namespace lesh {

enum class terminal_host : std::uint8_t {
	unknown = 0,
	rex = 1,
	ghostty = 2,
	kitty = 3,
	other = 4,
	iterm = 5,
	wezterm = 6,
};

// The environment's answer. `get` is `getenv`'s shape, for tests.
//
// REX FIRST: Rex is libghostty inside, so its XTVERSION and its TERM can read
// as Ghostty's; `REX_SERVER` is the one thing only Rex sets (#406).
template <typename Get>
[[nodiscard]] terminal_host terminal_host_from_environment(Get get) noexcept {
	const auto value = [&](const char* name) -> std::string_view {
		const char* v = get(name);
		return v == nullptr ? std::string_view{} : std::string_view{v};
	};
	if (!value("REX_SERVER").empty())
		return terminal_host::rex;
	const std::string_view program = value("TERM_PROGRAM");
	const std::string_view term = value("TERM");
	if (program == "ghostty" || term == "xterm-ghostty")
		return terminal_host::ghostty;
	if (term == "xterm-kitty" || !value("KITTY_WINDOW_ID").empty())
		return terminal_host::kitty;
	if (program == "iTerm.app")
		return terminal_host::iterm;
	if (program == "WezTerm")
		return terminal_host::wezterm;
	return term.empty() ? terminal_host::unknown : terminal_host::other;
}

// XTVERSION's text - what sits between `DCS > |` and ST - as a host, or
// `unknown` when it names none of ours. Each spelling is the terminal's own
// format string: Ghostty `ghostty 1.2.0` (src/termio/stream_handler.zig),
// kitty `kitty(0.39.1)`, WezTerm `WezTerm 20240203-110809-5046fc22`, iTerm2
// `iTerm2 3.5.10`. Anything else that answered is a terminal all the same:
// `other`.
[[nodiscard]] constexpr terminal_host terminal_host_from_version(std::string_view text) noexcept {
	const auto starts = [&](std::string_view name) {
		if (text.size() < name.size())
			return false;
		for (std::size_t i = 0; i < name.size(); ++i) {
			char c = text[i];
			if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c - 'A' + 'a');
			if (c != name[i])
				return false;
		}
		// The name ends there: a space, a `(`, or the text's end.
		return text.size() == name.size() || text[name.size()] == ' ' || text[name.size()] == '(';
	};
	if (text.empty())
		return terminal_host::unknown;
	if (starts("ghostty"))
		return terminal_host::ghostty;
	if (starts("kitty"))
		return terminal_host::kitty;
	if (starts("wezterm"))
		return terminal_host::wezterm;
	if (starts("iterm2"))
		return terminal_host::iterm;
	return terminal_host::other;
}

// The hosts known to draw 24-bit colour whatever COLORTERM says - the variable
// ssh and sudo drop on the way.
[[nodiscard]] constexpr bool terminal_host_draws_truecolor(terminal_host host) noexcept {
	switch (host) {
	case terminal_host::rex:
	case terminal_host::ghostty:
	case terminal_host::kitty:
	case terminal_host::iterm:
	case terminal_host::wezterm:
		return true;
	default:
		return false;
	}
}

} // namespace lesh
