// A completion source that answers after the list was made (#407): the open popup
// takes what it says and the user stays on his row.

#include "temp_path.h"
#include "ui_fakes.h"

#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/editor_host.h"
#include "ui/fish_completion.h"
#include "ui/loop.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

namespace {

using namespace lesh::ui;
using namespace std::chrono_literals;
using strings = std::vector<std::string>;

// `pick`: words at once, and more of them once `done`.
class late_source final : public completion_provider {
public:
	strings first{"alpha", "beta", "delta"};
	strings then{"aleph", "alpha", "beta", "beta2", "delta"};
	bool done = false;
	bool fell_back = false;
	mutable int asked = 0;

	[[nodiscard]] bool complete(const provider_request& request, provider_sink& sink) const override {
		++asked;
		if (!done && !request.open && request.waits == source_patience::may_wait) {
			sink.wait();
			return true;
		}
		const bool all = done && !(request.open && fell_back);
		for (const std::string& one : all ? then : first)
			sink.add(one);
		return true;
	}
};

struct empty_shell final : shell_knowledge {
	[[nodiscard]] command_kind classify(std::string_view) const override { return command_kind::unknown; }
	[[nodiscard]] bool path(std::string_view&) const override { return false; }
};

struct late_loop {
	empty_shell shell;
	provider_registry providers;
	late_source source;
	shell_completer completer{&shell};
	editor_host host{&shell, &completer};
	lesh::testing::fake_tty tty;
	event_loop loop{tty.fds(), options()};
	lesh_registry& reg{lesh::leshper::context_of(loop.editor()).actions()};

