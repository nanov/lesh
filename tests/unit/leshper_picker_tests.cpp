// Ctrl-R's picker, from the editor's side (#251).
//
// The editor's half is the query line, the filter index, the selection and the
// window it asks for; the rows are the host's. These tests answer
// `want_picker` from a vector with a substring filter and record every
// question, so what is asserted is what the EDITOR asks and what it does with
// the answer. The index itself - smart case, any-order words, the held
// snapshot, own first - is `UiHistoryPicker*`'s.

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

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using namespace lesh::leshper;

namespace {

// A host whose rows are a vector, best first, filtered by plain substring; the
// filter count is two, so cycling wraps on the second Ctrl-R.
class vector_host final : public host {
public:
	explicit vector_host(std::vector<std::string> best_first) : entries(std::move(best_first)) {}

	[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
		return LESH_COMMAND_UNKNOWN;
	}
	[[nodiscard]] bool carry_out(const want_completion&, completion_candidates&) override {
		return false;
	}
	[[nodiscard]] bool carry_out(const want_picker& what, picker_rows& answer) override {
		asked.push_back(what);
		asked_query.emplace_back(what.query == nullptr ? "" : what.query, what.query_length);
		if (what.closing) {
			++closed;
			return true;
		}
		if (what.source != LESH_PICKER_HISTORY)
			return false;
		const std::string_view query{asked_query.back()};
		matched.clear();
		for (const std::string& one : entries)
			if (one.find(query) != std::string::npos)
				matched.push_back(&one);
		views.clear();
		spans.clear();
		spans.reserve(matched.size());
		for (std::size_t at = what.first; at < matched.size() && at < what.first + what.count;
		     ++at) {
			const std::string& one = *matched[at];
			const std::size_t hit = query.empty() ? std::string::npos : one.find(query);
			picker_row_view row{one.data(), one.size(), nullptr, 0};
			if (hit != std::string::npos) {
				spans.push_back(picker_span{static_cast<std::uint32_t>(hit),
				                            static_cast<std::uint32_t>(hit + query.size())});
				row.spans = &spans.back();
				row.span_count = 1;
			}
			views.push_back(row);
		}
		answer.filter = what.filter % 2;
		label = answer.filter == 0 ? "all" : "mine";
		answer.label = label.data();
		answer.label_length = label.size();
		answer.total = matched.size();
		answer.rows = views.data();
		answer.row_count = views.size();
		return true;
	}

	std::vector<std::string> entries;
	std::vector<want_picker> asked;
	std::vector<std::string> asked_query;
	std::size_t closed = 0;

private:
	std::vector<const std::string*> matched;
	std::vector<picker_row_view> views;
	std::vector<picker_span> spans;
	std::string label;
};

constexpr char32_t ctrl_r = 0x12;
constexpr char32_t ctrl_g = 0x07;
constexpr char32_t ctrl_w = 0x17;
constexpr char32_t ctrl_p = 0x10;
constexpr char32_t ctrl_n = 0x0E;
constexpr char32_t enter = 0x0D;
constexpr char32_t undo_key = 0x1F;   // <C-_>

effects press(state& s, char32_t codepoint) { return step(s, key_event::of(codepoint)); }
effects press(state& s, named_key key) { return step(s, key_event::of(key)); }

void type(state& s, std::string_view text) {
	for (const char byte : text)
		(void)press(s, static_cast<char32_t>(static_cast<unsigned char>(byte)));
}

std::string text_of(const state& s) { return std::string(s.buffer.text()); }

template <class T>
std::size_t count_of(const effects& produced) {
	std::size_t n = 0;
	for (const auto& one : produced)
		n += std::holds_alternative<T>(one) ? 1u : 0u;
	return n;
}

state attached(vector_host& door, std::string_view text = {}) {
	state s;
	editing_context& context = context_of(s);
	context.actions().host = &door;
	// The session's `accept_line` asks the syntax layer first; this stand-in is
	// the complete-line half of it.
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
	return s;
}

std::string selected_text(const state& s) {
	const std::size_t row = s.picker.selected_row();
	return row < s.picker.row_count ? std::string{s.picker.rows[row].text} : std::string{"<none>"};
}

std::string_view top_layer(const state& s) { return s.keymaps.layers.back(); }

} // namespace

// ===========================================================================
// Opening
// ===========================================================================

TEST(LeshperPicker, CtrlROpensOverTheLineWithTheLineAsTheQuery) {
	vector_host door{{"git status", "make", "git log"}};
	state s = attached(door, "git");
	const effects produced = press(s, ctrl_r);

	ASSERT_TRUE(s.picker.active);
	EXPECT_EQ(top_layer(s), keymap_registry::history) << "the history panel's copy of `picker`";
	EXPECT_EQ(s.picker.definition, LESH_PANEL_HISTORY);
	EXPECT_EQ(s.picker.query, "git") << "atuin and fish both search for what was typed";
	EXPECT_EQ(s.picker.cursor, 3u);
	EXPECT_EQ(text_of(s), "git") << "the buffer is not touched by opening";
	ASSERT_EQ(door.asked.size(), 1u);
	EXPECT_TRUE(door.asked[0].fresh) << "the open is where the host takes its snapshot";
	EXPECT_EQ(door.asked[0].first, 0u);
	EXPECT_EQ(door.asked[0].count, 10u) << "an unknown terminal size asks for ten rows";
	EXPECT_EQ(s.picker.total, 2u);
	EXPECT_EQ(s.picker.label, "all");
	EXPECT_EQ(selected_text(s), "git status") << "the best row is selected";
	EXPECT_GE(count_of<render_request>(produced), 1u) << "an open the user cannot see is a hang";
}

