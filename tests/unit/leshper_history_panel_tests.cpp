// The history panel's full look (ADR-0023 step 5, #381), from the editor's side.
//
// `history_search` (Ctrl-R) and `history_up` open the one `history` panel with
// option sets of their own: Ctrl-R's is #251's plain list, `history_up`'s the
// owner's atuin-like panel - a header with the key hints, a `Search | Inspect`
// strip, duration and age columns, the newest row at the bottom numbered 1-9,
// a `>` marker and a `[ GLOBAL ] query` row holding the cursor. The rows come
// from a host that answers `want_picker` from a vector and fills the facts a
// question asks for, so what is asserted is the editor's picture and what it
// asked.

#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/effect.h"
#include "leshper/event.h"
#include "leshper/host.h"
#include "leshper/keymap.h"
#include "leshper/layout.h"
#include "leshper/pager.h"
#include "leshper/panel.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "leshper/surface.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

using namespace lesh::leshper;

namespace {

constexpr std::int64_t k_now = 1'700'000'000;

struct fact_entry {
	std::string text;
	std::int64_t ago = 0;            // seconds before `k_now`
	std::int64_t duration_ms = -1;
	std::int32_t status = 0;
	std::string path = "/src/lesh";
};

// Best first, filtered by plain substring; the facts a question asks for.
class facts_host final : public host {
public:
	explicit facts_host(std::vector<fact_entry> best_first) : entries(std::move(best_first)) {}

	[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
		return LESH_COMMAND_UNKNOWN;
	}
	[[nodiscard]] bool carry_out(const want_completion&, completion_candidates&) override {
		return false;
	}
	[[nodiscard]] bool carry_out(const want_picker& what, picker_rows& answer) override {
		asked.push_back(what);
		if (what.closing)
			return true;
		const std::string query{what.query == nullptr ? "" : what.query, what.query_length};
		matched.clear();
		for (const fact_entry& one : entries)
			if (one.text.find(query) != std::string::npos)
				matched.push_back(&one);
		views.clear();
		spans.clear();
		spans.reserve(matched.size());
		times.clear();
		times.reserve(matched.size());
		for (std::size_t at = what.first; at < matched.size() && at < what.first + what.count; ++at) {
			const fact_entry& one = *matched[at];
			picker_row_view row{one.text.data(), one.text.size(), nullptr, 0};
			const std::size_t hit = query.empty() ? std::string::npos : one.text.find(query);
			if (hit != std::string::npos) {
				spans.push_back(picker_span{static_cast<std::uint32_t>(hit),
				                            static_cast<std::uint32_t>(hit + query.size())});
				row.spans = &spans.back();
				row.span_count = 1;
			}
			if (what.facts != 0) {
				row.facts.time = k_now - one.ago;
				row.facts.duration_ms = one.duration_ms;
				row.facts.status = one.status;
				row.facts.has_status = true;
				row.facts.own = at % 2 == 0;
				if ((what.facts & picker_facts_path) != 0) {
					row.facts.path = one.path.data();
					row.facts.path_length = one.path.size();
				}
				if ((what.facts & picker_facts_time_text) != 0) {
					times.push_back("2023-11-14 22:13");
					row.facts.time_text = times.back().data();
					row.facts.time_text_length = times.back().size();
				}
			}
			views.push_back(row);
		}
		answer.filter = what.filter % 3;
		static constexpr std::string_view labels[] = {"history · global", "history · session",
		                                              "history · directory"};
		static constexpr std::string_view modes[] = {"GLOBAL", "SESSION", "DIRECTORY"};
		answer.label = labels[answer.filter].data();
		answer.label_length = labels[answer.filter].size();
		answer.mode = modes[answer.filter].data();
		answer.mode_length = modes[answer.filter].size();
		answer.now = what.facts != 0 ? k_now : 0;
		answer.total = matched.size();
		answer.rows = views.data();
		answer.row_count = views.size();
		return true;
	}

