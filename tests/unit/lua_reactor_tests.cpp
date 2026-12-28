// `lesh.reactor` (#261): a Lua function behind `lesh_reactor_register`, run by
// the real loop on the reactor's own fiber, with its own Lua thread.

#include "leshper/abi.h"
#include "leshper/registry.h"
#include "lua/runtime.h"
#include "lua/locations.h"
#include "runtime/shell_state.h"
#include "runtime/executor.h"
#include "ui/loop.h"

#include "temp_path.h"
#include "ui_fakes.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <string_view>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace lesh;
using namespace lesh::ui;
using lesh::leshper::registry;

class LuaReactor : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	tl::buffer_pool pool{1024 * 64};
	runtime::shell_state shell;
	runtime::tree_walking_executor executor{pool, shell};
	lua::runtime lua{shell, executor, lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	registry reg;
	lesh::testing::fake_tty tty;
	std::unique_ptr<event_loop> loop;

	void SetUp() override {
		lua.set_reporting(false);
		lua.attach_editor(&reg, nullptr);
	}
	void TearDown() override { loop.reset(); }

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	// The loop, made after the reactors are registered, as a session does.
	void start() {
		loop_options options;
		options.manage_terminal = false;
		options.prompt = "> ";
		loop = std::make_unique<event_loop>(tty.fds(), std::move(options));
		loop->attach_registry(reg);
		loop->enter_read();
	}

	template <typename F>
	bool turn_until(F&& done, int budget = 200) {
		for (int i = 0; i < budget; ++i) {
			if (done())
				return true;
			loop->turn(5);
		}
		return done();
	}

	[[nodiscard]] const leshper::decorations::layer* layer(std::string_view name) const {
		for (const auto& each : loop->editor().marks.layers())
			if (each.reactor == name)
				return &each;
		return nullptr;
	}
};

TEST_F(LuaReactor, RunsOnTheLoopAndEmits) {
	ASSERT_TRUE(run("assert(lesh.reactor{ name = 'shout', events = { 'buffer_changed' },\n"
	                "  run = function(req)\n"
	                "    assert(req:event() == 'buffer_changed')\n"
	                "    req:span(1, req:len(), 'error')\n"
	                "    req:virtual_text(req:cursor(), '<' .. req:sub(1, 2):upper() .. '>')\n"
	                "  end })"))
		<< lua.last_error();
	start();
	tty.type("hey");
	ASSERT_TRUE(turn_until([&] {
		const auto* l = layer("shout");
		return l != nullptr && !l->texts.empty() && l->texts.front().bytes == "<HE>";
	})) << lua.last_error();
	const auto* l = layer("shout");
	ASSERT_EQ(l->spans.size(), 1u);
	EXPECT_EQ(l->spans.front().start, 0u);
	EXPECT_EQ(l->spans.front().end, 3u);
	EXPECT_NE(l->spans.front().style_id, LESH_STYLE_NONE);
	EXPECT_EQ(l->texts.front().at, 3u);
}

