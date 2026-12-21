#include "leshper/pager.h"

#include "leshper/abi.h"

#include "leshper/sgr.h"
#include "leshtl/small_string.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace lesh::leshper {

namespace {

// The blank columns between one column of candidates and the next. Two, which
// is `ls`'s, and enough that a marker and the next name never read as one word.
constexpr std::uint16_t gutter = 2;

// Everything the grid arithmetic must not overflow. A `uint16_t` count of rows
// is the surface's own limit, and a candidate list long enough to exceed it at
// one column per row is a list nobody is reading; the picture truncates rather
// than wrapping the row count (N-4, and the same rule layout.cpp's `last_row`
// states).
constexpr std::size_t row_ceiling = 0xFFFEu;

std::uint16_t clamp_u16(std::size_t value) noexcept {
	return static_cast<std::uint16_t>(std::min<std::size_t>(value, row_ceiling));
}

// THE ROWS OF A GROUPED LIST (#371). Ungrouped, row `r` is candidates
// `[r * columns, (r + 1) * columns)`. Grouped, each run of one group starts on
// a row of its own under a header row, so the walk below is the one place that
// knows which row holds what; `measure`, `reveal` and `render` all ask it.
// `visit(row, header, first, end)` gets a header row with `header` its group
// and an empty range, or a row of entries with `header` 0. Stops early when
// `visit` answers true. Answers the rows it walked.
template <typename Visit>
std::size_t walk_rows(const pager_state& pager, std::size_t columns, Visit&& visit) {
	const std::size_t count = pager.candidates.size();
	std::size_t row = 0;
	std::size_t at = 0;
	while (at < count) {
		const std::uint8_t group = pager.candidates[at].group;
		std::size_t end = at + 1;
		while (end < count && pager.candidates[end].group == group)
			++end;
		if (group != 0 && visit(row++, group, at, at))
			return row;
		for (std::size_t first = at; first < end; first += columns) {
			if (visit(row++, std::uint8_t{0}, first, std::min(end, first + columns)))
				return row;
		}
		at = end;
	}
	return row;
}

[[nodiscard]] bool grouped(const pager_state& pager) noexcept {
	for (const pager_candidate& one : pager.candidates)
		if (one.group != 0)
			return true;
	return false;
}

// The grid row candidate `index` is drawn on.
[[nodiscard]] std::size_t row_of(const pager_state& pager, std::size_t columns,
                                 std::size_t index) {
	if (!grouped(pager))
		return index / columns;
	std::size_t found = 0;
	(void)walk_rows(pager, columns,
	                [&](std::size_t row, std::uint8_t header, std::size_t first, std::size_t end) {
		                if (header == 0 && index >= first && index < end) {
			                found = row;
			                return true;
		                }
		                return false;
	                });
	return found;
}

} // namespace

std::string_view pager_group_title(std::uint8_t group) noexcept {
	switch (group) {
		case LESH_PAGER_GROUP_COMMANDS: return "commands";
		case LESH_PAGER_GROUP_BUILTINS: return "builtins";
		case LESH_PAGER_GROUP_FUNCTIONS: return "functions";
		case LESH_PAGER_GROUP_ALIASES: return "aliases";
		case LESH_PAGER_GROUP_VARIABLES: return "variables";
		case LESH_PAGER_GROUP_DIRECTORIES: return "directories";
		case LESH_PAGER_GROUP_FILES: return "files";
		default: return {};
	}
}

void pager_insertion(const pager_candidate& one, tl::small_string& into) {
	into.assign(one.text);
	into.append(pager_trailer(one.kind));
}

std::uint16_t pager_row_budget(std::uint16_t rows) noexcept {
	if (rows <= 1)
		return 0;
	// Half the screen, and always at least one row left for the edit line.
	const std::uint16_t half = static_cast<std::uint16_t>(rows / 2);
	const std::uint16_t most = static_cast<std::uint16_t>(rows - 1);
	return std::max<std::uint16_t>(1, std::min(half, most));
}

