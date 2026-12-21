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
// goes (below the word by default, shrunk at the screen's bottom; with
// `placement = "above"`, above near the bottom with a reserve, above into rows
// the frame owns; shifted off the right edge), its rows (the configured
// columns, the width cap, the scrollbar), its documentation window, the
// theme's kind glyphs and its pens (the match spans, the selection band).
// Asserted as cell grids (N-3) out of `lay_out`.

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
          std::uint16_t reserve = 0, const popup_settings* look = nullptr,
          const kind_glyphs* kinds = nullptr, bool ascii = false) {
	layout_input in = input_for(s, "$ ");
	in.frame_top = frame_top;
	in.reserve_rows = reserve;
	in.popup_look = look;
	in.kinds = kinds;
	in.ascii = ascii;
	lay_out(into.pool, in, into.made);
	into.grid = rows_of(into.pool, into.made.screen);
}

// The popup as wide as its candidates (no cap), below the word.
const popup_settings* wide() {
	static const popup_settings look = [] {
		popup_settings made;
		made.max_width_permille = 1000;
		return made;
	}();
	return &look;
}

// Step 3's above-preferring placement, uncapped: what the placement tests
// written for it still assert.
const popup_settings* wide_above() {
	static const popup_settings look = [] {
		popup_settings made;
		made.max_width_permille = 1000;
		made.placement = popup_side::above;
		return made;
	}();
	return &look;
}

std::vector<offered> thirteen_files() {
	std::vector<offered> many;
	static const char* names[] = {"a0", "a1", "a2", "a3", "a4", "a5", "a6",
	                              "a7", "a8", "a9", "b0", "b1", "b2"};
	for (const char* one : names)
		many.push_back({one, pager_kind::file, pager_origin::none, {}});
	return many;
}

popup_settings with_columns(std::string_view spelled) {
	completion_settings set;
	EXPECT_EQ(set_completion_setting(set, "popup.columns", spelled), setting_status::ok) << spelled;
	set.popup.max_width_permille = 1000;
	return set.popup;
}

// A row with its trailing blanks gone, for a grid wider than what it shows.
std::string trimmed(const std::string& row) {
	const std::size_t end = row.find_last_not_of(' ');
	return end == std::string::npos ? std::string{} : row.substr(0, end + 1);
}

std::vector<std::string> trimmed(const std::vector<std::string>& grid) {
	std::vector<std::string> out;
	for (const std::string& row : grid)
		out.push_back(trimmed(row));
	return out;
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
	draw(f, popup_state("echo g", 5, g_commands()), 5, 0, wide());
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
	draw(f, popup_state("echo g", 5, g_commands()), 19, 0, wide_above());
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
	draw(f, s, 19, 0, wide_above());
	const std::uint16_t reserve = f.made.reserve_rows;
	ASSERT_EQ(reserve, 3u);
	// The popup closed; the line keeps the reserve and the prompt stays put.
	s.pager.clear();
	framed closed;
	draw(closed, s, 16, reserve, wide_above());
	EXPECT_EQ(closed.made.reserve_rows, 3u);
	EXPECT_EQ(closed.made.screen.rows(), 4u);
	EXPECT_EQ(closed.grid[3], "$ echo g                      ");
	// Reopened, it goes into the rows the reserve already owns.
	state again = popup_state("echo g", 5, g_commands());
	framed reopened;
	draw(reopened, again, 16, reserve, wide_above());
	EXPECT_EQ(reopened.made.reserve_rows, 3u);
	EXPECT_EQ(reopened.made.popup_rect.row, 0u);
	// And collapsed at accept: the line at the frame's top row.
	framed collapsed;
	draw(collapsed, s, 16, 0, wide_above());
	EXPECT_EQ(collapsed.made.screen.rows(), 1u);
	EXPECT_EQ(collapsed.grid[0], "$ echo g                      ");
}

TEST(LeshperPopupPlacement, RowsTheFrameOwnsAboveTakeItWithoutAReserve) {
	framed f;
	// Three rows of buffer above the word, the screen row unknown.
	draw(f, popup_state("a\nb\nc\necho g", 11, g_commands()), no_frame_top, 0, wide_above());
	EXPECT_EQ(f.made.reserve_rows, 0u);
	// The word starts at column 5 of its row, so the popup starts at 2.
	EXPECT_EQ(f.made.popup_rect, (rect{0, 2, 3, 21}));
	EXPECT_EQ(f.grid[3].substr(0, 6), "echo g");
	EXPECT_EQ(f.grid[0].substr(2, 7), " c gawk");
}