// #310: a `lesh.styles` value is a literal pen. Cyan and bold reach the
// terminal as bold and palette entry 6, a truecolour background through the
// truecolour row of `lesh.styles`, and a number that is not a style raises.
TEST_F(LuaReactor, AStylesValueEmitsItsLiteralPen) {
	ASSERT_TRUE(run("local S = lesh.styles\n"
	                "lesh.reactor{ name = 'pen', events = { 'buffer_changed' },\n"
	                "  run = function(req)\n"
	                "    req:span(1, 2, S(S.cyan, S.bold))\n"
	                "    req:span(3, 3, S(S.red, S.bg(S.hex(0x303030))))\n"
	                "    req:virtual_text(4, 'none', S.none)\n"
	                "  end }"))
		<< lua.last_error();
	start();
	std::string wire;
	const auto painted = [&](std::string_view what) {
		wire += tty.painted();
		return wire.find(what) != std::string::npos;
	};
	tty.type("hey");
	ASSERT_TRUE(turn_until([&] { return painted("none"); })) << lua.last_error() << wire;
	const auto* l = layer("pen");
	ASSERT_NE(l, nullptr);
	ASSERT_EQ(l->spans.size(), 2u);
	EXPECT_EQ(l->texts.front().style_id, LESH_STYLE_NONE);
	const std::uint32_t cyan_bold = l->spans.front().style_id;
	EXPECT_EQ(reg.literal_pens.size(), 2u);
	EXPECT_NE(wire.find("\x1b[1;38;5;6mhe"), std::string::npos) << wire;
	// The truecolour background, as a 256-colour terminal is sent it.
	EXPECT_NE(wire.find("38;5;1;48;5;236my"), std::string::npos) << wire;

	// The same number on the next keystroke is the same id, from the cache.
	wire.clear();
	tty.type("!");
	ASSERT_TRUE(turn_until([&] { return painted("!"); }));
	EXPECT_EQ(layer("pen")->spans.front().style_id, cyan_bold);
	EXPECT_EQ(reg.literal_pens.size(), 2u);

	ASSERT_TRUE(run("lesh.reactor{ name = 'pen', events = { 'buffer_changed' },\n"
	                "  run = function(req) req:span(1, 2, 3.5) end }"))
		<< lua.last_error();
	::testing::internal::CaptureStderr();
	tty.type("?");
	(void)turn_until([&] { return painted("?"); });
	for (int i = 0; i < 5; ++i)
		loop->turn(5);
	const std::string err = ::testing::internal::GetCapturedStderr();
	EXPECT_NE(err.find("not a style: 3.5"), std::string::npos) << err;
}

TEST_F(LuaReactor, ASupersededPollParksTheFiberInsideThePcallWhileTheHostRunsLua) {
	// Every `req:superseded()` is a fiber yield (#202). The reactor polls ten
	// times, so its pcall is parked across turns; between them the host stack
	// runs Lua on the main thread. LUA_USE_ASSERT is on in debug, so a Lua
	// state the two left inconsistent fails here, not later.
	ASSERT_TRUE(run("polls, done = 0, 0\n"
	                "lesh.reactor{ name = 'patient', events = { 'buffer_changed' },\n"
	                "  run = function(req)\n"
	                "    local t = {}\n"
	                "    for i = 1, 10 do\n"
	                "      polls = polls + 1\n"
	                "      t[i] = req:superseded() and 'x' or '.'\n"
	                "    end\n"
	                "    done = done + 1\n"
	                "    req:virtual_text(1, table.concat(t))\n"
	                "  end }"))
		<< lua.last_error();
	start();
	tty.type("a");
	int host_runs = 0;
	ASSERT_TRUE(turn_until([&] {
		host_runs += run("local s = 0 for i = 1, 100 do s = s + i end collectgarbage('step')") ? 1 : 0;
		return run("assert(done >= 1)");
	})) << lua.last_error();
	EXPECT_GT(host_runs, 1) << "the compute never parked: it finished inside one turn";
	EXPECT_TRUE(run("assert(polls >= 10)")) << lua.last_error();
	const auto* l = layer("patient");
	ASSERT_NE(l, nullptr);
	ASSERT_EQ(l->texts.size(), 1u);
	EXPECT_EQ(l->texts.front().bytes, "..........");
}

TEST_F(LuaReactor, AnErrorIsReportedOnceAndForkingRaises) {
	ASSERT_TRUE(run("calls = 0\n"
	                "lesh.reactor{ name = 'forker', events = { 'buffer_changed' },\n"
	                "  run = function(req) calls = calls + 1; lesh.run({ 'true' }) end }"))
		<< lua.last_error();
	start();
	::testing::internal::CaptureStderr();
	tty.type("a");
	(void)turn_until([&] { return run("assert(calls >= 1)"); });
	tty.type("b");
	(void)turn_until([&] { return run("assert(calls >= 2)"); });
	const std::string err = ::testing::internal::GetCapturedStderr();
	EXPECT_NE(err.find("reactor forker: "), std::string::npos) << err;
	EXPECT_NE(err.find("not available in a reactor"), std::string::npos) << err;
	EXPECT_EQ(err.find("reactor forker: "), err.rfind("reactor forker: ")) << "reported twice: " << err;
}