pager_grid measure_pager(const pager_state& pager, std::uint16_t columns,
                         std::uint16_t max_rows, const grapheme::width_policy& policy) {
	pager_grid grid;
	grid.count = pager.candidates.size();
	if (grid.count == 0 || columns == 0 || max_rows == 0)
		return grid;

	// The column is as wide as the widest thing that goes in one - the spec's
	// "columns sized to the longest candidate", with the marker counted because
	// the marker is drawn inside the column.
	int widest = 1;
	for (const pager_candidate& one : pager.candidates) {
		int width = grapheme::string_width(one.text, policy);
		if (pager_marker(one.kind) != '\0')
			++width;
		widest = std::max(widest, width);
		// A header is drawn across the page, so the page is at least as wide
		// as the widest header it holds (#371).
		if (one.group != 0)
			widest = std::max(widest, grapheme::string_width(pager_group_title(one.group), policy));
	}
	// A candidate wider than the screen gets the screen and is clipped by the
	// surface's own rule; it does not get to make the column width meaningless.
	// AND NEVER SO WIDE THAT THE GUTTER WRAPS THE COLUMN (#268): at 65534
	// columns or more a screen-wide entry plus its gutter does not fit the
	// uint16 the grid holds it in, and a column width of 0 or 1 is a division by
	// zero below or a grid of thousands of columns. Two cells of a 65535-wide
	// screen are nothing anybody can see.
	grid.entry_width =
		static_cast<std::uint16_t>(std::min<int>({widest, columns, UINT16_MAX - gutter}));
	grid.column_width = static_cast<std::uint16_t>(grid.entry_width + gutter);

	// The last column needs no gutter after it, which is why the width is added
	// back before the division rather than subtracted from the column.
	const int fit = (static_cast<int>(columns) + gutter) / static_cast<int>(grid.column_width);
	// Never more columns than there are candidates: four names do not get ten
	// columns, and a surface as wide as the terminal for a two-item list would
	// be the pager claiming space it drew nothing in.
	grid.columns = static_cast<std::uint16_t>(
		std::min<std::size_t>(static_cast<std::size_t>(std::max(1, fit)), grid.count));

	const std::size_t needed =
		grouped(pager) ? walk_rows(pager, grid.columns,
		                           [](std::size_t, std::uint8_t, std::size_t, std::size_t) {
			                           return false;
		                           })
		               : (grid.count + grid.columns - 1) / grid.columns;
	grid.rows = clamp_u16(needed);
	grid.visible_rows = std::min(grid.rows, max_rows);

	// The scroll offset, clamped and then made to contain the selection. Both
	// halves are here rather than in the mover, so that a resize - which changes
	// `visible_rows` and nothing else - cannot leave the selection off screen.
	const std::uint16_t furthest = static_cast<std::uint16_t>(grid.rows - grid.visible_rows);
	std::uint16_t first = std::min(pager.scroll_row, furthest);
	const std::size_t selected = std::min(pager.selected, grid.count - 1);
	const std::uint16_t selected_row = clamp_u16(row_of(pager, grid.columns, selected));
	if (selected_row < first)
		first = selected_row;
	else if (selected_row >= static_cast<std::uint16_t>(first + grid.visible_rows))
		first = static_cast<std::uint16_t>(selected_row - grid.visible_rows + 1);
	grid.first_row = first;
	return grid;
}

std::string_view pager_file_sequence(const file_palette::palette& colors, pager_kind kind,
                                     std::string_view name) noexcept {
	// The header argues every branch; this is `lister::color_of`'s chain with
	// the modes the pager lacks taken out, in the same order.
	if (!colors.live)
		return {};
	using file_kind = file_palette::color_kind;
	switch (kind) {
		case pager_kind::directory:
			return colors.seq(file_kind::dir);
		case pager_kind::symlink:
			return colors.link_as_target ? std::string_view{}
			                             : colors.seq(file_kind::link);
		case pager_kind::executable:
			if (colors.colored(file_kind::exec))
				return colors.seq(file_kind::exec);
			// `ex=00`: back to the extension entries, ls.c's fall-through.
			break;
		case pager_kind::file:
			// The ordinary file IS ls.c's C_FILE: extension entry, then `fi`.
			break;
		case pager_kind::plain:
		case pager_kind::word:
			return {};
	}
	if (const file_palette::color_ext* entry = colors.match_extension(name))
		return entry->seq;
	return colors.seq(file_kind::file);
}

