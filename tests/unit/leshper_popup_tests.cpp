#include "leshper/layout.h"
#include "leshper/panel.h"
#include "leshper/state.h"
#include "leshper/surface.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The completion popup (ADR-0023 step 3, #381) as the FRAME draws it: where it
// goes (below mid-screen, above near the bottom with a reserve, above into
// rows the frame owns, shifted off the right edge), its rows (kind letter,
// label, detail) and its pens (the match spans, the selection band). Asserted
// as cell grids (N-3) out of `lay_out`.

using namespace lesh::leshper;

namespace {

std::string glyphs_of(const cluster_pool& pool, const surface& painted, std::uint16_t row) {
	std::string out;
	for (std::uint16_t column = 0; column < painted.columns(); ++column) {
		const cell& one = painted.at(row, column);
		if (!one.glyph.is_continuation())
			out.append(pool.cluster_of(one.glyph));
	}
	return out;
}

std::vector<std::string> rows_of(const cluster_pool& pool, const surface& painted) {
	std::vector<std::string> out;
	for (std::uint16_t row = 0; row < painted.rows(); ++row)
		out.push_back(glyphs_of(pool, painted, row));
	return out;
}

struct offered {
	std::string_view text;
	pager_kind kind = pager_kind::word;
	pager_origin origin = pager_origin::none;
	std::vector<panel_span> spans;
};

// A line with the popup open over the word that starts at byte `from` and
// runs to the end of the buffer.
state popup_state(std::string_view buffer, std::size_t from, const std::vector<offered>& list,
                  std::uint16_t columns = 30, std::uint16_t rows = 20) {
	state s;
	s.buffer.replace(s.buffer.begin_position(), s.buffer.begin_position(), buffer);
	s.cursor = s.buffer.end_position();
	s.columns = columns;
	s.rows = rows;
	for (const offered& one : list) {
		pager_candidate made;
		made.text.assign(one.text);
		made.kind = one.kind;
		made.origin = static_cast<std::uint8_t>(one.origin);
		made.first_span = static_cast<std::uint32_t>(s.pager.spans.size());
		for (const panel_span& span : one.spans)
			s.pager.spans.push_back(span);
		made.span_count = static_cast<std::uint16_t>(one.spans.size());
		s.pager.candidates.push_back(made);
	}
	s.pager.open = true;
	s.pager.menu = complete_menu::popup;
	s.pager.replace_from = position::from_byte_offset(from);
	s.pager.replace_to = s.buffer.end_position();
	return s;
}

std::vector<offered> g_commands() {
	return {
		{"gawk", pager_kind::executable, pager_origin::command, {{0, 1}}},
		{"gbuiltin", pager_kind::word, pager_origin::builtin, {{0, 1}}},
		{"gfunc", pager_kind::word, pager_origin::function, {{0, 1}}},
	};
}

struct framed {
	cluster_pool pool;
	layout made;
	std::vector<std::string> grid;
};

void draw(framed& into, const state& s, std::uint16_t frame_top = no_frame_top,
          std::uint16_t reserve = 0) {
	layout_input in = input_for(s, "$ ");
	in.frame_top = frame_top;
	in.reserve_rows = reserve;
	lay_out(into.pool, in, into.made);
	into.grid = rows_of(into.pool, into.made.screen);
}

std::string dump(const std::vector<std::string>& grid) {
	std::string out;
	for (const std::string& row : grid)
		out.append("|").append(row).append("|\n");
	return out;
}

} // namespace

TEST(LeshperPopupPlacement, MidScreenItOpensBelowUnderTheWord) {
	framed f;
	draw(f, popup_state("echo g", 5, g_commands()), 5);
	// The label column starts at the word's first cell (column 7); the kind
	// letter and the left padding sit to its left.
	const std::vector<std::string> expected{
		"$ echo g                      ",
		"     c gawk                   ",
		"     c gbuiltin  builtin      ",
		"     c gfunc    function      ",
	};
	EXPECT_EQ(f.grid, expected) << dump(f.grid);
	EXPECT_EQ(f.made.popup_rect, (rect{1, 4, 3, 21}));
	EXPECT_EQ(f.made.reserve_rows, 0u);
	EXPECT_EQ(f.made.screen.cursor().row, 0u) << "the prompt did not move";
	EXPECT_EQ(f.made.screen.cursor().column, 8u);
}

TEST(LeshperPopupPlacement, WithTheScreenRowUnknownItOpensBelow) {
	framed f;
	draw(f, popup_state("echo g", 5, g_commands()));
	EXPECT_EQ(f.made.popup_rect.row, 1u);
	EXPECT_EQ(f.made.reserve_rows, 0u) << "no reserve on a guess";
}

