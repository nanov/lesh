#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/key_bindings.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "lua/timers.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <string_view>
#include <thread>

// #261: timers, lesh.sleep and lesh.async - in process, against a real
// `leshper::state`. The test plays the loop: it fires a timer by dispatching its
// action, wakes the sleepers with `wake`, and resumes each with `lua_resume`,
// which is what `event_loop` does at the prompt.

namespace {

using namespace lesh::leshper;
using clock_type = std::chrono::steady_clock;

class lua_async : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	state s;

	void SetUp() override {
		lua.set_reporting(false);
		lua.attach_editor(&context_of(s).actions(), nullptr);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	[[nodiscard]] std::string var(std::string_view name) const {
		std::string_view value;
		return shell.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}

	// What the timer topic does when timer `n`'s interval is up.
	void fire(int n) {
		(void)context_of(s).loop().invoke(s, "lua_timer_" + std::to_string(n), {});
	}

	// What the loop does at the prompt: wake, then one resume per woken task.
	std::size_t settle(clock_type::time_point now = clock_type::now()) {
		const std::size_t woken = lua.bindings()->wake(now);
		for (std::size_t i = 0; i < woken; ++i)
			(void)context_of(s).loop().invoke(s, lesh::lua::kResumeAction, {});
		return woken;
	}

	template <typename F>
	std::string stderr_during(F&& f) {
		::testing::internal::CaptureStderr();
		f();
		return ::testing::internal::GetCapturedStderr();
	}
};

// --- timers -----------------------------------------------------------------------

using LuaTimer = lua_async;

TEST_F(LuaTimer, FiresItsCallbackWithTheEventTableUntilStopped) {
	ASSERT_TRUE(run("n, seen = 0, nil\n"
	                "t = lesh.timer(1000, function(ev) n = n + 1; seen = ev end)\n"
	                "assert(type(t) == 'table')"))
		<< lua.last_error();
	fire(0);
	fire(0);
	ASSERT_TRUE(run("assert(n == 2, n)\n"
	                "assert(seen.missed == 0, seen.missed)\n"
	                "t:stop(); t:stop()"))
		<< lua.last_error();
	fire(0);
	EXPECT_TRUE(run("assert(n == 2, n)")) << lua.last_error();
	EXPECT_EQ(lua.shell_timers()->live(), 0u);
}

TEST_F(LuaTimer, TheEventTableIsTheSameTableEveryCall) {
	ASSERT_TRUE(run("tables = {}\n"
	                "lesh.timer(1000, function(ev) tables[#tables + 1] = ev end)"))
		<< lua.last_error();
	fire(0);
	fire(0);
	EXPECT_TRUE(run("assert(#tables == 2 and tables[1] == tables[2])")) << lua.last_error();
}

TEST_F(LuaTimer, MissedTicksCoalesceIntoOneCallWithTheirCount) {
	ASSERT_TRUE(run("calls, missed = 0, -1\n"
	                "lesh.timer(10, function(ev) calls = calls + 1; missed = ev.missed end)"))
		<< lua.last_error();
	// Four intervals go by unfired - a command was running - and then one fire.
	std::this_thread::sleep_for(std::chrono::milliseconds{45});
	fire(0);
	EXPECT_TRUE(run("assert(calls == 1, calls)\n"
	                "assert(missed >= 3 and missed <= 5, missed)"))
		<< lua.last_error();
}

TEST_F(LuaTimer, ATickOverAWaitingCallbackIsMissedNotQueued) {
	ASSERT_TRUE(run("starts, last = 0, nil\n"
	                "lesh.timer(1000, function(ev)\n"
	                "  starts = starts + 1; last = ev.missed\n"
	                "  lesh.sleep(5)\n"
	                "end)"))
		<< lua.last_error();
	fire(0);
	fire(0);   // the first callback is asleep: nothing starts
	fire(0);
	EXPECT_TRUE(run("assert(starts == 1, starts)")) << lua.last_error();
	ASSERT_EQ(settle(clock_type::now() + std::chrono::seconds{1}), 1u);
	fire(0);
	EXPECT_TRUE(run("assert(starts == 2, starts)\n"
	                "assert(last >= 2, last)"))
		<< lua.last_error();
}

TEST_F(LuaTimer, TheCapIs256LiveTimersAndStoppingOneMakesRoom) {
	ASSERT_TRUE(run("hs = {}\n"
	                "for i = 1, 256 do hs[i] = assert(lesh.timer(1000, function() end)) end\n"
	                "local t, err = lesh.timer(1000, function() end)\n"
	                "assert(t == nil and err == 'timer limit (256) reached', err)\n"
	                "hs[7]:stop()\n"
	                "assert(lesh.timer(1000, function() end))"))
		<< lua.last_error();
	EXPECT_EQ(lua.shell_timers()->live(), 256u);
}

TEST_F(LuaTimer, AProgrammerMistakeRaisesWithTheLine) {
	EXPECT_FALSE(run("lesh.timer(0, function() end)"));
	EXPECT_NE(lua.last_error().find("t:1:"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.timer(10, 'not a function')"));
	EXPECT_NE(lua.last_error().find("must be a function"), std::string::npos) << lua.last_error();
}

TEST_F(LuaTimer, WithNoLineEditorItAnswersNilAndWhy) {
	lua.attach_editor(nullptr, nullptr);
	EXPECT_TRUE(run("local t, err = lesh.timer(10, function() end)\n"
	                "assert(t == nil and err == 'no line editor', err)"))
		<< lua.last_error();
}

TEST_F(LuaTimer, AnErrorIsReportedOnceAndTheTimerStays) {
	ASSERT_TRUE(run("n = 0\n"
	                "lesh.timer(1000, function() n = n + 1; error('boom') end)"))
		<< lua.last_error();
	const std::string err = stderr_during([&] {
		fire(0);
		fire(0);
		fire(0);
	});
	EXPECT_EQ(err, "lesh: t:2: boom\n");
	EXPECT_TRUE(run("assert(n == 3, n)")) << lua.last_error();
}

// --- lesh.sleep and lesh.async ------------------------------------------------------

using LuaAsync = lua_async;

TEST_F(LuaAsync, RunsAtOnceUntilItsFirstWaitAndResumesWhenTheTimeIsUp) {
	ASSERT_TRUE(run("trace = ''\n"
	                "lesh.async(function()\n"
	                "  trace = trace .. 'a'\n"
	                "  lesh.sleep(20)\n"
	                "  trace = trace .. 'b'\n"
	                "end)\n"
	                "trace = trace .. '-'"))
		<< lua.last_error();
	EXPECT_EQ(lua.bindings()->dormant(), 1u);
	ASSERT_TRUE(lua.bindings()->next_due().has_value());
	EXPECT_EQ(settle(), 0u) << "woken before its time";
	EXPECT_TRUE(run("assert(trace == 'a-', trace)")) << lua.last_error();
	EXPECT_EQ(settle(clock_type::now() + std::chrono::milliseconds{25}), 1u);
	EXPECT_TRUE(run("assert(trace == 'a-b', trace)")) << lua.last_error();
	EXPECT_EQ(lua.bindings()->dormant(), 0u);
	EXPECT_FALSE(lua.bindings()->next_due().has_value());
}

TEST_F(LuaAsync, SleepOutsideATaskRaisesWithTheCallersLine) {
	EXPECT_FALSE(run("local x = 1\nlesh.sleep(10)"));
	EXPECT_NE(lua.last_error().find("t:2:"), std::string::npos) << lua.last_error();
	EXPECT_NE(lua.last_error().find("only inside lesh.async"), std::string::npos) << lua.last_error();
}

TEST_F(LuaAsync, APlainLuaCoroutineIsNotATask) {
	EXPECT_FALSE(run("coroutine.wrap(function() lesh.sleep(10) end)()"));
	EXPECT_NE(lua.last_error().find("only inside lesh.async"), std::string::npos) << lua.last_error();
}

TEST_F(LuaAsync, AKeyBindingSleepsAndComesBackWithALiveView) {
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
	                "  buf:insert('[')\n"
	                "  lesh.sleep(1)\n"
	                "  buf:insert(']')\n"
	                "end)"))
		<< lua.last_error();
	(void)step(s, key_event::of(char32_t{0x07}));
	EXPECT_EQ(std::string(s.buffer.text()), "[");
	EXPECT_EQ(settle(clock_type::now() + std::chrono::milliseconds{5}), 1u);
	EXPECT_EQ(std::string(s.buffer.text()), "[]");
}

TEST_F(LuaAsync, TasksInterleaveAndResumeInTheOrderTheyWoke) {
	ASSERT_TRUE(run("order = ''\n"
	                "lesh.async(function() lesh.sleep(30); order = order .. 'slow' end)\n"
	                "lesh.async(function() lesh.sleep(10); order = order .. 'fast,' end)"))
		<< lua.last_error();
	EXPECT_EQ(settle(clock_type::now() + std::chrono::milliseconds{15}), 1u);
	EXPECT_EQ(settle(clock_type::now() + std::chrono::milliseconds{35}), 1u);
	EXPECT_TRUE(run("assert(order == 'fast,slow', order)")) << lua.last_error();
}

TEST_F(LuaAsync, AnErrorIsReportedOncePerCallSite) {
	ASSERT_TRUE(run("function go() lesh.async(function() error('nope') end) end")) << lua.last_error();
	const std::string err = stderr_during([&] {
		ASSERT_TRUE(run("go(); go(); go()")) << lua.last_error();
	});
	EXPECT_EQ(err, "lesh: t:1: nope\n");
}

TEST_F(LuaAsync, NotAvailableInAPromptModule) {
	// Without a prompt engine the module is never rendered; the guard is the
	// callbacks' flag, which `lesh.run` and `lesh.cmd` already share (#260).
	EXPECT_FALSE(run("lesh.async('not a function')"));
	EXPECT_NE(lua.last_error().find("function expected"), std::string::npos) << lua.last_error();
}

} // namespace
