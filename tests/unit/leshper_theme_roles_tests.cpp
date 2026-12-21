#include "leshper/abi.h"
#include "leshper/blit.h"
#include "leshper/color_math.h"
#include "leshper/panel.h"
#include "leshper/registry.h"
#include "leshper/theme.h"
#include "leshper/theme_roles.h"
#include "leshper/theme_spec.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

// UI styling (#381 follow-up): the role catalogue and its links, the colour
// maths, the theme spec grammar with derived colours, and the rule that every
// pen is calculated and stored once, when an input changes.

using namespace lesh::leshper;

namespace {

std::uint32_t intern(registry& reg, const char* name) {
	std::uint32_t id = 0;
	EXPECT_EQ(lesh_style_intern(&reg, name, &id), LESH_OK) << name;
	return id;
}

std::string hex(rgb c) {
	char out[8];
	std::snprintf(out, sizeof out, "#%02x%02x%02x", c.r, c.g, c.b);
	return out;
}

std::string hex(color c) {
	EXPECT_EQ(c.kind, color_kind::truecolor);
	return hex(rgb{c.r, c.g, c.b});
}

terminal_colors dark_terminal() {
	terminal_colors t;
	t.bg_known = true;
	t.bg = {0x1e, 0x1e, 0x2e};
	t.fg_known = true;
	t.fg = {0xcd, 0xd6, 0xf4};
	return t;
}

} // namespace

// --- The catalogue ------------------------------------------------------------

TEST(LeshperThemeRoles, EveryNameIsFoundByThePerfectHashAndNothingElseIs) {
	for (std::size_t row = 0; row < role_row_count; ++row)
		EXPECT_EQ(find_role(role_rows[row].name), row) << role_rows[row].name;
	EXPECT_EQ(find_role("rainbow.sparkle"), no_role_row);
	EXPECT_EQ(find_role(""), no_role_row);
	EXPECT_EQ(find_role("popup.borde"), no_role_row);
}

TEST(LeshperThemeRoles, EachComponentRoleLinksToItsPanelRoleWhichLinksToTheGenericOne) {
	EXPECT_EQ(find_theme_alias("popup.border"), "panel.border");
	EXPECT_EQ(find_theme_alias("history.selection"), "panel.selection");
	EXPECT_EQ(find_theme_alias("dirs.kind.directory"), "panel.kind.directory");
	EXPECT_EQ(find_theme_alias("panel.border"), "ui.float.border");
	EXPECT_EQ(find_theme_alias("panel"), "ui.menu");
	EXPECT_EQ(find_theme_alias("ui.menu"), "ui.float");
	EXPECT_EQ(find_theme_alias("ui.ghost"), "suggestion");
	EXPECT_EQ(find_theme_alias("menu.selection"), "ui.menu.selection");
	EXPECT_TRUE(find_theme_alias("ui.float").empty()) << "the generic layer holds the pens";
}

TEST(LeshperThemeRoles, TheDefaultLookIsTodays) {
	// Every component's default is the panel's, which is what B11 shipped.
	const panel_pens& pens = default_panel_pens();
	for (std::size_t c = 0; c < ui_component_count; ++c)
		for (std::size_t r = 0; r < panel_role_count; ++r) {
			const std::uint16_t row = role_row_of(static_cast<ui_component>(c), static_cast<panel_role>(r));
			if (const style* pen = default_pen_of(row))
				EXPECT_EQ(*pen, pens.pen[r]) << role_rows[row].name;
		}
	EXPECT_EQ(default_pen_of(find_role("popup"))->bg, color::of_index(8));
	EXPECT_EQ(default_pen_of(find_role("ui.ghost"))->fg, color::of_index(8));
	EXPECT_EQ(*default_pen_of(find_role("menu.selection")),
	          (style{color::of_default(), color::of_default(), attribute::reverse}));
}