TEST(LeshperPicker, NoHostIsNoPickerAndTheKeyDoesNothing) {
	state s;
	type(s, "ab");
	(void)press(s, ctrl_r);
	EXPECT_FALSE(s.picker.active);
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
	EXPECT_EQ(text_of(s), "ab");
}

TEST(LeshperPicker, ViModesLeaveCtrlRAlone) {
	// zsh 5.9's `viins` `^R` is `redisplay`, fish 4.9's vi insert leaves it
	// unbound, and vi command mode's is `redo` everywhere.
	vector_host door{{"echo a"}};
	state s = attached(door);
	s.keymaps.set_mode(keymap_registry::vi_insert);
	(void)press(s, ctrl_r);
	EXPECT_FALSE(s.picker.active);
	s.keymaps.set_mode(keymap_registry::vi_command);
	(void)press(s, ctrl_r);
	EXPECT_FALSE(s.picker.active);
	EXPECT_TRUE(door.asked.empty());
}

// ===========================================================================
// The query
// ===========================================================================

TEST(LeshperPicker, TypingEditsTheQueryAndReasksAndNeverTheBuffer) {
	vector_host door{{"git status", "git log", "make"}};
	state s = attached(door);
	(void)press(s, ctrl_r);
	const generation before = s.gen;
	type(s, "lo");
	EXPECT_EQ(s.picker.query, "lo");
	EXPECT_EQ(text_of(s), "");
	EXPECT_TRUE(s.gen == before) << "a query edit is not a buffer edit";
	ASSERT_EQ(door.asked_query.size(), 3u);
	EXPECT_EQ(door.asked_query[1], "l");
	EXPECT_EQ(door.asked_query[2], "lo");
	EXPECT_FALSE(door.asked[2].fresh) << "one snapshot per picker session";
	EXPECT_EQ(s.picker.total, 1u);
	EXPECT_EQ(selected_text(s), "git log");
}

TEST(LeshperPicker, TheQueryLineHasItsOwnEditingKeys) {
	vector_host door{{"echo one two"}};
	state s = attached(door);
	(void)press(s, ctrl_r);
	type(s, "one two");
	(void)press(s, ctrl_w);
	EXPECT_EQ(s.picker.query, "one ");
	(void)press(s, named_key::backspace);
	EXPECT_EQ(s.picker.query, "one");
	(void)press(s, named_key::home);
	EXPECT_EQ(s.picker.cursor, 0u);
	type(s, "x");
	EXPECT_EQ(s.picker.query, "xone");
	EXPECT_EQ(s.picker.cursor, 1u);
	(void)press(s, named_key::left);
	(void)press(s, named_key::delete_forward);
	EXPECT_EQ(s.picker.query, "one");
	(void)press(s, 0x05);   // <C-e>
	EXPECT_EQ(s.picker.cursor, 3u);
	(void)press(s, 0x15);   // <C-u>
	EXPECT_EQ(s.picker.query, "");
	EXPECT_EQ(text_of(s), "") << "none of it reached the buffer";
}

TEST(LeshperPicker, TheLayoutDrawsTheQueryOnTheEditLineAndTheListUnderIt) {
	vector_host door{{"git status", "git log"}};
	state s = attached(door, "draft");
	s.columns = 40;
	s.rows = 24;
	(void)press(s, ctrl_r);
	(void)press(s, named_key::backspace);
	(void)press(s, named_key::backspace);
	(void)press(s, named_key::backspace);
	(void)press(s, named_key::backspace);
	(void)press(s, named_key::backspace);
	type(s, "log");

	cluster_pool pool;
	const layout_input in = input_for(s, "$ ");
	EXPECT_EQ(in.buffer, "log") << "the edit line shows the query";
	EXPECT_EQ(in.cursor.byte_offset(), 3u);
	const layout made = lay_out(pool, in);
	ASSERT_EQ(made.pager_rows, 2u) << "a header row and one match";
	EXPECT_EQ(made.screen.cursor().row, 0u) << "the cursor stays on the edit line";
	EXPECT_EQ(made.screen.cursor().column, 5u);
	const auto row_text = [&](std::uint16_t row) {
		std::string out;
		for (std::uint16_t column = 0; column < made.screen.columns(); ++column) {
			const cell& one = made.screen.at(row, column);
			if (!one.glyph.is_continuation())
				out.append(pool.cluster_of(one.glyph));
		}
		while (!out.empty() && out.back() == ' ')
			out.pop_back();
		return out;
	};
	EXPECT_EQ(row_text(0), "$ log");
	EXPECT_EQ(row_text(1), "all  1/1") << "the header: the filter's label, where the selection is";
	EXPECT_EQ(row_text(2), "git log");
	EXPECT_TRUE(made.screen.at(2, 4).pen.attrs == (attribute::reverse | attribute::bold
	                                                    | attribute::underline))
		<< "the selected row's match is picked out on the selection bar";
	EXPECT_TRUE(made.screen.at(2, 0).pen.attrs == attribute::reverse);
	EXPECT_TRUE(made.screen.at(2, 30).pen.attrs == attribute::reverse)
		<< "the bar is the whole row";
}

