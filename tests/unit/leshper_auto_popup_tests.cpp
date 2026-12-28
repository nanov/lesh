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
		held = what.held;
		popup = what.popup;
		const std::string_view text{what.buffer, what.length};
		std::size_t from = what.cursor;
		while (from > 0 && text[from - 1] != ' ' && text[from - 1] != '/')
			--from;
		const std::string_view typed = text.substr(from, what.cursor - from);
		gathered = typed.size();
		found.clear();
		for (const std::string& name : names)
			if (std::string_view{name}.starts_with(typed))
				found.push_back(name.ends_with('/')
				                    ? pager_candidate{name.substr(0, name.size() - 1), pager_kind::directory}
				                    : pager_candidate{name, pager_kind::file});
		answer.computed_against = what.computed_against;
		answer.items = found.data();
		answer.count = found.size();
		answer.replace_from = from;
		answer.replace_to = what.cursor;
		answer.serial = follows ? ++serial : 0;
		return true;
	}
	// The rows of the last answer the word still starts, as `editor_host`
	// answers; the matching itself is `ui_popup_refilter_tests.cpp`'s.
	[[nodiscard]] refiltered_candidates carry_out(const want_refilter& what) override {
		refiltered_candidates answer;
		++refiltered;
		const std::string_view text{what.buffer, what.length};
		const std::size_t from = text.rfind(' ', what.cursor - 1) + 1;
		const std::string_view typed = text.substr(from, what.cursor - from);
		if (what.serial != serial || typed.size() < gathered) {
			answer.what = at_once ? refiltered_candidates::verdict::at_once
			                      : refiltered_candidates::verdict::later;
			return answer;
		}
		rows.clear();
		for (std::uint32_t i = 0; i < found.size(); ++i)
			if (std::string_view{found[i].text}.starts_with(typed))
				rows.push_back(refiltered_row{i, 0, 0});
		answer.what = refiltered_candidates::verdict::rows;
		answer.rows = rows.data();
		answer.count = rows.size();
		return answer;
	}

	bool follows = false;
	bool at_once = false;
	bool held = false;
	std::uint64_t serial = 0;
	std::size_t gathered = 0;
	int refiltered = 0;
	std::vector<refiltered_row> rows;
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
	EXPECT_EQ(shown(), "closed");
	press(U'\x15');
	type("cat al");
	ASSERT_TRUE(rest());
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

// --- The open list follows the key (#457) ------------------------------------

TEST_F(LeshperAutoPopup, AnOpenListIsFilteredInTheKeysOwnTurn) {
	names.follows = true;
	names.names = {"alpha", "album", "alpine", "beta"};
	type("cat al");
	ASSERT_TRUE(rest());
	const int asked = names.asked;
	const char32_t keys[] = {U'p', U'i', kBackspace, kBackspace, U'b', kBackspace, U'p'};
	const char* const lists[] = {"alpha alpine", "alpine", "alpha alpine", "alpha album alpine",
	                             "album", "alpha album alpine", "alpha alpine"};
	for (std::size_t i = 0; i < std::size(keys); ++i) {
		press(keys[i]);
		EXPECT_EQ(shown(), lists[i]) << i;
		EXPECT_FALSE(pause.has_value()) << "nothing is owed: " << i;
		EXPECT_TRUE(s.pager.unselected);
		EXPECT_EQ(s.pager.replace_to, s.cursor);
	}
	EXPECT_EQ(names.asked, asked);
	// What is on the screen is what the keys act on.
	press(named_key::down);
	press(named_key::down);
	press(kEnter);
	EXPECT_EQ(line(), "cat alpine ");
}

TEST_F(LeshperAutoPopup, ItClosesInTheTurnOfTheLetterThatLeavesNothing) {
	names.follows = true;
	type("cat al");
	ASSERT_TRUE(rest());
	press(U'x');
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
	press(kBackspace);
	EXPECT_EQ(shown(), "closed") << "it comes back after the pause";
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "alpha album");
	type("bu");
	EXPECT_EQ(shown(), "album");
	press(U'm');
	EXPECT_EQ(shown(), "closed") << "the word itself";
	press(kBackspace);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "album");
}

