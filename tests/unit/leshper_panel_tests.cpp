#include "leshper/panel.h"

#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/effect.h"
#include "leshper/event.h"
#include "leshper/host.h"
#include "leshper/keymap.h"
#include "leshper/layout.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "leshper/surface.h"
#include "leshper/theme.h"
#include "substrate/grapheme.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The panel core (ADR-0023 step 1, #381): the size rule, the placement rule,
// the renderers, the clip stack and z-order, the theme's roles, the key layer
// and the actions. The picture is asserted as a CELL GRID (N-3), by
// `render_panel` for one panel's own surface and by `lay_out` for the frame.

using namespace lesh::leshper;
namespace grapheme = lesh::grapheme;
namespace tl = lesh::tl;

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

// A one-list panel definition: a box holding a list of `columns` flex columns.
panel_definition list_panel(panel_placement placement = panel_placement::below,
                            std::size_t columns = 1) {
	panel_definition def;
	def.name.assign("test");
	def.config.placement = placement;
	panel_view_def view;
	view.name.assign("search");
	panel_node root;
	root.kind = panel_component::box;
	const std::uint16_t box = view.tree.add(root);
	panel_node list;
	list.kind = panel_component::list;
	const std::uint16_t node = view.tree.add(list, box);
	for (std::size_t c = 0; c < columns; ++c)
		view.tree.add_column(node, panel_column{});
	def.views.push_back(std::move(view));
	return def;
}

panel_node& list_node(panel_definition& def) {
	return const_cast<panel_node&>(def.views[0].tree.nodes()[1]);
}

// A window of `rows` one-cell rows.
void fill(panel_window& window, const std::vector<std::string>& rows) {
	window.begin();
	for (const std::string& one : rows) {
		window.add_row();
		window.add_cell(one);
	}
	window.total = rows.size();
}

std::vector<std::string> paint(cluster_pool& pool, const panel_definition& def,
                               const panel_window& window, const panel_slot_state* slot,
                               std::uint16_t rows, std::uint16_t columns, bool ascii = false,
                               const panel_chrome* chrome = nullptr) {
	panel_paint what;
	what.definition = &def;
	what.window = &window;
	what.slot = slot;
	what.ascii = ascii;
	what.chrome = chrome;
	surface into;
	render_panel(into, pool, what, rows, columns);
	return rows_of(pool, into);
}

} // namespace

// --- Size --------------------------------------------------------------------

TEST(LeshperPanelSize, MinWinsOverMax) {
	panel_axis axis;
	axis.min = panel_extent{8, 0};
	axis.max = panel_extent{5, 0};
	EXPECT_EQ(resolve_axis(axis, 40, 40, 3, true), 8u);
	EXPECT_EQ(resolve_axis(axis, 40, 6, 3, true), 6u) << "never more than is available";
}

TEST(LeshperPanelSize, AFractionIsOfTheScreenAndShrinkFollowsTheContent) {
	panel_axis half;
	half.max = panel_extent{0, 500};
	EXPECT_EQ(resolve_axis(half, 30, 29, 100, true), 15u);
	EXPECT_EQ(resolve_axis(half, 30, 29, 4, true), 4u) << "fzf's ~: as tall as the content";
	EXPECT_EQ(resolve_axis(half, 30, 29, 4, false), 15u);
	panel_axis fixed;
	fixed.fixed = panel_extent{7, 0};
	EXPECT_EQ(resolve_axis(fixed, 30, 29, 4, true), 7u);
}

TEST(LeshperPanelSize, TheBandBudgetIsThePagersOwn) {
	// `max_height = 0.5` and the edit line's last row: `pager_row_budget`.
	const panel_config config;
	for (std::uint16_t rows = 2; rows < 60; ++rows)
		EXPECT_EQ(band_rows(config, rows, static_cast<std::uint16_t>(rows - 1), 0xFFFF),
		          pager_row_budget(rows))
			<< rows;
}

TEST(LeshperPanelSize, DistributeSharesFlexAndFreezesWhatAMinOrMaxMoved) {
	std::array<panel_axis, 3> sizes{};
	sizes[0].fixed = panel_extent{4, 0};
	sizes[2].max = panel_extent{3, 0};
	const std::array<std::uint16_t, 3> natural{};
	const std::array<bool, 3> flex{true, true, true};
	std::array<std::uint16_t, 3> out{};
	distribute(sizes.data(), natural.data(), flex.data(), 3, 20, 20, out.data());
	EXPECT_EQ(out[0], 4u);
	EXPECT_EQ(out[2], 3u);
	EXPECT_EQ(out[1], 13u) << "what the capped one gave up goes to the other flex child";
}

// --- The clip stack ----------------------------------------------------------