TEST(LeshperThemeRoles, InterningARoleInternsItsLinksFirst) {
	registry reg;
	const std::uint32_t border = intern(reg, "popup.border");
	const std::uint32_t panel_border = intern(reg, "panel.border");
	const std::uint32_t generic = intern(reg, "ui.float.border");
	EXPECT_LT(generic, panel_border);
	EXPECT_LT(panel_border, border);
	EXPECT_EQ(intern(reg, "popup.border"), border) << "a second intern finds the first";
	EXPECT_EQ(reg.role_style_ids[find_role("popup.border")], border);
}

// --- Links ----------------------------------------------------------------------

TEST(LeshperThemeLinks, AComponentFollowsTheGenericRoleUntilItIsSetItself) {
	registry reg;
	const std::uint32_t popup = intern(reg, "popup.selection");
	const std::uint32_t panel = intern(reg, "panel.selection");
	const std::uint32_t generic = intern(reg, "ui.menu.selection");
	style_table table;
	table.sync(reg.styles);
	EXPECT_TRUE(has(table.over(popup, style{}).attrs, attribute::reverse)) << "component -> generic -> default";

	const style blue{color::of_default(), color::of_index(4)};
	table.bind(generic, blue);
	EXPECT_EQ(table.over(popup, style{}), blue) << "the generic role reaches the component";
	EXPECT_EQ(table.over(panel, style{}), blue);

	const style red{color::of_default(), color::of_index(1)};
	table.bind(panel, red);
	EXPECT_EQ(table.over(popup, style{}), red) << "the panel family sits between";
	EXPECT_EQ(table.over(generic, style{}), blue);

	const style green{color::of_index(2)};
	table.bind(popup, green);
	EXPECT_EQ(table.over(popup, style{}), green) << "an explicit pen wins over its link";
	table.unbind(popup);
	EXPECT_EQ(table.over(popup, style{}), red) << "unbinding goes back to the link";
	table.unbind(panel);
	table.unbind(generic);
	EXPECT_FALSE(table.knows(generic)) << "an unbound own-pen row is unknown, as #216 says";
}

TEST(LeshperThemeLinks, AnUnboundGenericRoleTakesItsComponentsWithIt) {
	registry reg;
	const std::uint32_t popup = intern(reg, "popup.border");
	style_table table;
	table.sync(reg.styles);
	EXPECT_TRUE(table.knows(popup));
	table.unbind(reg.role_style_ids[find_role("ui.float.border")]);
	EXPECT_FALSE(table.knows(popup));
}

// --- The colour maths -------------------------------------------------------------
//
// Golden values from an independent Python implementation of Ottosson's OKLab.

TEST(LeshperColorMath, GoldenValues) {
	const rgb base{0x1e, 0x1e, 0x2e};
	EXPECT_EQ(hex(darken(base, 0.06)), "#11101f");
	EXPECT_EQ(hex(lighten(base, 0.12)), "#3c3c4e");
	EXPECT_EQ(hex(lighten({0x89, 0xb4, 0xfa}, 0.1)), "#a8d4ff");
	EXPECT_EQ(hex(saturate({0x89, 0xb4, 0xfa}, 0.2)), "#80b3ff");
	EXPECT_EQ(hex(desaturate({0x89, 0xb4, 0xfa}, 0.5)), "#9fb4d7");
	EXPECT_EQ(hex(mix({0, 0, 0}, {255, 255, 255}, 0.5)), "#636363");
	EXPECT_EQ(hex(mix({255, 0, 0}, {0, 0, 255}, 0.5)), "#8c53a2");
	EXPECT_EQ(hex(alpha_over({255, 255, 255}, {0, 0, 0}, 0.25)), "#404040");
	EXPECT_EQ(hex(lighten({255, 255, 255}, 0)), "#ffffff") << "the round trip is exact";
	EXPECT_EQ(hex(xterm_cube(196)), "#ff0000");
	EXPECT_EQ(hex(xterm_cube(244)), "#808080");
}

// --- The spec grammar -------------------------------------------------------------