TEST(LeshperPopupPlacement, AWordNearTheRightEdgeShiftsThePopupLeft) {
	framed f;
	draw(f, popup_state("echo something g", 15, g_commands()), 5, 0, wide());
	const rect at = f.made.popup_rect;
	EXPECT_EQ(at.right(), 30) << "flush with the right edge, never past it";
	EXPECT_EQ(at.column, 9u);
	EXPECT_EQ(f.grid[1].substr(9), " c gawk" + std::string(14, ' '));
}

TEST(LeshperPopupPlacement, TheHeightIsTenRowsAndTheSelectionStaysVisible) {
	const std::vector<offered> many = thirteen_files();
	state s = popup_state("ls ", 3, many);
	s.pager.selected = 12;
	framed f;
	draw(f, s, 0);
	EXPECT_EQ(f.made.popup_rect.rows, 10u);
	EXPECT_EQ(f.grid[10].substr(3, 4), "f b2") << dump(f.grid);
	EXPECT_EQ(f.grid[1].substr(3, 4), "f a3");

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
	draw(f, popup_state("echo g", 5, g_commands()), 16, 0, wide_above());
	EXPECT_EQ(f.made.popup_rect, (rect{1, 4, 3, 21})) << dump(f.grid);
	EXPECT_EQ(f.made.reserve_rows, 0u);
	// Two free rows: above, on a reserve of three.
	framed g;
	draw(g, popup_state("echo g", 5, g_commands()), 17, 0, wide_above());
	EXPECT_EQ(g.made.popup_rect, (rect{0, 4, 3, 21})) << dump(g.grid);
	EXPECT_EQ(g.made.reserve_rows, 3u);
}

TEST(LeshperPopupPlacement, WithTheRowKnownBelowWinsOverOwnedRowsAbove) {
	framed f;
	draw(f, popup_state("a\nb\nc\necho g", 11, g_commands()), 2, 0, wide_above());
	EXPECT_EQ(f.made.popup_rect.row, 4u) << dump(f.grid);
	EXPECT_EQ(f.made.reserve_rows, 0u);
	// Near the bottom the owned rows take it, and no reserve is needed.
	framed g;
	draw(g, popup_state("a\nb\nc\necho g", 11, g_commands()), 16, 0, wide_above());
	EXPECT_EQ(g.made.popup_rect.row, 0u) << dump(g.grid);
	EXPECT_EQ(g.made.reserve_rows, 0u);
}

TEST(LeshperPopupPlacement, WhenNeitherSideFitsTheLargerOneTakesItShrunk) {
	const std::vector<offered> many = thirteen_files();
	// Eight rows: the popup wants seven. Four free below, three above.
	framed f;
	draw(f, popup_state("ls ", 3, many, 30, 8), 3, 0, wide_above());
	EXPECT_EQ(f.made.popup_rect.row, 1u) << dump(f.grid);
	EXPECT_EQ(f.made.popup_rect.rows, 4u);
	EXPECT_EQ(f.made.reserve_rows, 0u);
	// Two free below, five above: above, five rows on a reserve of five.
	framed g;
	draw(g, popup_state("ls ", 3, many, 30, 8), 5, 0, wide_above());
	EXPECT_EQ(g.made.popup_rect, (rect{0, 2, 5, g.made.popup_rect.columns})) << dump(g.grid);
	EXPECT_EQ(g.made.reserve_rows, 5u);
	EXPECT_EQ(g.made.screen.cursor().row, 5u);
}

TEST(LeshperPopupPens, MatchedLettersWearTheMatchPenAndTheSelectionIsABand) {
	framed f;
	draw(f, popup_state("echo g", 5, g_commands()), 5, 0, wide());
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
	in.popup_look = wide();
	lay_out(f.pool, in, f.made);
	f.grid = rows_of(f.pool, f.made.screen);
	EXPECT_EQ(f.made.popup_rect, (rect{1, 3, 5, 23})) << dump(f.grid);
	EXPECT_EQ(f.grid[1], "   ┌─────────────────────┐    ");
	EXPECT_EQ(f.grid[2].rfind("   │ c gawk ", 0), 0u) << f.grid[2];
}