TEST_F(LeshperAutoPopup, AnAnswerHeldInMemoryIsAskedForInTheKeysTurn) {
	names.follows = true;
	names.at_once = true;
	type("cat alp");
	ASSERT_TRUE(rest());
	EXPECT_FALSE(names.held);
	EXPECT_EQ(shown(), "alpha");
	press(kBackspace);
	EXPECT_TRUE(names.held);
	EXPECT_EQ(shown(), "alpha album");
	EXPECT_FALSE(pause.has_value());
	EXPECT_EQ(top(), keymap_registry::pager_auto) << "it lost its keys";
	names.names = {"beta"};
	names.serial = 99;
	press(U'p');
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
}

// --- One Tab fills in and opens (#457) ---------------------------------------

TEST_F(LeshperAutoPopup, WithPreselectOffOneTabFillsInTheCommonPartAndOpensOnNoRow) {
	names.names = {"lesh", "leshper", "leshnici", "other"};
	settings().preselect = false;
	for (const bool automatic : {true, false}) {
		for (const complete_menu menu : {complete_menu::select, complete_menu::cycle, complete_menu::list,
		                                 complete_menu::popup}) {
			for (const bool on_a_key : {false, true}) {
				settings().auto_open = automatic;
				settings().menu = menu;
				press(U'\x05');
				press(U'\x15');
				type("cat le");
				pause.reset();
				press(on_a_key ? U'\x0b' : kTab);
				ASSERT_EQ(line(), "cat lesh");
				if (!automatic && !on_a_key && menu != complete_menu::popup) {
					EXPECT_EQ(shown(), "closed") << "zsh's two steps";
					EXPECT_EQ(s.keymaps.layers.size(), 1u);
					continue;
				}
				EXPECT_EQ(shown(), "lesh leshper leshnici");
				EXPECT_EQ(s.pager.menu, complete_menu::popup);
				EXPECT_TRUE(s.pager.unselected);
				EXPECT_EQ(s.pager.replace_to, s.cursor);
				EXPECT_FALSE(pause.has_value());
				// Its keys at once, painted or not: Tab was typed to have it.
				EXPECT_EQ(top(), keymap_registry::pager_auto);
				// Enter is the line's.
				press(kEnter);
				EXPECT_TRUE(accepted);
				EXPECT_EQ(line(), "cat lesh");
				EXPECT_EQ(shown(), "closed");
				EXPECT_EQ(s.keymaps.layers.size(), 1u);
				press(U'\x05');
				press(U'\x15');
				type("cat le");
				press(on_a_key ? U'\x0b' : kTab);
				// The second one moves in, and the third on.
				press(kTab);
				EXPECT_EQ(top(), keymap_registry::pager);
				EXPECT_FALSE(s.pager.unselected);
				EXPECT_EQ(s.pager.selected, 0u);
				press(kTab);
				EXPECT_EQ(s.pager.selected, 1u);
				press(kEnter);
				EXPECT_FALSE(accepted);
				EXPECT_EQ(line(), "cat leshper ");
				EXPECT_EQ(s.keymaps.layers.size(), 1u);
			}
		}
	}
}

// After Tab one is IN the first row, whether or not there was something to fill
// in: Enter takes it, and the next Enter runs the line.
TEST_F(LeshperAutoPopup, ATabThatOpensThePopupIsInTheFirstRow) {
	names.names = {"leshper", "leshnici", "other"};
	settings().menu = complete_menu::popup;
	for (const bool automatic : {true, false}) {
		for (const std::string_view typed : {"cat le", "cat lesh"}) {
			for (const bool on_a_key : {false, true}) {
				settings().auto_open = automatic;
				press(U'\x15');
				type(typed);
				pause.reset();
				press(on_a_key ? U'\x0b' : kTab);
				ASSERT_EQ(line(), "cat leshper ") << "the first name goes in";
				ASSERT_EQ(shown(), "leshper leshnici");
				EXPECT_EQ(top(), keymap_registry::pager);
				EXPECT_FALSE(s.pager.unselected);
				EXPECT_EQ(s.pager.selected, 0u);
				press(kEnter);
				EXPECT_FALSE(accepted);
				EXPECT_EQ(line(), "cat leshper ");
				EXPECT_EQ(shown(), "closed");
				EXPECT_EQ(s.keymaps.layers.size(), 1u);
				press(kEnter);
				EXPECT_TRUE(accepted);
				EXPECT_EQ(line(), "cat leshper ");
			}
		}
	}
}

