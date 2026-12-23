#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "ui/loop.h"

#include "ui_fakes.h"

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// THE POPUP THAT OPENS BY ITSELF (#453), at the loop: the pause is a deadline of
// the loop's own poll, a run of keys asks once, and the screen has the popup's
// rows back before a command writes under the line. What each key means is
// `leshper_auto_popup_tests.cpp`'s.

using namespace lesh::leshper;
using lesh::testing::fake_tty;
using lesh::ui::event_loop;
using lesh::ui::loop_options;

namespace {

class name_host final : public host {
public:
	[[nodiscard]] std::uint32_t classify_command(std::string_view) const override {
		return LESH_COMMAND_UNKNOWN;
	}
	using host::carry_out;
	[[nodiscard]] bool carry_out(const want_completion& what, completion_candidates& answer) override {
		asked.push_back(std::string{what.buffer, what.length});
		if (meanwhile)
			std::exchange(meanwhile, nullptr)();
		const std::string_view text{what.buffer, what.length};
		const std::size_t from = text.rfind(' ') + 1;
		found.clear();
		for (const std::string_view name : {"alpha", "album"})
			if (name.starts_with(text.substr(from)))
				found.push_back(pager_candidate{lesh::tl::small_string{name}, pager_kind::file});
		answer.computed_against = what.computed_against;
		answer.items = found.data();
		answer.count = found.size();
		answer.replace_from = from;
		answer.replace_to = what.cursor;
		return true;
	}

	std::vector<std::string> asked;
	// Runs inside the next answer: what the user does while a source is slow.
	std::function<void()> meanwhile;
	std::vector<pager_candidate> found;
};

struct typed_at {
	typed_at() : loop{tty.fds(), options()}, reg{context_of(loop.editor()).actions()} {
		reg.host = &names;
		reg.completion.auto_open = true;
		loop.attach_registry(reg);
		loop.enter_read();
		loop.editor().columns = 60;
		loop.editor().rows = 20;
		// The session's action; this one always accepts.
		EXPECT_EQ(lesh_action_register(&reg, "accept_line",
		                               [](lesh_editor* editor, const lesh_invocation*, void*) -> int32_t {
			                               return lesh_accept_line(editor);
		                               },
		                               nullptr),
		          LESH_OK);
		std::string enter;
		EXPECT_TRUE(parse_key_notation("<C-m>", enter));
		context_of(loop.editor()).keymaps().find(keymap_registry::emacs)->bind(enter, "accept_line");
	}
	static loop_options options() {
		loop_options made;
		made.manage_terminal = false;
		made.prompt = "> ";
		return made;
	}
	[[nodiscard]] const pager_state& pager() const { return loop.editor().pager; }
	template <typename Until>
	bool turn_until(Until until) {
		for (int i = 0; i < 2000 && !until(); ++i)
			loop.turn(5);
		return until();
	}

	name_host names;
	fake_tty tty;
	event_loop loop;
	registry& reg;
};

} // namespace

TEST(UiAutoPopup, OffTheLoopHasNoDeadlineAfterAKey) {
	typed_at t;
	t.reg.completion.auto_open = false;
	t.tty.type("cat al");
	t.loop.turn(50);
	EXPECT_EQ(t.loop.poll_timeout_ms(), -1);
	EXPECT_TRUE(t.names.asked.empty());
}

TEST(UiAutoPopup, ARunOfKeysMovesOneDeadlineAndAsksOnceWhenItStops) {
	typed_at t;
	for (const char c : std::string_view{"cat al"}) {
		t.tty.type(std::string_view{&c, 1});
		t.loop.turn(50);
		const int left = t.loop.poll_timeout_ms();
		if (c != ' ') {
			EXPECT_GE(left, 0);
			EXPECT_LE(left, static_cast<int>(lesh::ui::popup_open_pause.count()) + 1);
		}
	}
	ASSERT_TRUE(t.turn_until([&] { return t.pager().showing(); }));
	EXPECT_EQ(t.names.asked.back(), "cat al");
	EXPECT_NE(t.tty.painted().find("album"), std::string::npos) << "open and not painted";
	// The pause was one shot: nothing polls behind an open popup.
	EXPECT_EQ(t.loop.poll_timeout_ms(), -1);
}

