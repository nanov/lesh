#pragma once

// A panel's state (ADR-0023 section 2, #381): what a turn writes about the open
// panels, and the host-filled row window each one shows.
//
// TWO HALVES, the picker's split (#251). The INPUT half - which definition, the
// active view, the filter, the selection and the scroll hint, the query and its
// cursor, focus - is what the user typed and chose, and `operator==` compares
// it (N-3). The WINDOW is the host's answer to `want_panel`: environment, like
// the picker's rows, so it stays out of the comparison. Its rows, cells and
// spans are reused in place, so a refill reaches no heap once warm.
//
// HERE AND NOT IN panel.h because `state.h` holds these and is included by
// nearly everything; nothing below names a surface, a pen or a theme.

#include "leshper/text.h"
#include "substrate/grapheme.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::leshper {

// A matched span of one cell: half-open byte offsets into the cell's text
// (`picker_span`'s shape). A substring match is one span; a fuzzy match is one
// per matched character.
struct panel_span {
	std::uint32_t start = 0;
	std::uint32_t end = 0;

	friend bool operator==(const panel_span&, const panel_span&) noexcept = default;
};

// One cell of a row: bytes the formatter already produced, a style id (0 is
// the column's own pen) and a run of the window's span vector.
struct panel_cell {
	tl::small_string text;
	std::uint32_t style_id = 0;
	std::uint32_t first_span = 0;
	std::uint32_t span_count = 0;
};

// One row: a run of the window's cells. `header` is a group's title row (the
// pager's #371 headers), drawn across the panel and never selected.
struct panel_row {
	std::uint32_t first_cell = 0;
	std::uint16_t cell_count = 0;
	std::uint8_t group = 0;
	// A `panel_item_kind` (panel.h), for the kind column. 0 is none.
	std::uint8_t kind = 0;
	bool header = false;
};

// The rows a panel shows: match number `first` of `total` is `rows[0]`.
//
// FILLED IN PLACE. `begin` forgets the last answer's rows without freeing them;
// `add_row`, `add_cell` and `add_span` assign into what is there, so the window
// allocates only when an answer is longer or wider than any it has held.
class panel_window {
public:
	tl::small_string label;   // the host's words for the filter
	std::size_t first = 0;
	std::size_t total = 0;
	std::uint32_t filter = 0;

	void begin() noexcept {
		label.clear();
		first = 0;
		total = 0;
		_row_count = 0;
		_cell_count = 0;
		_spans.clear();
	}

	void add_row(std::uint8_t group = 0, std::uint8_t kind = 0, bool header = false) {
		if (_row_count == _rows.size())
			_rows.emplace_back();
		panel_row& row = _rows[_row_count++];
		row = panel_row{};
		row.first_cell = static_cast<std::uint32_t>(_cell_count);
		row.group = group;
		row.kind = kind;
		row.header = header;
	}

	// A cell on the last row; false (nothing added) before any row.
	bool add_cell(std::string_view bytes, std::uint32_t style_id = 0) {
		if (_row_count == 0)
			return false;
		if (_cell_count == _cells.size())
			_cells.emplace_back();
		panel_cell& cell = _cells[_cell_count++];
		cell.text.assign(bytes);
		cell.style_id = style_id;
		cell.first_span = static_cast<std::uint32_t>(_spans.size());
		cell.span_count = 0;
		++_rows[_row_count - 1].cell_count;
		return true;
	}

	// A match span on the last cell, SNAPPED to its cluster boundaries (the
	// start back, the end forward) and clamped to its text, then MERGED with
	// the span before it when the two touch, so the renderer's forward-only
	// cursor sees one run per highlighted stretch. An empty span is dropped.
	void add_span(std::uint32_t start, std::uint32_t end) {
		if (_cell_count == 0)
			return;
		panel_cell& cell = _cells[_cell_count - 1];
		const std::string_view text{cell.text};
		std::size_t from = start < text.size() ? start : text.size();
		std::size_t to = end < text.size() ? end : text.size();
		if (to <= from)
			return;
		if (from > 0 && from < text.size() && !ascii_boundary(text, from)) {
			const std::size_t back = grapheme::prev_boundary(text, from);
			if (grapheme::next_boundary(text, back) != from)
				from = back;
		}
		if (to < text.size() && !ascii_boundary(text, to)) {
			const std::size_t back = grapheme::prev_boundary(text, to);
			const std::size_t forward = grapheme::next_boundary(text, back);
			if (forward != to)
				to = forward;
		}
		if (cell.span_count > 0) {
			panel_span& last = _spans.back();
			if (from <= last.end) {
				if (to > last.end)
					last.end = static_cast<std::uint32_t>(to);
				return;
			}
		}
		_spans.push_back(panel_span{static_cast<std::uint32_t>(from), static_cast<std::uint32_t>(to)});
		++cell.span_count;
	}

