#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/jobs.h"
#include "lua/key_bindings.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "lua/timers.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <time.h>
#include <gtest/gtest.h>

#include <sys/stat.h>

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
	lesh::tl::buffer_pool pool{1024 * 64};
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

	// The loop's turns, by hand, until `done` says so or two seconds pass: the
	// jobs read and reaped, their callbacks run, the waits that are over woken.
	template <typename F>
	bool pump(F&& done) {
		const auto until = clock_type::now() + std::chrono::seconds{30};
		while (clock_type::now() < until) {
			lua.shell_jobs()->service();
			lua.shell_jobs()->dispatch();
			(void)settle();
			if (done())
				return true;
			std::this_thread::sleep_for(std::chrono::milliseconds{2});
		}
		return false;
	}
	bool pump_until(std::string_view lua_condition) {
		const std::string code = "return " + std::string{lua_condition};
		return pump([&] { return run("assert(" + std::string{lua_condition} + ")"); });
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
	                "t:close(); t:close()"))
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
	const auto started = clock_type::now();
	ASSERT_TRUE(run("calls, missed = 0, -1\n"
	                "lesh.timer(10, function(ev) calls = calls + 1; missed = ev.missed end)"))
		<< lua.last_error();
	// Four intervals go by unfired - a command was running - and then one fire.
	std::this_thread::sleep_for(std::chrono::milliseconds{45});
	fire(0);
	// At most the intervals there were: the sleep may be longer than it was asked.
	const auto most = std::chrono::duration_cast<std::chrono::milliseconds>(
		clock_type::now() - started).count() / 10;
	EXPECT_TRUE(run("assert(calls == 1, calls)\n"
	                "assert(missed >= 3 and missed <= " + std::to_string(most) + ", missed)"))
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
	                "hs[7]:close()\n"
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

// #261's JIT question, answered by the machine: a `lesh.jit` function whose hot
// loop is compiled still waits, because every wait is a lua_CFunction and the
// recorder never puts a call to one in a trace - the loop leaves its trace
// through a side exit and the call runs in the interpreter, where yielding is
// what a coroutine does. So `lesh.jit` refuses nothing and the waits need no
// check of their own.
TEST_F(LuaAsync, AJitFunctionWaitsFromTheInterpreterNotFromATrace) {
	ASSERT_TRUE(run("TRACES, done = 0, nil\n"
	                "H = function(what) if what == 'stop' then TRACES = TRACES + 1 end end\n"
	                "jit.attach(H, 'trace')\n"
	                "lesh.async(lesh.jit(function()\n"
	                "  local s = 0\n"
	                "  for i = 1, 3000 do\n"
	                "    s = s + i\n"
	                "    if i % 1000 == 0 then lesh.sleep(1) end\n"
	                "  end\n"
	                "  done = s\n"
	                "end))"))
		<< lua.last_error();
	for (int i = 0; i < 3; ++i)
		EXPECT_EQ(settle(clock_type::now() + std::chrono::seconds{1}), 1u) << i;
	EXPECT_TRUE(run("jit.attach(H)\n"
	                "assert(done == 4501500, tostring(done))\n"
	                "assert(TRACES > 0, 'the loop never compiled')"))
		<< lua.last_error();
}

// --- lesh.job ---------------------------------------------------------------------

using LuaJob = lua_async;