// ---------------------------------------------------------------------------
// THE DEFAULT PLACEMENT (owner, 2026-12-21): below the word, shrunk to the
// free rows under it but never under three, the frame growing past the
// screen's bottom by the shortfall alone.
// ---------------------------------------------------------------------------

TEST(LeshperPopupBelow, AtTheBottomItShrinksToThreeRowsAndScrollsOnlyTheShortfall) {
	state s = popup_state("ls ", 3, thirteen_files(), 30, 20);
	framed f;
	// One free row under the prompt: three rows, two of them a scroll.
	draw(f, s, 18);
	EXPECT_EQ(f.made.popup_rect, (rect{1, 2, 3, f.made.popup_rect.columns})) << dump(f.grid);
	EXPECT_EQ(f.made.screen.rows(), 4u) << "the frame grew by the popup: 2 past the screen";
	EXPECT_EQ(f.made.reserve_rows, 0u) << "nothing goes above";
	EXPECT_EQ(f.made.screen.cursor().row, 0u) << "the prompt is the frame's top row";
	// Five free rows: five rows, nothing scrolls.
	framed g;
	draw(g, s, 14);
	EXPECT_EQ(g.made.popup_rect.rows, 5u) << dump(g.grid);
	EXPECT_EQ(14 + g.made.screen.rows(), 20) << "flush with the screen's bottom";
	// The prompt on the last row and a popup of two: two rows, both a scroll.
	framed h;
	draw(h, popup_state("echo g", 5, {g_commands()[0], g_commands()[1]}), 19);
	EXPECT_EQ(h.made.popup_rect.rows, 2u) << dump(h.grid);
	EXPECT_EQ(h.made.popup_rect.row, 1u);
	// Room for all of it: all of it.
	framed k;
	draw(k, s, 2);
	EXPECT_EQ(k.made.popup_rect.rows, 10u);
}

TEST(LeshperPopupBelow, OwnedRowsAboveDoNotPullItAbove) {
	framed f;
	draw(f, popup_state("a\nb\nc\necho g", 11, g_commands()), 16, 0, wide());
	EXPECT_EQ(f.made.popup_rect.row, 4u) << dump(f.grid);
	EXPECT_EQ(f.made.reserve_rows, 0u);
}

TEST(LeshperPopupBelow, MaxHeightCapsTheListAndTheScrollbarMarksTheOverflow) {
	popup_settings look;
	look.max_height = 4;
	state s = popup_state("ls ", 3, thirteen_files());
	s.pager.selected = 5;
	framed f;
	draw(f, s, 2, 0, &look);
	const std::vector<std::string> expected{
		"$ ls                          ",
		"   f a2│                      ",
		"   f a3▐                      ",
		"   f a4│                      ",
		"   f a5│                      ",
	};
	EXPECT_EQ(f.grid, expected) << dump(f.grid);
	// The bar wears the theme's chrome roles.
	const panel_pens& pens = default_panel_pens();
	EXPECT_EQ(f.made.screen.at(1, 7).pen, layer_pen(pens[panel_role::scrollbar], pens[panel_role::panel]));
	EXPECT_EQ(f.made.screen.at(2, 7).pen,
	          layer_pen(pens[panel_role::scrollbar_thumb], pens[panel_role::panel]));
	// Off, the cell is padding again; and a list that fits has no bar.
	look.scrollbar = false;
	framed g;
	draw(g, s, 2, 0, &look);
	EXPECT_EQ(g.grid[1], "   f a2                       ") << dump(g.grid);
	framed h;
	draw(h, popup_state("echo g", 5, g_commands()), 5, 0, wide());
	EXPECT_EQ(h.grid[1], "     c gawk                   ") << dump(h.grid);
}

// ---------------------------------------------------------------------------
// THE LAYOUT IS CONFIGURATION (owner, 2026-12-21): columns, the width cap and
// the truncation order.
// ---------------------------------------------------------------------------

std::vector<offered> described() {
	return {
		{"gawk", pager_kind::executable, pager_origin::command, {{0, 1}}},
		{"gbuiltin", pager_kind::word, pager_origin::builtin, {{0, 1}}},
		{"git", pager_kind::executable, pager_origin::command, {{0, 1}}},
	};
}

