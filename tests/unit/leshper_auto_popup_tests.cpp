#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

// THE POPUP THAT OPENS BY ITSELF (#453), at the editor: keys through the real
// keymaps, a host that knows a list of names, and the pause run by hand - what
// the loop does when its deadline passes. The clock and the paint are
// `ui_auto_popup_tests.cpp`'s.

using namespace lesh::leshper;

namespace {

class name_host final : public host {
public:
	explicit name_host(std::vector<std::string> of) : names(std::move(of)) {}

	[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
		return LESH_COMMAND_UNKNOWN;
	}
	using host::carry_out;
	[[nodiscard]] bool carry_out(const want_completion& what, completion_candidates& answer) override {
		++asked;
		automatic = what.automatic;
		popup = what.popup;
		const std::string_view text{what.buffer, what.length};
		std::size_t from = what.cursor;
		while (from > 0 && text[from - 1] != ' ')
			--from;
		const std::string_view typed = text.substr(from, what.cursor - from);
		found.clear();
		for (const std::string& name : names)
			if (std::string_view{name}.starts_with(typed))
				found.push_back(pager_candidate{name, pager_kind::file});
		answer.computed_against = what.computed_against;
		answer.items = found.data();
		answer.count = found.size();
		answer.replace_from = from;
		answer.replace_to = what.cursor;
		return true;
	}

	std::vector<std::string> names;
	std::vector<pager_candidate> found;
	int asked = 0;
	bool automatic = false;
	bool popup = false;
};

constexpr char32_t kEnter = U'\r';
constexpr char32_t kTab = U'\t';
constexpr char32_t kEsc = 0x1B;
constexpr char32_t kBackspace = 0x7F;

class LeshperAutoPopup : public ::testing::Test {
protected:
	LeshperAutoPopup() {
		editing_context& context = context_of(s);
		context.actions().host = &names;
		context.actions().completion.auto_open = true;
		// The session's action; this one always accepts.
		EXPECT_EQ(lesh_action_register(&context.actions(), "accept_line",
		                               [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
			                               return lesh_accept_line(editor);
		                               },
		                               nullptr),
		          LESH_OK);
		bind(keymap_registry::emacs, "<Tab>", "complete_word");
		bind(keymap_registry::emacs, "<C-m>", "accept_line");
		bind(keymap_registry::emacs, "<C-k>", "complete_popup");
		bind(keymap_registry::vi_insert, "<Tab>", "complete_word");
		s.columns = 80;
		s.rows = 24;
	}

	void bind(std::string_view map, std::string_view key, std::string_view action) {
		std::string encoded;
		ASSERT_TRUE(parse_key_notation(key, encoded));
		context_of(s).keymaps().find(map)->bind(encoded, action);
	}
	completion_settings& settings() { return context_of(s).actions().completion; }

	void take(const effects& out) {
		accepted = false;
		for (const effect& one : out) {
			if (const auto* due = std::get_if<popup_pause>(&one))
				pause = *due;
			accepted = accepted || std::holds_alternative<line_accepted>(one);
		}
	}
	void press(char32_t key) { take(step(s, key_event::of(key))); }
	void press(named_key key) { take(step(s, key_event::of(key))); }
	void type(std::string_view text) {
		for (const char c : text)
			press(static_cast<char32_t>(static_cast<unsigned char>(c)));
	}
	// The loop's half: the pause ends, and the action runs if the line is what
	// it was.
	bool rest() {
		if (!pause.has_value())
			return false;
		const popup_pause due = *std::exchange(pause, std::nullopt);
		if (!(due.computed_against == s.gen) || !(due.cursor == s.cursor))
			return false;
		take(step(s, timer_fired{0, intern_timer_action(context_of(s).actions(),
		                                                "popup_open_automatically")}));
		if (draws)
			give_automatic_popup_its_keys(s);
		return true;
	}
	[[nodiscard]] std::string shown() const {
		if (!s.pager.showing())
			return "closed";
		std::string out;
		for (const pager_candidate& one : s.pager.candidates) {
			out += out.empty() ? "" : " ";
			out += std::string_view{one.text};
		}
		return out;
	}
	[[nodiscard]] std::string_view line() const { return s.buffer.text(); }
	[[nodiscard]] std::string_view top() const { return s.keymaps.layers.back(); }