TEST_F(LeshperAutoPopup, TheNextTabGoesToTheSecondRow) {
	names.names = {"leshper", "leshnici", "other"};
	settings().menu = complete_menu::popup;
	for (const std::string_view typed : {"cat le", "cat lesh"}) {
		press(U'\x15');
		type(typed);
		pause.reset();
		press(kTab);
		press(kTab);
		EXPECT_EQ(s.pager.selected, 1u);
		press(kEnter);
		EXPECT_EQ(line(), "cat leshnici ");
	}
}

TEST_F(LeshperAutoPopup, ALetterAfterATabKeepsTheNameAndIsTheNextWords) {
	names.names = {"leshper", "leshnici", "other"};
	settings().menu = complete_menu::popup;
	for (const bool follows : {true, false}) {
		names.follows = follows;
		for (const std::string_view typed : {"cat le", "cat lesh"}) {
			press(U'\x15');
			type(typed);
			pause.reset();
			press(kTab);
			const int asked = names.asked;
			press(U'o');
			EXPECT_EQ(line(), "cat leshper o");
			EXPECT_EQ(shown(), "closed");
			EXPECT_EQ(s.keymaps.layers.size(), 1u);
			EXPECT_EQ(names.asked, asked);
			// Another word, another popup, and Enter is the line's.
			ASSERT_TRUE(rest());
			EXPECT_EQ(shown(), "other");
			press(kEnter);
			EXPECT_TRUE(accepted);
			EXPECT_EQ(line(), "cat leshper o");
		}
	}
}

TEST_F(LeshperAutoPopup, TheOtherEnterRulesHoldForAPopupTabOpened) {
	names.names = {"leshper", "leshnici", "other"};
	settings().menu = complete_menu::popup;
	for (const std::string_view typed : {"cat le", "cat lesh"}) {
		for (const bool preselect : {true, false}) {
			for (const complete_enter rule : {complete_enter::moved, complete_enter::accept, complete_enter::line}) {
				settings().preselect = preselect;
				settings().enter = rule;
				press(U'\x15');
				type(typed);
				pause.reset();
				press(kTab);
				ASSERT_TRUE(s.pager.showing());
				EXPECT_EQ(s.pager.unselected, !preselect);
				press(kEnter);
				const bool takes = preselect && rule != complete_enter::line;
				// The name is in the line already: `line` runs it as it stands.
				EXPECT_EQ(line(), preselect ? "cat leshper " : "cat lesh");
				EXPECT_EQ(accepted, !takes);
				EXPECT_EQ(shown(), "closed");
			}
		}
	}
}

TEST_F(LeshperAutoPopup, ThePopupTabOpenedFollowsTheWordWithAutoOffToo) {
	names.names = {"lesh", "leshper", "leshnici"};
	settings().auto_open = false;
	settings().menu = complete_menu::popup;
	for (const bool follows : {true, false}) {
		names.follows = follows;
		press(U'\x05');
		press(U'\x15');
		type("cat le");
		press(kTab);
		ASSERT_EQ(line(), "cat lesh ");
		press(kEsc);
		ASSERT_EQ(line(), "cat le");
		settings().preselect = false;
		press(kTab);
		settings().preselect = true;
		ASSERT_EQ(line(), "cat lesh");
		ASSERT_EQ(shown(), "lesh leshper leshnici");
		press(U'p');
		EXPECT_EQ(pause.has_value(), !follows);
		if (!follows) {
			ASSERT_TRUE(rest());
			EXPECT_FALSE(names.automatic) << "it is asked about as Tab asks";
		}
		EXPECT_EQ(shown(), "leshper");
		EXPECT_EQ(top(), keymap_registry::pager_auto);
		// Closed, it is over: with `auto` off nothing opens by itself.
		press(U' ');
		EXPECT_EQ(shown(), "closed");
		EXPECT_EQ(s.keymaps.layers.size(), 1u);
		press(U'l');
		press(kBackspace);
		EXPECT_FALSE(pause.has_value());
	}
}

TEST_F(LeshperAutoPopup, EscapeDoesNotHoldATabBack) {
	names.follows = true;
	names.names = {"lesh", "leshper", "leshnici"};
	type("cat les");
	ASSERT_TRUE(rest());
	press(kEsc);
	press(kBackspace);
	ASSERT_EQ(shown(), "closed");
	press(kTab);
	EXPECT_EQ(line(), "cat lesh ");
	EXPECT_EQ(shown(), "lesh leshper leshnici");
	// And Escape closes this one for the word as well.
	press(kEsc);
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(line(), "cat le");
	press(U's');
	EXPECT_FALSE(pause.has_value());
}