// `git` carries a description of its own; the others fall back to the origin.
state described_state(std::uint16_t columns = 60) {
	state s = popup_state("echo g", 5, described(), columns);
	pager_candidate& git = s.pager.candidates[2];
	const std::string_view text = "the stupid content tracker";
	git.description_at = static_cast<std::uint32_t>(s.pager.descriptions.size());
	git.description_length = static_cast<std::uint16_t>(text.size());
	s.pager.descriptions.append(text);
	return s;
}

TEST(LeshperPopupLook, TheDefaultIsKindLabelAndADimDescription) {
	framed f;
	draw(f, described_state(80), 5);
	const std::vector<std::string> expected{
		"$ echo g",
		"     c gawk",
		"     c gbuiltin                    builtin",
		"     c git      the stupid content tracker",
	};
	EXPECT_EQ(trimmed(f.grid), expected) << dump(f.grid);
	EXPECT_EQ(f.made.popup_rect, (rect{1, 4, 3, 39})) << dump(f.grid);
	const panel_pens& pens = default_panel_pens();
	EXPECT_EQ(f.made.screen.at(3, 40).pen, layer_pen(pens[panel_role::detail], pens[panel_role::panel]))
		<< "the description is dim";
	EXPECT_EQ(f.made.screen.at(2, 5).pen,
	          layer_pen(pens[panel_role::kind_command], pens[panel_role::panel]));
}

TEST(LeshperPopupLook, ColumnsAreAnOrderedListOfGroups) {
	// The label first, the source two cells after it, then the kind glyph:
	// the label is the popup's first column, so the popup starts one padding
	// cell left of the word.
	const popup_settings look = with_columns("label,source:2;kind");
	framed f;
	draw(f, described_state(), 5, 0, &look);
	const std::vector<std::string> expected{
		"$ echo g",
		"       gawk      command c",
		"       gbuiltin  command c",
		"       git       command c",
	};
	EXPECT_EQ(trimmed(f.grid), expected) << dump(f.grid);
	EXPECT_EQ(f.made.popup_rect, (rect{1, 6, 3, 21}));
	// A column no candidate fills is left out: there is no origin on a file.
	const popup_settings origin = with_columns("kind;label;origin");
	const std::vector<offered> files = thirteen_files();
	framed g;
	draw(g, popup_state("ls ", 3, {files[0], files[1]}), 0, 0, &origin);
	EXPECT_EQ(g.grid[1], "   f a0                       ") << dump(g.grid);
	EXPECT_EQ(g.made.popup_rect.columns, 6u);
}

TEST(LeshperPopupLook, PastTheWidthCapTheDescriptionGivesFirstThenTheLabel) {
	// Natural: 1 + kind 1 + 1 + label 8 + 1 + description 26 + 1 = 39.
	popup_settings look;
	look.max_width_cells = 30;
	look.max_width_permille = 0;
	framed f;
	draw(f, described_state(), 5, 0, &look);
	EXPECT_EQ(f.made.popup_rect.columns, 30u) << dump(f.grid);
	const std::vector<std::string> cut{
		"$ echo g",
		"     c gawk",
		"     c gbuiltin           builtin",
		"     c git      the stupid conte…",
	};
	EXPECT_EQ(trimmed(f.grid), cut) << dump(f.grid);
	// Narrower than a description of three cells: it goes, and the label is cut.
	look.max_width_cells = 9;
	framed g;
	draw(g, described_state(), 5, 0, &look);
	EXPECT_EQ(g.made.popup_rect.columns, 9u) << dump(g.grid);
	const std::vector<std::string> narrow{
		"$ echo g",
		"     c gawk",
		"     c gbui…",
		"     c git",
	};
	EXPECT_EQ(trimmed(g.grid), narrow) << dump(g.grid);
}

TEST(LeshperPopupLook, TheCapIsAFractionOfTheScreenByDefault) {
	// 60% of 40 columns is 24.
	framed f;
	draw(f, described_state(40), 5);
	EXPECT_EQ(f.made.popup_rect.columns, 24u) << dump(f.grid);
	EXPECT_EQ(trimmed(f.grid[3]), "     c git      the stupid…") << dump(f.grid);
	EXPECT_EQ(trimmed(f.grid[2]), "     c gbuiltin     builtin") << dump(f.grid);
}