TEST(LeshperPopupPlacement, NearTheBottomItOpensAboveOnAReserve) {
	framed f;
	// The prompt on the screen's last row: below would scroll.
	draw(f, popup_state("echo g", 5, g_commands()), 19);
	const std::vector<std::string> expected{
		"     c gawk                   ",
		"     c gbuiltin  builtin      ",
		"     c gfunc    function      ",
		"$ echo g                      ",
	};
	EXPECT_EQ(f.grid, expected) << dump(f.grid);
	EXPECT_EQ(f.made.reserve_rows, 3u);
	EXPECT_EQ(f.made.above_rows, 3u);
	EXPECT_EQ(f.made.popup_rect, (rect{0, 4, 3, 21}));
	EXPECT_EQ(f.made.screen.cursor().row, 3u) << "the edit line sits under the reserve";
}

TEST(LeshperPopupPlacement, AReserveOutlivesThePopupAndIsNotMadeTwice) {
	framed f;
	state s = popup_state("echo g", 5, g_commands());
	draw(f, s, 19);
	const std::uint16_t reserve = f.made.reserve_rows;
	ASSERT_EQ(reserve, 3u);
	// The popup closed; the line keeps the reserve and the prompt stays put.
	s.pager.clear();
	framed closed;
	draw(closed, s, 16, reserve);
	EXPECT_EQ(closed.made.reserve_rows, 3u);
	EXPECT_EQ(closed.made.screen.rows(), 4u);
	EXPECT_EQ(closed.grid[3], "$ echo g                      ");
	// Reopened, it goes into the rows the reserve already owns.
	state again = popup_state("echo g", 5, g_commands());
	framed reopened;
	draw(reopened, again, 16, reserve);
	EXPECT_EQ(reopened.made.reserve_rows, 3u);
	EXPECT_EQ(reopened.made.popup_rect.row, 0u);
	// And collapsed at accept: the line at the frame's top row.
	framed collapsed;
	draw(collapsed, s, 16, 0);
	EXPECT_EQ(collapsed.made.screen.rows(), 1u);
	EXPECT_EQ(collapsed.grid[0], "$ echo g                      ");
}

TEST(LeshperPopupPlacement, RowsTheFrameOwnsAboveTakeItWithoutAReserve) {
	framed f;
	// Three rows of buffer above the word, the screen row unknown.
	draw(f, popup_state("a\nb\nc\necho g", 11, g_commands()));
	EXPECT_EQ(f.made.reserve_rows, 0u);
	// The word starts at column 5 of its row, so the popup starts at 2.
	EXPECT_EQ(f.made.popup_rect, (rect{0, 2, 3, 21}));
	EXPECT_EQ(f.grid[3].substr(0, 6), "echo g");
	EXPECT_EQ(f.grid[0].substr(2, 7), " c gawk");
}

TEST(LeshperPopupPlacement, AWordNearTheRightEdgeShiftsThePopupLeft) {
	framed f;
	draw(f, popup_state("echo something g", 15, g_commands()), 5);
	const rect at = f.made.popup_rect;
	EXPECT_EQ(at.right(), 30) << "flush with the right edge, never past it";
	EXPECT_EQ(at.column, 9u);
	EXPECT_EQ(f.grid[1].substr(9), " c gawk" + std::string(14, ' '));
}

TEST(LeshperPopupPlacement, TheHeightIsTenRowsAndTheSelectionStaysVisible) {
	std::vector<offered> many;
	static const char* names[] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6",
	                              "a7", "a8", "a9", "b0", "b1", "b2"};
	for (const char* one : names)
		many.push_back({one, pager_kind::file, pager_origin::none, {}});
	state s = popup_state("ls ", 3, many);
	s.pager.selected = 12;
	framed f;
	draw(f, s, 0);
	EXPECT_EQ(f.made.popup_rect.rows, 10u);
	EXPECT_EQ(f.grid[10].substr(3, 6), "f b2  ") << dump(f.grid);
	EXPECT_EQ(f.grid[1].substr(3, 6), "f a3  ");

	// A short screen clamps it.
	state small = popup_state("ls ", 3, many, 30, 6);
	framed g;
	draw(g, small, 0);
	EXPECT_EQ(g.made.popup_rect.rows, 5u);
}

// B3 by the space on each side (the owner's rule, B15): the popup's own
// height decides, not the ten-row maximum.
TEST(LeshperPopupPlacement, AShortPopupNearTheBottomStillFitsBelow) {
	framed f;
	// Three free rows under the prompt, three candidates: below, no scroll.
	draw(f, popup_state("echo g", 5, g_commands()), 16);
	EXPECT_EQ(f.made.popup_rect, (rect{1, 4, 3, 21})) << dump(f.grid);
	EXPECT_EQ(f.made.reserve_rows, 0u);
	// Two free rows: above, on a reserve of three.
	framed g;
	draw(g, popup_state("echo g", 5, g_commands()), 17);
	EXPECT_EQ(g.made.popup_rect, (rect{0, 4, 3, 21})) << dump(g.grid);
	EXPECT_EQ(g.made.reserve_rows, 3u);
}