	name_host names{{"alpha", "album", "beta"}};
	state s;
	std::optional<popup_pause> pause;
	bool accepted = false;
	bool draws = true;   // the loop's, after the paint
};

} // namespace

TEST_F(LeshperAutoPopup, OffAsksForNothingAndOpensNothing) {
	settings().auto_open = false;
	type("cat al");
	EXPECT_FALSE(pause.has_value());
	EXPECT_EQ(names.asked, 0);
	EXPECT_EQ(shown(), "closed");
}

TEST_F(LeshperAutoPopup, ItOpensOnThePauseWithNothingSelectedWhateverMenuSays) {
	for (const complete_menu menu : {complete_menu::select, complete_menu::cycle, complete_menu::list,
	                                 complete_menu::popup}) {
		settings().menu = menu;
		type("cat al");
		EXPECT_EQ(names.asked, 0) << "typing asked the completer";
		ASSERT_TRUE(rest());
		EXPECT_TRUE(names.automatic);
		EXPECT_TRUE(names.popup);
		EXPECT_EQ(shown(), "alpha album");
		EXPECT_EQ(s.pager.menu, complete_menu::popup);
		EXPECT_TRUE(s.pager.unselected);
		EXPECT_EQ(line(), "cat al");
		press(U'\x15');   // Ctrl-U
		EXPECT_EQ(shown(), "closed");
		EXPECT_EQ(s.keymaps.layers.size(), 1u);
		names.asked = 0;
	}
}

TEST_F(LeshperAutoPopup, EnterRunsTheLineAsTypedWhateverTheEnterRuleSays) {
	for (const complete_enter rule : {complete_enter::moved, complete_enter::accept, complete_enter::line}) {
		settings().enter = rule;
		press(U'\x15');
		type("cat al");
		ASSERT_TRUE(rest());
		press(kEnter);
		EXPECT_TRUE(accepted);
		EXPECT_EQ(line(), "cat al");
		EXPECT_EQ(shown(), "closed");
		EXPECT_EQ(s.keymaps.layers.size(), 1u);
	}
}

TEST_F(LeshperAutoPopup, TabMovesIntoItAndNeverOpensASecond) {
	for (const complete_menu menu : {complete_menu::select, complete_menu::cycle, complete_menu::list,
	                                 complete_menu::popup}) {
		settings().menu = menu;
		press(U'\x15');
		type("cat al");
		ASSERT_TRUE(rest());
		const int asked = names.asked;
		press(kTab);
		EXPECT_EQ(names.asked, asked) << "Tab asked again";
		EXPECT_EQ(shown(), "alpha album");
		EXPECT_FALSE(s.pager.unselected);
		EXPECT_EQ(s.pager.selected, 0u);
		EXPECT_EQ(top(), keymap_registry::pager);
		press(kTab);
		EXPECT_EQ(s.pager.selected, 1u);
		press(kEnter);
		EXPECT_FALSE(accepted);
		EXPECT_EQ(line(), "cat album ");
		EXPECT_EQ(s.keymaps.layers.size(), 1u);
	}
}

TEST_F(LeshperAutoPopup, CompletePopupOnAKeyMovesIntoItToo) {
	type("cat al");
	ASSERT_TRUE(rest());
	const int asked = names.asked;
	press(U'\x0b');   // Ctrl-K, `complete_popup`
	EXPECT_EQ(names.asked, asked);
	EXPECT_EQ(top(), keymap_registry::pager);
	EXPECT_EQ(s.pager.selected, 0u);
	EXPECT_FALSE(s.pager.unselected);
}

TEST_F(LeshperAutoPopup, DownEntersAndUpIsTheLinesUntilThen) {
	type("cat al");
	ASSERT_TRUE(rest());
	press(named_key::up);   // no history here: nothing changes, nothing is entered
	EXPECT_NE(top(), keymap_registry::pager);
	EXPECT_TRUE(!s.pager.open || s.pager.unselected);
	press(named_key::down);
	ASSERT_EQ(top(), keymap_registry::pager);
	EXPECT_EQ(s.pager.selected, 0u);
	press(named_key::up);
	EXPECT_EQ(top(), keymap_registry::pager);
	EXPECT_EQ(s.pager.selected, 1u) << "Up walks the popup once it is entered";
}