	std::vector<fact_entry> entries;
	std::vector<want_picker> asked;

private:
	std::vector<const fact_entry*> matched;
	std::vector<picker_row_view> views;
	std::vector<picker_span> spans;
	std::vector<std::string> times;
};

std::vector<fact_entry> five() {
	return {
		{"git push", 300, 2'400, 0},
		{"make test", 3'600, 61'000, 2},
		{"ls", 7'200, 12, 0},
		{"cargo build --release", 86'400, 400'000, 0},
		{"git status", 172'800, -1, 0},
	};
}

effects press(state& s, char32_t codepoint, key_modifiers mods = {}) {
	return step(s, key_event::of(codepoint, mods));
}
effects press(state& s, named_key key) { return step(s, key_event::of(key)); }

void type(state& s, std::string_view text) {
	for (const char byte : text)
		(void)press(s, static_cast<char32_t>(static_cast<unsigned char>(byte)));
}

state attached(facts_host& door, std::string_view text = {}, std::uint16_t columns = 60,
               std::uint16_t rows = 16) {
	state s;
	editing_context& context = context_of(s);
	context.actions().host = &door;
	EXPECT_EQ(lesh_action_register(&context.actions(), "accept_line",
	                               [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
		                               return lesh_accept_line(editor);
	                               },
	                               nullptr),
	          LESH_OK);
	if (!text.empty()) {
		apply_edit(s, s.cursor, s.cursor, text);
		s.undo.break_coalescing();
	}
	s.columns = columns;
	s.rows = rows;
	return s;
}

void run(state& s, std::string_view action) {
	ASSERT_EQ(context_of(s).loop().invoke(s, action, invocation{}).status, LESH_OK) << action;
}

void set_option(state& s, std::string_view action, std::string_view name, std::string_view value) {
	ASSERT_EQ(lesh_panel_option_set(&context_of(s).actions(), LESH_PANEL_HISTORY, action.data(),
	                                action.size(), name.data(), name.size(), value.data(),
	                                value.size()),
	          LESH_OK)
		<< action << " " << name << "=" << value;
}

struct picture {
	cluster_pool pool;
	layout made;
};

void paint(state& s, picture& into) {
	layout_input in = input_for(s, "$ ");
	attach_panels(in, s, context_of(s).actions().panels);
	lay_out(into.pool, in, into.made);
}

std::string row_text(const picture& p, std::uint16_t row) {
	std::string out;
	const surface& screen = p.made.screen;
	for (std::uint16_t column = 0; column < screen.columns(); ++column) {
		const cell& one = screen.at(row, column);
		if (!one.glyph.is_continuation())
			out.append(p.pool.cluster_of(one.glyph));
	}
	while (!out.empty() && out.back() == ' ')
		out.pop_back();
	return out;
}

std::vector<std::string> grid(const picture& p) {
	std::vector<std::string> out;
	for (std::uint16_t row = 0; row < p.made.screen.rows(); ++row)
		out.push_back(row_text(p, row));
	return out;
}

std::string dump(const std::vector<std::string>& rows) {
	std::string out;
	for (const std::string& one : rows)
		out += "|" + one + "\n";
	return out;
}

// The column `text` starts at on `row`, or npos.
std::size_t column_of(const picture& p, std::uint16_t row, std::string_view text) {
	return row_text(p, row).find(text);
}

} // namespace

// ===========================================================================
// The atuin-like layout
// ===========================================================================

TEST(LeshperHistoryPanel, HistoryUpDrawsTheFullPanelNewestAtTheBottom) {
	facts_host door{five()};
	state s = attached(door, "gi x", 100, 16);
	s.cursor = position::from_byte_offset(2);   // the prefix is `gi`
	run(s, "history_up");
	ASSERT_TRUE(s.picker.active);
	EXPECT_EQ(s.picker.query, "gi") << "B9: the line's prefix, up to the cursor";
	EXPECT_FALSE(s.picker.options.input_on_line) << "B7: history_up types in the panel";

	picture p;
	paint(s, p);
	const std::vector<std::string> rows = grid(p);
	std::printf("%s", dump(rows).c_str());
	// The edit line keeps the buffer; the panel is the rest of the screen: 15
	// rows, its header, its strip, 12 list rows and the query row.
	ASSERT_EQ(rows.size(), 16u);
	EXPECT_EQ(rows[0], "$ gi x");
	EXPECT_EQ(rows[1].rfind("history · global  1/2", 0), 0u) << rows[1];
	EXPECT_NE(rows[1].find("<enter>: run"), std::string::npos) << "the hints, right: " << rows[1];
	EXPECT_NE(rows[1].find("<c-o>: view"), std::string::npos) << rows[1];
	EXPECT_EQ(rows[1].find("<c-j>"), std::string::npos) << "one key per label: " << rows[1];
	EXPECT_EQ(rows[2], "Search | Inspect");
	// Newest at the bottom, nearest the query row, numbered from it.
	EXPECT_EQ(rows[14], "> 1 2.4s 5m ago git push");
	EXPECT_EQ(rows[13], "  2      2d ago git status") << "an unknown duration is blank";
	for (std::uint16_t r = 3; r < 13; ++r)
		EXPECT_EQ(rows[r], "") << r;
	EXPECT_EQ(rows[15], "[ GLOBAL ] gi");
	EXPECT_EQ(p.made.screen.cursor().row, 15u) << "the cursor is the query row's";
	EXPECT_EQ(p.made.screen.cursor().column, 13u);
}

TEST(LeshperHistoryPanel, DurationsWearTheThemeScaleAndAgesReadAsAgo) {
	facts_host door{five()};
	state s = attached(door, {}, 60, 16);
	run(s, "history_up");
	picture p;
	paint(s, p);
	const std::vector<std::string> rows = grid(p);
	ASSERT_EQ(rows[14], "> 1  2.4s 5m ago git push") << dump(rows);
	EXPECT_EQ(rows[13], "  2 1m01s 1h ago make test");
	EXPECT_EQ(rows[12], "  3  12ms 2h ago ls");
	EXPECT_EQ(rows[11], "  4 6m40s 1d ago cargo build --release");
	EXPECT_EQ(rows[10], "  5       2d ago git status") << "an unknown duration is blank";

	// The pens: 12ms under 1s is scale.1, 2.4s scale.2, 1m01s scale.4,
	// 6m40s past 5m scale.5 - each layered on its row.
	const panel_pens& pens = default_panel_pens();
	const auto pen_at = [&](std::uint16_t row, std::string_view text) {
		const std::size_t column = column_of(p, row, text);
		EXPECT_NE(column, std::string::npos) << text;
		return p.made.screen.at(row, static_cast<std::uint16_t>(column)).pen;
	};
	EXPECT_EQ(pen_at(12, "12ms").fg, pens[panel_role::scale_1].fg);
	EXPECT_EQ(pen_at(13, "1m01s").fg, pens[panel_role::scale_4].fg);
	EXPECT_EQ(pen_at(11, "6m40s").fg, pens[panel_role::scale_5].fg);
	EXPECT_NE(pens[panel_role::scale_1].fg, pens[panel_role::scale_5].fg)
		<< "the default theme tells fast from slow";
	EXPECT_TRUE((pen_at(13, "1h ago").attrs & attribute::dim) == attribute::dim)
		<< "an age is a detail";
	EXPECT_EQ(pen_at(15, "GLOBAL").fg, pens[panel_role::mode].fg) << "the filter label";
	EXPECT_TRUE((pen_at(14, "1").attrs & attribute::reverse) == attribute::reverse)
		<< "the selection bar under the number";
}

TEST(LeshperHistoryPanel, UpInAReversedListGoesToOlderRowsWhichAreHigher) {
	facts_host door{five()};
	state s = attached(door);
	run(s, "history_up");
	ASSERT_EQ(s.picker.selected, 0u);
	(void)press(s, named_key::up);
	EXPECT_EQ(s.picker.selected, 1u) << "Up is up the screen: an older row";
	(void)press(s, named_key::down);
	(void)press(s, named_key::down);
	EXPECT_EQ(s.picker.selected, 0u) << "clamped at the newest";
	picture p;
	(void)press(s, named_key::up);
	paint(s, p);
	EXPECT_EQ(row_text(p, 13).rfind("> 2", 0), 0u) << dump(grid(p));
}

TEST(LeshperHistoryPanel, TypingEditsThePanelsQueryAndNotTheLine) {
	facts_host door{five()};
	state s = attached(door, "draft");
	set_option(s, "history_up", "query", "empty");
	run(s, "history_up");
	type(s, "make");
	EXPECT_EQ(s.picker.query, "make");
	EXPECT_EQ(std::string(s.buffer.text()), "draft");
	picture p;
	paint(s, p);
	EXPECT_EQ(row_text(p, 0), "$ draft") << "the line is the line's";
	EXPECT_EQ(row_text(p, 15), "[ GLOBAL ] make");
	EXPECT_EQ(row_text(p, 14), "> 1 1m01s 1h ago make test");
	EXPECT_EQ(row_text(p, 1).rfind("history · global  1/1", 0), 0u);
	EXPECT_EQ(p.made.screen.cursor().column, 15u);
	(void)press(s, 0x12);   // Ctrl-R again: the next filter
	paint(s, p);
	EXPECT_EQ(row_text(p, 15), "[ SESSION ] make");
}

// ===========================================================================
// Quick pick (B12)
// ===========================================================================

TEST(LeshperHistoryPanel, AltDigitTakesTheNumberedRow) {
	facts_host door{five()};
	state s = attached(door);
	run(s, "history_up");
	(void)press(s, U'3', key_modifiers{.alt = true});
	EXPECT_FALSE(s.picker.active);
	EXPECT_EQ(std::string(s.buffer.text()), "ls") << "row 3 counted from the query row";
	EXPECT_TRUE(door.asked.back().accepted);
}

TEST(LeshperHistoryPanel, AltDigitDoesNothingWhereNoNumberIsDrawn) {
	facts_host door{five()};
	state s = attached(door);
	(void)press(s, 0x12);   // Ctrl-R: the plain list, no numbers
	ASSERT_TRUE(s.picker.active);
	(void)press(s, U'2', key_modifiers{.alt = true});
	EXPECT_TRUE(s.picker.active) << "B12: a number the panel does not draw is no key";
	EXPECT_EQ(std::string(s.buffer.text()), "");
}

// ===========================================================================
// Inspect
// ===========================================================================

TEST(LeshperHistoryPanel, CtrlOShowsTheSelectedEntrysFacts) {
	facts_host door{five()};
	state s = attached(door);
	run(s, "history_up");
	(void)press(s, named_key::up);   // make test
	(void)press(s, 0x0F);            // Ctrl-O
	EXPECT_EQ(s.picker.view, 1u);
	EXPECT_EQ(door.asked.back().facts,
	          picker_facts_numbers | picker_facts_path | picker_facts_time_text)
		<< "Inspect asks for the time's text and the path";
	EXPECT_EQ(s.picker.selected, 1u) << "the selection is kept";
	picture p;
	paint(s, p);
	const std::vector<std::string> rows = grid(p);
	std::printf("%s", dump(rows).c_str());
	EXPECT_EQ(rows[2], "Search | Inspect");
	EXPECT_EQ(rows[3], "command    make test");
	EXPECT_EQ(rows[4], "time       2023-11-14 22:13 (1h ago)");
	EXPECT_EQ(rows[5], "duration   1m01s");
	EXPECT_EQ(rows[6], "exit       2");
	EXPECT_EQ(rows[7], "directory  /src/lesh");
	EXPECT_EQ(rows[8], "session    another");
	EXPECT_EQ(rows[15], "[ GLOBAL ]") << "the query row stays where it was";
	const panel_pens& pens = default_panel_pens();
	EXPECT_EQ(p.made.screen.at(6, 0).pen.fg, pens[panel_role::scale_5].fg) << "a failure is red";

	(void)press(s, 0x0F);   // back to Search
	EXPECT_EQ(s.picker.view, 0u);
	paint(s, p);
	EXPECT_EQ(row_text(p, 13).rfind("> 2 1m01s", 0), 0u);
	// Enter in Inspect runs the selection, as in Search.
	(void)press(s, 0x0F);
	(void)press(s, 0x0D);
	EXPECT_FALSE(s.picker.active);
}

TEST(LeshperHistoryPanel, CtrlRsPlainListAsksForNoFactsAndKeepsItsLook) {
	facts_host door{five()};
	state s = attached(door, {}, 40, 24);
	(void)press(s, 0x12);
	ASSERT_TRUE(s.picker.active);
	EXPECT_TRUE(s.picker.options.plain());
	EXPECT_EQ(door.asked.back().facts, 0u);
	picture p;
	paint(s, p);
	EXPECT_EQ(row_text(p, 1), "history · global  1/5");
	EXPECT_EQ(row_text(p, 2), "git push");
	EXPECT_EQ(p.made.screen.rows(), 7u) << "five rows and the header, under the line";
	// Ctrl-O shows Inspect here too: the same panel.
	(void)press(s, 0x0F);
	EXPECT_EQ(s.picker.view, 1u);
	paint(s, p);
	EXPECT_EQ(row_text(p, 2), "command    git push") << dump(grid(p));
}

// ===========================================================================
// One panel, two option sets
// ===========================================================================

TEST(LeshperHistoryPanel, EqualOptionsGiveEqualStateAndGridsForBothActions) {
	facts_host door{five()};
	state up = attached(door, "git");
	state search = attached(door, "git");
	for (const auto& [name, value] :
	     std::vector<std::pair<std::string, std::string>>{{"height", "35"},
	                                                      {"max_height", "1.0"},
	                                                      {"input", "panel"},
	                                                      {"reverse", "true"},
	                                                      {"numbers", "true"},
	                                                      {"hints", "true"},
	                                                      {"tabs", "true"},
	                                                      {"query", "prefix"},
	                                                      {"columns", "duration,age,command"}})
		set_option(search, "history_search", name, value);
	run(up, "history_up");
	run(search, "history_search");
	EXPECT_TRUE(up.picker == search.picker);
	EXPECT_TRUE(up.picker.options == search.picker.options);
	picture a;
	picture b;
	paint(up, a);
	paint(search, b);
	EXPECT_EQ(grid(a), grid(b)) << dump(grid(a)) << "---\n" << dump(grid(b));
	for (state* s : {&up, &search}) {
		(void)press(*s, named_key::up);
		type(*s, "t");
	}
	paint(up, a);
	paint(search, b);
	EXPECT_TRUE(up.picker == search.picker);
	EXPECT_EQ(grid(a), grid(b));
}

TEST(LeshperHistoryPanel, AnActionsSetLayersOverTheDefaultsOverTheBuiltIn) {
	state s;
	registry& reg = context_of(s).actions();
	const panel_definition& def = *reg.panels.find(LESH_PANEL_HISTORY);
	EXPECT_EQ(def.options_for("history_search"), panel_options{}) << "B9: Ctrl-R is #251's";
	const panel_options& up = def.options_for("history_up");
	EXPECT_EQ(up.height, 35u);
	EXPECT_EQ(up.max_permille, 1000u);
	EXPECT_TRUE(up.reverse && up.numbers && up.hints && up.tabs && !up.input_on_line);
	EXPECT_EQ(up.query, panel_query::prefix);

	set_option(s, "", "height", "20");
	EXPECT_EQ(def.options_for("history_search").height, 20u) << "the defaults reach every action";
	EXPECT_EQ(def.options_for("history_up").height, 20u);
	set_option(s, "history_up", "height", "30");
	EXPECT_EQ(def.options_for("history_up").height, 30u) << "the action's own wins";
	EXPECT_EQ(def.options_for("history_search").height, 20u);
	set_option(s, "", "reverse", "false");
	EXPECT_FALSE(def.options_for("history_up").reverse);

	char value[32];
	size_t length = 0;
	ASSERT_EQ(lesh_panel_option_get(&reg, LESH_PANEL_HISTORY, "history_up", 10, "columns", 7, value,
	                                sizeof value, &length),
	          LESH_OK);
	EXPECT_EQ(std::string_view(value, length), "duration,age,command");
	ASSERT_EQ(lesh_panel_option_get(&reg, LESH_PANEL_HISTORY, "history_up", 10, "max_height", 10,
	                                value, sizeof value, &length),
	          LESH_OK);
	EXPECT_EQ(std::string_view(value, length), "1.0");
}

TEST(LeshperHistoryPanel, OptionsAreCheckedBeforeAnyIsSet) {
	state s;
	registry& reg = context_of(s).actions();
	uint32_t which = 0;
	const auto check = [&](std::string_view action, std::string_view name, std::string_view value) {
		return lesh_panel_option_check(&reg, LESH_PANEL_HISTORY, action.data(), action.size(),
		                               name.data(), name.size(), value.data(), value.size(), &which);
	};
	EXPECT_EQ(check("", "height", "12"), LESH_OK);
	EXPECT_EQ(check("", "height", "0"), LESH_ERR_INVAL);
	EXPECT_EQ(check("", "heigth", "12"), LESH_ERR_NOTFOUND);
	EXPECT_EQ(which, 0u);
	EXPECT_EQ(check("history_down", "height", "12"), LESH_ERR_NOTFOUND);
	EXPECT_EQ(which, 1u) << "no such action";
	EXPECT_EQ(check("", "columns", "age,command"), LESH_OK);
	EXPECT_EQ(check("", "columns", "age,age"), LESH_ERR_INVAL) << "a column once";
	EXPECT_EQ(check("", "columns", "age,,command"), LESH_ERR_INVAL);
	EXPECT_EQ(check("", "columns", "exit,cwd,duration,age,command"), LESH_OK);
	EXPECT_EQ(check("", "max_height", "0.35"), LESH_OK);
	EXPECT_EQ(check("", "max_height", "1.5"), LESH_ERR_INVAL);
	EXPECT_EQ(check("", "max_height", "1"), LESH_ERR_INVAL) << "a count of cells is two or more";
	EXPECT_EQ(check("", "filter", "session"), LESH_OK);
	EXPECT_EQ(check("", "query", "prefix"), LESH_OK);
	EXPECT_EQ(check("", "input", "panel"), LESH_OK);
	EXPECT_EQ(check("", "placement", "above"), LESH_OK);
	EXPECT_EQ(check("", "placement", "float"), LESH_ERR_INVAL);
	EXPECT_EQ(check("", "numbers", "yes"), LESH_ERR_INVAL);
	EXPECT_EQ(lesh_panel_option_check(nullptr, 0, "anything", 8, "tabs", 4, "true", 4, nullptr),
	          LESH_OK)
		<< "without a registry the action is not checked";
}

TEST(LeshperHistoryPanel, ASavedTokenPutsTheUsersLayersBack) {
	state s;
	registry& reg = context_of(s).actions();
	const panel_definition& def = *reg.panels.find(LESH_PANEL_HISTORY);
	set_option(s, "", "height", "12");
	uint64_t token = 0;
	ASSERT_EQ(lesh_panel_save(&reg, LESH_PANEL_HISTORY, &token), LESH_OK);
	set_option(s, "", "height", "30");
	set_option(s, "history_up", "columns", "age,command");
	ASSERT_EQ(lesh_panel_style_set(&reg, LESH_PANEL_HISTORY, "panel.scale.5", 13, "red", 3), LESH_OK);
	EXPECT_NE(def.config.styles[static_cast<std::size_t>(panel_role::scale_5)], 0u);
	ASSERT_EQ(lesh_panel_restore(&reg, token), LESH_OK);
	EXPECT_EQ(def.options_for("history_search").height, 12u);
	EXPECT_EQ(def.options_for("history_up").column_count, 3u);
	EXPECT_EQ(def.config.styles[static_cast<std::size_t>(panel_role::scale_5)], 0u);
	EXPECT_EQ(lesh_panel_restore(&reg, token), LESH_ERR_NOTFOUND) << "a token is used once";
	ASSERT_EQ(lesh_panel_save(&reg, LESH_PANEL_HISTORY, &token), LESH_OK);
	EXPECT_EQ(lesh_panel_discard(&reg, token), LESH_OK);
	EXPECT_TRUE(reg.panel_saves.empty());
	EXPECT_EQ(lesh_panel_style_check("panel.nope", 10, "red", 3), LESH_ERR_NOTFOUND);
	EXPECT_EQ(lesh_panel_style_check("panel.scale.1", 13, "not a colour", 12), LESH_ERR_INVAL);
}

// ===========================================================================
// Options one by one
// ===========================================================================

TEST(LeshperHistoryPanel, ExitAndCwdColumnsAndAnAboveTopDownPanel) {
	facts_host door{five()};
	state s = attached(door, "x", 60, 12);
	set_option(s, "history_up", "columns", "exit,cwd,command");
	set_option(s, "history_up", "reverse", "false");
	set_option(s, "history_up", "placement", "above");
	set_option(s, "history_up", "tabs", "false");
	set_option(s, "history_up", "hints", "false");
	set_option(s, "history_up", "height", "3");
	set_option(s, "history_up", "query", "empty");
	run(s, "history_up");
	EXPECT_EQ(door.asked.back().facts, picker_facts_numbers | picker_facts_path);
	picture p;
	paint(s, p);
	const std::vector<std::string> rows = grid(p);
	std::printf("%s", dump(rows).c_str());
	ASSERT_EQ(rows.size(), 6u) << dump(rows);
	EXPECT_EQ(rows[0], "history · global  1/5");
	EXPECT_EQ(rows[1], "[ GLOBAL ]") << "not reversed: the query row is on top";
	EXPECT_EQ(rows[2], "> 1 0 /src/lesh git push");
	EXPECT_EQ(rows[3], "  2 2 /src/lesh make test");
	EXPECT_EQ(rows[4], "  3 0 /src/lesh ls");
	EXPECT_EQ(rows[5], "$ x") << "above: the edit line is under the panel";
	EXPECT_EQ(p.made.screen.cursor().row, 1u);
	EXPECT_EQ(p.made.screen.cursor().column, 11u);
	(void)press(s, named_key::down);
	EXPECT_EQ(s.picker.selected, 1u) << "not reversed: Down is the older row";
}

TEST(LeshperHistoryPanel, HeightIsClampedToTheScreenLessTheEditLine) {
	facts_host door{five()};
	state s = attached(door, {}, 60, 8);
	run(s, "history_up");
	EXPECT_EQ(picker_list_rows(8, s.picker.options), 4u) << "8 rows: 7 for the band, 3 of chrome";
	picture p;
	paint(s, p);
	EXPECT_EQ(p.made.screen.rows(), 8u);
	set_option(s, "history_up", "max_height", "0.5");
	EXPECT_EQ(picker_list_rows(24, context_of(s).actions().panels.find(LESH_PANEL_HISTORY)
	                                   ->options_for("history_up")),
	          9u)
		<< "half of 24 less the chrome";
}

TEST(LeshperHistoryPanel, ARepaintOfTheFullPanelIsTheSameFromAFreshLayout) {
	// The layout keeps the panel's definition and rows between paints; a
	// reused layout and a fresh one must draw the same picture as the
	// selection moves inside the window and the view changes.
	facts_host door{five()};
	state s = attached(door);
	run(s, "history_up");
	picture reused;
	for (const char32_t key : {char32_t{0}, char32_t{1}, char32_t{0x0F}, char32_t{1}, char32_t{0x0F}}) {
		if (key == 1)
			(void)press(s, named_key::up);
		else if (key != 0)
			(void)press(s, key);
		paint(s, reused);
		picture fresh;
		paint(s, fresh);
		EXPECT_EQ(grid(reused), grid(fresh));
	}
}