// ---------------------------------------------------------------------------
// THE DOCUMENTATION WINDOW (`doc = { enabled = true }`).
// ---------------------------------------------------------------------------

TEST(LeshperPopupDoc, TheSelectedDescriptionWrapsInABoxBesideThePopup) {
	popup_settings look;
	look.doc = true;
	look.doc_max_width = 14;
	look.columns[2] = popup_column{};   // no description column: just kind and label
	look.columns[1] = popup_column{popup_field::label, 1, 1};
	look.column_count = 2;
	state s = described_state();
	s.pager.selected = 2;
	framed f;
	draw(f, s, 5, 0, &look);
	const std::vector<std::string> expected{
		"$ echo g",
		"     c gawk      the stupid",
		"     c gbuiltin  content",
		"     c git       tracker",
	};
	EXPECT_EQ(trimmed(f.grid), expected) << dump(f.grid);
	EXPECT_EQ(f.made.doc_rect, (rect{1, 16, 3, 14}));
	const panel_pens& pens = default_panel_pens();
	EXPECT_EQ(f.made.screen.at(1, 17).pen, layer_pen(pens[panel_role::doc], pens[panel_role::panel]));
	// Nothing selected, or off: no box.
	s.pager.unselected = true;
	framed g;
	draw(g, s, 5, 0, &look);
	EXPECT_EQ(g.made.doc_rect, rect{});
	s.pager.unselected = false;
	look.doc = false;
	framed h;
	draw(h, s, 5, 0, &look);
	EXPECT_EQ(h.made.doc_rect, rect{});
}

TEST(LeshperPopupDoc, WithNoRoomRightItGoesLeft) {
	popup_settings look;
	look.doc = true;
	look.doc_max_width = 12;
	look.column_count = 2;
	state s = popup_state("echo something g", 15, described(), 30);
	pager_candidate& git = s.pager.candidates[2];
	const std::string_view text = "one two three four five six";
	git.description_at = 0;
	git.description_length = static_cast<std::uint16_t>(text.size());
	s.pager.descriptions.append(text);
	s.pager.selected = 2;
	framed f;
	draw(f, s, 2, 0, &look);
	const rect popup = f.made.popup_rect;
	const rect doc = f.made.doc_rect;
	EXPECT_EQ(doc.right(), popup.column) << dump(f.grid);
	EXPECT_EQ(doc.columns, 12u);
	EXPECT_EQ(doc.rows, 3u) << "ten cells of text a row: three rows";
	EXPECT_EQ(trimmed(f.grid[1]), "   one two     c gawk") << dump(f.grid);
	EXPECT_EQ(trimmed(f.grid[2]), "   three four  c gbuiltin") << dump(f.grid);
	EXPECT_EQ(trimmed(f.grid[3]), "   five six    c git") << dump(f.grid);
}

// ---------------------------------------------------------------------------
// THE KIND GLYPHS ARE THE THEME'S (owner, 2026-12-21).
// ---------------------------------------------------------------------------

TEST(LeshperPopupKinds, ThePresetAndAnOverrideComeFromTheThemesTable) {
	kind_glyphs kinds;
	kinds.preset = kind_preset::nerd;
	framed f;
	draw(f, popup_state("echo g", 5, g_commands()), 5, 0, wide(), &kinds);
	EXPECT_EQ(trimmed(f.grid[1]), "     \xef\x84\xa0 gawk") << dump(f.grid);
	// An override for one kind keeps the preset for the rest.
	kinds.own[static_cast<std::size_t>(item_kind::command)].assign(">");
	framed g;
	draw(g, popup_state("ls ", 3, {thirteen_files()[0], {"bin", pager_kind::directory, pager_origin::none, {}}}), 0, 0, wide(),
	     &kinds);
	EXPECT_EQ(trimmed(g.grid[1]), "   \xef\x85\x9b a0") << dump(g.grid);
	EXPECT_EQ(trimmed(g.grid[2]), "   \xef\x81\xbb bin") << dump(g.grid);
	framed h;
	draw(h, popup_state("echo g", 5, g_commands()), 5, 0, wide(), &kinds);
	EXPECT_EQ(h.grid[1].substr(0, 10), "     > gaw") << dump(h.grid);
}

