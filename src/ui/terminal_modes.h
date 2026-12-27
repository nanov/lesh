#pragma once

// THE MODE STACK (#410): every terminal mode lesh turns on goes through this
// one manager, and it alone knows the bytes that put the terminal back.
//
// Most shell bugs at the terminal are LEAKED MODES - a child handed kitty key
// encodings, paste markers in `cat`, a screen frozen by an open synchronized
// update, a bar cursor in vim. So the rule is structural: nothing writes a
// mode's set sequence but `enter` and `set`, and `leave` writes the reset of
// everything that is on, in one buffer, for one `write(2)`. `ui::terminal`
// owns the one instance; it calls `leave` before a command gets the terminal
// (which covers `exec` and Ctrl-Z: a command only ever runs after it), and it
// publishes `restore` to the exit path after every change, so a normal exit,
// a `LESH_ASSERT` and a fatal signal write the same bytes (tty.h).
//
// WHAT IS RESTORED IS THE RESET FORM. Every mode here is off on a terminal no
// program has touched, and every shell resets them for its children the same
// way; the original value is not asked for.
//
// THE ORDERS, fixed and asserted byte for byte by the tests:
//
//   enter  - the modes in `terminal_mode` order: the kitty push first, bracketed
//            paste last, so the prompt still follows the paste toggle directly
//            on the wire (#405's marks are written against that).
//   leave  - the cursor shape back (DECSCUSR 0) when a shape was set, the kitty
//            pop, the other modes in reverse entry order, synchronized output's
//            end when the terminal takes it (#411), bracketed paste off last.
//            The kitty pop goes first so a child reading keys gets legacy bytes
//            from its first one.
//
// A SET MODE IS RE-ASSERTED, A PUSHED ONE IS NOT. `enter` is called on every
// read entry; writing `CSI ? 2004 h` again is idempotent on the terminal and
// puts back what a child may have reset, while the kitty flags live on a stack
// in the terminal and a second push would leave an entry behind after the pop.
//
// ALLOCATION: none. The bytes go to a fixed buffer on the caller's stack.

#include "leshper/synchronized_output.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace lesh::ui {

// In entry order. Bracketed paste stays last.
enum class terminal_mode : std::uint8_t {
	kitty_keyboard,      // CSI > 5 u / CSI < u (#278): pushed, not set
	application_cursor,  // DECCKM, ?1
	application_keypad,  // DECKPAM / DECKPNM
	focus_reporting,     // ?1004
	mouse,               // ?1000 with SGR encoding ?1006
	grapheme_clusters,   // ?2027
	color_scheme_reports, // ?2031: DSR 997 on a light/dark switch (#410)
	alternate_screen,   // ?1049
	bracketed_paste,     // ?2004 (#97's floor)
	count,
};

inline constexpr std::size_t kTerminalModeCount = static_cast<std::size_t>(terminal_mode::count);

struct terminal_mode_bytes {
	std::string_view on;
	std::string_view off;
};

// Each mode's two sequences. Indexed by `terminal_mode`.
inline constexpr std::array<terminal_mode_bytes, kTerminalModeCount> kTerminalModeBytes{{
	{"\x1b[>5u", "\x1b[<u"},
	{"\x1b[?1h", "\x1b[?1l"},
	{"\x1b=", "\x1b>"},
	{"\x1b[?1004h", "\x1b[?1004l"},
	{"\x1b[?1000h\x1b[?1006h", "\x1b[?1006l\x1b[?1000l"},
	{"\x1b[?2027h", "\x1b[?2027l"},
	{"\x1b[?2031h", "\x1b[?2031l"},
	{"\x1b[?1049h", "\x1b[?1049l"},
	{"\x1b[?2004h", "\x1b[?2004l"},
}};

// DECSCUSR 0: the terminal's own cursor shape (#405).
inline constexpr std::string_view kCursorShapeReset = "\x1b[0 q";

// What a change writes: a fixed buffer, big enough for every mode's reset
// and the two extras at once.
struct mode_bytes {
	std::size_t size = 0;
	char data[160];

	void append(std::string_view part) noexcept {
		std::memcpy(data + size, part.data(), part.size());
		size += part.size();
	}
	[[nodiscard]] std::string_view view() const noexcept { return {data, size}; }
	[[nodiscard]] bool empty() const noexcept { return size == 0; }
};