// #457: an open list the host could not filter is asked about again after the
// short pause, not after the one before the first opening. The deadline is the
// loop's own, so it is read and not timed.
TEST(UiAutoPopup, AnOpenListIsAskedAboutAgainSoonerThanItOpened) {
	static_assert(lesh::ui::popup_refresh_pause < lesh::ui::popup_open_pause);
	typed_at t;
	t.tty.type("cat al");
	ASSERT_TRUE(t.turn_until([&] { return t.pager().showing(); }));
	t.tty.type("p");
	t.loop.turn(50);
	ASSERT_TRUE(t.pager().stale) << "this host cannot filter";
	EXPECT_GE(t.loop.poll_timeout_ms(), 0);
	EXPECT_LE(t.loop.poll_timeout_ms(), static_cast<int>(lesh::ui::popup_refresh_pause.count()) + 1);
	ASSERT_TRUE(t.turn_until([&] { return !t.pager().stale; }));
	EXPECT_EQ(t.names.asked.back(), "cat alp");
}

TEST(UiAutoPopup, ALineThatMovedOnIsNotAskedAbout) {
	typed_at t;
	t.tty.type("cat al");
	t.loop.turn(50);
	ASSERT_TRUE(t.names.asked.empty());
	t.tty.type("\x01");   // Ctrl-A, before the pause ends
	t.loop.turn(50);
	ASSERT_TRUE(t.turn_until([&] { return t.loop.poll_timeout_ms() == -1; }));
	EXPECT_TRUE(t.names.asked.empty());
	EXPECT_FALSE(t.pager().open);
}

// THE ORDER, FORCED (owner, 2026-12-23: load changes the speed and not the
// guarantees). The keys land while the completer is answering, so they are in
// the terminal before the popup is drawn, however fast or slow the machine is.
TEST(UiAutoPopup, EnterTypedWhileTheListWasBeingMadeRunsTheLineAsTyped) {
	typed_at t;
	t.names.meanwhile = [&] { t.tty.type("\t"); };
	t.tty.type("cat al");
	ASSERT_TRUE(t.turn_until([&] { return !t.names.asked.empty(); }));
	ASSERT_TRUE(t.pager().showing());
	EXPECT_EQ(t.loop.editor().keymaps.layers.size(), 1u) << "it took its keys with one unread";
	t.loop.turn(50);
	EXPECT_EQ(t.loop.editor().buffer.text(), "cat al") << "Tab went into the popup";
	EXPECT_NE(t.loop.editor().keymaps.layers.back(), keymap_registry::pager);

	typed_at u;
	u.names.meanwhile = [&] { u.tty.type("\x1b[B\r"); };   // Down, then Enter
	u.tty.type("cat al");
	ASSERT_TRUE(u.turn_until([&] { return !u.names.asked.empty(); }));
	ASSERT_TRUE(u.turn_until([&] { return u.loop.editor().buffer.empty(); })) << "Enter took a row";
	EXPECT_NE(u.tty.painted().find("cat al"), std::string::npos);
	EXPECT_FALSE(u.pager().open);
	EXPECT_EQ(u.names.asked.size(), 1u);
}

TEST(UiAutoPopup, APauseThatEndsWithKeysUnreadAsksAboutTheLineTheyMake) {
	typed_at t;
	t.tty.type("cat al");
	t.loop.turn(50);
	// The deadline passes with the loop not turning, and Enter arrives.
	std::this_thread::sleep_for(lesh::ui::popup_open_pause * 2);
	t.tty.type("\r");
	ASSERT_TRUE(t.turn_until([&] { return t.loop.poll_timeout_ms() == -1; }));
	EXPECT_TRUE(t.loop.editor().buffer.empty());
	EXPECT_TRUE(t.names.asked.empty()) << "asked about: " << t.names.asked.front();
	EXPECT_FALSE(t.pager().open) << "the last line's popup on the next one";
}

TEST(UiAutoPopup, TurnedOffByNoKeyTheOpenPopupGoesAtTheNextTurn) {
	typed_at t;
	t.tty.type("cat al");
	ASSERT_TRUE(t.turn_until([&] { return t.pager().showing(); }));
	t.reg.completion.auto_open = false;
	EXPECT_TRUE(t.loop.turn(0).rendered);
	EXPECT_FALSE(t.pager().open);
	EXPECT_EQ(t.loop.editor().keymaps.layers.size(), 1u);
}

TEST(UiAutoPopup, TheScreenHasItsRowsBackBeforeTheCommandStarts) {
	typed_at t;
	t.tty.type("cat al");
	ASSERT_TRUE(t.turn_until([&] { return t.pager().showing(); }));
	(void)t.tty.painted();
	t.tty.type("\r");
	t.loop.turn(50);
	const std::string wire = t.tty.painted();
	const std::size_t erased = wire.find("\x1b[J");
	const std::size_t started = wire.find("\r\n");
	ASSERT_NE(started, std::string::npos) << ::testing::PrintToString(wire);
	EXPECT_LT(erased, started) << ::testing::PrintToString(wire);
	EXPECT_EQ(wire.find("album"), std::string::npos) << ::testing::PrintToString(wire);
}