// ===========================================================================
// The selection and the window
// ===========================================================================

TEST(LeshperPicker, UpAndDownMoveTheSelectionClampedAtBothEnds) {
	vector_host door{{"a1", "a2", "a3"}};
	state s = attached(door);
	(void)press(s, ctrl_r);
	(void)press(s, named_key::up);
	EXPECT_EQ(s.picker.selected, 0u) << "clamped, not wrapped";
	(void)press(s, named_key::down);
	(void)press(s, ctrl_n);
	EXPECT_EQ(selected_text(s), "a3");
	(void)press(s, named_key::down);
	EXPECT_EQ(selected_text(s), "a3");
	(void)press(s, ctrl_p);
	EXPECT_EQ(selected_text(s), "a2");
	EXPECT_EQ(door.asked.size(), 1u) << "a move inside the window asks nothing";
}

TEST(LeshperPicker, LeavingTheWindowAsksForTheNextOne) {
	std::vector<std::string> many;
	for (int at = 0; at < 25; ++at)
		many.push_back("cmd" + std::to_string(at));
	vector_host door{many};
	state s = attached(door);
	s.columns = 40;
	s.rows = 24;
	(void)press(s, ctrl_r);
	ASSERT_EQ(s.picker.row_count, 10u);
	for (int at = 0; at < 10; ++at)
		(void)press(s, named_key::down);
	EXPECT_EQ(selected_text(s), "cmd10");
	ASSERT_EQ(door.asked.size(), 2u);
	EXPECT_EQ(door.asked[1].first, 1u) << "the window scrolls the least it can";
	EXPECT_EQ(s.picker.selected_row(), 9u);
	(void)press(s, named_key::page_down);
	EXPECT_EQ(selected_text(s), "cmd20");
	(void)press(s, named_key::page_down);
	EXPECT_EQ(selected_text(s), "cmd24");
	EXPECT_EQ(s.picker.total, 25u);
}

TEST(LeshperPicker, CtrlRAgainCyclesTheFilterAndTheHostWrapsIt) {
	vector_host door{{"a", "b"}};
	state s = attached(door);
	(void)press(s, ctrl_r);
	(void)press(s, named_key::down);
	(void)press(s, ctrl_r);
	EXPECT_EQ(s.picker.filter, 1u);
	EXPECT_EQ(s.picker.label, "mine");
	EXPECT_EQ(s.picker.selected, 0u) << "a new list starts at its best row";
	(void)press(s, ctrl_r);
	EXPECT_EQ(s.picker.filter, 0u) << "the host has two filters, so the third press is the first";
	EXPECT_EQ(door.asked.back().filter, 2u);
}

// ===========================================================================
// Leaving
// ===========================================================================

TEST(LeshperPicker, TabPutsTheSelectionOnTheLineToEdit) {
	vector_host door{{"git status", "git log"}};
	state s = attached(door, "gi");
	(void)press(s, ctrl_r);
	(void)press(s, named_key::down);
	const effects produced = press(s, char32_t{0x09});
	EXPECT_FALSE(s.picker.active);
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
	EXPECT_EQ(text_of(s), "git log");
	EXPECT_EQ(s.cursor.byte_offset(), 7u);
	EXPECT_EQ(count_of<line_accepted>(produced), 0u);
	EXPECT_EQ(door.closed, 1u) << "the host is told it may drop the snapshot";
	(void)press(s, undo_key);
	EXPECT_EQ(text_of(s), "gi") << "one undo step back to the line the picker opened over";
}

TEST(LeshperPicker, RightDoesWhatTabDoes) {
	vector_host door{{"make test"}};
	state s = attached(door);
	(void)press(s, ctrl_r);
	(void)press(s, named_key::right);
	EXPECT_EQ(text_of(s), "make test");
	EXPECT_FALSE(s.picker.active);
}

TEST(LeshperPicker, EnterRunsTheSelection) {
	vector_host door{{"echo hi"}};
	state s = attached(door, "draft");
	(void)press(s, ctrl_r);
	(void)press(s, ctrl_w);
	const effects produced = press(s, enter);
	EXPECT_EQ(text_of(s), "echo hi");
	EXPECT_EQ(count_of<line_accepted>(produced), 1u) << "atuin's enter_accept";
	EXPECT_FALSE(s.picker.active);
}

TEST(LeshperPicker, EnterWithNoMatchRunsNothing) {
	vector_host door{{"echo hi"}};
	state s = attached(door, "draft");
	(void)press(s, ctrl_r);
	type(s, "zz");
	EXPECT_EQ(s.picker.total, 0u);
	const effects produced = press(s, enter);
	EXPECT_EQ(count_of<line_accepted>(produced), 0u);
	EXPECT_TRUE(s.picker.active) << "the picker stays for the user to change the query";
	EXPECT_EQ(text_of(s), "draft");
}