class mode_stack {
public:
	// Whether the editor wants `mode` while it owns the terminal. Wanting it
	// writes nothing; `enter` or `set` does.
	[[nodiscard]] bool wanted(terminal_mode mode) const noexcept { return bit(_wanted, mode); }
	// On the terminal right now.
	[[nodiscard]] bool on(terminal_mode mode) const noexcept { return bit(_on, mode); }
	// Between `enter` and `leave`: the editor owns the terminal.
	[[nodiscard]] bool engaged() const noexcept { return _engaged; }

	// Turns `mode` on or off for the editor from now on. While engaged the
	// change is written at once (a kitty answer that lands with the prompt up
	// pushes then); otherwise at the next `enter`.
	[[nodiscard]] mode_bytes set(terminal_mode mode, bool want) noexcept {
		mode_bytes out;
		put(_wanted, mode, want);
		if (!_engaged || on(mode) == want)
			return out;
		const terminal_mode_bytes& bytes = kTerminalModeBytes[index(mode)];
		out.append(want ? bytes.on : bytes.off);
		put(_on, mode, want);
		return out;
	}

	// Off now and still wanted: `set` or `enter` puts it back.
	[[nodiscard]] mode_bytes pause(terminal_mode mode) noexcept {
		mode_bytes out;
		if (!on(mode))
			return out;
		out.append(kTerminalModeBytes[index(mode)].off);
		put(_on, mode, false);
		return out;
	}

	// The editor takes the terminal: every wanted mode on, in entry order.
	[[nodiscard]] mode_bytes enter() noexcept {
		mode_bytes out;
		_engaged = true;
		for (std::size_t i = 0; i < kTerminalModeCount; ++i) {
			const auto mode = static_cast<terminal_mode>(i);
			if (!wanted(mode))
				continue;
			if (mode == terminal_mode::kitty_keyboard && on(mode))
				continue;  // pushed once; see the header
			out.append(kTerminalModeBytes[i].on);
			put(_on, mode, true);
		}
		return out;
	}

	// The terminal goes to somebody else: everything back, in the restore
	// order. Wanted modes stay wanted for the next `enter`.
	[[nodiscard]] mode_bytes leave() noexcept {
		mode_bytes out = restore();
		_on = 0;
		_cursor_shape = 0;
		_engaged = false;
		return out;
	}

	// What `leave` would write now, changing nothing: the exit path's copy.
	[[nodiscard]] mode_bytes restore() const noexcept {
		mode_bytes out;
		if (!_engaged)
			return out;
		if (_cursor_shape != 0)
			out.append(kCursorShapeReset);
		if (on(terminal_mode::kitty_keyboard))
			out.append(kTerminalModeBytes[index(terminal_mode::kitty_keyboard)].off);
		for (std::size_t i = index(terminal_mode::bracketed_paste); i-- > 1;)
			if (on(static_cast<terminal_mode>(i)))
				out.append(kTerminalModeBytes[i].off);
		if (_synchronized.on())
			out.append(leshper::synchronized_output::end);
		if (on(terminal_mode::bracketed_paste))
			out.append(kTerminalModeBytes[index(terminal_mode::bracketed_paste)].off);
		return out;
	}

	// THE CURSOR SHAPE (#405) is written inside the frames, by the loop; the
	// stack is told, so the reset rides `leave` and the exit path. Telling it 0
	// is the loop having written the reset itself.
	void cursor_shape_written(std::uint8_t shape) noexcept { _cursor_shape = shape; }
	[[nodiscard]] std::uint8_t cursor_shape() const noexcept { return _cursor_shape; }

	// SYNCHRONIZED OUTPUT (#411): not a mode left on between frames but a
	// bracket each frame opens and closes. The stack holds the one flag, so the
	// end marker is part of every restore while the terminal takes it.
	[[nodiscard]] const leshper::synchronized_output& synchronized() const noexcept {
		return _synchronized;
	}
	void set_synchronized(bool supported) noexcept { _synchronized.set(supported); }

private:
	static constexpr std::size_t index(terminal_mode mode) noexcept {
		return static_cast<std::size_t>(mode);
	}
	static constexpr bool bit(std::uint16_t set, terminal_mode mode) noexcept {
		return (set & (1u << index(mode))) != 0;
	}
	static constexpr void put(std::uint16_t& set, terminal_mode mode, bool value) noexcept {
		const auto mask = static_cast<std::uint16_t>(1u << index(mode));
		set = static_cast<std::uint16_t>(value ? set | mask : set & ~mask);
	}

	std::uint16_t _wanted = 0;
	std::uint16_t _on = 0;
	std::uint8_t _cursor_shape = 0;
	bool _engaged = false;
	leshper::synchronized_output _synchronized;
};

} // namespace lesh::ui