	// Between two ASCII bytes there is always a cluster boundary but CR LF's
	// (UAX #29 GB3): the common case, answered without the segmenter.
	[[nodiscard]] static bool ascii_boundary(std::string_view text, std::size_t at) noexcept {
		const auto before = static_cast<unsigned char>(text[at - 1]);
		const auto after = static_cast<unsigned char>(text[at]);
		return before < 0x80 && after < 0x80 && !(before == '\r' && after == '\n');
	}

	[[nodiscard]] std::size_t row_count() const noexcept { return _row_count; }
	[[nodiscard]] const panel_row& row(std::size_t at) const noexcept { return _rows[at]; }

	// Cell `column` of `row`, or null past its last cell.
	[[nodiscard]] const panel_cell* cell(const panel_row& row, std::size_t column) const noexcept {
		return column < row.cell_count ? &_cells[row.first_cell + column] : nullptr;
	}

	[[nodiscard]] const panel_span* spans_of(const panel_cell& cell) const noexcept {
		return cell.span_count == 0 ? nullptr : &_spans[cell.first_span];
	}

private:
	tl::vector<panel_row> _rows;
	std::size_t _row_count = 0;
	tl::vector<panel_cell> _cells;
	std::size_t _cell_count = 0;
	tl::vector<panel_span> _spans;
};

// AN OPEN'S OPTION SET (ADR-0023 section 6): what one action opening a panel
// sets for that open, over the definition's defaults. A typed struct read by
// field load, `completion_settings`' pattern; the open copies it into the
// panel's state, so a later key reads one struct.
//
// STEP 4 HOLDS WHAT CTRL-R USES (#381): ten rows (B9), the query on the edit
// line (B7) and the source's first filter, which for history is global. The
// in-panel query, columns, reverse, numbers and the initial-query modes are
// step 5's, with `history_up`.
struct panel_options {
	// Rows of list the panel shows at most; the band is also held to half the
	// screen, so a short terminal shows fewer.
	std::uint16_t height = 10;
	// The query on the edit line, where the terminal cursor stays. False - the
	// query inside the panel - is refused at the open until step 5.
	bool input_on_line = true;
	// The filter the list opens on; the host wraps it into its source's range.
	std::uint32_t filter = 0;

	friend bool operator==(const panel_options&, const panel_options&) noexcept = default;
};

// One open panel, the input half.
struct panel_slot_state {
	// The definition's id in the panel registry (panel.h), never 0.
	std::uint32_t definition = 0;
	std::uint16_t view = 0;
	std::uint32_t filter = 0;
	// Into the WHOLE list (0 = the row nearest the input).
	std::size_t selected = 0;
	// The scroll hint: the first row the window should hold.
	std::size_t first = 0;
	tl::small_string query;
	// Byte offset into `query`, on a cluster boundary.
	std::size_t query_cursor = 0;
	// The span an accept replaces, set at open: the whole line.
	position replace_from;
	position replace_to;
	bool focused = false;
	// Which of `panel_set::windows` holds this panel's rows. Not input: an
	// artefact of which window was free, so `operator==` skips it.
	std::uint8_t window = 0;

	friend bool operator==(const panel_slot_state& a, const panel_slot_state& b) noexcept {
		return a.definition == b.definition && a.view == b.view && a.filter == b.filter
		    && a.selected == b.selected && a.first == b.first && a.query == b.query
		    && a.query_cursor == b.query_cursor && a.replace_from == b.replace_from
		    && a.replace_to == b.replace_to && a.focused == b.focused;
	}
};

// Every open panel, in open order.
//
// VECTORS, NOT A FIXED ARRAY IN `state`: a state with nothing open pays two
// empty vectors, and #374 measured what a wider `state` costs the keystroke
// path. The vectors grow on the first open and keep their capacity after, so
// a warm open/close allocates nothing.
struct panel_set {
	// At most this many panels are open at once (ADR-0023 section 2): a fifth
	// open is refused, rather than a vector grown per paint.
	static constexpr std::size_t most = 4;

	tl::vector<panel_slot_state> open;
	tl::vector<panel_window> windows;
	// Which windows are in use, one bit each.
	std::uint8_t windows_used = 0;

	// Bumped by every change a repaint must show, the picker's rule: the
	// commit compares one integer instead of the contents.
	std::uint64_t revision = 0;

	[[nodiscard]] bool empty() const noexcept { return open.empty(); }

	// The focused panel, or null.
	[[nodiscard]] panel_slot_state* focused() noexcept {
		for (panel_slot_state& one : open)
			if (one.focused)
				return &one;
		return nullptr;
	}
	[[nodiscard]] const panel_slot_state* focused() const noexcept {
		for (const panel_slot_state& one : open)
			if (one.focused)
				return &one;
		return nullptr;
	}

	[[nodiscard]] panel_window& window_of(const panel_slot_state& slot) noexcept {
		return windows[slot.window];
	}
	[[nodiscard]] const panel_window& window_of(const panel_slot_state& slot) const noexcept {
		return windows[slot.window];
	}

	friend bool operator==(const panel_set& a, const panel_set& b) noexcept {
		return a.open == b.open;
	}
};

} // namespace lesh::leshper