TEST(LeshperPanelClip, APushIntersectsAndAWriteStaysInside) {
	clip_stack clips{rect{0, 0, 3, 10}};
	ASSERT_TRUE(clips.push(rect{1, 2, 5, 4}));
	EXPECT_EQ(clips.top(), (rect{1, 2, 2, 4}));
	cluster_pool pool;
	surface s{10, 3};
	(void)clip_write(s, pool, clips.top(), 1, 0, "abcdefgh", style{}, grapheme::default_width_policy);
	EXPECT_EQ(glyphs_of(pool, s, 1), "  cdef    ") << "clipped on the left and on the right";
	(void)clip_write(s, pool, clips.top(), 0, 0, "zz", style{}, grapheme::default_width_policy);
	EXPECT_EQ(glyphs_of(pool, s, 0), "          ") << "a row outside the clip writes nothing";
	clips.pop();
	EXPECT_EQ(clips.top(), (rect{0, 0, 3, 10}));
}

TEST(LeshperPanelClip, AWideClusterCutByAnEdgeIsNotDrawn) {
	cluster_pool pool;
	surface s{6, 1};
	(void)clip_write(s, pool, rect{0, 0, 1, 3}, 0, 0, "a中b", style{}, grapheme::default_width_policy);
	EXPECT_EQ(glyphs_of(pool, s, 0), "a中   ");
	surface t{6, 1};
	(void)clip_write(t, pool, rect{0, 0, 1, 2}, 0, 0, "a中b", style{}, grapheme::default_width_policy);
	EXPECT_EQ(glyphs_of(pool, t, 0), "a     ");
}

TEST(LeshperPanelClip, TheStackRefusesAPushPastItsDepth) {
	clip_stack clips{rect{0, 0, 10, 10}};
	for (std::size_t i = 1; i < clip_stack::depth; ++i)
		ASSERT_TRUE(clips.push(rect{0, 0, 10, 10}));
	EXPECT_FALSE(clips.push(rect{0, 0, 10, 10}));
}

// --- The window --------------------------------------------------------------

TEST(LeshperPanelWindow, SpansSnapToClustersAndAdjacentOnesMerge) {
	panel_window window;
	window.begin();
	window.add_row();
	window.add_cell("aé b");   // é is two bytes, [1, 3)
	window.add_span(2, 3);       // inside é: snapped back to [1, 3)
	window.add_span(3, 4);       // touches: merged into [1, 4)
	window.add_span(5, 9);       // clamped to the text: [5, 5) is empty, dropped
	const panel_cell* one = window.cell(window.row(0), 0);
	ASSERT_NE(one, nullptr);
	ASSERT_EQ(one->span_count, 1u);
	EXPECT_EQ(window.spans_of(*one)[0], (panel_span{1, 4}));
}

TEST(LeshperPanelWindow, ARefillReusesItsStorage) {
	panel_window window;
	fill(window, {"one", "two", "three"});
	fill(window, {"x"});
	EXPECT_EQ(window.row_count(), 1u);
	EXPECT_EQ(window.cell(window.row(0), 0)->text, "x");
}

// --- The tree ----------------------------------------------------------------

TEST(LeshperPanelTree, ChildrenAreContiguousOrRefused) {
	panel_tree tree;
	const std::uint16_t root = tree.add(panel_node{});
	EXPECT_EQ(tree.add(panel_node{}), no_node) << "one root";
	panel_node box;
	const std::uint16_t a = tree.add(box, root);
	const std::uint16_t b = tree.add(box, a);
	ASSERT_NE(b, no_node);
	EXPECT_EQ(tree.add(box, root), no_node) << "the root's run is broken by its grandchild";
	panel_node list;
	list.kind = panel_component::list;
	const std::uint16_t l = tree.add(list, a);
	EXPECT_EQ(tree.add(box, l), no_node) << "only a box has children";
	EXPECT_TRUE(tree.add_column(l, panel_column{}));
	EXPECT_FALSE(tree.add_column(b, panel_column{}));
}

// --- Rendering ---------------------------------------------------------------

TEST(LeshperPanelList, RowsTopDownWithTheSelectionAReverseBand) {
	cluster_pool pool;
	const panel_definition def = list_panel();
	panel_window window;
	fill(window, {"alpha", "beta", "gamma"});
	panel_slot_state slot;
	slot.selected = 1;
	panel_paint what;
	what.definition = &def;
	what.window = &window;
	what.slot = &slot;
	surface into;
	render_panel(into, pool, what, 3, 8);
	EXPECT_EQ(rows_of(pool, into), (std::vector<std::string>{"alpha   ", "beta    ", "gamma   "}));
	// The panel's background is palette 8 (B11) and the selection is reverse
	// video over it, the whole row wide.
	EXPECT_EQ(into.at(0, 7).pen.bg, color::of_index(8));
	EXPECT_TRUE(has(into.at(1, 7).pen.attrs, attribute::reverse));
	EXPECT_FALSE(has(into.at(0, 0).pen.attrs, attribute::reverse));
}

TEST(LeshperPanelList, TheBottomLayoutPutsRowZeroNextToTheInput) {
	cluster_pool pool;
	panel_definition def = list_panel();
	list_node(def).bottom = true;
	panel_window window;
	fill(window, {"newest", "older"});
	EXPECT_EQ(paint(pool, def, window, nullptr, 3, 6),
	          (std::vector<std::string>{"      ", "older ", "newest"}));
}

