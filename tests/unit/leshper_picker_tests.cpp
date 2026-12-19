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
#include "leshper/registry.h"
#include "leshper/state.h"

#include <gtest/gtest.h>

#include <cstddef>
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
	EXPECT_EQ(top_layer(s), keymap_registry::picker);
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