// ONE CONTEXT, NOT A THREAD SCAN (#316): a coroutine the reactor makes is
// another Lua thread, and asking which thread was running let it through. The
// context is the entry's, so the coroutine is refused like the reactor, and
// the error names the reactor's line.
TEST_F(LuaReactor, ACoroutineInsideAReactorCannotForkEither) {
	ASSERT_TRUE(run("why = nil\n"
	                "lesh.reactor{ name = 'sneaky', events = { 'buffer_changed' },\n"
	                "  run = function(req)\n"
	                "    local ok, err = pcall(coroutine.wrap(function() lesh.cmd('true') end))\n"
	                "    why = err\n"
	                "  end }"))
		<< lua.last_error();
	start();
	tty.type("a");
	ASSERT_TRUE(turn_until([&] { return run("assert(why ~= nil)"); }));
	ASSERT_TRUE(run("assert(why:find('t:4: lesh.cmd is not available in a reactor', 1, true), why)"))
		<< lua.last_error();
}

TEST_F(LuaReactor, ARequestKeptPastItsRunRaises) {
	ASSERT_TRUE(run("kept = nil\n"
	                "lesh.reactor{ name = 'keeper', events = { 'buffer_changed' },\n"
	                "  run = function(req) kept = req end }"))
		<< lua.last_error();
	start();
	tty.type("a");
	ASSERT_TRUE(turn_until([&] { return run("assert(kept ~= nil)"); }));
	EXPECT_FALSE(run("kept:text()"));
	EXPECT_NE(lua.last_error().find("used after its run returned"), std::string::npos) << lua.last_error();
}