TEST_F(LeshperAutoPopup, EscapeClosesItForThisWordOnly) {
	type("cat al");
	ASSERT_TRUE(rest());
	press(kEsc);
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(line(), "cat al");
	press(U'p');
	EXPECT_FALSE(pause.has_value()) << "the word Escape closed it on";
	press(kBackspace);
	EXPECT_FALSE(pause.has_value());
	press(U' ');
	press(U'a');
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "alpha album");
	// Entered and closed: the same.
	press(kTab);
	press(kEsc);
	press(U'l');
	EXPECT_FALSE(pause.has_value());
	// The word taken away and another begun in its place.
	press(kBackspace);
	press(kBackspace);
	press(U'b');
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "beta");
}

TEST_F(LeshperAutoPopup, TypingKeepsTheListUntilThePauseAndThenFiltersInPlace) {
	type("cat a");
	ASSERT_TRUE(rest());
	const int asked = names.asked;
	press(U'l');
	EXPECT_EQ(shown(), "alpha album") << "no flicker: the list stays";
	EXPECT_EQ(names.asked, asked);
	press(U'p');
	ASSERT_TRUE(rest());
	EXPECT_EQ(names.asked, asked + 1);
	EXPECT_EQ(shown(), "alpha");
	press(kBackspace);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "alpha album");
	type("x");
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "closed") << "nothing matches";
	press(kBackspace);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "alpha album") << "a typo taken back";
}

TEST_F(LeshperAutoPopup, TheWordAsTypedIsNothingToOffer) {
	type("cat beta");
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
}

TEST_F(LeshperAutoPopup, AKeyIntoAStaleListFillsItFirst) {
	type("cat a");
	ASSERT_TRUE(rest());
	type("lb");
	press(kTab);   // before the pause
	EXPECT_EQ(shown(), "album");
	EXPECT_EQ(s.pager.selected, 0u);
	EXPECT_FALSE(s.pager.unselected);
	press(kEnter);
	EXPECT_EQ(line(), "cat album ");
}

TEST_F(LeshperAutoPopup, ATabWhoseWordNothingMatchesAnyMoreIsAnOrdinaryTab) {
	type("cat b");
	ASSERT_TRUE(rest());
	type("eta");
	press(kTab);
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(line(), "cat beta ") << "the only match, completed as Tab always did";
}

TEST_F(LeshperAutoPopup, TypingAfterEnteringGivesTheLineBack) {
	type("cat a");
	ASSERT_TRUE(rest());
	press(kTab);
	press(U'l');
	EXPECT_EQ(line(), "cat al");
	EXPECT_TRUE(s.pager.unselected);
	EXPECT_EQ(top(), keymap_registry::pager_auto);
	press(kEnter);
	EXPECT_TRUE(accepted);
	EXPECT_EQ(line(), "cat al");
}

TEST_F(LeshperAutoPopup, WhateverIsNotTypingTheWordClosesIt) {
	const auto open = [&] {
		press(U'\x05');   // Ctrl-E, then Ctrl-U
		press(U'\x15');
		type("cat al");
		ASSERT_TRUE(rest());
		ASSERT_TRUE(s.pager.showing());
	};
	open();
	press(U' ');
	EXPECT_EQ(shown(), "closed") << "a blank";
	EXPECT_FALSE(pause.has_value());
	open();
	press(U';');
	EXPECT_EQ(shown(), "closed") << "an operator";
	open();
	press(named_key::left);
	EXPECT_EQ(shown(), "closed") << "a cursor move";
	EXPECT_FALSE(pause.has_value());
	open();
	take(step(s, paste_event{"pha beta"}));
	EXPECT_EQ(shown(), "closed") << "a paste";
	EXPECT_FALSE(pause.has_value()) << "a paste is not typing";
	open();
	take(step(s, signal_event{2}));
	EXPECT_EQ(shown(), "closed") << "a signal";
	open();
	take(step(s, resize_event{40, 10}));
	EXPECT_EQ(shown(), "alpha album") << "a resize keeps it";
	EXPECT_LE(s.keymaps.layers.size(), 2u);
}

