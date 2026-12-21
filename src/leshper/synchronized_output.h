#pragma once

#include "leshtl/small_string.h"

#include <cstddef>
#include <string_view>

namespace lesh::leshper {

// SYNCHRONIZED OUTPUT (#411): mode 2026, the bracket that makes a terminal
// show a frame whole or not at all - no flicker, no half-drawn popup.
//
// ONE FLAG AND ONE HELPER, and every frame lesh writes goes through it: the
// loop's render, the erase before a command or a picker, and the popup's
// save-under paints (#406). The flag is the terminal's answer to DECRQM
// `CSI ? 2026 $ p`; it starts off and stays off until a DECRPM says 1 or 2, so
// a terminal that never answers is never sent a marker. `ui::terminal` owns the
// one instance, which is where #410's mode manager will take it over.
//
// THE CONTRACT, which is what keeps the mode from ever being left on:
//
//   `open` appends the begin marker to the frame's buffer and answers where it
//   put it; `close` appends the end marker to the SAME buffer, so the two go
//   out in one `write(2)` - or, when nothing was written after the begin,
//   takes the begin back out, and an empty frame writes no markers at all.
//   No syscall here, no extra buffer, no allocation past the buffer's own.
//
// A buffer may hold one bracket, never two nested: a frame is opened once,
// closed once, written once.
class synchronized_output {
public:
	static constexpr std::string_view begin = "\x1b[?2026h";
	static constexpr std::string_view end = "\x1b[?2026l";
	// What `open` answers when the terminal does not take the bracket.
	static constexpr std::size_t unopened = static_cast<std::size_t>(-1);

	[[nodiscard]] bool on() const noexcept { return _on; }
	void set(bool on) noexcept { _on = on; }

	[[nodiscard]] std::size_t open(tl::small_string& out) const {
		if (!_on)
			return unopened;
		const std::size_t at = out.size();
		out.append(begin);
		return at;
	}

	void close(tl::small_string& out, std::size_t opened) const {
		if (opened == unopened)
			return;
		if (out.size() == opened + begin.size())
			out.resize(opened);  // an empty frame: no markers
		else
			out.append(end);
	}

private:
	bool _on = false;
};

} // namespace lesh::leshper