TEST(LeshperPopupKinds, TheAsciiSetFallsBackToTheLetters) {
	kind_glyphs kinds;
	kinds.preset = kind_preset::nerd;
	kinds.own[static_cast<std::size_t>(item_kind::file)].assign("\xe2\x97\x8f");   // a dot, not ASCII
	kinds.own[static_cast<std::size_t>(item_kind::directory)].assign("D");
	framed f;
	draw(f, popup_state("ls ", 3, {thirteen_files()[0], {"bin", pager_kind::directory, pager_origin::none, {}}}), 0, 0,
	     wide(), &kinds, true);
	EXPECT_EQ(f.grid[1].substr(0, 7), "   f a0") << dump(f.grid);
	EXPECT_EQ(f.grid[2].substr(0, 8), "   D bin") << "a plain-ASCII override is its own fallback";
}

TEST(LeshperPopupKinds, TheTableNamesItsKindsAndChecksAGlyph) {
	EXPECT_EQ(item_kind_named("directory"), item_kind::directory);
	EXPECT_EQ(item_kind_named("dir"), item_kind::directory);
	EXPECT_EQ(item_kind_named("link"), item_kind::symlink);
	EXPECT_EQ(item_kind_named("nope"), item_kind::none);
	EXPECT_TRUE(kind_glyph_ok("\xef\x84\xa0"));
	EXPECT_FALSE(kind_glyph_ok("a\tb"));
	EXPECT_FALSE(kind_glyph_ok(std::string(17, 'x')));
	const kind_glyphs letters;
	EXPECT_EQ(letters.glyph(item_kind::branch).unicode, "b");
}

// ---------------------------------------------------------------------------
// The settings' spelling.
// ---------------------------------------------------------------------------

TEST(LeshperPopupSettings, TheColumnsAndTheWidthParseAndSpellBack) {
	completion_settings set;
	setting_scratch scratch;
	EXPECT_EQ(completion_setting(set, "popup.columns", scratch), "kind;label,description");
	ASSERT_EQ(set_completion_setting(set, "popup.columns", "label,description:2;kind"), setting_status::ok);
	EXPECT_EQ(set.popup.column_count, 3u);
	EXPECT_EQ(set.popup.columns[1], (popup_column{popup_field::description, 0, 2}));
	EXPECT_EQ(set.popup.columns[2], (popup_column{popup_field::kind, 1, 1}));
	EXPECT_EQ(completion_setting(set, "popup.columns", scratch), "label,description:2;kind");
	for (const char* bad : {"", "kind", "label,label", "label;nope", "label:x", "label:9", "label,"})
		EXPECT_EQ(set_completion_setting(set, "popup.columns", bad), setting_status::bad_value) << bad;
	EXPECT_EQ(completion_setting(set, "popup.max_width", scratch), "0.6");
	ASSERT_EQ(set_completion_setting(set, "popup.max_width", "40"), setting_status::ok);
	EXPECT_EQ(set.popup.max_width_cells, 40u);
	EXPECT_EQ(completion_setting(set, "popup.max_width", scratch), "40");
	ASSERT_EQ(set_completion_setting(set, "popup.max_width", "0.75"), setting_status::ok);
	EXPECT_EQ(set.popup.max_width_permille, 750u);
	EXPECT_EQ(set.popup.max_width_cells, 0u);
	EXPECT_EQ(completion_setting(set, "popup.max_width", scratch), "0.75");
	for (const char* bad : {"0", "0.0", "1.5", "1", "0.1234", "x", "1001"})
		if (std::string_view{bad} != "1")
			EXPECT_EQ(set_completion_setting(set, "popup.max_width", bad), setting_status::bad_value) << bad;
	ASSERT_EQ(set_completion_setting(set, "popup.max_width", "1"), setting_status::ok);
	EXPECT_EQ(completion_setting(set, "popup.max_width", scratch), "1.0");
	EXPECT_EQ(set_completion_setting(set, "popup.placement", "above"), setting_status::ok);
	EXPECT_EQ(set.popup.placement, popup_side::above);
	EXPECT_EQ(set_completion_setting(set, "popup.max_height", "0"), setting_status::bad_value);
	EXPECT_EQ(set_completion_setting(set, "popup.doc.enabled", "true"), setting_status::ok);
	EXPECT_TRUE(set.popup.doc);
	for (const std::string_view name : completion_setting_names)
		EXPECT_FALSE(completion_setting(set, name, scratch).empty()) << name;
}