TEST(LeshperPopupPlacement, WithTheRowKnownBelowWinsOverOwnedRowsAbove) {
	framed f;
	draw(f, popup_state("a\nb\nc\necho g", 11, g_commands()), 2);
	EXPECT_EQ(f.made.popup_rect.row, 4u) << dump(f.grid);
	EXPECT_EQ(f.made.reserve_rows, 0u);
	// Near the bottom the owned rows take it, and no reserve is needed.
	framed g;
	draw(g, popup_state("a\nb\nc\necho g", 11, g_commands()), 16);
	EXPECT_EQ(g.made.popup_rect.row, 0u) << dump(g.grid);
	EXPECT_EQ(g.made.reserve_rows, 0u);
}

TEST(LeshperPopupPlacement, WhenNeitherSideFitsTheLargerOneTakesItShrunk) {
	std::vector<offered> many;
	static const char* names[] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6",
	                              "a7", "a8", "a9", "b0", "b1", "b2"};
	for (const char* one : names)
		many.push_back({one, pager_kind::file, pager_origin::none, {}});
	// Eight rows: the popup wants seven. Four free below, three above.
	framed f;
	draw(f, popup_state("ls ", 3, many, 30, 8), 3);
	EXPECT_EQ(f.made.popup_rect.row, 1u) << dump(f.grid);
	EXPECT_EQ(f.made.popup_rect.rows, 4u);
	EXPECT_EQ(f.made.reserve_rows, 0u);
	// Two free below, five above: above, five rows on a reserve of five.
	framed g;
	draw(g, popup_state("ls ", 3, many, 30, 8), 5);
	EXPECT_EQ(g.made.popup_rect, (rect{0, 2, 5, g.made.popup_rect.columns})) << dump(g.grid);
	EXPECT_EQ(g.made.reserve_rows, 5u);
	EXPECT_EQ(g.made.screen.cursor().row, 5u);
}

TEST(LeshperPopupPens, MatchedLettersWearTheMatchPenAndTheSelectionIsABand) {
	framed f;
	draw(f, popup_state("echo g", 5, g_commands()), 5);
	const panel_pens& pens = default_panel_pens();
	const surface& screen = f.made.screen;
	// Row 1 is selected: the selection band over the panel, across the list
	// (the padding cells keep the panel pen), and the matched `g` in the match
	// pen over it.
	const style row = layer_pen(pens[panel_role::selection], pens[panel_role::panel]);
	EXPECT_EQ(screen.at(1, 4).pen, pens[panel_role::panel]);
	EXPECT_EQ(screen.at(1, 6).pen, row);
	EXPECT_EQ(screen.at(1, 23).pen, row);
	EXPECT_EQ(screen.at(1, 7).pen, layer_pen(pens[panel_role::match], row));
	EXPECT_EQ(screen.at(1, 8).pen, row);
	// Row 2 is not: the panel pen, the match pen on its `g`, the dim detail.
	EXPECT_EQ(screen.at(2, 8).pen, pens[panel_role::panel]);
	EXPECT_EQ(screen.at(2, 7).pen, layer_pen(pens[panel_role::match], pens[panel_role::panel]));
	EXPECT_EQ(screen.at(2, 23).pen, layer_pen(pens[panel_role::detail], pens[panel_role::panel]));
	EXPECT_EQ(screen.at(2, 5).pen, layer_pen(pens[panel_role::kind_command], pens[panel_role::panel]));
	// The quiet roles are readable on the panel (B11).
	EXPECT_NE(screen.at(2, 23).pen.fg, screen.at(2, 23).pen.bg);
}

TEST(LeshperPopupPens, OpenOnNothingDrawsNoBand) {
	framed f;
	state s = popup_state("echo g", 5, g_commands());
	s.pager.unselected = true;
	draw(f, s, 5);
	const panel_pens& pens = default_panel_pens();
	const style plain = pens[panel_role::panel];
	const style band = layer_pen(pens[panel_role::selection], plain);
	for (std::uint16_t row = 1; row <= 3; ++row)
		for (std::uint16_t column : {6, 12, 23})
			EXPECT_NE(f.made.screen.at(row, column).pen, band) << row << "," << column;
	EXPECT_EQ(f.made.screen.at(1, 6).pen, plain);
}

TEST(LeshperPopupPens, TheBelowMenuIsNotDrawnAsAPopup) {
	framed f;
	state s = popup_state("echo g", 5, g_commands());
	s.pager.menu = complete_menu::select;
	draw(f, s, 5);
	EXPECT_EQ(f.made.popup_rect, rect{});
	EXPECT_TRUE(f.made.page_shown);
}

TEST(LeshperPopupPens, ATallerBorderComesFromTheTheme) {
	framed f;
	state s = popup_state("echo g", 5, g_commands());
	panel_chrome chrome;
	chrome.border = border_style::single;
	layout_input in = input_for(s, "$ ");
	in.frame_top = 5;
	in.chrome = &chrome;
	lay_out(f.pool, in, f.made);
	f.grid = rows_of(f.pool, f.made.screen);
	EXPECT_EQ(f.made.popup_rect, (rect{1, 3, 5, 23})) << dump(f.grid);
	EXPECT_EQ(f.grid[1], "   ┌─────────────────────┐    ");
	EXPECT_EQ(f.grid[2].rfind("   │ c gawk ", 0), 0u) << f.grid[2];
}