TEST_F(LuaReactor, MistakesRaiseAndNoEditorAnswersNil) {
	EXPECT_FALSE(run("lesh.reactor{ name = 'Bad', events = { 'buffer_changed' }, run = print }"));
	EXPECT_NE(lua.last_error().find("snake_case"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.reactor{ name = 'r', events = { 'buffer_change' }, run = print }"));
	EXPECT_NE(lua.last_error().find("did you mean 'buffer_changed'"), std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.reactor{ name = 'r', events = {}, run = print }"));
	EXPECT_FALSE(run("lesh.reactor{ name = 'r', events = { 'cursor_moved' } }"));

	lua.attach_editor(nullptr, nullptr);
	EXPECT_TRUE(run("local ok, err = lesh.reactor{ name = 'r', events = { 'cursor_moved' }, run = print }\n"
	                "assert(ok == nil and err == 'no line editor', err)"))
		<< lua.last_error();
}

// THE HANDLE (#316): `lesh.reactor` answers one, and `close` unregisters the
// reactor it names; a handle from before a re-registration names nothing.
TEST_F(LuaReactor, AHandleUnregistersItsReactor) {
	ASSERT_TRUE(run("a = lesh.reactor{ name = 'r', events = { 'cursor_moved' }, run = print }\n"
	                "b = lesh.reactor{ name = 'r', events = { 'cursor_moved' }, run = print }\n"
	                "assert(not a:alive() and b:alive())\n"
	                "a:close()"))
		<< lua.last_error();
	EXPECT_NE(reg.reactors.find("r"), nullptr);
	ASSERT_TRUE(run("b:close(); assert(not b:alive())")) << lua.last_error();
	EXPECT_EQ(reg.reactors.find("r"), nullptr);
}

// #424: `req:again(ms)` runs the reactor again on the same line with the
// "timer" event, `req:tick()` is the virtual clock it was taken at, and
// `lesh.now()` is that clock in milliseconds.
TEST_F(LuaReactor, AgainRunsTheReactorOnTheSameLineWithTheTimerEvent) {
	ASSERT_TRUE(run("events, ticks = {}, {}\n"
	                "local t0 = lesh.now()\n"
	                "assert(type(t0) == 'number' and lesh.now() >= t0)\n"
	                "h = lesh.reactor{ name = 'rain', events = { 'buffer_changed' }, priority = 5,\n"
	                "  run = function(req)\n"
	                "    events[#events + 1] = req:event()\n"
	                "    ticks[#ticks + 1] = req:tick()\n"
	                "    assert(req:tick() <= math.floor(lesh.now() / 10))\n"
	                "    if #events < 4 then req:again(5) end\n"
	                "    req:span(1, req:len(), 'error')\n"
	                "  end }\n"
	                "assert(h)"))
		<< lua.last_error();
	ASSERT_NE(reg.reactors.find("rain"), nullptr);
	EXPECT_EQ(reg.reactors.find("rain")->paint_priority, 5);
	start();
	tty.type("x");
	ASSERT_TRUE(turn_until([&] { return run("assert(#events == 4)"); })) << lua.last_error();
	EXPECT_TRUE(run("assert(events[1] == 'buffer_changed', events[1])\n"
	                "for i = 2, 4 do assert(events[i] == 'timer', events[i]) end\n"
	                "for i = 2, 4 do assert(ticks[i] > ticks[i - 1]) end"))
		<< lua.last_error();
	EXPECT_EQ(loop->reactor_wake_deadline(), 0u) << "it stopped asking and nothing is pending";

	// `handle:wake()` asks for one more run; a closed handle wakes nothing.
	ASSERT_TRUE(run("assert(h:wake() == true)")) << lua.last_error();
	ASSERT_TRUE(turn_until([&] { return run("assert(#events == 5)"); })) << lua.last_error();
	EXPECT_TRUE(run("assert(events[5] == 'timer')")) << lua.last_error();
	EXPECT_TRUE(run("h:close(); local ok, err = h:wake(); assert(ok == nil and err == 'closed')"))
		<< lua.last_error();
}

TEST_F(LuaReactor, APriorityThatIsNotAnIntegerRaisesAndAgainChecksItsArgument) {
	EXPECT_FALSE(run("lesh.reactor{ name = 'p', events = { 'cursor_moved' }, run = print, priority = 1.5 }"));
	EXPECT_NE(lua.last_error().find("priority must be an integer"), std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.reactor{ name = 'p', events = { 'cursor_moved' }, run = print, priority = 'high' }"));
	ASSERT_TRUE(run("failed = nil\n"
	                "lesh.reactor{ name = 'q', events = { 'buffer_changed' },\n"
	                "  run = function(req) failed = not pcall(req.again, req, -1) end }"))
		<< lua.last_error();
	start();
	tty.type("y");
	ASSERT_TRUE(turn_until([&] { return run("assert(failed == true)"); })) << lua.last_error();
}

// THE RUNAWAY GUARD (#309). A reactor that loops without polling is stopped
// once its slice passes the budget, the error is reported once, and the loop
// goes on: the next keystroke is read and the same reactor runs normally on it.
TEST_F(LuaReactor, ARunawayReactorIsStoppedReportedOnceAndTheLoopCarriesOn) {
	ASSERT_TRUE(run("calls = 0\n"
	                "lesh.reactor{ name = 'spin', events = { 'buffer_changed' },\n"
	                "  run = function(req)\n"
	                "    calls = calls + 1\n"
	                "    if req:sub(-1) == 'x' then\n"
	                "      -- a pcall inside run does not keep it alive\n"
	                "      while true do pcall(function() while true do end end) end\n"
	                "    end\n"
	                "    req:virtual_text(1, '<' .. req:text() .. '>')\n"
	                "  end }"))
		<< lua.last_error();
	start();
	const auto shows = [&](std::string_view text) {
		const auto* l = layer("spin");
		return l != nullptr && !l->texts.empty() && l->texts.front().bytes == text;
	};
	::testing::internal::CaptureStderr();
	tty.type("x");
	ASSERT_TRUE(turn_until([&] { return run("assert(calls >= 1)"); })) << lua.last_error();
	tty.type("y");
	const bool answered = turn_until([&] { return shows("<xy>"); });
	tty.type("x");
	(void)turn_until([&] { return run("assert(calls >= 3)"); });
	tty.type("y");
	const bool again = turn_until([&] { return shows("<xyxy>"); });
	const std::string err = ::testing::internal::GetCapturedStderr();
	EXPECT_TRUE(answered) << "the keystroke after a stopped run was not answered";
	EXPECT_TRUE(again);
	EXPECT_TRUE(run("assert(calls == 4, calls)")) << lua.last_error();
	EXPECT_NE(err.find("reactor spin: "), std::string::npos) << err;
	EXPECT_NE(err.find("without calling req:superseded()"), std::string::npos) << err;
	EXPECT_EQ(err.find("reactor spin: "), err.rfind("reactor spin: ")) << "reported twice: " << err;
	// Outside a reactor's slice nothing is stopped:
	// the host's own Lua may run past the budget.
	EXPECT_TRUE(run("local t = os.clock() while os.clock() - t < 0.05 do end")) << lua.last_error();
}

// #423: the same in compiled code, with no hook set while it runs; and a slice
// that ends in time is let be.
TEST_F(LuaReactor, ACompiledSliceHasTheSameDeadline) {
	ASSERT_TRUE(run("TRACES, calls = 0, 0\n"
	                "H = function(what) if what == 'stop' then TRACES = TRACES + 1 end end\n"
	                "jit.attach(H, 'trace')\n"
	                "lesh.reactor{ name = 'spin', events = { 'buffer_changed' },\n"
	                "  run = function(req)\n"
	                "    calls = calls + 1\n"
	                "    assert(debug.gethook() == nil)\n"
	                "    local s = 0\n"
	                "    for i = 1, 100000 do s = s + i end\n"
	                "    compiled = TRACES > 0\n"
	                "    if req:sub(-1) == 'x' then while true do end end\n"
	                "    done = req:text()\n"
	                "  end }"))
		<< lua.last_error();
	start();
	::testing::internal::CaptureStderr();
	tty.type("a");
	EXPECT_TRUE(turn_until([&] { return run("assert(done == 'a')"); })) << lua.last_error();
	tty.type("x");
	EXPECT_TRUE(turn_until([&] { return run("assert(calls >= 2)"); })) << lua.last_error();
	tty.type("b");
	EXPECT_TRUE(turn_until([&] { return run("assert(done == 'axb')"); })) << lua.last_error();
	const std::string err = ::testing::internal::GetCapturedStderr();
	EXPECT_NE(err.find("without calling req:superseded()"), std::string::npos) << err;
	EXPECT_TRUE(run("jit.attach(H) assert(compiled) assert(debug.gethook() == nil)")) << lua.last_error();
}

// The CPU tick is SIGPROF's, and a trap on it is the user's: the hook watches.
TEST_F(LuaReactor, TheDeadlineHoldsWhereSigprofIsTrapped) {
	ASSERT_TRUE(run("calls = 0\n"
	                "lesh.cmd('trap : PROF')\n"
	                "lesh.reactor{ name = 'spin', events = { 'buffer_changed' },\n"
	                "  run = function(req)\n"
	                "    calls = calls + 1\n"
	                "    if req:sub(-1) == 'x' then while true do end end\n"
	                "    done = req:text()\n"
	                "  end }"))
		<< lua.last_error();
	start();
	::testing::internal::CaptureStderr();
	tty.type("x");
	EXPECT_TRUE(turn_until([&] { return run("assert(calls >= 1)"); })) << lua.last_error();
	tty.type("b");
	EXPECT_TRUE(turn_until([&] { return run("assert(done == 'xb')"); })) << lua.last_error();
	const std::string err = ::testing::internal::GetCapturedStderr();
	EXPECT_NE(err.find("without calling req:superseded()"), std::string::npos) << err;
	EXPECT_TRUE(run("lesh.cmd('trap - PROF') assert(debug.gethook() == nil)")) << lua.last_error();
}

// `req:superseded()` is the yield, and it starts the budget again: a reactor
// that polls between short pieces of work may run for far longer than the
// budget in all. The pieces are paced on `os.clock()`, the process's CPU time,
// which never runs slower than this thread's - the budget's clock (#363) - so
// a 0.5 ms piece is at most 0.5 ms of the budget however loaded the machine.
TEST_F(LuaReactor, AReactorThatPollsIsNeverStopped) {
	ASSERT_TRUE(run("pieces = nil\n"
	                "lesh.reactor{ name = 'polite', events = { 'buffer_changed' },\n"
	                "  run = function(req)\n"
	                "    local start, n = os.clock(), 0\n"
	                "    while os.clock() - start < 0.06 do\n"
	                "      local t = os.clock()\n"
	                "      while os.clock() - t < 0.0005 do end\n"
	                "      n = n + 1\n"
	                "      if req:superseded() then return end\n"
	                "    end\n"
	                "    pieces = n\n"
	                "  end }"))
		<< lua.last_error();
	start();
	::testing::internal::CaptureStderr();
	tty.type("a");
	const bool finished = turn_until([&] { return run("assert(pieces ~= nil)"); }, 5000);
	const std::string err = ::testing::internal::GetCapturedStderr();
	EXPECT_TRUE(finished) << lua.last_error();
	EXPECT_EQ(err.find("reactor polite: "), std::string::npos) << err;
}

// THE BUDGET IS CPU TIME (#363): a slice the kernel keeps off the core is not
// a spin. A read of a FIFO stands in for the scheduler: the writer holds it
// 60 ms, more than twice the budget, and the reactor spends no CPU waiting -
// between two stretches long enough to reach the hook, the first of which
// starts the budget and the second reads it. On the wall clock it was stopped.
TEST_F(LuaReactor, ASliceKeptOffTheCoreIsNotASpin) {
	const std::string fifo = dir.file("fifo");
	ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
	ASSERT_TRUE(run("done = nil\n"
	                "lesh.reactor{ name = 'patient', events = { 'buffer_changed' },\n"
	                "  run = function(req)\n"
	                "    local s = 0\n"
	                "    for i = 1, 30000 do s = s + i end\n"
	                "    local f = assert(io.open('" + fifo + "', 'r'))\n"
	                "    assert(f:read(1) == 'x')\n"
	                "    f:close()\n"
	                "    for i = 1, 30000 do s = s + i end\n"
	                "    done = true\n"
	                "  end }"))
		<< lua.last_error();
	// The open blocks until the reactor opens its end, so the 60 ms start once
	// the first stretch has run.
	std::thread writer([&] {
		const int fd = ::open(fifo.c_str(), O_WRONLY);
		std::this_thread::sleep_for(std::chrono::milliseconds{60});
		(void)::write(fd, "x", 1);
		::close(fd);
	});
	start();
	::testing::internal::CaptureStderr();
	tty.type("a");
	const bool finished = turn_until([&] { return run("assert(done)"); }, 5000);
	const std::string err = ::testing::internal::GetCapturedStderr();
	// A reactor that never reached its open would leave the writer blocked in
	// its own; a reader that opens and closes releases it.
	const int release = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK);
	writer.join();
	::close(release);
	EXPECT_TRUE(finished) << lua.last_error();
	EXPECT_EQ(err.find("reactor patient: "), std::string::npos) << err;
}

// The same for a fiber park: a `lesh.jit` reactor whose hot loop polls. The
// poll is a lua_CFunction, so it runs in the interpreter and the fiber parks
// there, never inside a trace.
TEST_F(LuaReactor, AJitReactorParksFromTheInterpreterNotFromATrace) {
	ASSERT_TRUE(run("TRACES, sum = 0, nil\n"
	                "H = function(what) if what == 'stop' then TRACES = TRACES + 1 end end\n"
	                "jit.attach(H, 'trace')\n"
	                "lesh.reactor{ name = 'hot', events = { 'buffer_changed' },\n"
	                "  run = lesh.jit(function(req)\n"
	                "    local s = 0\n"
	                "    for i = 1, 3000 do\n"
	                "      s = s + i\n"
	                "      if i % 1000 == 0 and req:superseded() then return end\n"
	                "    end\n"
	                "    sum = s\n"
	                "    req:virtual_text(1, tostring(s))\n"
	                "  end) }"))
		<< lua.last_error();
	start();
	tty.type("a");
	ASSERT_TRUE(turn_until([&] { return run("assert(sum ~= nil)"); })) << lua.last_error();
	EXPECT_TRUE(run("jit.attach(H)\n"
	                "assert(sum == 4501500 and TRACES > 0, tostring(TRACES))"))
		<< lua.last_error();
}

} // namespace