// The two cases side by side: with nothing to fill in the popup opens as it
// always has, on its first row unless `preselect` is off.
TEST_F(LeshperAutoPopup, WithNothingToFillInOrOneNameLeftTabIsAsItWas) {
	settings().auto_open = false;
	settings().menu = complete_menu::popup;
	type("cat al");
	press(kTab);
	EXPECT_EQ(line(), "cat alpha ");
	EXPECT_EQ(shown(), "alpha album");
	EXPECT_FALSE(s.pager.unselected);
	EXPECT_EQ(top(), keymap_registry::pager);
	press(kEsc);
	press(U'p');
	press(kTab);
	EXPECT_EQ(line(), "cat alpha ");
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
}

// --- Backspace over a closed popup (#457) ------------------------------------

TEST_F(LeshperAutoPopup, BackspaceLeavesAClosedPopupClosedAndALetterOpensIt) {
	type("cat al");
	pause.reset();   // the pause never came: the popup was never up
	press(kBackspace);
	EXPECT_FALSE(pause.has_value());
	press(U'l');
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "alpha album");
	// Closed by anything but the last letter, it stays closed too.
	press(U' ');
	press(kBackspace);
	EXPECT_FALSE(pause.has_value()) << "a space ended the word";
	press(U'p');
	ASSERT_TRUE(rest());
	press(named_key::left);
	press(named_key::right);
	press(kBackspace);
	EXPECT_FALSE(pause.has_value()) << "a cursor move closed it";
}

TEST_F(LeshperAutoPopup, BackspaceAfterALetterThatMatchedNothingBringsItBack) {
	for (const bool follows : {false, true}) {
		names.follows = follows;
		type("cat al");
		ASSERT_TRUE(rest());
		type("xyz");
		(void)rest();
		ASSERT_EQ(shown(), "closed");
		pause.reset();
		// Every one of them, however fast they come: the list is owed until it is up.
		press(kBackspace);
		press(kBackspace);
		press(kBackspace);
		ASSERT_TRUE(rest());
		EXPECT_EQ(shown(), "alpha album");
		// Not once the cursor has been elsewhere.
		type("x");
		(void)rest();
		press(named_key::left);
		press(named_key::right);
		press(kBackspace);
		EXPECT_FALSE(pause.has_value());
		press(U'');
		press(U'');
	}
}

// Whether the list had been painted between two keys is the machine's business
// and decides nothing: `alx` typed at once ends as `al`, then `x` does.
TEST_F(LeshperAutoPopup, AWordThatNeverMatchedIsBroughtBackTheSame) {
	type("cat alx");
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "closed");
	press(kBackspace);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "alpha album");
}

TEST_F(LeshperAutoPopup, BackspaceRightAfterAnAcceptBringsTheListBack) {
	const auto accept = [&] {
		press(U'');
		press(U'');
		type("cat al");
		ASSERT_TRUE(rest());
		press(kTab);
		press(kEnter);
		ASSERT_EQ(line(), "cat alpha ");
		EXPECT_FALSE(pause.has_value());
	};
	accept();
	press(kBackspace);
	EXPECT_TRUE(pause.has_value());
	press(kBackspace);
	ASSERT_TRUE(rest());
	EXPECT_EQ(line(), "cat alph");
	EXPECT_EQ(shown(), "alpha");
	// Not right after: another word was begun, or the cursor moved.
	accept();
	press(U'b');
	press(kBackspace);
	pause.reset();   // the `b`'s
	press(kBackspace);
	ASSERT_EQ(line(), "cat alpha");
	EXPECT_FALSE(pause.has_value());
	accept();
	press(named_key::left);
	press(named_key::right);
	press(kBackspace);
	EXPECT_FALSE(pause.has_value());
	// The one match a Tab put in by itself was accepted as well.
	press(U'');
	type("cat be");
	pause.reset();
	press(kTab);
	ASSERT_EQ(line(), "cat beta ");
	press(kBackspace);
	press(kBackspace);
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "beta");
}