TEST(LeshperThemeSpec, PlainSpecsParseAsTheStyleGrammarDoes) {
	const theme_spec_parse plain = parse_theme_spec("cyan+#222.bold");
	ASSERT_TRUE(plain.ok);
	EXPECT_EQ(plain.value.fg, color::of_index(6));
	EXPECT_EQ(plain.value.bg, color::of_rgb(0x22, 0x22, 0x22));
	EXPECT_TRUE(plain.fg_expr.empty());
	EXPECT_TRUE(plain.bg_expr.empty());
	EXPECT_TRUE(parse_theme_spec("").ok);
}

TEST(LeshperThemeSpec, DerivedColoursKeepTheirDotsInsideTheCall) {
	const theme_spec_parse one = parse_theme_spec("+lighten(ui.float.bg,0.12).bold");
	ASSERT_TRUE(one.ok);
	EXPECT_EQ(one.bg_expr, "lighten(ui.float.bg,0.12)");
	EXPECT_TRUE(has(one.value.attrs, attribute::bold));

	const theme_spec_parse two = parse_theme_spec("mix(fg,bg,40%)+8.+darken(bg,6%)");
	ASSERT_TRUE(two.ok);
	EXPECT_EQ(two.fg_expr, "mix(fg,bg,40%)");
	EXPECT_EQ(two.value.bg, color::of_index(8)) << "the fallback";
	EXPECT_EQ(two.bg_expr, "darken(bg,6%)");

	const theme_spec_parse nested = parse_theme_spec("+darken(saturate(#89b4fa,0.2),0.1)");
	EXPECT_TRUE(nested.ok);

	const theme_spec_parse overwritten = parse_theme_spec("+darken(bg,0.1).+red");
	ASSERT_TRUE(overwritten.ok);
	EXPECT_TRUE(overwritten.bg_expr.empty()) << "a later plain colour wins";
}

TEST(LeshperThemeSpec, BadSpecsAreRefusedWithTheOffset) {
	for (const std::string_view bad :
	     {"+darken(bg)", "+darken(bg,2)", "+darken(bg,150%)", "+blur(bg,0.1)", "+darken(bg,0.1",
	      "+darken(nope,0.1)", "+mix(bg,0.5)", "+darken(bg,x)", "bold.+lighten(.fg,0.1)"}) {
		const theme_spec_parse parsed = parse_theme_spec(bad);
		EXPECT_FALSE(parsed.ok) << bad;
	}
	EXPECT_EQ(parse_theme_spec("bold.+darken(bg)").error_at, 5u);
}

// --- Derivation, stored once ------------------------------------------------------

TEST(LeshperThemeDerive, ADerivedColourIsItsFallbackUntilTheTerminalAnswers) {
	registry reg;
	const std::uint32_t floating = intern(reg, "ui.float");
	style_table table;
	table.sync(reg.styles);
	ASSERT_TRUE(table.bind_spec(floating, "+8.+darken(bg,0.06)"));
	EXPECT_EQ(table.over(floating, style{}).bg, color::of_index(8)) << "no reply yet: the fallback";

	table.set_terminal(dark_terminal());
	EXPECT_EQ(hex(table.over(floating, style{}).bg), "#11101f");

	// Without a fallback, a derived colour with no reply leaves the base.
	ASSERT_TRUE(table.bind_spec(floating, "+darken(bg,0.06)"));
	style_table fresh;
	fresh.sync(reg.styles);
	ASSERT_TRUE(fresh.bind_spec(floating, "+darken(bg,0.06)"));
	EXPECT_EQ(fresh.over(floating, style{}).bg.kind, color_kind::terminal_default);
}