TEST(LeshperPicker, EscAndCtrlGLeaveTheLineAsItWas) {
	vector_host door{{"echo hi"}};
	for (const char32_t key : {char32_t{0x1B}, ctrl_g}) {
		state s = attached(door, "draft");
		(void)press(s, ctrl_r);
		type(s, " more");
		(void)press(s, named_key::down);
		(void)press(s, key);
		EXPECT_FALSE(s.picker.active);
		EXPECT_EQ(s.keymaps.layers.size(), 1u);
		EXPECT_EQ(text_of(s), "draft");
		EXPECT_EQ(s.cursor.byte_offset(), 5u);
	}
}

TEST(LeshperPicker, AnUnboundKeyIsSwallowedNotTypedIntoTheBuffer) {
	vector_host door{{"echo hi"}};
	state s = attached(door, "x");
	(void)press(s, ctrl_r);
	(void)press(s, 0x0C);   // <C-l>: bound in emacs, not in the picker
	(void)press(s, 0x01 + ('t' - 'a'));
	EXPECT_EQ(text_of(s), "x");
	EXPECT_EQ(s.picker.query, "x");
	EXPECT_TRUE(s.picker.active);
}

TEST(LeshperPicker, EndPickerDropsItAndItsLayer) {
	vector_host door{{"echo hi"}};
	state s = attached(door);
	(void)press(s, ctrl_r);
	end_picker(s);
	EXPECT_FALSE(s.picker.active);
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
}

// An end no picker key made - Ctrl-C, an accept from outside - still reaches the
// host, so its snapshot does not outlive the picker (#251's review).
TEST(LeshperPicker, EndPickerAsksTheHostItsClosingQuestion) {
	vector_host door{{"echo hi"}};
	state s = attached(door);
	(void)press(s, ctrl_r);
	ASSERT_FALSE(door.asked.empty());
	ASSERT_FALSE(door.asked.back().closing);
	end_picker(s);
	ASSERT_FALSE(door.asked.empty());
	EXPECT_TRUE(door.asked.back().closing);
	EXPECT_FALSE(door.asked.back().accepted);
	const std::size_t asked = door.asked.size();
	end_picker(s);   // a closed picker asks nothing
	EXPECT_EQ(door.asked.size(), asked);
}

// A bracketed paste while a picker is open edits the QUERY at its cursor, never
// the hidden line (fish's and atuin's rule). A line break is a space - fish
// 4.9.3 types a literal newline into its search field, which then matches
// nothing - and the other control bytes go, as fish's `__fish_paste` drops them.
TEST(LeshperPicker, APasteEditsTheQueryAndNeverTheBuffer) {
	vector_host door{{"git status", "git log", "make"}};
	state s = attached(door, "draft");
	(void)press(s, ctrl_r);
	ASSERT_TRUE(s.picker.active);
	const generation before = s.gen;
	(void)step(s, paste_event{"\r\ngit\r\nlo\tg\x01"});
	EXPECT_EQ(text_of(s), "draft");
	EXPECT_TRUE(s.gen == before) << "the paste reached the buffer";
	EXPECT_EQ(s.picker.query, "draft git lo g");
	EXPECT_EQ(s.picker.cursor, s.picker.query.size());
	EXPECT_TRUE(s.picker.active);
}

// ===========================================================================
// A picker the host opens for a command (`zi`, #251)
// ===========================================================================

TEST(LeshperPicker, TheClosingQuestionSaysWhichMatchAnAcceptTook) {
	vector_host door{{"git status", "git log", "make"}};
	state s = attached(door, "g");
	(void)press(s, ctrl_r);
	(void)press(s, named_key::down);
	(void)press(s, char32_t{0x09});
	ASSERT_TRUE(door.asked.back().closing);
	EXPECT_TRUE(door.asked.back().accepted);
	EXPECT_EQ(door.asked.back().first, 1u) << "match number 1 of the whole list";

	(void)press(s, ctrl_r);
	(void)press(s, ctrl_g);
	ASSERT_TRUE(door.asked.back().closing);
	EXPECT_FALSE(door.asked.back().accepted) << "a cancel accepted nothing";
}

TEST(LeshperPicker, TheHostOpensAPickerWithNoActionAndNoBufferChange) {
	vector_host door{{"git status", "make"}};
	state s = attached(door, "draft");
	const generation before = s.gen;
	EXPECT_EQ(context_of(s).loop().open_picker(s, LESH_PICKER_HISTORY, "mak"), LESH_OK);
	EXPECT_TRUE(s.picker.active);
	EXPECT_EQ(s.picker.query, "mak");
	EXPECT_EQ(s.picker.total, 1u);
	EXPECT_TRUE(door.asked.back().fresh);
	EXPECT_EQ(s.keymaps.layers.back(), keymap_registry::picker);
	EXPECT_EQ(text_of(s), "draft");
	EXPECT_TRUE(s.gen == before);

	// A source the host does not have opens nothing.
	state t = attached(door);
	EXPECT_EQ(context_of(t).loop().open_picker(t, LESH_PICKER_DIRECTORIES, ""),
	          LESH_ERR_NOTFOUND);
	EXPECT_FALSE(t.picker.active);
	EXPECT_EQ(t.keymaps.layers.size(), 1u);
}

// ===========================================================================
// The picture on the panel core (ADR-0023 step 4, #381)
// ===========================================================================
//
// THE ORACLE is #251's `render_picker`, copied here as it was in pager.cpp the
// commit before step 4 deleted it, with the pens the loop always gave it (it
// never set `picker_pen`, so these defaults were the only ones ever drawn). The
// panel core must draw every state below cell for cell as it did: glyph, pen
// and width, on a band of the same rows.