TEST_F(LuaJob, OnExitGetsLeshRunsResultAndTheHandleSaysSo) {
	ASSERT_TRUE(run("res = nil\n"
	                "h = assert(lesh.job({ 'sh', '-c', 'echo out; echo err >&2; exit 3' }, {\n"
	                "  on_exit = function(r) res = r end }))\n"
	                "assert(type(h.pid) == 'number' and h.pid > 0)\n"
	                "assert(h:alive())"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("res ~= nil")) << lua.last_error();
	EXPECT_TRUE(run("assert(res.code == 3 and res.ok == false, res.code)\n"
	                "assert(res.stdout == 'out\\n' and res.stderr == 'err\\n')\n"
	                "assert(not h:alive())"))
		<< lua.last_error();
}

TEST_F(LuaJob, AChunkCallbackSeesTheOutputAndLinesSplitsIt) {
	ASSERT_TRUE(run("got, lines, done = '', {}, false\n"
	                "lesh.job({ 'sh', '-c', 'printf \"a\\nb\\nc\"' }, {\n"
	                "  stdout = function(chunk) got = got .. chunk end })\n"
	                "lesh.job({ 'sh', '-c', 'printf \"one\\ntwo\\nthree\"' }, { lines = true,\n"
	                "  stdout = function(line) lines[#lines + 1] = line end,\n"
	                "  on_exit = function(r) done = r.stdout == '' end })"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("done and got == 'a\\nb\\nc'")) << lua.last_error();
	EXPECT_TRUE(run("assert(#lines == 3 and lines[1] == 'one' and lines[3] == 'three',\n"
	                "  table.concat(lines, ','))"))
		<< lua.last_error();
}

TEST_F(LuaJob, WaitYieldsTheTaskAndAnswersTheResult) {
	ASSERT_TRUE(run("out = nil\n"
	                "lesh.async(function()\n"
	                "  local h = lesh.job({ 'sh', '-c', 'echo waited' })\n"
	                "  out = h:wait().stdout\n"
	                "end)\n"
	                "assert(out == nil)"))
		<< lua.last_error();
	EXPECT_TRUE(pump_until("out == 'waited\\n'")) << lua.last_error();
}

TEST_F(LuaJob, AWaitTimeoutAnswersNilAndLeavesTheJobRunning) {
	ASSERT_TRUE(run("why, still = nil, nil\n"
	                "lesh.async(function()\n"
	                "  local h = lesh.job({ 'sleep', '5' }, { detach = true })\n"
	                "  local r, err = h:wait(0.02)\n"
	                "  why, still = err, h:alive()\n"
	                "  h:kill()\n"
	                "end)"))
		<< lua.last_error();
	EXPECT_TRUE(pump_until("why == 'timeout' and still == true")) << lua.last_error();
}

TEST_F(LuaJob, WaitOutsideATaskRaises) {
	EXPECT_FALSE(run("local h = lesh.job({ 'true' })\nh:wait()"));
	EXPECT_NE(lua.last_error().find("only inside lesh.async"), std::string::npos) << lua.last_error();
}

TEST_F(LuaJob, StdinTrueKeepsThePipeOpenForWrite) {
	ASSERT_TRUE(run("res = nil\n"
	                "h = lesh.job({ 'cat' }, { stdin = true, on_exit = function(r) res = r end })\n"
	                "assert(h:write('hello '))\n"
	                "assert(h:write('world'))\n"
	                "h:close_stdin()"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("res ~= nil")) << lua.last_error();
	EXPECT_TRUE(run("assert(res.stdout == 'hello world', res.stdout)")) << lua.last_error();
	EXPECT_FALSE(run("lesh.job({ 'true' }):write('x')"));
	EXPECT_NE(lua.last_error().find("stdin = true"), std::string::npos) << lua.last_error();
}

// `close` ends a job as its owner's end would: SIGTERM, then on_exit (#316).
TEST_F(LuaJob, CloseEndsTheJobAndOnExitStillRuns) {
	ASSERT_TRUE(run("res = nil\n"
	                "h = lesh.job({ 'sleep', '5' }, { stdin = true, on_exit = function(r) res = r end })\n"
	                "h:close()"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("res ~= nil")) << lua.last_error();
	EXPECT_TRUE(run("assert(res.signal == 'SIGTERM', tostring(res.signal))\n"
	                "assert(not h:alive()); h:close()\n"
	                "local ok, err = h:write('x')\n"
	                "assert(ok == nil and err == 'closed', err)"))
		<< lua.last_error();
}

// #316 point 8: a subshell the shell forks and does not exec - `( ... ) &` -
// must not keep a job's stdin pipe open, or `close_stdin` delivers no EOF
// until it ends.
TEST_F(LuaJob, ASubshellForkedMeanwhileDoesNotHoldTheJobsStdinOpen) {
	ASSERT_TRUE(run("res = nil\n"
	                "h = lesh.job({ 'cat' }, { stdin = true, on_exit = function(r) res = r end })"))
		<< lua.last_error();
	const std::string fifo = dir.file("never");
	ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
	// `read` from a FIFO nobody writes: a builtin, so the subshell lives on
	// without exec'ing anything.
	(void)executor.run_input("( read -t 60 x <>'" + fifo + "' ) >/dev/null 2>&1 & SUB=$!");
	ASSERT_TRUE(run("h:close_stdin()")) << lua.last_error();
	// The pump gives up long before the subshell's minute is over.
	const auto started = clock_type::now();
	ASSERT_TRUE(pump_until("res ~= nil")) << lua.last_error();
	EXPECT_LT(clock_type::now() - started, std::chrono::seconds{50})
		<< "cat saw EOF only when the subshell ended";
	(void)executor.run_input("kill $SUB 2>/dev/null; wait $SUB 2>/dev/null");
}

// #316 point 7: a handle verb the user calls raises at the user's line.
TEST_F(LuaJob, AMisusedVerbNamesTheCallersLine) {
	EXPECT_FALSE(run("h = lesh.job({ 'true' })\n"
	                 "h:write('x')"));
	EXPECT_EQ(lua.last_error().rfind("t:2: job:write:", 0), 0u) << lua.last_error();
	EXPECT_FALSE(run("\nlesh.sleep(-1)"));
	EXPECT_EQ(lua.last_error().rfind("t:2: lesh.sleep:", 0), 0u) << lua.last_error();
}

TEST_F(LuaJob, KillTakesANameOrANumber) {
	ASSERT_TRUE(run("res = nil\n"
	                "h = lesh.job({ 'sleep', '5' }, { on_exit = function(r) res = r end })\n"
	                "assert(h:kill('INT'))"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("res ~= nil")) << lua.last_error();
	EXPECT_TRUE(run("assert(res.signal == 'SIGINT', tostring(res.signal))\n"
	                "local ok, err = h:kill()\n"
	                "assert(ok == nil and err == 'closed')"))
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.job({ 'true' }):kill('NOPE')"));
	EXPECT_NE(lua.last_error().find("unknown signal"), std::string::npos) << lua.last_error();
}

TEST_F(LuaJob, AJobATaskStartedStopsWhenTheTaskEndsUnlessDetached) {
	ASSERT_TRUE(run("owned, free = nil, nil\n"
	                "lesh.async(function()\n"
	                "  lesh.job({ 'sleep', '5' }, { on_exit = function(r) owned = r end })\n"
	                "  lesh.job({ 'sleep', '0.05' }, { detach = true, on_exit = function(r) free = r end })\n"
	                "end)"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("owned ~= nil and free ~= nil")) << lua.last_error();
	EXPECT_TRUE(run("assert(owned.signal == 'SIGTERM', tostring(owned.signal))\n"
	                "assert(free.ok)"))
		<< lua.last_error();
}

// A COROUTINE OF THE USER'S IS STILL THE TASK'S (#316): the owner is the
// context's scope, not the running thread's, so a job started inside a
// `coroutine.wrap` the task made is stopped with the task. It used to belong
// to nobody and run on.
TEST_F(LuaJob, AJobStartedInACoroutineInsideATaskBelongsToTheTask) {
	ASSERT_TRUE(run("owned = nil\n"
	                "lesh.async(function()\n"
	                "  coroutine.wrap(function()\n"
	                "    lesh.job({ 'sleep', '5' }, { on_exit = function(r) owned = r end })\n"
	                "  end)()\n"
	                "end)"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("owned ~= nil")) << lua.last_error();
	EXPECT_TRUE(run("assert(owned.signal == 'SIGTERM', tostring(owned.signal))")) << lua.last_error();
}

TEST_F(LuaJob, AJobStartedAtConfigTimeBelongsToTheSession) {
	ASSERT_TRUE(run("res = nil\n"
	                "lesh.job({ 'sleep', '0.05' }, { on_exit = function(r) res = r end })"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("res ~= nil")) << lua.last_error();
	EXPECT_TRUE(run("assert(res.ok)")) << lua.last_error();
}

TEST_F(LuaJob, ACallbackThatWaitsHoldsTheRestBehindIt) {
	ASSERT_TRUE(run("seen = {}\n"
	                "lesh.job({ 'sh', '-c', 'printf \"1\\n2\\n\"' }, { lines = true, detach = true,\n"
	                "  stdout = function(l) seen[#seen + 1] = l .. '<'; lesh.sleep(5); seen[#seen + 1] = '>' end })"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("#seen == 4")) << lua.last_error();
	EXPECT_TRUE(run("assert(table.concat(seen) == '1<>2<>', table.concat(seen))")) << lua.last_error();
}

TEST_F(LuaJob, ALargeLineBacklogIsDeliveredInBoundedTurns) {
	// #314: 400k lines read while nobody dispatched - a foreground command was
	// running - then handed to the callback at the prompt. Each turn delivers
	// at most `kLinesPerTurn` of them, so a key typed meanwhile waits for one
	// turn, not the whole backlog; and the whole backlog is linear, not one
	// memmove of the rest per line.
	constexpr int kLines = 400000;
	ASSERT_TRUE(run("n, last = 0, nil\n"
	                "h = lesh.job({ 'seq', '" + std::to_string(kLines) + "' }, { lines = true,\n"
	                "  stdout = function(l) n = n + 1; last = l end })"))
		<< lua.last_error();
	lesh::lua::jobs& jobs = *lua.shell_jobs();
	const auto read_until = clock_type::now() + std::chrono::seconds{30};
	while (jobs.active() != 0 && clock_type::now() < read_until)
		jobs.service();
	ASSERT_EQ(jobs.active(), 0u) << "seq never finished";
	std::size_t turns = 0;
	// The CPU time of this thread: what a turn costs, however long the machine
	// takes to run it.
	const auto cpu_now = [] {
		timespec at{};
		(void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &at);
		return std::chrono::seconds{at.tv_sec} + std::chrono::nanoseconds{at.tv_nsec};
	};
	std::chrono::nanoseconds slowest{};
	const auto started = cpu_now();
	while (jobs.owed() && turns < 1000000) {
		const auto at = cpu_now();
		jobs.dispatch();
		slowest = std::max<std::chrono::nanoseconds>(slowest, cpu_now() - at);
		++turns;
	}
	const auto took = cpu_now() - started;
	const auto ms = [](std::chrono::nanoseconds d) {
		return std::chrono::duration<double, std::milli>(d).count();
	};
	std::printf("%d-line backlog: %zu turns, %.1f ms in all, slowest turn %.2f ms\n", kLines, turns,
	            ms(took), ms(slowest));
	EXPECT_TRUE(run("assert(n == " + std::to_string(kLines) + " and last == '" + std::to_string(kLines)
	                + "', n .. ' ' .. tostring(last))"))
		<< lua.last_error();
	EXPECT_GE(turns, kLines / lesh::lua::jobs::kLinesPerTurn) << "a turn delivered past the cap";
	// Generous for the sanitized build: before the fix this was one turn of
	// 8.6 s on release.
	EXPECT_LT(slowest, std::chrono::milliseconds{100}) << "one turn took " << ms(slowest) << " ms";
	EXPECT_LT(took, std::chrono::seconds{4}) << "the backlog took " << ms(took) << " ms";
}

TEST_F(LuaJob, ACallbackWaitingForItsOwnJobRaises) {
	// #314: the job is not over until its callbacks return, so the wait could
	// never end. It raises - a report - and the job goes on to its `on_exit`.
	ASSERT_TRUE(run("res, h = nil, nil\n"
	                "h = lesh.job({ 'sh', '-c', 'echo one; echo two' }, { lines = true,\n"
	                "  stdout = function(l) h:wait() end,\n"
	                "  on_exit = function(r) res = r end })"))
		<< lua.last_error();
	const std::string reported =
		stderr_during([&] { EXPECT_TRUE(pump_until("res ~= nil")) << lua.last_error(); });
	EXPECT_NE(reported.find("cannot wait for that job"), std::string::npos) << reported;
	EXPECT_TRUE(run("assert(res.ok)")) << lua.last_error();
	// With a timeout too: it could only ever answer "timeout".
	ASSERT_TRUE(run("res, h = nil, nil\n"
	                "h = lesh.job({ 'sh', '-c', 'echo one' }, {\n"
	                "  stdout = function(l) h:wait(5) end,\n"
	                "  on_exit = function(r) res = r end })"))
		<< lua.last_error();
	const std::string again =
		stderr_during([&] { EXPECT_TRUE(pump_until("res ~= nil")) << lua.last_error(); });
	EXPECT_NE(again.find("cannot wait for that job"), std::string::npos) << again;
}

TEST_F(LuaJob, ProgrammerMistakesRaiseAndACommandThatIsNotThereAnswersNil) {
	EXPECT_FALSE(run("lesh.job('ls')"));
	EXPECT_NE(lua.last_error().find("t:1:"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.job({ 'ls' }, { tty = true })"));
	EXPECT_NE(lua.last_error().find("tty is not available"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.job({ 'ls' }, { on_exit = 'x' })"));
	EXPECT_TRUE(run("local h, err = lesh.job({ 'no-such-command-261' })\n"
	                "assert(h == nil and err:find('not found'), err)"))
		<< lua.last_error();
}

TEST_F(LuaJob, AHandleKeptAfterTheJobIsGoneStillAnswers) {
	ASSERT_TRUE(run("old = lesh.job({ 'sh', '-c', 'echo first' }, { on_exit = function() end })"))
		<< lua.last_error();
	ASSERT_TRUE(pump_until("not old:alive()")) << lua.last_error();
	// Its record is reused by the next job.
	ASSERT_TRUE(run("new = lesh.job({ 'sleep', '0.05' })")) << lua.last_error();
	ASSERT_TRUE(run("got = nil\n"
	                "lesh.async(function() got = old:wait().stdout end)"))
		<< lua.last_error();
	EXPECT_TRUE(run("assert(got == 'first\\n', got)\n"
	                "assert(new:alive() and not old:alive())"))
		<< lua.last_error();
}

} // namespace