TEST(LeshperThemeDerive, ChainsFollowTheRolesTheyNameAndTheirLinks) {
	registry reg;
	const std::uint32_t floating = intern(reg, "ui.float");
	const std::uint32_t selection = intern(reg, "ui.menu.selection");
	const std::uint32_t popup = intern(reg, "popup.selection");
	style_table table;
	table.sync(reg.styles);
	table.set_terminal(dark_terminal());
	ASSERT_TRUE(table.bind_spec(floating, "+darken(bg,0.06)"));
	ASSERT_TRUE(table.bind_spec(selection, "+lighten(ui.float.bg,0.12)"));
	EXPECT_EQ(hex(table.over(selection, style{}).bg), hex(lighten({0x11, 0x10, 0x1f}, 0.12)));
	EXPECT_EQ(table.over(popup, style{}), table.over(selection, style{})) << "and the link carries it";

	// The base moves; the chain follows, at the change.
	ASSERT_TRUE(table.bind_spec(floating, "+#303030"));
	EXPECT_EQ(hex(table.over(selection, style{}).bg), hex(lighten({0x30, 0x30, 0x30}, 0.12)));

	// A reference to a role nobody interned reads its default: `ui.float.border`
	// has no background, so it is the terminal's.
	ASSERT_TRUE(table.bind_spec(selection, "+lighten(ui.float.border.bg,0.1)"));
	EXPECT_EQ(hex(table.over(selection, style{}).bg), hex(lighten({0x1e, 0x1e, 0x2e}, 0.1)));
}

TEST(LeshperThemeDerive, ACycleResolvesToItsFallbacksAndEnds) {
	registry reg;
	const std::uint32_t a = intern(reg, "ui.float");
	const std::uint32_t b = intern(reg, "ui.header");
	style_table table;
	table.sync(reg.styles);
	table.set_terminal(dark_terminal());
	ASSERT_TRUE(table.bind_spec(a, "+1.+lighten(ui.header.bg,0.1)"));
	ASSERT_TRUE(table.bind_spec(b, "+2.+lighten(ui.float.bg,0.1)"));
	// One of the two closes the cycle and keeps its fallback; the other is
	// derived from that. Nothing loops and nothing is garbage.
	const color ab = table.over(a, style{}).bg;
	const color bb = table.over(b, style{}).bg;
	EXPECT_TRUE(ab == color::of_index(1) || bb == color::of_index(2));
}

TEST(LeshperThemeDerive, WithoutTruecolorADerivedColourIsQuantizedOnce) {
	registry reg;
	const std::uint32_t floating = intern(reg, "ui.float");
	style_table table;
	table.sync(reg.styles);
	terminal_colors term = dark_terminal();
	term.truecolor = false;
	table.set_terminal(term);
	ASSERT_TRUE(table.bind_spec(floating, "+lighten(bg,0.2)"));
	const color stored = table.over(floating, style{}).bg;
	ASSERT_EQ(stored.kind, color_kind::indexed);
	EXPECT_GE(stored.index, 16) << "never one of the user's sixteen";
	const rgb want = lighten({0x1e, 0x1e, 0x2e}, 0.2);
	EXPECT_EQ(stored.index, quantize_to_256(want.r, want.g, want.b));
}

TEST(LeshperThemeDerive, PaletteSlotsAreKnownFromTheTerminalOrNotAtAll) {
	registry reg;
	const std::uint32_t floating = intern(reg, "ui.float");
	style_table table;
	table.sync(reg.styles);
	ASSERT_TRUE(table.bind_spec(floating, "+8.+lighten(ui.menu.bg,0.1)"));
	EXPECT_EQ(table.over(floating, style{}).bg, color::of_index(8)) << "slot 8's colour is the user's";
	terminal_colors term;
	term.ansi_known = 1u << 8;
	term.ansi[8] = {0x58, 0x5b, 0x70};
	table.set_terminal(term);
	// `ui.menu` was never interned: its default, slot 8, now known.
	EXPECT_EQ(hex(table.over(floating, style{}).bg), hex(lighten({0x58, 0x5b, 0x70}, 0.1)));
	ASSERT_TRUE(table.bind_spec(floating, "+8.+lighten(8,0.1)"));
	EXPECT_EQ(hex(table.over(floating, style{}).bg), hex(lighten({0x58, 0x5b, 0x70}, 0.1)));
}

