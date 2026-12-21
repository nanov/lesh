#pragma once

// GHOSTSNP v1, libghostty's terminal snapshot, as Rex's `rex.data.terminal.v1`
// stream opens with it (#406). Version 1 and nothing else: the format is
// declared unstable, so any other version, a CRC that does not match, or a
// record that does not parse is a failure, and the caller falls back to
// `format vt`.
//
// THE LAYOUT, as read from Rex 1.0.1 and checked against captured fixtures
// (`tests/fixtures/rex/`). Little-endian throughout.
//
//   envelope  "GHOSTSNP", u16 version
//   record    u16 tag, u32 length, u32 CRC-32C over tag, length and payload,
//             then the payload. Tags: 1 TERMINAL, 2 SCREEN, 3 PAGE, 4 HISTORY,
//             5 READY, 6 FINISH, 7 CONTINUATION, 8..10 kitty graphics.
//   TERMINAL  u16 columns @0, u16 rows @2, u16 active screen key @21.
//   SCREEN    u16 key @0 (0 primary, 1 alternate), u16 page count @2,
//             u64 history rows @4, u16 cursor x @12, u16 cursor y @14 (in the
//             active area). Its PAGE records follow it.
//   PAGE      u16 columns, u16 rows, u16 styles, u16 links, 12 bytes we skip;
//             styles: u16 id + 16 bytes (fg, bg, underline colour: a tag byte
//             0 none / 1 palette index / 2 RGB, then three bytes; u16 flags);
//             links: u16 id, u8 kind (1: u32 implicit id; else u32 + an id
//             string), u32 + the URI;
//             rows: u8 flags (bit 0 soft-wrapped, bits 4-5 the cell word's
//             width as a power of two bytes), u16 cell count, the cells;
//             graphemes: u32 count, then u16 row, u16 column, u16 n, n u32
//             codepoints that follow the cell's own.
//   cell      a u64 word (narrower words are the codepoint shifted left two):
//             bits 0-1 content (0 codepoint, 1 codepoint + grapheme, 2 bg
//             palette, 3 bg RGB), 2-25 the codepoint or colour, 26-41 style
//             id, 42-43 wide (0 narrow, 1 wide, 2 spacer tail, 3 spacer head),
//             48-63 link id.
//   style     flags: bit 0 bold, 1 italic, 2 faint, 3 blink, 4 inverse,
//             5 invisible, 6 strikethrough, 7 overline, 8-10 underline
//             (1 single, 2 double, 3 curly, 4 dotted, 5 dashed).
//
// READY ends the records the screen needs; the HISTORY pages after it are the
// scrollback the reader never asks for, so the stream is closed at READY.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/rex/grid.h"

#include <cstdint>
#include <string_view>

namespace lesh::ui::rex {

class snapshot_reader {
public:
	void reset();

	// Bytes as they arrive. False once the stream is known to be unusable; true
	// otherwise, `ready()` telling whether READY has been read.
	[[nodiscard]] bool feed(std::string_view bytes);
	[[nodiscard]] bool ready() const noexcept { return _ready; }
	[[nodiscard]] bool failed() const noexcept { return _failed; }

	[[nodiscard]] std::uint16_t columns() const noexcept { return _columns; }
	[[nodiscard]] std::uint16_t rows() const noexcept { return _rows; }
	[[nodiscard]] std::uint16_t cursor_x() const noexcept { return _cursor_x; }
	[[nodiscard]] std::uint16_t cursor_y() const noexcept { return _cursor_y; }
	// Bytes up to and including READY.
	[[nodiscard]] std::size_t bytes_to_ready() const noexcept { return _offset; }

	// Screen rows `first .. first + count - 1` of the PRIMARY screen into `out`.
	// False when the alternate screen is active, or a page does not parse.
	[[nodiscard]] bool decode(std::uint16_t first, std::uint16_t count, screen_grid& out) const;

private:
	[[nodiscard]] bool record(std::uint16_t tag, std::string_view payload);

	tl::small_string _buffer;
	std::size_t _offset = 0;
	bool _envelope = false;
	bool _ready = false;
	bool _failed = false;
	std::uint16_t _columns = 0;
	std::uint16_t _rows = 0;
	std::uint16_t _active = 0;
	std::uint16_t _cursor_x = 0;
	std::uint16_t _cursor_y = 0;
	bool _in_active = false;
	bool _saw_screen = false;
	struct span {
		std::size_t at = 0;
		std::size_t length = 0;
	};
	tl::vector<span> _pages;  // the active screen's, in order
};

} // namespace lesh::ui::rex