namespace {

struct oracle_pens {
	style header{style{color::of_default(), color::of_default(), attribute::dim}};
	style entry{};
	style selected{style{color::of_default(), color::of_default(), attribute::reverse}};
	attribute match = attribute::bold | attribute::underline;
};

std::uint16_t oracle_slice(cluster_pool& pool, surface& page, std::uint16_t row,
                           std::uint16_t column, std::string_view text, const style& pen,
                           const style& newline_pen) {
	while (!text.empty() && column < page.columns()) {
		std::size_t stop = 0;
		while (stop < text.size() && text[stop] != '\n' && text[stop] != '\t')
			++stop;
		if (stop > 0)
			column = page.write(pool, row, column, text.substr(0, stop), pen);
		if (stop == text.size())
			break;
		column = page.write(pool, row, column, text[stop] == '\n' ? "↵" : " ",
		                    text[stop] == '\n' ? newline_pen : pen);
		text.remove_prefix(stop + 1);
	}
	return column;
}

void oracle_render(surface& page, cluster_pool& pool, const picker_state& picker,
                   std::uint16_t columns, std::uint16_t max_rows) {
	const oracle_pens pens;
	page.cursor() = cursor_placement{};
	if (!picker.active || columns == 0 || max_rows == 0) {
		page.resize(0, 0);
		return;
	}
	const std::size_t shown_rows =
		std::min<std::size_t>(picker.row_count, static_cast<std::size_t>(max_rows - 1));
	page.resize(columns, static_cast<std::uint16_t>(1 + shown_rows));
	char where[64];
	int written = 0;
	if (picker.total == 0)
		written = std::snprintf(where, sizeof(where), "  no matches");
	else
		written = std::snprintf(where, sizeof(where), "  %zu/%zu", picker.selected + 1,
		                        picker.total);
	const std::uint16_t column = page.write(pool, 0, 0, picker.label, pens.header);
	if (written > 0)
		page.write(pool, 0, column,
		           std::string_view{where, std::min<std::size_t>(static_cast<std::size_t>(written),
		                                                         sizeof(where) - 1)},
		           pens.header);
	const std::size_t selected_row = picker.selected_row();
	style newline_pen = pens.entry;
	newline_pen.attrs = newline_pen.attrs | attribute::dim;
	for (std::size_t at = 0; at < shown_rows; ++at) {
		const picker_row& one = picker.rows[at];
		const auto row = static_cast<std::uint16_t>(1 + at);
		const bool is_selected = at == selected_row;
		const style& pen = is_selected ? pens.selected : pens.entry;
		if (is_selected)
			for (std::uint16_t x = 0; x < page.columns(); ++x) {
				cell& one_cell = page.at(row, x);
				one_cell = blank_cell;
				one_cell.pen = pen;
			}
		style match_pen = pen;
		match_pen.attrs = match_pen.attrs | pens.match;
		const style row_newline = is_selected ? pen : newline_pen;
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
			x = oracle_slice(pool, page, row, x, text.substr(from, start - from), pen, row_newline);
			x = oracle_slice(pool, page, row, x, text.substr(start, end - start), match_pen,
			                 row_newline);
			from = end;
		}
		if (from < text.size())
			oracle_slice(pool, page, row, x, text.substr(from), pen, row_newline);
	}
}

// Cell for cell: glyph text (the pools differ), pen and width.
::testing::AssertionResult same_picture(const surface& want, const cluster_pool& want_pool,
                                        const surface& got, const cluster_pool& got_pool) {
	if (want.rows() != got.rows() || want.columns() != got.columns())
		return ::testing::AssertionFailure()
		       << "size " << got.rows() << "x" << got.columns() << ", oracle " << want.rows()
		       << "x" << want.columns();
	for (std::uint16_t r = 0; r < want.rows(); ++r)
		for (std::uint16_t c = 0; c < want.columns(); ++c) {
			const cell& a = want.at(r, c);
			const cell& b = got.at(r, c);
			const std::string_view ga = a.glyph.is_continuation() ? std::string_view{"<cont>"}
			                                                      : want_pool.cluster_of(a.glyph);
			const std::string_view gb = b.glyph.is_continuation() ? std::string_view{"<cont>"}
			                                                      : got_pool.cluster_of(b.glyph);
			if (ga != gb || !(a.pen == b.pen) || a.width != b.width)
				return ::testing::AssertionFailure()
				       << "cell " << r << "," << c << ": got '" << gb << "' w" << int{b.width}
				       << " attrs " << static_cast<int>(b.pen.attrs) << ", oracle '" << ga
				       << "' w" << int{a.width} << " attrs " << static_cast<int>(a.pen.attrs);
		}
	return ::testing::AssertionSuccess();
}

struct fixture_row {
	const char* text;
	std::vector<picker_span> spans;
};

void fill(picker_state& picker, std::string_view label, const std::vector<fixture_row>& rows,
          std::size_t total, std::size_t selected) {
	picker.active = true;
	picker.label = label;
	picker.rows.clear();
	picker.spans.clear();
	for (const fixture_row& one : rows) {
		picker.rows.push_back({one.text, static_cast<std::uint32_t>(picker.spans.size()),
		                       static_cast<std::uint32_t>(one.spans.size())});
		for (const picker_span& span : one.spans)
			picker.spans.push_back(span);
	}
	picker.row_count = rows.size();
	picker.total = total;
	picker.first = 0;
	picker.selected = selected;
}

} // namespace

