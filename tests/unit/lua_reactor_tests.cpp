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

#include <gtest/gtest.h>

#include <string>
#include <string_view>

namespace {

using namespace lesh;
using namespace lesh::ui;
using lesh::leshper::registry;

class LuaReactor : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	buffer_pool pool{1024 * 64};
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