surface render_pager(cluster_pool& pool, const pager_state& pager, const pager_grid& grid,
                     const pager_pens& pens, const file_palette::palette* colors,
                     const grapheme::width_policy& policy) {
	surface page;
	render_pager(page, pool, pager, grid, pens, colors, policy);
	return page;
}

void render_pager(surface& page, cluster_pool& pool, const pager_state& pager,
                  const pager_grid& grid, const pager_pens& pens,
                  const file_palette::palette* colors, const grapheme::width_policy& policy) {
	// Everything a fresh surface would be, so what is drawn below cannot depend
	// on what `page` held before - only the cells' capacity carries over.
	page.cursor() = cursor_placement{};
	if (grid.empty() || grid.columns == 0) {
		page.resize(0, 0);
		return;
	}

	// As wide as the columns it drew, minus the gutter the last one does not
	// need. Never wider than the terminal: `measure_pager` capped the entry at
	// the width and fitted at least one column, so this cannot exceed it.
	const std::uint16_t width =
		static_cast<std::uint16_t>(grid.columns * grid.column_width - gutter);
	page.resize(width, grid.visible_rows);
	// The picture is exactly as wide as the columns it drew, never as wide as
	// the terminal: A-6 says this surface is the pager's own, and a caller that
	// wants it centred or padded does that when it composites. layout.cpp
	// deliberately does neither - it copies it flush left, which is where every
	// shell's pager has always been.

	tl::small_string marker(1, ' ');
	// One grid row: a group's header, or the entries `[first, end)`.
	const auto draw_row = [&](std::uint16_t row, std::uint8_t header, std::size_t first,
	                          std::size_t end) {
		if (header != 0) {
			(void)page.write(pool, row, 0, pager_group_title(header), pens.header, policy);
			return;
		}
		for (std::size_t at = first; at < end; ++at) {
			const auto column = static_cast<std::uint16_t>(at - first);
			const pager_candidate& one = pager.candidates[at];
			// A menu open on nothing (#371) highlights nothing.
			const bool is_selected = !pager.unselected && at == pager.selected;
			const style& pen = is_selected ? pens.selected : pens.entry;
			const std::uint16_t start =
				static_cast<std::uint16_t>(column * grid.column_width);

			// The whole entry slot carries the pen, not only the glyphs. A
			// selection drawn as a reverse-video BAR is what every pager looks
			// like; painting only the letters would leave a ragged highlight
			// whose width was the candidate's rather than the column's.
			for (std::uint16_t at_column = start;
			     at_column < start + grid.entry_width && at_column < page.columns();
			     ++at_column) {
				cell& one_cell = page.at(row, at_column);
				one_cell = blank_cell;
				one_cell.pen = pen;
			}

			// THE FILE PALETTE COLOURS THE NAME AND ONLY THE NAME (#229), which
			// is `ls`'s own footprint - the sequence wraps the filename, never
			// the padding, and never the `-F` marker (`ls --classify` prints the
			// marker after the colour's reset).
			//
			// WHY THE SELECTION WINS WHOLE rather than compositing reverse video
			// over the file colour: `LS_COLORS` may say anything - a background,
			// a dim blue - and reversing an arbitrary pen is a legibility
			// lottery the one row the user is acting on cannot afford. zsh's
			// menu selection does the same (its `ma` capability REPLACES the
			// entry's list-colour) and fish's selected-row pens replace too;
			// the bar stays the one thing on the menu that is always the
			// terminal's own contrast.
			//
			// WHY THE SEQUENCE IS APPLIED OVER `pens.entry` rather than over a
			// reset pen: the sequence's own parameters are honoured verbatim
			// either way, and what it does NOT state is the menu's to decide.
			// Today `pens.entry` is `style{}` - byte-identical to the reset `ls`
			// emits before each name - and the day a theme dims the pager, a
			// name that tore the theme's background out from under itself would
			// be the wrong parity to keep.
			//
			// PER-ROW COST: `pager_file_sequence` is table reads plus ls.c's
			// suffix walk, `apply_sgr_parameters` is a constexpr scan of a
			// dozen bytes; nothing here allocates, which is what the
			// every-keystroke repaint of a narrowing menu requires.
			style name_pen = pen;
			if (!is_selected && colors != nullptr) {
				const std::string_view seq =
					pager_file_sequence(*colors, one.kind, one.text);
				if (file_palette::sequence_colors(seq))
					name_pen = apply_sgr_parameters(seq, name_pen);
			}

			const std::uint16_t after =
				page.write(pool, row, start, one.text, name_pen, policy);
			const char mark = pager_marker(one.kind);
			if (mark != '\0') {
				marker[0] = mark;
				page.write(pool, row, after, marker, pen, policy);
			}
		}
	};

	const std::size_t top = grid.first_row;
	const std::size_t bottom = top + grid.visible_rows;
	if (!grouped(pager)) {
		for (std::uint16_t row = 0; row < grid.visible_rows; ++row) {
			const std::size_t first = (top + row) * grid.columns;
			if (first >= grid.count)
				break;
			draw_row(row, 0, first, std::min(grid.count, first + grid.columns));
		}
		return;
	}
	(void)walk_rows(pager, grid.columns,
	                [&](std::size_t row, std::uint8_t header, std::size_t first, std::size_t end) {
		                if (row >= bottom)
			                return true;
		                if (row >= top)
			                draw_row(static_cast<std::uint16_t>(row - top), header, first, end);
		                return false;
	                });
}