TEST(LeshperPicker, ThePanelCoreDrawsWhatRenderPickerDrew) {
	// Spans on cluster boundaries, as the host's index produces them.
	const std::vector<std::vector<fixture_row>> lists{
		{},
		{{"git status", {{0, 3}}}},
		{{"git status --short", {{0, 3}, {4, 10}}},
		 {"git log\n--oneline\n-n 5", {{0, 3}}},
		 {"git\tdiff\t--stat", {{0, 3}}},
		 {"make -j8", {}},
		 {"", {}},
		 {"echo 日本語 and more", {{5, 14}}},
		 {"printf x 🙂 y", {{9, 13}}},
		 {"cafe\xCC\x81 au lait", {{0, 6}}},
		 {"ls -la /usr/local/share/very/long/path/that/goes/on/and/on/past/the/edge", {{3, 6}}},
		 {"tail\n", {{0, 4}}},
		 {"\n\n", {}},
		 {"echo done", {{0, 9}}}},
	};
	const std::vector<std::string_view> labels{"global", "",
	                                           "a label far wider than any narrow screen"};
	const std::uint16_t widths[] = {1, 2, 3, 5, 8, 13, 20, 40, 80};
	const std::uint16_t heights[] = {1, 2, 3, 4, 6, 12, 24, 40};
	std::size_t compared = 0;
	for (const auto& rows : lists)
		for (const std::string_view label : labels)
			for (const std::size_t selected : {std::size_t{0}, std::size_t{2}, std::size_t{30}})
				for (const std::uint16_t columns : widths)
					for (const std::uint16_t height : heights) {
						state s;
						s.columns = columns;
						s.rows = height;
						const std::size_t total = rows.empty() ? 0 : rows.size() + 30;
						fill(s.picker, label, rows, total, rows.empty() ? 0 : selected);
						cluster_pool got_pool;
						const layout_input in = input_for(s, "$ ");
						const layout made = lay_out(got_pool, in);
						cluster_pool want_pool;
						surface want;
						oracle_render(want, want_pool, s.picker, columns, pager_row_budget(height));
						SCOPED_TRACE(::testing::Message()
						             << rows.size() << " rows, label '" << label << "', selected "
						             << selected << ", " << columns << "x" << height);
						ASSERT_TRUE(same_picture(want, want_pool, made.page(), got_pool));
						ASSERT_EQ(made.pager_rows, want.rows());
						++compared;
					}
	EXPECT_GT(compared, 1000u);
}

TEST(LeshperPicker, AReusedLayoutRedrawsANewAnswerAndKeepsItsCopyForAMove) {
	// The layout copies the rows into its panel window once per host answer
	// (`picker_state::answer`). A move inside the window repaints from that
	// copy; a keystroke that re-asks must not.
	vector_host door{{"git status", "git log", "make"}};
	state s = attached(door);
	s.columns = 30;
	s.rows = 12;
	(void)press(s, ctrl_r);
	cluster_pool pool;
	layout made;
	const auto row_text = [&](std::uint16_t row) {
		std::string out;
		for (std::uint16_t column = 0; column < made.page().columns(); ++column) {
			const cell& one = made.page().at(row, column);
			if (!one.glyph.is_continuation())
				out.append(pool.cluster_of(one.glyph));
		}
		while (!out.empty() && out.back() == ' ')
			out.pop_back();
		return out;
	};
	lay_out(pool, input_for(s, "$ "), made);
	ASSERT_EQ(made.page().rows(), 4u);
	EXPECT_EQ(row_text(1), "git status");

	const std::uint64_t answer = s.picker.answer;
	(void)press(s, named_key::down);
	EXPECT_EQ(s.picker.answer, answer) << "a move inside the window asks nothing";
	lay_out(pool, input_for(s, "$ "), made);
	EXPECT_TRUE(made.page().at(2, 0).pen.attrs == attribute::reverse) << "the bar moved";
	EXPECT_EQ(row_text(2), "git log");

	type(s, "ma");
	EXPECT_NE(s.picker.answer, answer);
	lay_out(pool, input_for(s, "$ "), made);
	ASSERT_EQ(made.page().rows(), 2u);
	EXPECT_EQ(row_text(1), "make") << "the new answer, not the copy";
}

TEST(LeshperPicker, AMatchEndingInsideAClusterTakesTheWholeCluster) {
	// THE ONE PLACE THE PICTURE DIFFERS, on purpose. `cafe` + U+0301 searched
	// for `e` is a match that ends between the base and its mark: the host's
	// substring spans are on code points, not clusters. `render_picker` wrote
	// the two halves separately and the mark was lost - a bare `e`. The panel
	// core snaps a span out to the cluster (`panel_window::add_span`), so the
	// cell is the `é` that was typed, in the match pen.
	state s;
	s.columns = 20;
	s.rows = 12;
	fill(s.picker, "global", {{"cafe\xCC\x81", {{3, 4}}}}, 1, 0);
	cluster_pool got_pool;
	const layout made = lay_out(got_pool, input_for(s, "$ "));
	cluster_pool want_pool;
	surface want;
	oracle_render(want, want_pool, s.picker, s.columns, pager_row_budget(s.rows));
	EXPECT_EQ(want_pool.cluster_of(want.at(1, 3).glyph), "e") << "the old picture lost the mark";
	const cell& got = made.page().at(1, 3);
	EXPECT_EQ(got_pool.cluster_of(got.glyph), "e\xCC\x81");
	EXPECT_TRUE(got.pen.attrs == (attribute::reverse | attribute::bold | attribute::underline));
}