// THE ACCEPTANCE CRITERION: resolution happens on an input change, never on a
// read. Reading every pen any number of times resolves nothing; one change
// resolves once.
TEST(LeshperThemeDerive, ReadsResolveNothingAndOneChangeResolvesOnce) {
	registry reg;
	std::array<std::uint32_t, panel_role_count> ids{};
	for (std::size_t r = 0; r < panel_role_count; ++r)
		ids[r] = intern(reg, std::string{role_rows[role_row_of(ui_component::popup, static_cast<panel_role>(r))].name}.c_str());
	const std::uint32_t floating = intern(reg, "ui.float");
	style_table table;
	table.sync(reg.styles);
	table.set_terminal(dark_terminal());
	ASSERT_TRUE(table.bind_spec(floating, "+darken(bg,0.06)"));
	const std::uint64_t before = table.resolutions();
	panel_pens pens;
	for (int key = 0; key < 1000; ++key) {
		table.sync(reg.styles);
		resolve_panel_pens(table, ids, pens);
		(void)table.over(floating, style{});
	}
	EXPECT_EQ(table.resolutions(), before);
	ASSERT_TRUE(table.bind_spec(floating, "+darken(bg,0.08)"));
	EXPECT_EQ(table.resolutions(), before + 1);
	table.set_terminal(dark_terminal());
	EXPECT_EQ(table.resolutions(), before + 1) << "the same reply again changes nothing";
	table.begin_batch();
	table.bind(ids[0], style{});
	table.bind(ids[1], style{});
	table.end_batch();
	EXPECT_EQ(table.resolutions(), before + 2) << "a batch resolves once";
}

// The name lookup the catalogue replaced: a scan over the default tables.
TEST(LeshperThemeRoles, ThePerfectHashAgainstTheScanItReplaced) {
	const auto scan = [](std::string_view name) -> std::size_t {
		for (std::size_t i = 0; i < role_row_count; ++i)
			if (role_rows[i].name == name)
				return i;
		return role_row_count;
	};
	constexpr int rounds = 2000;
	std::size_t sink = 0;
	const auto t0 = std::chrono::steady_clock::now();
	for (int k = 0; k < rounds; ++k)
		for (const role_row& row : role_rows)
			sink += scan(row.name);
	const auto t1 = std::chrono::steady_clock::now();
	for (int k = 0; k < rounds; ++k)
		for (const role_row& row : role_rows)
			sink += find_role(row.name);
	const auto t2 = std::chrono::steady_clock::now();
	const double lookups = static_cast<double>(rounds) * role_row_count;
	std::printf("[ role lookup ] %zu names: scan %.1f ns, perfect hash %.1f ns (sink %zu)\n", role_row_count,
	            std::chrono::duration<double, std::nano>(t1 - t0).count() / lookups,
	            std::chrono::duration<double, std::nano>(t2 - t1).count() / lookups, sink % 2);
	SUCCEED();
}

// --- elevate and the adaptive default (owner, 2026-12-21) -------------------------

namespace {

terminal_colors light_terminal() {
	terminal_colors t;
	t.bg_known = true;
	t.bg = {0xfa, 0xfa, 0xfa};
	t.fg_known = true;
	t.fg = {0x38, 0x3a, 0x42};
	return t;
}

double lightness(rgb c) { return to_oklab(c).l; }

rgb rgb_of_color(color c) {
	EXPECT_EQ(c.kind, color_kind::truecolor);
	return {c.r, c.g, c.b};
}

} // namespace