// ---------------------------------------------------------------------------
// The operations.
// ---------------------------------------------------------------------------

void pager_move(pager_state& pager, std::int64_t by) {
	const std::int64_t count = static_cast<std::int64_t>(pager.candidates.size());
	if (count == 0) {
		pager.selected = 0;
		return;
	}
	// Wrapping, so Tab is a cycle. The modulus is taken twice because C++'s is
	// signed: `-1 % 5` is -1, and the second fold is what turns it into 4. `by`
	// is folded BEFORE the add: it is an extension's int64, and the sum of it and
	// the selection is not guaranteed to exist.
	std::int64_t at = static_cast<std::int64_t>(pager.selected % pager.candidates.size())
	                + by % count;
	at %= count;
	if (at < 0)
		at += count;
	pager.selected = static_cast<std::size_t>(at);
}

std::uint16_t popup_row_budget(std::uint16_t rows) noexcept {
	if (rows <= 1)
		return 0;
	return std::min<std::uint16_t>(popup_rows_default, static_cast<std::uint16_t>(rows - 1));
}

pager_grid measure_popup(const pager_state& pager, std::uint16_t rows) noexcept {
	pager_grid grid;
	grid.count = pager.candidates.size();
	const std::uint16_t budget = popup_row_budget(rows);
	if (grid.count == 0 || budget == 0)
		return grid;
	grid.columns = 1;
	grid.rows = clamp_u16(grid.count);
	grid.visible_rows = std::min(grid.rows, budget);
	const std::uint16_t furthest = static_cast<std::uint16_t>(grid.rows - grid.visible_rows);
	std::uint16_t first = std::min(pager.scroll_row, furthest);
	const std::uint16_t selected = clamp_u16(pager.unselected ? 0 : pager.selected);
	if (selected < first)
		first = selected;
	else if (selected >= static_cast<std::uint16_t>(first + grid.visible_rows))
		first = static_cast<std::uint16_t>(selected - grid.visible_rows + 1);
	grid.first_row = first;
	return grid;
}

void pager_reveal(pager_state& pager, const pager_grid& grid) {
	if (grid.columns == 0 || grid.visible_rows == 0 || grid.count == 0) {
		pager.scroll_row = 0;
		return;
	}
	// The popup lists one candidate per row and draws no header rows.
	const std::uint16_t selected_row =
		pager.menu == complete_menu::popup ? clamp_u16(pager.selected)
		                                   : clamp_u16(row_of(pager, grid.columns, pager.selected));
	const std::uint16_t furthest =
		grid.rows > grid.visible_rows
			? static_cast<std::uint16_t>(grid.rows - grid.visible_rows)
			: 0;
	std::uint16_t first = std::min(pager.scroll_row, furthest);
	if (selected_row < first)
		first = selected_row;
	else if (selected_row >= static_cast<std::uint16_t>(first + grid.visible_rows))
		first = static_cast<std::uint16_t>(selected_row - grid.visible_rows + 1);
	pager.scroll_row = first;
}

