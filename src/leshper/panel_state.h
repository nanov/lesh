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
// nearly everything; nothing below names a surface or a theme (a row
// template carries an inline style's pen, a value).

#include "leshper/row_template.h"
#include "leshper/text.h"
#include "substrate/grapheme.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <array>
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
//
// `role` replaces the column's pen role for this cell (a `panel_role`, panel.h),
// or `no_role` for the column's own: a duration's place on the theme scale is a
// property of the value, not of the column (ADR-0023 step 5).
inline constexpr std::uint8_t no_role = 0xFFu;
struct panel_cell {
	tl::small_string text;
	std::uint32_t style_id = 0;
	std::uint32_t first_span = 0;
	std::uint32_t span_count = 0;
	// A HYPERLINK (OSC 8, #410) over the cell's text: bytes [link_at,
	// link_at + link_size) of the window's link text, an encoded URI. 0 is none.
	std::uint32_t link_at = 0;
	std::uint32_t link_size = 0;
	std::uint8_t role = no_role;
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
	// The filter's short name, for an in-panel query's `[ GLOBAL ]`.
	tl::small_string mode;
	std::size_t first = 0;
	std::size_t total = 0;
	std::uint32_t filter = 0;

	void begin() noexcept {
		label.clear();
		mode.clear();
		first = 0;
		total = 0;
		_row_count = 0;
		_cell_count = 0;
		_spans.clear();
		_link_text.clear();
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

	// More bytes on the last cell (a row template's affixes, #414), before any
	// span is added to it: into the capacity the cell's string already has.
	void append_to_cell(std::string_view bytes) {
		if (_cell_count != 0)
			_cells[_cell_count - 1].text.append(bytes);
	}

	// A cell on the last row; false (nothing added) before any row.
	bool add_cell(std::string_view bytes, std::uint32_t style_id = 0, std::uint8_t role = no_role) {
		if (_row_count == 0)
			return false;
		if (_cell_count == _cells.size())
			_cells.emplace_back();
		panel_cell& cell = _cells[_cell_count++];
		cell.text.assign(bytes);
		cell.style_id = style_id;
		cell.role = role;
		cell.first_span = static_cast<std::uint32_t>(_spans.size());
		cell.span_count = 0;
		cell.link_at = 0;
		cell.link_size = 0;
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

	// The last cell links to the URI `append_uri` writes (OSC 8, #410): it
	// appends the encoded bytes to `out`, which is the window's link text.
	template <typename Append>
	void link_cell(Append&& append_uri) {
		if (_cell_count == 0)
			return;
		panel_cell& cell = _cells[_cell_count - 1];
		const std::size_t at = _link_text.size();
		append_uri(_link_text);
		cell.link_at = static_cast<std::uint32_t>(at);
		cell.link_size = static_cast<std::uint32_t>(_link_text.size() - at);
	}
	[[nodiscard]] std::string_view link_of(const panel_cell& cell) const noexcept {
		return std::string_view{_link_text}.substr(cell.link_at, cell.link_size);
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
	tl::small_string _link_text;
};

// AN OPEN'S OPTION SET (ADR-0023 section 6): what one action opening a panel
// sets for that open, over the definition's defaults. A typed struct read by
// field load, `completion_settings`' pattern; the open copies it into the
// panel's state, so a later key reads one struct.
//
// THE DEFAULT IS CTRL-R'S LOOK SINCE #251 (B9): ten rows below the line, at
// most half the screen, the query on the edit line (B7), the source's first
// filter, one column. Every other value is ADR-0023 step 5's history panel:
// atuin's columns, the reversed list, quick-pick numbers, the tabs and the
// query inside the panel - `history_up`'s set, and anything a user configures
// through `lesh.panels.history{...}`.

// What a list column shows of a history row.
enum class panel_field : std::uint8_t { command, duration, age, status, path };
inline constexpr std::size_t panel_field_count = 5;

// What the query starts as when the panel opens.
enum class panel_query : std::uint8_t {
	empty,    // nothing
	line,     // the whole line (Ctrl-R since #251)
	prefix,   // the line up to the cursor (`history_up`)
};

struct panel_options {
	// Rows of list the panel shows at most.
	std::uint16_t height = 10;
	// The band's ceiling, chrome included, in cells or thousandths of the
	// screen; unset is half the screen (`pager_row_budget`). Never past the
	// screen less the edit line's row.
	std::uint16_t max_cells = 0;
	std::uint16_t max_permille = 0;
	// Above the edit line instead of below it.
	bool above = false;
	// The query on the edit line, where the terminal cursor stays (B7);
	// false is a query row inside the panel, `[ GLOBAL ] query`, with the
	// cursor there.
	bool input_on_line = true;
	// The filter the list opens on; the host wraps it into its source's range.
	std::uint32_t filter = 0;
	// Row 0 - the best, the newest - nearest the input at the panel's
	// bottom, and Up moving away from it (atuin's default layout).
	bool reverse = false;
	// Quick-pick numbers 1-9 on the rows nearest the input; Alt-1..9 take one
	// (B12), and only while they are drawn.
	bool numbers = false;
	// The key hints on the header's right.
	bool hints = false;
	// The `Search | Inspect` strip under the header.
	bool tabs = false;
	panel_query query = panel_query::line;
	// The list's columns, left to right; the first `column_count` are used.
	std::uint8_t column_count = 1;
	std::array<panel_field, panel_field_count> columns{panel_field::command, panel_field::command,
	                                                  panel_field::command, panel_field::command,
	                                                  panel_field::command};
	// THE ROW TEMPLATE (#414): the row in the prompt's template language, the
	// history panel's fields or the directories panel's. Empty is `columns` as
	// a template (`row_from_columns`). One option with `columns`: the two are
	// spellings of the row, so a layer that names either replaces both.
	row_template row{};

	// The row this set draws: `row`, or the columns as a template.
	[[nodiscard]] constexpr row_template effective_row() const noexcept;

	// Ctrl-R's look exactly: the plain list the panel core paints directly.
	[[nodiscard]] bool plain() const noexcept;
	// The rows the history panel's chrome takes: its header, the strip, the
	// query row.
	[[nodiscard]] std::uint16_t chrome_rows() const noexcept {
		return static_cast<std::uint16_t>(1 + (tabs ? 1 : 0) + (input_on_line ? 0 : 1));
	}
	// Whether a column shows `field`.
	[[nodiscard]] bool shows(panel_field field) const noexcept {
		if (!row.empty())
			return row.shows(static_cast<std::uint8_t>(field));
		for (std::size_t i = 0; i < column_count && i < panel_field_count; ++i)
			if (columns[i] == field)
				return true;
		return false;
	}

	friend bool operator==(const panel_options&, const panel_options&) noexcept = default;
};

// THE COLUMNS AS A ROW TEMPLATE (#414): `columns` is sugar for the template
// that draws the same row - the command with its matched letters, the
// duration on the theme's scale, the age, the exit status and the directory in
// `extra`, one cell apart.
[[nodiscard]] constexpr row_template row_from_columns(const panel_options& options) noexcept {
	row_template made;
	const std::size_t count = options.column_count < panel_field_count ? options.column_count : panel_field_count;
	for (std::size_t c = 0; c < count; ++c) {
		row_item one;
		one.field = static_cast<std::uint8_t>(options.columns[c]);
		one.group = static_cast<std::uint8_t>(c);
		std::string_view spec;
		if (options.columns[c] == panel_field::command) {
			one.match = true;
			spec = "match";
		} else if (options.columns[c] != panel_field::duration) {
			one.role = static_cast<std::uint8_t>(panel_role::detail);
			spec = "extra";
		}
		(void)made.keep(spec, one.spec_at, one.spec_length);
		one.gap = c + 1 < count ? 1 : 0;
		made.items[made.count++] = one;
	}
	return made;
}

constexpr row_template panel_options::effective_row() const noexcept {
	return row.empty() ? row_from_columns(*this) : row;
}

// Ctrl-R's row, `{command:match}`: the plain list's one column. The
// directories panel's `{path:match}` is the same template.
inline constexpr row_template plain_picker_row = [] {
	row_template made;
	(void)compile_row_template("{command:match}", row_fields::history, made);
	return made;
}();

inline bool panel_options::plain() const noexcept {
	return input_on_line && !reverse && !numbers && !hints && !tabs && !above
	    && (row.empty() ? column_count == 1 && columns[0] == panel_field::command
	                    : row == plain_picker_row);
}

// THE OPTION SET AS NAMES AND VALUES (ADR-0023 section 6), what
// `lesh.panels.history{...}` writes and the ABI's `lesh_panel_option_*` take.
// Each option is one bit, so a set records which options it names: an
// action's own set over the user's defaults over the built-in set (B9).
enum panel_option_bit : std::uint32_t {
	option_height = 1u << 0,
	option_max_height = 1u << 1,
	option_placement = 1u << 2,
	option_input = 1u << 3,
	option_filter = 1u << 4,
	option_reverse = 1u << 5,
	option_numbers = 1u << 6,
	option_hints = 1u << 7,
	option_tabs = 1u << 8,
	option_query = 1u << 9,
	option_columns = 1u << 10,
};

// `name = value` into `into`, answering the option's bit, or 0 when `name` is
// no option (`*known` false) or `value` is not one it takes (`*known` true).
// Pure: a check is a parse into a scratch set.
// `fields` is whose fields a `row` template names (#414).
std::uint32_t parse_panel_option(panel_options& into, std::string_view name,
                                 std::string_view value, bool* known,
                                 row_fields fields = row_fields::history) noexcept;
// Option `name` of `from` as `parse_panel_option` spells it, into `out`
// (cleared first); false for no such option.
bool format_panel_option(const panel_options& from, std::string_view name, tl::small_string& out,
                         row_fields fields = row_fields::history);
// The fields `bits` names, from `from` into `into`.
void copy_panel_options(panel_options& into, const panel_options& from, std::uint32_t bits) noexcept;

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