TEST(LeshperPicker, TheBuiltInDefinitionsDrawTheSamePicture) {
	// Through the registry's `history` and `directories`, as the loop attaches
	// them, rather than the fallback a bare layout input takes.
	for (const std::uint32_t id : {LESH_PANEL_HISTORY, LESH_PANEL_DIRECTORIES}) {
		state s;
		s.columns = 30;
		s.rows = 12;
		const panel_registry& panels = context_of(s).actions().panels;
		ASSERT_NE(panels.find(id), nullptr);
		fill(s.picker, "dirs",
		     {{"git status", {{0, 3}}}, {"git log\n--oneline", {{0, 3}}},
		      {"日本語 git\tdiff", {{10, 13}}}},
		     3, 1);
		s.picker.definition = id;
		layout_input in = input_for(s, "$ ");
		attach_panels(in, s, panels);
		ASSERT_EQ(in.picker_definition, panels.find(id));
		cluster_pool got_pool;
		const layout made = lay_out(got_pool, in);
		cluster_pool want_pool;
		surface want;
		oracle_render(want, want_pool, s.picker, s.columns, pager_row_budget(s.rows));
		EXPECT_TRUE(same_picture(want, want_pool, made.page(), got_pool)) << "panel " << id;
	}
}

// ===========================================================================
// The panels (ADR-0023 step 4, #381)
// ===========================================================================

TEST(LeshperPicker, HistoryAndDirectoriesAreBuiltInPanelsWithTodaysOptionSet) {
	state s;
	const panel_registry& panels = context_of(s).actions().panels;
	const panel_definition* history = panels.find(LESH_PANEL_HISTORY);
	const panel_definition* directories = panels.find(LESH_PANEL_DIRECTORIES);
	ASSERT_NE(history, nullptr);
	ASSERT_NE(directories, nullptr);
	EXPECT_EQ(panels.id_of("history"), LESH_PANEL_HISTORY);
	EXPECT_EQ(panels.id_of("directories"), LESH_PANEL_DIRECTORIES);
	EXPECT_EQ(history->config.keys, keymap_registry::history);
	EXPECT_EQ(directories->config.keys, keymap_registry::picker) << "zi keeps `picker`";
	EXPECT_EQ(history->config.source, LESH_PICKER_HISTORY);
	EXPECT_EQ(directories->config.source, LESH_PICKER_DIRECTORIES);
	for (const panel_definition* one : {history, directories}) {
		EXPECT_TRUE(one->picker_lane);
		EXPECT_EQ(one->options.height, 10u);
		EXPECT_TRUE(one->options.input_on_line) << "B7: the query is the edit line";
		EXPECT_EQ(one->options.filter, 0u) << "global first";
		EXPECT_EQ(one->config.placement, panel_placement::below);
		EXPECT_TRUE(one->config.focusable);
		EXPECT_TRUE(one->config.modal);
	}
}

TEST(LeshperPicker, TheHistoryKeymapIsACopyOfPickerThatDivergesFreely) {
	state s;
	keymap_registry& maps = context_of(s).keymaps();
	keymap* history = maps.find(keymap_registry::history);
	const keymap* picker = maps.find(keymap_registry::picker);
	ASSERT_NE(history, nullptr);
	ASSERT_NE(picker, nullptr);
	// Ctrl-R starts with every key it had; ADR-0023 step 5 adds Ctrl-O (the
	// next view) and Alt-1..9 (quick pick), which `zi`'s map does not get.
	for (const keymap::entry& one : picker->entries()) {
		const auto& all = history->entries();
		EXPECT_NE(std::find(all.begin(), all.end(), one), all.end()) << std::string_view{one.action};
	}
	EXPECT_EQ(history->entries().size(), picker->entries().size() + 10);
	std::size_t picks = 0;
	for (const keymap::entry& one : history->entries())
		picks += std::string_view{one.action} == "panel_pick" ? 1u : 0u;
	EXPECT_EQ(picks, 9u);
	EXPECT_NE(static_cast<const keymap*>(history), picker) << "a copy, not an alias";
}

namespace {

struct panel_probe {
	int32_t open = -1, moved = -1, status = -1, cycled = -1, edited = -1, view = -1,
	        bad_view = -1;
	int32_t opened = 0;
	uint32_t panel = 0, filter = 0;
	size_t total = 0, selected = 0;
	char picked[32]{};
	size_t picked_length = 0;
};

} // namespace