// A host that cannot filter: the list waits for the pause.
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
	EXPECT_EQ(shown(), "closed") << "one name is left, and Tab completes it";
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

TEST_F(LeshperAutoPopup, TypingAfterEnteringKeepsTheNameAndClosesTheList) {
	type("cat a");
	ASSERT_TRUE(rest());
	press(kTab);
	press(U'l');
	EXPECT_EQ(line(), "cat alpha l");
	EXPECT_EQ(shown(), "closed");
	press(kEnter);
	EXPECT_TRUE(accepted);
	EXPECT_EQ(line(), "cat alpha l");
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

// #492: the key ends the popup when it has nothing to do on the line, too.
TEST_F(LeshperAutoPopup, AKeyThatChangesNothingClosesItForTheWord) {
	for (const char32_t key : {U'\x05', U'\x0c'}) {
		press(U'\x15');
		type("cat al");
		ASSERT_TRUE(rest());
		ASSERT_EQ(top(), keymap_registry::pager_auto);
		press(key);
		EXPECT_EQ(shown(), "closed");
		EXPECT_EQ(line(), "cat al");
		EXPECT_EQ(s.cursor.byte_offset(), 6u);
		EXPECT_EQ(s.keymaps.layers.size(), 1u);
		EXPECT_FALSE(pause.has_value());
	}
	// The first half of a sequence is no key yet.
	bind(keymap_registry::emacs, "<C-x><C-e>", "beginning_of_line");
	press(U'\x15');
	type("cat al");
	ASSERT_TRUE(rest());
	press(U'\x18');
	EXPECT_EQ(shown(), "alpha album");
	press(U'\x05');
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(s.cursor.byte_offset(), 0u);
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
	EXPECT_EQ(line(), "cat alpha ") << "Tab takes the only name";
	EXPECT_EQ(shown(), "closed");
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
	EXPECT_FALSE(pause.has_value());
	press(U'p');
	ASSERT_TRUE(rest());
	EXPECT_EQ(shown(), "alpha");
}

// #492: a key a popup that was entered does not bind closes it, and an answer
// still on its way does not bring it back.
TEST_F(LeshperAutoPopup, AKeyAnEnteredPopupDoesNotBindClosesItForGood) {
	for (const char32_t key : {U'\x0c', U'\x11'}) {   // Ctrl-L, and one nobody bound
		s = state{};
		context_of(s).actions().host = &names;
		context_of(s).actions().completion.auto_open = true;
		type("cat al");
		ASSERT_TRUE(rest());
		press(named_key::down);
		ASSERT_EQ(top(), keymap_registry::pager);
		press(key);
		EXPECT_EQ(shown(), "closed");
		EXPECT_EQ(s.keymaps.layers.size(), 1u);
		EXPECT_EQ(line(), "cat alpha ") << "the name stays";
		take(step(s, timer_fired{k_completion_late, intern_timer_action(context_of(s).actions(),
		                                                               "popup_open_automatically")}));
		EXPECT_EQ(shown(), "closed");
	}
}

TEST_F(LeshperAutoPopup, CtrlWInAnEnteredPopupClosesItAndTakesTheWord) {
	type("cat al");
	ASSERT_TRUE(rest());
	press(named_key::down);
	press(U'\x17');
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(line(), "cat ");
	EXPECT_FALSE(pause.has_value() && rest());
	type("be");
	ASSERT_TRUE(rest()) << "another word, another popup";
	EXPECT_EQ(shown(), "beta");
}

// --- The row the list is on stands in the line -------------------------------

TEST_F(LeshperAutoPopup, TabWritesTheFirstNameAndEveryMoveSwapsIt) {
	for (const complete_menu menu : {complete_menu::select, complete_menu::cycle, complete_menu::popup})
		for (const bool automatic : {false, true}) {
			SCOPED_TRACE(automatic);
			settings().menu = menu;
			settings().auto_open = automatic;
			press(U'\x15');
			type("cat al");
			if (automatic) {
				ASSERT_TRUE(rest());
				EXPECT_EQ(line(), "cat al") << "by itself it writes nothing";
				EXPECT_FALSE(s.pager.written);
			}
			press(kTab);
			const int asked = names.asked;
			EXPECT_EQ(line(), "cat alpha ");
			EXPECT_EQ(s.cursor.byte_offset(), 10u);
			press(kTab);
			EXPECT_EQ(line(), "cat album ");
			press(kTab);
			EXPECT_EQ(line(), "cat alpha ") << "it wraps";
			take(step(s, key_event::of(U'\t', key_modifiers{.shift = true})));
			EXPECT_EQ(line(), "cat album ");
			press(named_key::up);
			press(named_key::down);
			EXPECT_TRUE(line() == "cat alpha " || line() == "cat album ") << line();
			EXPECT_EQ(shown(), "alpha album");
			EXPECT_EQ(names.asked, asked) << "a swap asked the completer";
			EXPECT_EQ(names.refiltered, 0);
			EXPECT_FALSE(pause.has_value()) << "a swap was taken for typing";
			// One undo step, however many names went by.
			press(kEnter);
			EXPECT_FALSE(accepted);
			press(U'\x1f');
			EXPECT_EQ(line(), "cat al");
			EXPECT_EQ(s.cursor.byte_offset(), 6u);
			pause.reset();
		}
}

TEST_F(LeshperAutoPopup, EscapeGivesBackExactlyWhatWasTyped) {
	names.names = {"leshper", "leshnici", "other"};
	settings().menu = complete_menu::popup;
	for (const bool automatic : {false, true})
		for (const int tabs : {1, 2, 5}) {
			settings().auto_open = automatic;
			press(U'\x15');
			type("cat le | wc");
			for (int i = 0; i < 5; ++i)
				press(named_key::left);
			pause.reset();
			ASSERT_EQ(s.cursor.byte_offset(), 6u);
			for (int i = 0; i < tabs; ++i)
				press(kTab);
			EXPECT_EQ(line(), tabs % 2 == 1 ? "cat leshper | wc" : "cat leshnici | wc");
			press(kEsc);
			EXPECT_EQ(line(), "cat le | wc") << "the common part goes too";
			EXPECT_EQ(s.cursor.byte_offset(), 6u);
			EXPECT_EQ(shown(), "closed");
			EXPECT_EQ(s.keymaps.layers.size(), 1u);
			EXPECT_FALSE(pause.has_value());
			press(U'\x05');
		}
}

TEST_F(LeshperAutoPopup, WhatIsTypedBehindTheName) {
	names.names = {"alpha", "album/", "beta"};
	settings().menu = complete_menu::popup;
	settings().auto_open = false;
	struct row {
		int tabs;
		char32_t key;
		std::string_view then;
		bool open;
	};
	for (const row& one : std::initializer_list<row>{
			 {1, U'x', "cat alpha x", false},
			 {1, U' ', "cat alpha ", false},
			 {1, U';', "cat alpha;", false},
			 {1, U'|', "cat alpha|", false},
			 {1, U'&', "cat alpha&", false},
			 {1, kBackspace, "cat alpha", false},
			 {1, U'/', "cat alpha /", false},
			 {2, U'/', "cat album/", true},
			 {2, U'x', "cat album/x", false},
			 {2, U' ', "cat album/ ", false},
			 {2, kBackspace, "cat album", false}}) {
		press(U'\x15');
		type("cat al");
		for (int i = 0; i < one.tabs; ++i)
			press(kTab);
		press(one.key);
		EXPECT_EQ(line(), one.then);
		EXPECT_EQ(s.pager.open, one.open) << one.then;
		if (one.open) {
			// What the folder holds, on no row: another slash changes nothing, Enter
			// runs the line, and Tab writes the first name there.
			EXPECT_TRUE(s.pager.unselected);
			press(U'/');
			EXPECT_EQ(line(), one.then);
			EXPECT_TRUE(s.pager.open);
			press(kTab);
			EXPECT_EQ(line(), "cat album/alpha ");
		}
		press(kEsc);
	}
}

TEST_F(LeshperAutoPopup, TheOnlyFolderIsCompletedAndItsListIsOnNoRow) {
	names.names = {"src/", "alpha", "album"};
	settings().menu = complete_menu::popup;
	for (const bool automatic : {false, true}) {
		settings().auto_open = automatic;
		press(U'\x15');
		type("cd sr");
		if (automatic) {
			ASSERT_TRUE(rest());
			ASSERT_EQ(shown(), "src");
		}
		press(kTab);
		EXPECT_EQ(line(), "cd src/");
		EXPECT_EQ(shown(), "src alpha album");
		EXPECT_TRUE(s.pager.unselected);
		press(U'/');
		EXPECT_EQ(line(), "cd src/") << "the slash is there";
		EXPECT_EQ(shown(), "src alpha album");
		press(kEnter);
		EXPECT_TRUE(accepted) << "Enter is the line's";
		EXPECT_EQ(line(), "cd src/");
		// A slash typed by hand is as ever.
		press(U'\x15');
		type("cd src/");
		(void)rest();
		press(U'/');
		EXPECT_EQ(line(), "cd src//");
	}
}

TEST_F(LeshperAutoPopup, ANameThatIsWhatWasTypedIsSwappedAndTakenBackToo) {
	names.names = {"alpha", "alpha-two"};
	names.names[0] = "al";
	names.names[1] = "alb/";
	settings().menu = complete_menu::popup;
	settings().auto_open = false;
	type("cat al");
	press(kTab);
	EXPECT_EQ(line(), "cat al ");
	press(kTab);
	EXPECT_EQ(line(), "cat alb/");
	press(kTab);
	EXPECT_EQ(line(), "cat al ");
	press(kEsc);
	EXPECT_EQ(line(), "cat al");
	press(U'\x1f');
	EXPECT_NE(line(), "cat al ") << "nothing of the names is left to undo";
}

// A line somebody else wrote under the open list is not written over.
TEST_F(LeshperAutoPopup, ALineChangedUnderTheListEndsTheSwapping) {
	settings().menu = complete_menu::popup;
	settings().auto_open = false;
	type("cat al");
	press(kTab);
	ASSERT_EQ(line(), "cat alpha ");
	apply_edit(s, position{}, position{}, "sudo ");
	press(kTab);
	EXPECT_EQ(line(), "sudo cat alpha ");
	EXPECT_EQ(shown(), "closed");
	EXPECT_EQ(s.keymaps.layers.size(), 1u);
}

TEST_F(LeshperAutoPopup, InViInsertModeAndOnALineOfTwoRowsItIsTheSame) {
	s.keymaps.set_mode(keymap_registry::vi_insert);
	settings().auto_open = false;
	apply_edit(s, position{}, position{}, "echo 'one\n'; ");
	s.cursor = s.buffer.end_position();
	type("cat al");
	press(kTab);
	press(kTab);
	EXPECT_EQ(line(), "echo 'one\n'; cat album ");
	press(kEsc);
	EXPECT_EQ(line(), "echo 'one\n'; cat al");
	EXPECT_EQ(s.keymaps.mode(), keymap_registry::vi_insert) << "one Escape for the list";
}

// A blank that stands behind the word is the name's: no second one, and the
// cursor behind it. What is typed there is a word of its own all the same.
TEST_F(LeshperAutoPopup, InFrontOfABlankTheNameGetsNoSecondOne) {
	names.names = {"alpha", "al", "beta", "album/"};
	constexpr std::string_view typed = "cat al zz";
	struct row {
		std::vector<char32_t> keys;
		std::string_view then;
		std::size_t cursor;
	};
	const auto open = [&](std::string_view text, std::size_t at) {
		press(kEsc);
		apply_edit(s, position{}, s.buffer.end_position(), text);
		s.undo.reset();
		s.cursor = position::from_byte_offset(at);
	};
	for (const complete_menu menu : {complete_menu::select, complete_menu::popup})
		for (const bool automatic : {false, true}) {
			settings().menu = menu;
			settings().auto_open = automatic;
			for (const row& one : std::initializer_list<row>{
					 {{kTab}, "cat alpha zz", 10},
					 {{kTab, kTab}, "cat al zz", 7},
					 {{kTab, kTab, kTab}, "cat album/ zz", 10},
					 {{kTab, kEnter}, "cat alpha zz", 10},
					 {{kTab, U'x'}, "cat alpha x zz", 11},
					 {{kTab, U'x', U'y'}, "cat alpha xy zz", 12},
					 {{kTab, kEnter, U'x'}, "cat alpha x zz", 11},
					 {{kTab, U' '}, "cat alpha  zz", 10},
					 {{kTab, U' ', U'x'}, "cat alpha x zz", 11},
					 {{kTab, kEnter, U' '}, "cat alpha  zz", 10},
					 {{kTab, U';'}, "cat alpha; zz", 10},
					 {{kTab, kBackspace}, "cat alpha zz", 9},
					 {{kTab, kBackspace, kBackspace}, "cat alph zz", 8},
					 {{kTab, kEnter, kBackspace}, "cat alpha zz", 9},
					 {{kTab, kEsc}, typed, 6},
					 {{kTab, kTab, kEsc}, typed, 6},
					 {{kTab, kTab, kTab, kEsc}, typed, 6},
					 {{kTab, U'\x1f'}, typed, 6},
					 {{kTab, kEnter, U'\x1f'}, typed, 6},
					 {{kTab, kTab, kTab, kEnter, U'\x1f'}, typed, 6}}) {
				open(typed, 6);
				for (const char32_t key : one.keys)
					press(key);
				EXPECT_EQ(line(), one.then) << ::testing::PrintToString(one.keys);
				EXPECT_EQ(s.cursor.byte_offset(), one.cursor) << ::testing::PrintToString(one.keys);
			}
			// The only match, a tab for the blank, and two blanks.
			for (const auto& [text, then] : {std::pair{"cat be zz", "cat beta zz"},
			                                 std::pair{"cat be\tzz", "cat beta\tzz"},
			                                 std::pair{"cat be  zz", "cat beta  zz"},
			                                 std::pair{"cat be|zz", "cat beta |zz"},
			                                 std::pair{"cat be\nzz", "cat beta \nzz"}}) {
				open(text, 6);
				press(kTab);
				EXPECT_EQ(line(), then);
				EXPECT_EQ(s.cursor.byte_offset(), 9u);
				press(U'\x1f');
				EXPECT_EQ(line(), text);
				EXPECT_EQ(s.cursor.byte_offset(), 6u);
			}
			open("cat be zz", 6);
			press(kTab);
			press(U'x');
			EXPECT_EQ(line(), "cat beta x zz");
			// Nothing of it is left once the line is another.
			press(U'\x05');
			press(U'y');
			press(kBackspace);
			EXPECT_EQ(line(), "cat beta x zz");
		}
}

// The same for text that no key typed (#507): one paste, one undo step.
TEST_F(LeshperAutoPopup, TextPutInBehindSuchANameIsAWordOfItsOwn) {
	names.names = {"beta", "album/"};
	const auto open = [&](std::string_view text, std::size_t at) {
		press(kEsc);
		apply_edit(s, position{}, s.buffer.end_position(), text);
		s.undo.reset();
		s.cursor = position::from_byte_offset(at);
	};
	const auto paste = [&](std::string_view text) { take(step(s, paste_event{text})); };
	open("one two", 7);
	press(U'\x15');  // into the kill store
	for (const bool automatic : {false, true}) {
		settings().auto_open = automatic;
		for (const auto& [text, then] : {std::pair{"PP", "cat beta PP zz"},
		                                 std::pair{"P ", "cat beta P  zz"},
		                                 std::pair{"a\nb", "cat beta a\nb zz"}}) {
			open("cat be zz", 6);
			press(kTab);
			paste(text);
			EXPECT_EQ(line(), then);
			EXPECT_EQ(s.cursor.byte_offset(), 9u + std::string_view{text}.size());
			press(U'\x1f');
			EXPECT_EQ(line(), "cat beta zz");
			EXPECT_EQ(s.cursor.byte_offset(), 9u);
		}
		open("cat be zz", 6);
		press(kTab);
		paste("P");
		paste("Q");
		press(U'x');
		EXPECT_EQ(line(), "cat beta PQx zz") << "one blank for all of it";

		open("cat be zz", 6);
		press(kTab);
		press(U'\x19');
		EXPECT_EQ(line(), "cat beta one two zz");
		EXPECT_EQ(s.cursor.byte_offset(), 16u);
		press(U'\x1f');
		EXPECT_EQ(line(), "cat beta zz");

		open("cat be zz", 6);
		press(kTab);
		paste("");
		EXPECT_EQ(line(), "cat beta zz");

		// Nowhere else: after a move, and where lesh put the blank itself.
		open("cat be zz", 6);
		press(kTab);
		press(U'\x05');
		paste("P");
		EXPECT_EQ(line(), "cat beta zzP");
		open("cat be|zz", 6);
		press(kTab);
		paste("P");
		EXPECT_EQ(line(), "cat beta P|zz");
		press(U'\x19');
		EXPECT_EQ(line(), "cat beta Pone two|zz");
	}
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
