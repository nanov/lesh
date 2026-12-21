#pragma once

// THE SAVE-UNDER'S CELLS (#406): the rows of the terminal's screen that the
// completion popup paints over, as the terminal itself holds them, and the
// bytes that put them back.
//
// Two readers fill the same grid: the GHOSTSNP decoder (`ghostsnp.h`, Rex's
// data stream) and `parse_vt` below (Rex's `format vt`, the fallback). One
// encoder empties it. A cell is what libghostty's is, at the level that
// survives a round trip through the screen:
//
//   empty   never written (or erased with the default background). The
//           terminal treats it as a space; trailing ones are not a row's text.
//   glyph   a grapheme cluster with its pen and its OSC 8 link. Width 2 is a
//           wide cluster; the cell after it is a width-0 glyph, its right half.
//   blank   erased with a coloured background (BCE): no text, a pen.
//
// A pen is the SGR sequence that recreates the cell's style from a reset, kept
// once per distinct style in `pens`; a link is an OSC 8 body (`8;id=x;uri`).
//
// THE RESTORE'S THREE FIDELITY RULES, from the spike (Rex 1.0.1, byte-identical
// `format vt`, `text` and `text unwrap` after a popup came and went over
// `ls --color`, `git log --graph`, coloured diffs, CJK, emoji, flags, links,
// curly underline, truecolor and BCE rows):
//   1. NEVER EL. An erase that reaches the last column clears the row's
//      soft-wrap flag; the encoder re-blanks with ECH, and only inside the
//      span the popup covered.
//   2. NEVER COVER THE LAST COLUMN. The placement keeps the popup off it, so a
//      row's wrap flag - set only by a glyph written past it - is never at risk;
//      a soft-wrapped row is rewritten with the next row's first cell after it,
//      which is what sets the flag again.
//   3. WIDTHS AS THE TERMINAL MEASURES THEM. Clusters are segmented and
//      measured with lesh's grapheme tables, which agree with libghostty's
//      (`GraphemeWidth.AgreesWithLibghostty`).

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstdint>
#include <string_view>

namespace lesh::ui::rex {

enum class cell_kind : std::uint8_t { empty, glyph, blank };

struct grid_cell {
	std::uint16_t text_at = 0;  // into the row's `text`
	std::uint8_t text_len = 0;
	std::uint8_t width = 1;     // a glyph's columns; 0 is a wide glyph's right half
	cell_kind kind = cell_kind::empty;
	std::uint16_t pen = 0;      // into `screen_grid::pens`; 0 is the default
	std::uint16_t link = 0;     // into `screen_grid::links`; 0 is none
};

struct grid_row {
	tl::vector<grid_cell> cells;  // exactly `columns` of them
	tl::small_string text;        // the glyphs' bytes
	bool wrap = false;            // soft-wrapped into the next row

	[[nodiscard]] std::string_view text_of(const grid_cell& c) const noexcept {
		return text.view().substr(c.text_at, c.text_len);
	}
	// One past the last cell that is not `empty`.
	[[nodiscard]] std::uint16_t length() const noexcept;
	void clear(std::uint16_t columns);
};

class screen_grid {
public:
	screen_grid();

	// `count` empty rows standing for screen rows `first .. first + count - 1`
	// of a `columns` x `screen_rows` screen.
	void reset(std::uint16_t columns, std::uint16_t screen_rows, std::uint16_t first,
	           std::uint16_t count);

	[[nodiscard]] std::uint16_t columns() const noexcept { return _columns; }
	[[nodiscard]] std::uint16_t screen_rows() const noexcept { return _screen_rows; }
	[[nodiscard]] std::uint16_t first_row() const noexcept { return _first; }
	[[nodiscard]] std::uint16_t row_count() const noexcept {
		return static_cast<std::uint16_t>(_rows.size());
	}
	[[nodiscard]] bool holds(int screen_row) const noexcept {
		return screen_row >= _first && screen_row < _first + static_cast<int>(_rows.size());
	}
	[[nodiscard]] grid_row& at(int screen_row) noexcept { return _rows[static_cast<std::size_t>(screen_row - _first)]; }
	[[nodiscard]] const grid_row& at(int screen_row) const noexcept {
		return _rows[static_cast<std::size_t>(screen_row - _first)];
	}

	// The terminal's cursor, in screen coordinates, when the grid was read.
	std::uint16_t cursor_row = 0;
	std::uint16_t cursor_column = 0;

	[[nodiscard]] std::uint16_t intern_pen(std::string_view sgr);
	[[nodiscard]] std::uint16_t intern_link(std::string_view osc8);
	[[nodiscard]] std::string_view pen(std::uint16_t id) const noexcept { return _pens[id].view(); }
	[[nodiscard]] std::string_view link(std::uint16_t id) const noexcept { return _links[id].view(); }

	// Writes a glyph at `column` of `row` (and its right half when wide).
	static void put(grid_row& row, std::uint16_t column, std::string_view text, std::uint8_t width,
	                std::uint16_t pen, std::uint16_t link);

	// Drops every row outside `first .. first + count - 1` (screen rows), keeping
	// the rest's storage.
	void crop(std::uint16_t first, std::uint16_t count);
	// The screen scrolled up by `rows`: every row is that much higher, and the
	// ones that left the top are gone.
	void shift_up(int rows);

	// A row's text (for tests and logs): glyphs, a space for an empty or blank
	// cell, right halves skipped, trailing spaces trimmed.
	void row_text(int screen_row, tl::small_string& out) const;

private:
	friend bool parse_vt(std::string_view, std::uint16_t, std::uint16_t, screen_grid&);
	std::uint16_t _columns = 0;
	std::uint16_t _screen_rows = 0;
	std::uint16_t _first = 0;
	tl::vector<grid_row> _rows;
	tl::vector<tl::small_string> _pens;
	tl::vector<tl::small_string> _links;
};

// Rex's `format vt` (with `extra_cursor`), the whole output or a tail that
// starts on a row boundary, into the screen's `screen_rows` rows: the last
// `screen_rows` lines it draws, the screen being the bottom of the output.
// Fails on nothing it can still place; what it does not recognise is skipped.
[[nodiscard]] bool parse_vt(std::string_view vt, std::uint16_t columns, std::uint16_t screen_rows,
                            screen_grid& out);

// THE RESTORE: VT that rewrites screen rows `r0 .. r1` of `grid` at screen rows
// `r0 - shift ..` as they were, assuming the popup covered columns `c0 .. c1 - 1`
// of them (`c1` never the last column). Absolute positioning, no cursor
// save: the caller wraps it (`begin_overpaint` / `end_overpaint`).
void encode_restore(const screen_grid& grid, int r0, int r1, int shift, std::uint16_t c0,
                    std::uint16_t c1, tl::small_string& out);

// DECSC/DECRC around a paint that leaves the cursor and pen where the editor
// had them. Synchronized output is not theirs (#411): the save-under brackets
// the whole paint through the terminal's one `leshper::synchronized_output`.
void begin_overpaint(tl::small_string& out);
void end_overpaint(tl::small_string& out);
// CUP to the zero-based screen cell.
void cursor_to(int row, int column, tl::small_string& out);

} // namespace lesh::ui::rex