TEST(LeshperColorMath, ElevateMovesAwayFromTheColourAndANegativeAmountSinks) {
	const rgb dark{0x1e, 0x1e, 0x2e};
	const rgb light{0xfa, 0xfa, 0xfa};
	// Golden values from the same Python, with Okhsl's toe.
	EXPECT_EQ(hex(elevate(dark, 0.06)), "#2c2c3d");
	EXPECT_EQ(hex(elevate(light, 0.06)), "#e9e9e9");
	EXPECT_GT(lightness(elevate(dark, 0.06)), lightness(dark)) << "a dark colour is lifted";
	EXPECT_LT(lightness(elevate(light, 0.06)), lightness(light)) << "a light one is lowered";
	EXPECT_LT(lightness(elevate(dark, -0.06)), lightness(dark)) << "a negative amount sinks a dark one";
	EXPECT_GT(lightness(elevate({0xe0, 0xe0, 0xe0}, -0.06)), lightness({0xe0, 0xe0, 0xe0}))
		<< "and lifts a light one";
	// The toe is why: `lighten` barely moves black, `elevate` makes a step a
	// black terminal shows.
	EXPECT_EQ(hex(lighten({0, 0, 0}, 0.06)), "#010101");
	EXPECT_EQ(hex(elevate({0, 0, 0}, 0.06)), "#0b0b0b");
	EXPECT_EQ(hex(elevate(dark, 0)), hex(dark)) << "the round trip is exact";
}

TEST(LeshperThemeSpec, ElevateTakesASignedAmountAndNothingElseDoes) {
	for (const std::string_view good :
	     {"+elevate(bg,0.06)", "+elevate(bg,-0.06)", "+elevate(bg,-6%)", "+elevate(bg,-1)",
	      "+elevate(ui.float.bg,0.04)", "mix(fg,elevate(bg,-0.1),0.5)"})
		EXPECT_TRUE(parse_theme_spec(good).ok) << good;
	for (const std::string_view bad :
	     {"+elevate(bg,-1.5)", "+elevate(bg,-)", "+elevate(bg)", "+darken(bg,-0.1)", "+lighten(bg,-0.1)",
	      "+mix(bg,fg,-0.1)", "+elevate(bg,--0.1)"})
		EXPECT_FALSE(parse_theme_spec(bad).ok) << bad;

	registry reg;
	const std::uint32_t floating = intern(reg, "ui.float");
	style_table table;
	table.sync(reg.styles);
	table.set_terminal(dark_terminal());
	ASSERT_TRUE(table.bind_spec(floating, "+elevate(bg,-0.06)"));
	EXPECT_EQ(hex(table.over(floating, style{}).bg), hex(elevate({0x1e, 0x1e, 0x2e}, -0.06)));
	EXPECT_LT(lightness(rgb_of_color(table.over(floating, style{}).bg)), lightness({0x1e, 0x1e, 0x2e}))
		<< "the one-line flip: the card sinks below the background";
}

TEST(LeshperThemeRoles, EveryAdaptiveDefaultParsesAndDerives) {
	std::size_t adaptive = 0;
	for (const role_row& row : role_rows) {
		if (row.adaptive.empty())
			continue;
		++adaptive;
		const theme_spec_parse parsed = parse_theme_spec(row.adaptive);
		EXPECT_TRUE(parsed.ok) << row.name << ": " << row.adaptive;
		EXPECT_FALSE(parsed.fg_expr.empty() && parsed.bg_expr.empty()) << row.name;
		// No palette slot: the default asks no OSC 4.
		for (const std::string_view expr : {parsed.fg_expr, parsed.bg_expr})
			EXPECT_FALSE(reads_palette(expr, [](std::string_view, bool, color&) { return false; })) << row.name;
	}
	EXPECT_EQ(adaptive, 8u);
	// The two roles of the selected row, and their component links.
	EXPECT_EQ(find_theme_alias("ui.menu.selection.text"), "ui.menu.selection");
	EXPECT_EQ(find_theme_alias("ui.menu.selection.extra"), "ui.menu.extra");
	EXPECT_EQ(find_theme_alias("panel.selection.text"), "ui.menu.selection.text");
	EXPECT_EQ(find_theme_alias("popup.selection.extra"), "panel.selection.extra");
	EXPECT_EQ(find_theme_alias("menu.selection.text"), "ui.menu.selection.text");
}