TEST(LeshperPicker, ThePanelVerbsActOnAnOpenPicker) {
	vector_host door{{"git status", "git log", "git diff", "make"}};
	state s = attached(door, "git");
	panel_probe seen;
	ASSERT_EQ(lesh_action_register(
		          &context_of(s).actions(), "probe_panels",
		          [](lesh_editor* e, const lesh_invocation*, void* data) -> int32_t {
			          auto& p = *static_cast<panel_probe*>(data);
			          p.open = lesh_panel_open(e, LESH_PANEL_HISTORY, "git", 3);
			          p.moved = lesh_panel_move(e, 1, LESH_PANEL_BY_ROW);
			          p.edited = lesh_panel_edit(e, LESH_PICKER_INSERT, " ", 1);
			          p.cycled = lesh_panel_cycle_filter(e);
			          p.view = lesh_panel_view(e, 0);
			          p.bad_view = lesh_panel_view(e, 1);
			          p.status = lesh_panel_status(e, &p.opened, &p.panel, nullptr, &p.filter,
			                                       &p.total, &p.selected);
			          (void)lesh_panel_selected(e, 0, p.picked, sizeof(p.picked), &p.picked_length);
			          return LESH_OK;
		          },
		          &seen),
	          LESH_OK);
	ASSERT_EQ(context_of(s).loop().invoke(s, "probe_panels", invocation{}).status, LESH_OK);
	EXPECT_EQ(seen.open, LESH_OK);
	EXPECT_EQ(seen.moved, LESH_OK);
	EXPECT_EQ(seen.edited, LESH_OK);
	EXPECT_EQ(seen.cycled, LESH_OK);
	EXPECT_EQ(seen.view, LESH_OK);
	EXPECT_EQ(seen.bad_view, LESH_OK) << "history has Search and Inspect (ADR-0023 step 5)";
	EXPECT_EQ(seen.status, LESH_OK);
	EXPECT_EQ(seen.opened, 1);
	EXPECT_EQ(seen.panel, LESH_PANEL_HISTORY);
	EXPECT_EQ(seen.filter, 1u);
	EXPECT_EQ(s.picker.query, "git ");
	EXPECT_EQ(s.keymaps.layers.back(), keymap_registry::history);
	EXPECT_EQ(std::string(seen.picked, seen.picked_length), selected_text(s));

	// The accept is the panel verb too.
	ASSERT_EQ(lesh_action_register(&context_of(s).actions(), "probe_accept",
	                               [](lesh_editor* e, const lesh_invocation*, void*) -> int32_t {
		                               return lesh_panel_accept(e, LESH_PANEL_ACCEPT_EDIT);
	                               },
	                               nullptr),
	          LESH_OK);
	const std::string chosen = selected_text(s);
	ASSERT_EQ(context_of(s).loop().invoke(s, "probe_accept", invocation{}).status, LESH_OK);
	EXPECT_FALSE(s.picker.active);
	EXPECT_EQ(text_of(s), chosen);
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
	EXPECT_TRUE(door.asked.back().accepted);
}

TEST(LeshperPicker, ThePickerVerbsAreWrappersThatStillAnswerNotFoundWhenClosed) {
	vector_host door{{"git status", "make"}};
	state s = attached(door);
	ASSERT_EQ(lesh_action_register(
		          &context_of(s).actions(), "probe_closed",
		          [](lesh_editor* e, const lesh_invocation*, void*) -> int32_t {
			          if (lesh_picker_move(e, 1) != LESH_ERR_NOTFOUND
			              || lesh_picker_edit(e, LESH_PICKER_INSERT, "x", 1) != LESH_ERR_NOTFOUND
			              || lesh_picker_cycle_filter(e) != LESH_ERR_NOTFOUND
			              || lesh_picker_accept(e) != LESH_ERR_NOTFOUND
			              || lesh_picker_close(e) != LESH_OK)
				          return LESH_ERR_INVAL;
			          // `lesh_picker_open` is `zi`'s: the `picker` map, whatever the source.
			          return lesh_picker_open(e, LESH_PICKER_HISTORY, "ma", 2);
		          },
		          nullptr),
	          LESH_OK);
	ASSERT_EQ(context_of(s).loop().invoke(s, "probe_closed", invocation{}).status, LESH_OK);
	EXPECT_TRUE(s.picker.active);
	EXPECT_EQ(s.picker.definition, LESH_PANEL_DIRECTORIES);
	EXPECT_EQ(s.picker.source, LESH_PICKER_HISTORY) << "the source is the caller's";
	EXPECT_EQ(s.keymaps.layers.back(), keymap_registry::picker);
	EXPECT_EQ(selected_text(s), "make");
}

TEST(LeshperPicker, TheBuiltInPanelsAreNotRedefined) {
	// Owner, ADR-0023: a built-in is configured through its option set
	// (`lesh.panels.history{...}`), never redefined - a definition from the
	// ABI would drop the picker's look and its lane.
	state s;
	registry& reg = context_of(s).actions();
	lesh_panel_config config{};
	config.size = sizeof(config);
	uint32_t id = 0;
	for (const std::string_view name : {std::string_view{"history"}, std::string_view{"directories"}})
		EXPECT_EQ(lesh_panel_define(&reg, name.data(), name.size(), &config, &id), LESH_ERR_REFUSED)
			<< name;
	EXPECT_TRUE(reg.panels.find(LESH_PANEL_HISTORY)->picker_lane);
	EXPECT_EQ(reg.panels.find(LESH_PANEL_HISTORY)->config.keys, keymap_registry::history);
	EXPECT_EQ(lesh_panel_define(&reg, "mine", 4, &config, &id), LESH_OK) << "any other name is free";
}