TEST(LeshperPanelList, NumbersLabelTheNearestRows) {
	cluster_pool pool;
	panel_definition def = list_panel();
	list_node(def).numbers = true;
	panel_window window;
	fill(window, {"a", "b", "c"});
	EXPECT_EQ(paint(pool, def, window, nullptr, 3, 5),
	          (std::vector<std::string>{"1 a  ", "2 b  ", "3 c  "}));
}

TEST(LeshperPanelList, TheMarkerSitsOnTheSelectedRow) {
	cluster_pool pool;
	const panel_definition def = list_panel();
	panel_window window;
	fill(window, {"a", "b"});
	panel_slot_state slot;
	slot.selected = 1;
	panel_chrome chrome;
	chrome.marker = glyph_pair{"▶", ">"};
	EXPECT_EQ(paint(pool, def, window, &slot, 2, 4, false, &chrome),
	          (std::vector<std::string>{"  a ", "▶ b "}));
	EXPECT_EQ(paint(pool, def, window, &slot, 2, 4, true, &chrome),
	          (std::vector<std::string>{"  a ", "> b "}));
}

TEST(LeshperPanelList, ColumnsAlignAndMatchedBytesWearTheMatchPen) {
	cluster_pool pool;
	panel_definition def = list_panel(panel_placement::below, 2);
	panel_column right;
	right.width.fixed = panel_extent{4, 0};
	right.align = panel_align::right;
	const_cast<panel_column&>(def.views[0].tree.columns()[0]) = right;
	panel_window window;
	window.begin();
	window.add_row();
	window.add_cell("1s");
	window.add_cell("git commit");
	window.add_span(4, 7);
	window.total = 1;
	panel_paint what;
	what.definition = &def;
	what.window = &window;
	surface into;
	render_panel(into, pool, what, 1, 16);
	EXPECT_EQ(rows_of(pool, into), (std::vector<std::string>{"  1s git commit "}));
	const auto attrs = [&](std::uint16_t column) { return into.at(0, column).pen.attrs; };
	EXPECT_FALSE(has(attrs(8), attribute::underline));
	EXPECT_TRUE(has(attrs(9), attribute::bold) && has(attrs(9), attribute::underline)) << "c";
	EXPECT_TRUE(has(attrs(11), attribute::underline)) << "m";
	EXPECT_FALSE(has(attrs(12), attribute::underline));
}

TEST(LeshperPanelList, ScaleStylesMapAValueToAScaleRole) {
	panel_column column;
	column.scaled = true;
	column.scale = {100, 1000, 10000, 60000};
	EXPECT_EQ(scale_role(column, 5), panel_role::scale_1);
	EXPECT_EQ(scale_role(column, 100), panel_role::scale_2);
	EXPECT_EQ(scale_role(column, 9999), panel_role::scale_3);
	EXPECT_EQ(scale_role(column, 60000), panel_role::scale_5);
	// The scale's roles: 1/3/5 alias `command.builtin` / `string.single` /
	// `command.unknown` (B11).
	const panel_pens& pens = default_panel_pens();
	EXPECT_EQ(pens[panel_role::scale_1].fg, color::of_index(2));
	EXPECT_EQ(pens[panel_role::scale_3].fg, color::of_index(3));
	EXPECT_EQ(pens[panel_role::scale_5].fg, color::of_index(1));
	EXPECT_EQ(pens[panel_role::scale_2], pens[panel_role::scale_1]) << "its parent";
}