TEST_F(LeshperAutoPopup, NothingOpensInTheMiddleOfAWordOrOnAnEmptyLine) {
	press(U' ');
	EXPECT_FALSE(pause.has_value());
	press(U'\x15');
	type("alx");
	s.cursor = position::from_byte_offset(1);
	pause.reset();
	press(U'l');
	EXPECT_FALSE(pause.has_value());
}

TEST_F(LeshperAutoPopup, AMenuAKeyOpenedIsLeftAlone) {
	type("cat al");
	press(kTab);   // before the pause: an ordinary Tab
	ASSERT_TRUE(s.pager.showing());
	EXPECT_FALSE(s.pager.automatic);
	EXPECT_EQ(s.pager.menu, complete_menu::select);
	(void)rest();
	EXPECT_EQ(s.pager.menu, complete_menu::select) << "the pause opened a second one";
	EXPECT_FALSE(s.pager.automatic);
	EXPECT_EQ(s.keymaps.layers.size(), 2u);
}

TEST_F(LeshperAutoPopup, AKeyTypedBeforeItWasDrawnIsTheLines) {
	draws = false;
	const auto open = [&] {
		press(U'\x05');
		press(U'\x15');
		type("cat al");
		ASSERT_TRUE(rest());
		ASSERT_TRUE(s.pager.showing());
	};
	open();
	press(kEnter);
	EXPECT_TRUE(accepted);
	EXPECT_EQ(line(), "cat al");
	EXPECT_EQ(shown(), "closed");
	open();
	press(named_key::down);
	EXPECT_NE(top(), keymap_registry::pager) << "Down went into a popup nobody had seen";
	EXPECT_TRUE(!s.pager.open || s.pager.unselected);
	open();
	press(kTab);   // Tab with no popup: the menu Tab opens
	EXPECT_FALSE(s.pager.automatic);
	EXPECT_EQ(s.pager.menu, complete_menu::select);
	EXPECT_EQ(s.keymaps.layers.size(), 2u);
	press(kEsc);
	open();
	press(U'p');   // typed on: still open, and drawn at the next pause
	EXPECT_EQ(shown(), "alpha album");
	draws = true;
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "alpha");
	press(kTab);
	EXPECT_EQ(top(), keymap_registry::pager);
}

TEST_F(LeshperAutoPopup, ViCommandModeNeverOpensItAndEscapeLeavesInsertMode) {
	s.keymaps.set_mode(keymap_registry::vi_insert);
	type("cat al");
	ASSERT_TRUE(rest());
	ASSERT_EQ(shown(), "alpha album");
	press(kEsc);
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(s.keymaps.mode(), keymap_registry::vi_command);
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
	pause.reset();
	press(U'x');
	EXPECT_FALSE(pause.has_value());
}

TEST_F(LeshperAutoPopup, TurningItOffWithAKeyClosesItInThatKeysTurn) {
	ASSERT_EQ(lesh_action_register(
				  &context_of(s).actions(), "toggle_auto",
				  [](lesh_editor*, const lesh_invocation*, void* at) -> int32_t {
					  auto* const settings = static_cast<completion_settings*>(at);
					  settings->auto_open = !settings->auto_open;
					  return LESH_OK;
				  },
				  &settings()),
	          LESH_OK);
	bind(keymap_registry::emacs, "<M-p>", "toggle_auto");
	type("cat al");
	ASSERT_TRUE(rest());
	const key_event alt_p = key_event::of(U'p', key_modifiers{.alt = true});
	take(step(s, alt_p));
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
	press(U'b');
	EXPECT_FALSE(pause.has_value());
	take(step(s, alt_p));
	press(kBackspace);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "alpha album");
}

TEST(LeshperAutoPopupWord, AWordStartsAfterABlankOrAnOperatorNoBackslashEscapes) {
	EXPECT_EQ(typed_word_start("", 0), 0u);
	EXPECT_EQ(typed_word_start("git", 3), 0u);
	EXPECT_EQ(typed_word_start("cat my\\ fi", 10), 4u);
	EXPECT_EQ(typed_word_start("cat my\\\\ fi", 11), 9u);
	EXPECT_EQ(typed_word_start("a|b", 3), 2u);
	EXPECT_EQ(typed_word_start("echo $(l", 8), 7u);
	EXPECT_EQ(typed_word_start("a ", 2), 2u);
}