	static loop_options options() {
		loop_options made;
		made.manage_terminal = false;
		made.prompt = "> ";
		return made;
	}
	late_loop() {
		providers.set_fish(nullptr);
		providers.set_core("pick", &source);
		completer.set_providers(&providers);
		reg.host = &host;
		reg.completion.auto_open = true;
		reg.completion.menu = lesh::leshper::complete_menu::popup;
		loop.attach_registry(reg);
		loop.set_completion_patience_for_tests(0ms);
		loop.enter_read();
		loop.editor().columns = 60;
		loop.editor().rows = 20;
		for (const auto& [key, action] : {std::pair{"<Tab>", "complete_word"}}) {
			std::string notation;
			EXPECT_TRUE(lesh::leshper::parse_key_notation(key, notation));
			lesh::leshper::context_of(loop.editor()).keymaps().find(lesh::leshper::keymap_registry::emacs)
				->bind(notation, action);
		}
	}
	template <typename Until>
	bool turn_until(Until until) {
		for (int i = 0; i < 6000 && !until(); ++i)
			loop.turn(5);
		return until();
	}
	// Until nothing is due any more; what a turn asks for is seen by the next one.
	void settle() {
		int quiet = 0;
		ASSERT_TRUE(turn_until([&] { return (quiet = loop.poll_timeout_ms() == -1 ? quiet + 1 : 0) >= 4; }));
	}
	void type(std::string_view keys) {
		tty.type(std::string{keys});
		loop.turn(5);
		settle();
	}
	// The source has its answer, and says so.
	void answers() {
		source.done = true;
		loop.completion_source_done();
		loop.turn(5);
		settle();
	}
	[[nodiscard]] const lesh::leshper::pager_state& popup() const { return loop.editor().pager; }
	// `*` in front of the row the user is on.
	[[nodiscard]] strings rows() const {
		strings out;
		if (popup().open)
			for (std::size_t i = 0; i < popup().candidates.size(); ++i)
				out.push_back((!popup().unselected && popup().selected == i ? "*" : "")
				              + std::string{std::string_view{popup().candidates[i].text}});
		return out;
	}
	[[nodiscard]] std::string line() const {
		return std::string{std::string_view{loop.editor().buffer.text()}};
	}
};

const std::string kDown = "\x1b[B";

TEST(UiLateAnswer, APopupNobodyIsIn) {
	late_loop t;
	t.type("pick ");
	EXPECT_FALSE(t.popup().open) << "it waits for a letter";
	t.type("a");
	EXPECT_EQ(t.rows(), (strings{"alpha"}));
	t.answers();
	EXPECT_EQ(t.rows(), (strings{"aleph", "alpha"})) << "and nothing is selected";
	t.type("l");
	EXPECT_EQ(t.rows(), (strings{"aleph", "alpha"}));
	t.type("p");
	EXPECT_EQ(t.rows(), (strings{"alpha"})) << "the letters go to the line and filter it";
}

TEST(UiLateAnswer, TheUserStaysOnHisRow) {
	late_loop t;
	t.type("pick \t");
	ASSERT_EQ(t.rows(), (strings{"*alpha", "beta", "delta"}));
	t.type(kDown);
	ASSERT_EQ(t.rows(), (strings{"alpha", "*beta", "delta"}));
	t.answers();
	EXPECT_EQ(t.rows(), (strings{"aleph", "alpha", "*beta", "beta2", "delta"}));
	EXPECT_EQ(t.popup().scroll_row, 1) << "on the same line of the screen";
	t.type(kDown);
	EXPECT_EQ(t.rows(), (strings{"aleph", "alpha", "beta", "*beta2", "delta"}));
	t.type("\r");
	EXPECT_EQ(t.line(), "pick beta2 ");
}

TEST(UiLateAnswer, APopupThatLosesTheUsersRowStaysAsItWas) {
	late_loop t;
	t.source.then = {"aleph", "zeta"};
	t.type("pick \t");
	t.type(kDown);
	ASSERT_EQ(t.rows(), (strings{"alpha", "*beta", "delta"}));
	t.answers();
	EXPECT_EQ(t.rows(), (strings{"alpha", "*beta", "delta"}));
	t.type("\r");
	EXPECT_EQ(t.line(), "pick beta ");
}

TEST(UiLateAnswer, AfterALetterInTheOpenPopup) {
	late_loop t;
	t.type("pick b");
	t.source.fell_back = true;
	t.type("e");
	ASSERT_EQ(t.rows(), (strings{"beta"}));
	t.answers();
	EXPECT_EQ(t.rows(), (strings{"beta", "beta2"}));
	EXPECT_EQ(t.line(), "pick be");
}

TEST(UiLateAnswer, EscapeKeepsItClosed) {
	for (const std::string into : {"", kDown.c_str()}) {
		late_loop t;
		t.type("pick \t" + into);
		ASSERT_TRUE(t.popup().open);
		t.type("\x1b");
		ASSERT_FALSE(t.popup().open);
		t.answers();
		EXPECT_FALSE(t.popup().open);
		EXPECT_EQ(t.line(), "pick ");
		// The next word opens it again.
		t.type("x a");
		EXPECT_EQ(t.rows(), (strings{"aleph", "alpha"}));
	}
}

TEST(UiLateAnswer, WhatHadNothingToShowOpens) {
	late_loop t;
	t.source.first = {};
	t.type("pick a");
	EXPECT_FALSE(t.popup().open);
	t.answers();
	EXPECT_EQ(t.rows(), (strings{"aleph", "alpha"}));
	// But not on a line that went on.
	late_loop u;
	u.source.first = {};
	u.type("pick a");
	u.type("\x01");
	u.answers();
	EXPECT_FALSE(u.popup().open);
}

TEST(UiLateAnswer, AMenuBelowTheLineStays) {
	late_loop t;
	t.reg.completion.auto_open = false;
	t.reg.completion.menu = lesh::leshper::complete_menu::select;
	t.type("pick ");
	t.type("\t");
	const strings before = t.rows();
	ASSERT_EQ(before, (strings{"*alpha", "beta", "delta"}));
	t.answers();
	EXPECT_EQ(t.rows(), before);
}

} // namespace