const pager_candidate* pager_selected(const pager_state& pager) noexcept {
	if (pager.unselected || pager.selected >= pager.candidates.size())
		return nullptr;
	return &pager.candidates[pager.selected];
}

// ---------------------------------------------------------------------------
// F-30.
// ---------------------------------------------------------------------------

tl::small_string pager_common_prefix(const pager_state& pager) {
	if (pager.candidates.empty())
		return {};

	std::string_view shared{pager.candidates.front().text};
	for (const pager_candidate& candidate : pager.candidates) {
		const std::string_view one{candidate.text};
		std::size_t agree = 0;
		while (agree < shared.size() && agree < one.size() && shared[agree] == one[agree])
			++agree;
		shared = shared.substr(0, agree);
		if (shared.empty())
			break;
	}
	if (shared.empty())
		return {};

	// Back off to the last cluster boundary the agreement reached. Two names
	// agreeing on the first two bytes of a three-byte character agree on nothing
	// anybody can insert.
	const std::string_view whole{pager.candidates.front().text};
	std::size_t boundary = 0;
	for (std::size_t at = 0; at < whole.size();) {
		const std::size_t next = grapheme::next_boundary(whole, at);
		if (next > shared.size())
			break;
		boundary = next;
		at = next;
	}
	return tl::small_string{shared.substr(0, boundary)};
}

pager_decision decide_pager(const pager_state& pager, std::string_view typed, bool fold_case) {
	pager_decision answer;
	if (pager.candidates.empty())
		return answer;

	if (pager.candidates.size() == 1) {
		// One candidate is never ambiguous, and it inserts WHOLE - text plus its
		// kind's trailer - even when the user had already typed all of it. That
		// is what makes a second Tab on a finished word add the space rather
		// than open a pager over one entry.
		answer.what = pager_decision::kind::insert;
		pager_insertion(pager.candidates.front(), answer.text);
		return answer;
	}

	tl::small_string shared = pager_common_prefix(pager);
	// It must EXTEND what is there, not merely be longer than it. A history
	// search's candidates are whole lines and share a prefix that has nothing to
	// do with the query; inserting it would replace the line with a stranger's
	// beginning. Completion candidates start with the token by construction, so
	// this costs the ordinary case one comparison and buys the general case its
	// correctness.
	const std::string_view head = std::string_view{shared}.substr(0, std::min(shared.size(), typed.size()));
	const bool extends = shared.size() > typed.size() && head == typed;
	// Folded: as long as what is typed and different from it only in case.
	const auto lower = [](char c) {
		return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
	};
	const bool refolds = fold_case && shared.size() >= typed.size() && head != typed
	                     && std::equal(head.begin(), head.end(), typed.begin(), typed.end(),
	                                   [&](char a, char b) { return lower(a) == lower(b); });
	if (extends || refolds) {
		// The agreement goes further than the user has typed: insert it and stay
		// closed (F-30). No trailer - the candidates disagree about what comes
		// next, which is the whole reason there is more than one of them.
		answer.what = pager_decision::kind::insert;
		answer.text = std::move(shared);
		return answer;
	}

	answer.what = pager_decision::kind::open;
	return answer;
}

// ---------------------------------------------------------------------------
// The picker's picture (#251).
// ---------------------------------------------------------------------------

namespace {

// Rows of matches a picker shows at most: atuin's inline height and about what
// fish's history pager fills on an ordinary terminal.
constexpr std::uint16_t picker_rows_most = 10;

// Paints `text` - a slice of one entry, all of it inside or all of it outside a
// match - from `column`, one display line whatever it holds. A newline is a
// glyph, not a row break: the row is one line of a list. A tab is a space, and
// any other control is dropped by `write`, which is the surface's own rule.
std::uint16_t paint_slice(cluster_pool& pool, surface& page, std::uint16_t row,
                          std::uint16_t column, std::string_view text, const style& pen,
                          const style& newline_pen, const grapheme::width_policy& policy) {
	while (!text.empty() && column < page.columns()) {
		std::size_t stop = 0;
		while (stop < text.size() && text[stop] != '\n' && text[stop] != '\t')
			++stop;
		if (stop > 0)
			column = page.write(pool, row, column, text.substr(0, stop), pen, policy);
		if (stop == text.size())
			break;
		column = page.write(pool, row, column, text[stop] == '\n' ? "↵" : " ",
		                    text[stop] == '\n' ? newline_pen : pen, policy);
		text.remove_prefix(stop + 1);
	}
	return column;
}

} // namespace