TEST(LeshperPanelList, FormattersRunAtFillTime) {
	tl::small_string out;
	format_duration(350, out);
	EXPECT_EQ(out, "350ms");
	format_duration(1234, out);
	EXPECT_EQ(out, "1.2s");
	format_duration(125'000, out);
	EXPECT_EQ(out, "2m05s");
	format_age(3 * 86'400 + 5, out);
	EXPECT_EQ(out, "3d ago");
	format_count(1234, out);
	EXPECT_EQ(out, "1.2k");
}

TEST(LeshperPanelChrome, ABorderTitleAndFooterInTheFrame) {
	cluster_pool pool;
	panel_definition def = list_panel();
	def.config.chrome.set = panel_chrome_override::border;
	def.config.chrome.values.border = border_style::rounded;
	def.slots[0] = panel_slot_spec{panel_slot_kind::literal, tl::small_string{"lesh"}};
	def.slots[5] = panel_slot_spec{panel_slot_kind::position, {}};
	panel_window window;
	fill(window, {"one", "two"});
	panel_slot_state slot;
	EXPECT_EQ(paint(pool, def, window, &slot, 4, 9),
	          (std::vector<std::string>{"╭lesh───╮", "│one    │", "│two    │", "╰────1/2╯"}));
}

TEST(LeshperPanelChrome, EveryGlyphHasAnAsciiFallback) {
	cluster_pool pool;
	panel_definition def = list_panel();
	def.config.chrome.set = panel_chrome_override::border;
	def.config.chrome.values.border = border_style::double_line;
	panel_window window;
	fill(window, {"x"});
	EXPECT_EQ(paint(pool, def, window, nullptr, 3, 4, true),
	          (std::vector<std::string>{"+==+", "|x |", "+==+"}));
	for (const border_style one : {border_style::single, border_style::rounded,
	                               border_style::double_line, border_style::heavy}) {
		const border_glyphs& g = border_glyphs_of(one);
		for (const glyph_pair& pair : {g.top_left, g.top, g.top_right, g.left, g.right,
		                               g.bottom_left, g.bottom, g.bottom_right, g.tee_left,
		                               g.tee_right, g.tee_down, g.tee_up})
			for (const char c : pair.ascii)
				EXPECT_LT(static_cast<unsigned char>(c), 0x80u);
	}
}

TEST(LeshperPanelChrome, UnframedHeaderIsARowOfItsOwnWithHints) {
	cluster_pool pool;
	panel_definition def = list_panel();
	def.slots[0] = panel_slot_spec{panel_slot_kind::literal, tl::small_string{"lesh"}};
	def.slots[2] = panel_slot_spec{panel_slot_kind::hints, {}};
	keymap map;
	tl::small_string keys;
	ASSERT_TRUE(parse_key_notation("<Esc>", keys));
	map.bind(keys, "panel_close");
	ASSERT_TRUE(parse_key_notation("<C-m>", keys));
	map.bind(keys, "panel_accept_line");
	ASSERT_TRUE(parse_key_notation("<C-n>", keys));
	map.bind(keys, "panel_next");   // no hint label: not listed
	derive_hints(map, def.hints);
	EXPECT_NE(std::string_view{def.hints}.find("<esc>: exit"), std::string_view::npos) << std::string_view{def.hints};
	EXPECT_NE(std::string_view{def.hints}.find(": run"), std::string_view::npos) << std::string_view{def.hints};
	EXPECT_EQ(std::string_view{def.hints}.find("<c-n>"), std::string_view::npos) << std::string_view{def.hints};
	panel_window window;
	fill(window, {"a"});
	const std::vector<std::string> rows = paint(pool, def, window, nullptr, 2, 40);
	EXPECT_EQ(rows[0].substr(0, 4), "lesh");
	EXPECT_EQ(rows[0].substr(40 - def.hints.size()), std::string{def.hints});
	EXPECT_EQ(rows[1].substr(0, 1), "a");
}

TEST(LeshperPanelChrome, TheShadowIsAOneCellOffset) {
	cluster_pool pool;
	panel_definition def = list_panel();
	def.config.chrome.set = panel_chrome_override::shadow;
	def.config.chrome.values.shadow = true;
	panel_window window;
	fill(window, {"ab"});
	panel_paint what;
	what.definition = &def;
	what.window = &window;
	surface into;
	render_panel(into, pool, what, 2, 3);
	EXPECT_EQ(into.at(1, 2).pen, default_panel_pens()[panel_role::shadow]);
	EXPECT_EQ(glyphs_of(pool, into, 0), "ab ");
}

// --- The theme ---------------------------------------------------------------

TEST(LeshperPanelTheme, RolesAliasTheShellThemeAndFollowIt) {
	registry reg;
	std::uint32_t option = 0;
	ASSERT_EQ(lesh_style_intern(&reg, "panel.kind.option", &option), LESH_OK);
	std::uint32_t keyword = 0;
	ASSERT_EQ(lesh_style_intern(&reg, "keyword", &keyword), LESH_OK);
	EXPECT_LT(keyword, option) << "the alias's target was interned first";
	style_table table;
	table.sync(reg.styles);
	EXPECT_EQ(table.over(option, style{}).fg, color::of_index(5)) << "keyword's palette 5";

	// A user theme that recolours `keyword` recolours the option kind with it.
	table.bind(keyword, style{color::of_index(4)});
	EXPECT_EQ(table.over(option, style{}).fg, color::of_index(4));
	// An explicit pen for the role wins; unbinding it goes back to the alias.
	table.bind(option, style{color::of_index(3)});
	EXPECT_EQ(table.over(option, style{}).fg, color::of_index(3));
	table.unbind(option);
	EXPECT_EQ(table.over(option, style{}).fg, color::of_index(4));
}

// The gap steps 1-2 shipped with: the quiet roles were `comment`'s palette 8,
// the panel's own background, so a detail, a hint, a number and a border were
// drawn invisible. Each is the default foreground dimmed, which reads on any
// background, and none of them shares a colour with the panel.
TEST(LeshperPanelTheme, TheQuietRolesAreReadableOnThePanel) {
	const panel_pens& pens = default_panel_pens();
	const style background = pens[panel_role::panel];
	for (const panel_role role : {panel_role::border, panel_role::detail, panel_role::hint,
	                              panel_role::number, panel_role::header, panel_role::footer,
	                              panel_role::scrollbar, panel_role::title}) {
		const style pen = layer_pen(pens[role], background);
		EXPECT_EQ(pen.fg.kind, color_kind::terminal_default) << panel_roles[static_cast<std::size_t>(role)].name;
		EXPECT_NE(pen.fg, pen.bg) << panel_roles[static_cast<std::size_t>(role)].name;
		EXPECT_TRUE(has(pen.attrs, attribute::dim)) << panel_roles[static_cast<std::size_t>(role)].name;
	}
}

TEST(LeshperPanelTheme, FileKindsAliasThePathRoles) {
	const panel_pens& pens = default_panel_pens();
	EXPECT_EQ(pens[panel_role::kind_directory], find_default_style("path.directory")->pen);
	EXPECT_EQ(pens[panel_role::kind_executable], find_default_style("path.executable")->pen);
	EXPECT_EQ(pens[panel_role::kind_symlink], find_default_style("path.link")->pen);
	EXPECT_EQ(pens[panel_role::kind_file], find_default_style("path.file")->pen);
}

TEST(LeshperPanelTheme, TheBackgroundIsPaletteEightAndTheSelectionAnAttribute) {
	const panel_pens& pens = default_panel_pens();
	EXPECT_EQ(pens[panel_role::panel].bg, color::of_index(8));
	EXPECT_EQ(pens[panel_role::panel].fg.kind, color_kind::terminal_default);
	EXPECT_TRUE(has(pens[panel_role::selection].attrs, attribute::reverse));
	EXPECT_EQ(pens[panel_role::selection].bg.kind, color_kind::terminal_default);
	EXPECT_EQ(pens[panel_role::border_focus], pens[panel_role::border]) << "falls back to its parent";
}

TEST(LeshperPanelTheme, ResolvingAThemeSeesAnOverrideOfTheBackground) {
	registry reg;
	std::array<std::uint32_t, panel_role_count> ids{};
	for (std::size_t r = 0; r < panel_role_count; ++r)
		ASSERT_EQ(lesh_style_intern(&reg, panel_roles[r].name.data(), &ids[r]), LESH_OK);
	style_table table;
	table.sync(reg.styles);
	table.bind(ids[0], style{color::of_default(), color::of_index(0)});
	panel_pens pens;
	resolve_panel_pens(table, ids, pens);
	EXPECT_EQ(pens[panel_role::panel].bg, color::of_index(0));
	EXPECT_EQ(pens[panel_role::detail], *default_pen_of(find_role("panel.detail")))
		<< "still the default's";
}

// --- Placement in the frame --------------------------------------------------

namespace {

struct frame {
	cluster_pool pool;
	panel_definition def;
	panel_window window;
	panel_slot_state slot;
	layout_input in;

	frame(panel_placement placement, std::uint16_t columns, std::uint16_t rows)
	    : def(list_panel(placement)) {
		in.prompt = "$ ";
		in.buffer = "ls";
		in.cursor = position::from_byte_offset(2);
		in.columns = columns;
		in.rows = rows;
	}

	void open(std::vector<std::string> rows) {
		fill(window, rows);
		in.panels[0] = layout_input::panel_input{&def, &slot, &window, true};
		in.panel_count = 1;
	}

	std::vector<std::string> picture() { return rows_of(pool, lay_out(pool, in).screen); }
};

} // namespace

TEST(LeshperPanelPlacement, BelowTakesItsRowsUnderTheEditLine) {
	frame f(panel_placement::below, 8, 10);
	f.open({"one", "two"});
	const layout made = lay_out(f.pool, f.in);
	EXPECT_EQ(rows_of(f.pool, made.screen),
	          (std::vector<std::string>{"$ ls    ", "one     ", "two     "}));
	EXPECT_EQ(made.pager_rows, 2u);
	EXPECT_EQ(made.edit_rows(), 1u);
	EXPECT_EQ(made.screen.cursor().row, 0u);
}

TEST(LeshperPanelPlacement, BelowIsClampedToHalfTheScreen) {
	frame f(panel_placement::below, 8, 6);
	f.open({"1", "2", "3", "4", "5"});
	EXPECT_EQ(f.picture().size(), 4u) << "one edit row and three of the five";
}

TEST(LeshperPanelPlacement, AboveTakesTheTopRowsAndTheLineMovesDown) {
	frame f(panel_placement::above, 8, 10);
	f.open({"one", "two"});
	const layout made = lay_out(f.pool, f.in);
	EXPECT_EQ(rows_of(f.pool, made.screen),
	          (std::vector<std::string>{"one     ", "two     ", "$ ls    "}));
	EXPECT_EQ(made.above_rows, 2u);
	EXPECT_EQ(made.screen.cursor().row, 2u);
	EXPECT_EQ(made.screen.cursor().column, 4u);
}

TEST(LeshperPanelPlacement, AFloatOpensBelowTheCursorAndGrowsTheFrame) {
	frame f(panel_placement::floating, 12, 10);
	f.def.config.row = 1;
	f.open({"ab", "cd"});
	const layout made = lay_out(f.pool, f.in);
	EXPECT_EQ(rows_of(f.pool, made.screen),
	          (std::vector<std::string>{"$ ls        ", "    ab      ", "    cd      "}));
}

TEST(LeshperPanelPlacement, AFloatFlipsIntoOwnedRowsWhenBelowWillNotFit) {
	frame f(panel_placement::floating, 12, 4);
	f.in.buffer = "a\nb\nc\nls";
	f.in.cursor = position::from_byte_offset(8);
	f.def.config.row = 1;
	f.def.config.column = 0;
	f.open({"xx", "yy"});
	const layout made = lay_out(f.pool, f.in);
	// The cursor is on the screen's last row: below does not fit, so the
	// float flips to end one row above the line, over rows the frame owns.
	EXPECT_EQ(rows_of(f.pool, made.screen),
	          (std::vector<std::string>{"$ a         ", "b xx        ", "c yy        ", "ls          "}));
}

TEST(LeshperPanelPlacement, AFloatShrinksTowardItsMinimumThenGivesUp) {
	panel_config config;
	config.placement = panel_placement::floating;
	config.row = 1;
	config.height.min = panel_extent{2, 0};
	// Five rows wanted, the anchor on row 2 of a 5-row terminal, nothing owned
	// above: below has two rows (3 and 4), and two is the minimum.
	float_placement placed = place_float(config, 5, 4, 2, 0, 3, 5, 20);
	ASSERT_TRUE(placed.shown);
	EXPECT_EQ(placed.at, (rect{3, 0, 2, 4}));
	EXPECT_EQ(placed.grow, 2u);
	config.height.min = panel_extent{3, 0};
	placed = place_float(config, 5, 4, 3, 0, 1, 5, 20);
	EXPECT_FALSE(placed.shown) << "one row below, nothing owned above: not shown";
}

TEST(LeshperPanelPlacement, AFloatShiftsLeftToStayOnScreen) {
	panel_config config;
	config.placement = panel_placement::floating;
	config.row = 1;
	const float_placement placed = place_float(config, 1, 6, 0, 8, 1, 10, 10);
	ASSERT_TRUE(placed.shown);
	EXPECT_EQ(placed.at.column, 4u);
}

TEST(LeshperPanelPlacement, AResizeIsTheSameFunctionAtTheNewSize) {
	frame f(panel_placement::below, 8, 10);
	f.open({"1", "2", "3", "4"});
	EXPECT_EQ(f.picture().size(), 5u);
	f.in.rows = 4;
	EXPECT_EQ(f.picture().size(), 3u) << "half of four is two";
	const layout resized = reflow(f.pool, f.in, resize_event{8, 10});
	EXPECT_EQ(resized.screen.rows(), 5u);
}

TEST(LeshperPanelPlacement, FloatsStackByZindexAndTiesByOpenOrder) {
	cluster_pool pool;
	panel_definition low = list_panel(panel_placement::floating);
	low.config.row = 1;
	low.config.zindex = 100;
	panel_definition high = list_panel(panel_placement::floating);
	high.config.row = 1;
	high.config.zindex = 50;
	panel_window a;
	fill(a, {"AAAA"});
	panel_window b;
	fill(b, {"bb"});
	layout_input in;
	in.prompt = "$ ";
	in.columns = 10;
	in.rows = 5;
	in.panels[0] = layout_input::panel_input{&low, nullptr, &a, false};
	in.panels[1] = layout_input::panel_input{&high, nullptr, &b, false};
	in.panel_count = 2;
	EXPECT_EQ(glyphs_of(pool, lay_out(pool, in).screen, 1), "  AAAA    ")
		<< "the higher zindex is on top whatever the open order";
	high.config.zindex = 100;
	EXPECT_EQ(glyphs_of(pool, lay_out(pool, in).screen, 1), "  bbAA    ")
		<< "a tie: the later open is on top";
}

TEST(LeshperPanelPlacement, ABandAndTheEditLineNeverOverlap) {
	frame f(panel_placement::below, 8, 3);
	f.open({"1", "2", "3", "4"});
	f.in.buffer = "aaaaaaaaaaaaaaaaaaaaaa";
	f.in.cursor = position::from_byte_offset(22);
	const layout made = lay_out(f.pool, f.in);
	EXPECT_EQ(made.pager_rows, 1u);
	EXPECT_EQ(made.edit_rows(), 2u);
	EXPECT_EQ(glyphs_of(f.pool, made.screen, 2), "1       ");
}

TEST(LeshperPanelPlacement, NothingOpenIsTheOldPictureByteForByte) {
	cluster_pool pool;
	layout_input in;
	in.prompt = "$ ";
	in.buffer = "echo";
	in.cursor = position::from_byte_offset(4);
	in.columns = 10;
	in.rows = 4;
	const layout made = lay_out(pool, in);
	EXPECT_EQ(made.panel_count, 0u);
	EXPECT_EQ(made.screen.rows(), 1u);
	EXPECT_EQ(made.page().rows(), 0u);
}

TEST(LeshperLayoutReuse, AReusedLayoutWithPanelsEqualsAFreshOne) {
	frame f(panel_placement::below, 12, 10);
	f.open({"one", "two"});
	panel_definition floating = list_panel(panel_placement::floating);
	floating.config.row = 1;
	panel_window window;
	fill(window, {"pop"});
	layout reused;
	lay_out(f.pool, f.in, reused);
	f.in.panels[1] = layout_input::panel_input{&floating, nullptr, &window, false};
	f.in.panel_count = 2;
	lay_out(f.pool, f.in, reused);
	EXPECT_EQ(reused, lay_out(f.pool, f.in));
	f.in.panel_count = 0;
	lay_out(f.pool, f.in, reused);
	EXPECT_EQ(reused, lay_out(f.pool, f.in)) << "the slots the last picture used are emptied";
}

// --- The key layer and the actions -------------------------------------------

namespace {

// A host with one source: rows of text, the query as a substring filter.
class rows_host final : public host {
public:
	explicit rows_host(std::vector<std::string> rows) : entries(std::move(rows)) {}

	[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
		return LESH_COMMAND_UNKNOWN;
	}
	[[nodiscard]] bool carry_out(const want_completion&, completion_candidates&) override {
		return false;
	}
	[[nodiscard]] bool carry_out(const want_panel& what, panel_rows& answer) override {
		if (what.closing) {
			++closed;
			accepted = what.accepted;
			return true;
		}
		if (what.source != 7)
			return false;
		const std::string query{what.query == nullptr ? "" : what.query, what.query_length};
		matched.clear();
		for (const std::string& one : entries)
			if (one.find(query) != std::string::npos)
				matched.push_back(&one);
		cells.clear();
		rows.clear();
		cells.reserve(matched.size());
		for (std::size_t at = what.first; at < matched.size() && at < what.first + what.count; ++at) {
			cells.push_back(panel_cell_view{matched[at]->data(), matched[at]->size(), 0, nullptr, 0});
			rows.push_back(panel_row_view{&cells.back(), 1, 0, 0, false});
		}
		answer.total = matched.size();
		answer.rows = rows.data();
		answer.row_count = rows.size();
		answer.filter = what.filter % 3;
		return true;
	}

	std::vector<std::string> entries;
	std::vector<const std::string*> matched;
	std::vector<panel_cell_view> cells;
	std::vector<panel_row_view> rows;
	int closed = 0;
	bool accepted = false;
};

struct opener {
	std::uint32_t panel = 0;
	std::string query;
	int32_t status = LESH_OK;
};

int32_t open_action(lesh_editor* editor, const lesh_invocation*, void* self) {
	opener& me = *static_cast<opener*>(self);
	me.status = lesh_panel_open(editor, me.panel, me.query.data(), me.query.size());
	return LESH_OK;
}

effects press(state& s, char32_t codepoint, key_modifiers modifiers = {}) {
	return step(s, key_event::of(codepoint, modifiers));
}
effects press(state& s, named_key key) { return step(s, key_event::of(key)); }

// A state with a `history`-like panel defined on its registry, keymap `tpanel`.
struct fixture {
	state s;
	rows_host door{{"git status", "git commit", "ls", "make test"}};
	opener open;
	std::uint32_t id = 0;

	fixture() {
		step(s, resize_event{40, 20});
		registry& reg = context_of(s).actions();
		reg.host = &door;
		keymap* map = reg.keymaps->create("tpanel");
		map->default_action = "panel_self_insert";
		tl::small_string keys;
		const auto bind = [&](std::string_view notation, std::string_view action) {
			EXPECT_TRUE(parse_key_notation(notation, keys));
			map->bind(keys, action);
		};
		bind("<Down>", "panel_next");
		bind("<Up>", "panel_previous");
		bind("<Esc>", "panel_close");
		bind("<Tab>", "panel_accept");
		bind("<C-o>", "panel_view_next");
		bind("<C-r>", "panel_cycle_filter");
		bind("<A-2>", "panel_pick");
		bind("<BS>", "panel_backward_delete_char");
		lesh_panel_config config{};
		config.size = sizeof(config);
		config.placement = LESH_PANEL_BELOW;
		config.max_height = lesh_panel_extent{10, 0};
		config.flags = LESH_PANEL_SHRINK | LESH_PANEL_FOCUSABLE | LESH_PANEL_MODAL;
		config.source = 7;
		config.keys = "tpanel";
		config.keys_length = 6;
		EXPECT_EQ(lesh_panel_define(&reg, "tpanel", 6, &config, &id), LESH_OK);
		panel_definition* def = reg.panels.find(id);
		const std::uint16_t box = def->views.emplace_back().tree.add(panel_node{});
		panel_node list;
		list.kind = panel_component::list;
		def->views[0].tree.add(list, box);
		def->views.emplace_back().tree.add(list);
		open.panel = id;
		EXPECT_EQ(lesh_action_register(&reg, "test_open_panel", &open_action, &open), LESH_OK);
	}

	void open_with(std::string query) {
		open.query = std::move(query);
		context_of(s).loop().invoke(s, "test_open_panel", invocation{});
	}

	const panel_slot_state& slot() const { return s.panels.open.back(); }
	const panel_window& window() const { return s.panels.window_of(slot()); }
};

} // namespace

TEST(LeshperPanelKeys, OpeningPushesTheLayerAndClosingPopsIt) {
	fixture f;
	f.open_with("git");
	ASSERT_EQ(f.open.status, LESH_OK);
	ASSERT_EQ(f.s.panels.open.size(), 1u);
	EXPECT_TRUE(f.slot().focused);
	EXPECT_EQ(f.s.keymaps.layers.back(), "tpanel");
	EXPECT_EQ(f.window().total, 2u) << "the query filtered the host's rows";
	EXPECT_TRUE(context_of(f.s).keymaps().find("tpanel")->opaque) << "modal is opaque";
	press(f.s, U'\x1b');
	EXPECT_TRUE(f.s.panels.open.empty());
	EXPECT_EQ(f.s.keymaps.layers.back(), "emacs");
	EXPECT_EQ(f.door.closed, 1);
}

TEST(LeshperPanelKeys, TypingEditsTheQueryAndRequeries) {
	fixture f;
	f.open_with("");
	EXPECT_EQ(f.window().total, 4u);
	press(f.s, U'm');
	EXPECT_EQ(f.slot().query, "m");
	EXPECT_EQ(f.window().total, 2u) << "git commit, make test";
	EXPECT_EQ(f.s.buffer.text(), "") << "a modal panel's query is not the buffer";
	press(f.s, U'\x7f');
	EXPECT_EQ(f.slot().query, "");
}

TEST(LeshperPanelKeys, MovingIsClampedAndAcceptReplacesTheLine) {
	fixture f;
	apply_edit(f.s, position{}, position{}, "draft");
	f.open_with("git");
	press(f.s, named_key::up);
	EXPECT_EQ(f.slot().selected, 0u) << "clamped at the top";
	press(f.s, named_key::down);
	press(f.s, named_key::down);
	EXPECT_EQ(f.slot().selected, 1u) << "clamped at the bottom";
	press(f.s, U'\t');
	EXPECT_EQ(f.s.buffer.text(), "git commit");
	EXPECT_TRUE(f.s.panels.open.empty());
	EXPECT_TRUE(f.door.accepted);
	EXPECT_EQ(f.s.keymaps.layers.back(), "emacs");
}

TEST(LeshperPanelKeys, QuickPickTakesTheNthNearestRow) {
	fixture f;
	f.open_with("");
	press(f.s, U'2', key_modifiers{.alt = true});
	EXPECT_EQ(f.s.buffer.text(), "git commit");
}

TEST(LeshperPanelKeys, ViewsAndFiltersCycle) {
	fixture f;
	f.open_with("");
	press(f.s, U'\x0f');
	EXPECT_EQ(f.slot().view, 1u);
	press(f.s, U'\x0f');
	EXPECT_EQ(f.slot().view, 0u) << "wraps";
	press(f.s, U'\x12');
	EXPECT_EQ(f.slot().filter, 1u);
}

TEST(LeshperPanelKeys, AFifthOpenIsRefused) {
	fixture f;
	registry& reg = context_of(f.s).actions();
	lesh_panel_config config{};
	config.size = sizeof(config);
	config.placement = LESH_PANEL_FLOAT;
	for (int i = 0; i < 4; ++i) {
		std::uint32_t id = 0;
		const std::string name = "p" + std::to_string(i);
		ASSERT_EQ(lesh_panel_define(&reg, name.data(), name.size(), &config, &id), LESH_OK);
		f.open.panel = id;
		f.open_with("");
		ASSERT_EQ(f.open.status, LESH_OK) << i;
	}
	f.open.panel = f.id;
	f.open_with("");
	EXPECT_EQ(f.open.status, LESH_ERR_REFUSED);
	EXPECT_EQ(f.s.panels.open.size(), 4u);
}

TEST(LeshperPanelKeys, TheRowWindowIsOutOfTheReplayCompare) {
	fixture f;
	f.open_with("git");
	state copy = f.s;
	EXPECT_EQ(copy, f.s);
	copy.panels.windows[copy.panels.open[0].window].begin();
	EXPECT_EQ(copy, f.s) << "the host's rows are environment, not input";
	copy.panels.open[0].selected = 1;
	EXPECT_NE(copy, f.s) << "the selection is input";
}

TEST(LeshperPanelKeys, TheFrameShowsTheFocusedPanelThroughAttachPanels) {
	fixture f;
	f.open_with("git");
	cluster_pool pool;
	layout_input in = input_for(f.s, "$ ");
	attach_panels(in, f.s, context_of(f.s).actions().panels);
	const layout made = lay_out(pool, in);
	EXPECT_EQ(made.pager_rows, 2u);
	EXPECT_EQ(glyphs_of(pool, made.screen, 1).substr(0, 10), "git status");
}