TEST(LeshperThemeAdaptive, TodaysPensUntilATruecolorTerminalAnswersItsColours) {
	registry reg;
	const std::uint32_t floating = intern(reg, "popup");
	const std::uint32_t selection = intern(reg, "popup.selection");
	const std::uint32_t match = intern(reg, "popup.match");
	style_table table;
	table.sync(reg.styles);
	const auto todays = [&](const char* why) {
		EXPECT_EQ(table.over(floating, style{}).bg, color::of_index(8)) << why;
		EXPECT_TRUE(has(table.over(selection, style{}).attrs, attribute::reverse)) << why;
		EXPECT_TRUE(has(table.over(match, style{}).attrs, attribute::underline)) << why;
	};
	todays("no reply yet");
	terminal_colors only_bg = dark_terminal();
	only_bg.fg_known = false;
	table.set_terminal(only_bg);
	todays("one colour of two");
	terminal_colors indexed = dark_terminal();
	indexed.truecolor = false;
	table.set_terminal(indexed);
	todays("256 colours");

	table.set_terminal(dark_terminal());
	EXPECT_EQ(hex(table.over(floating, style{}).bg), hex(elevate({0x1e, 0x1e, 0x2e}, 0.06)));
	const style selected = table.over(selection, style{});
	EXPECT_FALSE(has(selected.attrs, attribute::reverse)) << "a colour band, not reverse video";
	EXPECT_TRUE(has(selected.attrs, attribute::bold));
	EXPECT_EQ(selected.bg.kind, color_kind::truecolor);
	const style matched = table.over(match, style{});
	EXPECT_TRUE(has(matched.attrs, attribute::bold));
	EXPECT_FALSE(has(matched.attrs, attribute::underline));
	EXPECT_EQ(matched.fg.kind, color_kind::truecolor);

	table.set_terminal(light_terminal());
	EXPECT_LT(lightness(rgb_of_color(table.over(floating, style{}).bg)), lightness({0xfa, 0xfa, 0xfa}))
		<< "on a light terminal the card is a shade darker";
}

TEST(LeshperThemeAdaptive, ASetRoleWinsItsDependentsFollowAndUnsettingBringsItBack) {
	registry reg;
	const std::uint32_t floating = intern(reg, "ui.float");
	const std::uint32_t selection = intern(reg, "ui.menu.selection");
	style_table table;
	table.sync(reg.styles);
	table.set_terminal(dark_terminal());
	const style adapted = table.over(selection, style{});
	ASSERT_TRUE(table.bind_spec(floating, "+#402020"));
	EXPECT_EQ(hex(table.over(floating, style{}).bg), "#402020");
	EXPECT_NE(table.over(selection, style{}).bg, adapted.bg) << "the selection is mixed from the float";
	ASSERT_TRUE(table.bind_spec(selection, "reverse"));
	EXPECT_TRUE(has(table.over(selection, style{}).attrs, attribute::reverse)) << "a set role is the user's";
	table.restore(floating);
	table.restore(selection);
	EXPECT_EQ(table.over(selection, style{}), adapted) << "unset: the adaptive default again";
}

// The hard rule, for the default theme: the reply resolves once, reads never.
TEST(LeshperThemeAdaptive, TheReplyResolvesTheDefaultOnceAndReadsNothing) {
	registry reg;
	std::array<std::uint32_t, panel_role_count> ids{};
	for (std::size_t r = 0; r < panel_role_count; ++r)
		ids[r] = intern(reg, std::string{role_rows[role_row_of(ui_component::popup, static_cast<panel_role>(r))].name}.c_str());
	style_table table;
	table.sync(reg.styles);
	const std::uint64_t before = table.resolutions();
	table.set_terminal(dark_terminal());
	EXPECT_EQ(table.resolutions(), before + 1) << "the reply";
	panel_pens pens;
	for (int key = 0; key < 1000; ++key) {
		table.sync(reg.styles);
		resolve_panel_pens(table, ids, pens);
	}
	EXPECT_EQ(table.resolutions(), before + 1);
	EXPECT_EQ(pens[panel_role::panel].bg.kind, color_kind::truecolor);
	table.set_terminal(dark_terminal());
	EXPECT_EQ(table.resolutions(), before + 1) << "the same reply again";
	table.set_terminal(light_terminal());
	EXPECT_EQ(table.resolutions(), before + 2) << "a new scheme, once";
}