std::uint16_t picker_visible_rows(std::uint16_t rows) noexcept {
	if (rows == 0)
		return picker_rows_most;
	const std::uint16_t budget = pager_row_budget(rows);
	if (budget <= 1)
		return 1;
	return std::min<std::uint16_t>(picker_rows_most, static_cast<std::uint16_t>(budget - 1));
}

surface render_picker(cluster_pool& pool, const picker_state& picker, std::uint16_t columns,
                      std::uint16_t max_rows, const picker_pens& pens,
                      const grapheme::width_policy& policy) {
	surface page;
	render_picker(page, pool, picker, columns, max_rows, pens, policy);
	return page;
}

void render_picker(surface& page, cluster_pool& pool, const picker_state& picker,
                   std::uint16_t columns, std::uint16_t max_rows, const picker_pens& pens,
                   const grapheme::width_policy& policy) {
	page.cursor() = cursor_placement{};
	if (!picker.active || columns == 0 || max_rows == 0) {
		page.resize(0, 0);
		return;
	}
	const std::size_t shown_rows =
		std::min<std::size_t>(picker.row_count, static_cast<std::size_t>(max_rows - 1));
	page.resize(columns, static_cast<std::uint16_t>(1 + shown_rows));

	// THE HEADER: the host's word for the filter, then where the selection is in
	// the list. Formatted into a stack buffer - this is every keystroke's repaint.
	char where[64];
	int written = 0;
	if (picker.total == 0)
		written = std::snprintf(where, sizeof(where), "  no matches");
	else
		written = std::snprintf(where, sizeof(where), "  %zu/%zu", picker.selected + 1,
		                        picker.total);
	std::uint16_t column = page.write(pool, 0, 0, picker.label, pens.header, policy);
	if (written > 0)
		page.write(pool, 0, column,
		           std::string_view{where, std::min<std::size_t>(static_cast<std::size_t>(written),
		                                                         sizeof(where) - 1)},
		           pens.header, policy);

	const std::size_t selected_row = picker.selected_row();
	style newline_pen = pens.entry;
	newline_pen.attrs = newline_pen.attrs | attribute::dim;
	for (std::size_t at = 0; at < shown_rows; ++at) {
		const picker_row& one = picker.rows[at];
		const std::uint16_t row = static_cast<std::uint16_t>(1 + at);
		const bool is_selected = at == selected_row;
		const style& pen = is_selected ? pens.selected : pens.entry;
		// The bar is the whole row, the pager's rule (render_pager says why).
		if (is_selected) {
			for (std::uint16_t x = 0; x < page.columns(); ++x) {
				cell& one_cell = page.at(row, x);
				one_cell = blank_cell;
				one_cell.pen = pen;
			}
		}
		style match_pen = pen;
		match_pen.attrs = match_pen.attrs | pens.match;
		style row_newline = is_selected ? pen : newline_pen;

		// The spans are sorted and disjoint (the host's promise, `picker_span`),
		// so the walk alternates plain and matched slices left to right.
		const std::string_view text{one.text};
		std::size_t from = 0;
		std::uint16_t x = 0;
		const std::size_t last_span =
			std::min<std::size_t>(static_cast<std::size_t>(one.first_span) + one.span_count,
			                      picker.spans.size());
		for (std::size_t s = one.first_span; s < last_span && x < page.columns(); ++s) {
			const picker_span& span = picker.spans[s];
			const std::size_t start = std::min<std::size_t>(span.start, text.size());
			const std::size_t end = std::min<std::size_t>(span.end, text.size());
			if (start < from || end <= start)
				continue;
			x = paint_slice(pool, page, row, x, text.substr(from, start - from), pen,
			                row_newline, policy);
			x = paint_slice(pool, page, row, x, text.substr(start, end - start), match_pen,
			                row_newline, policy);
			from = end;
		}
		if (from < text.size())
			paint_slice(pool, page, row, x, text.substr(from), pen, row_newline, policy);
	}
}

} // namespace lesh::leshper
