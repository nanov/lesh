#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/callbacks.h"
#include "lua/jobs.h"
#include "lua/key_bindings.h"
#include "lua/locations.h"
#include "lua/protected.h"
#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "substrate/unwind_canary.h"
#include "ui/prompt/abi.h"
#include "ui/prompt/prompt.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>

// #361: since #350 stage 6d lesh builds without exceptions, so a Lua error
// crossing one of lesh's C++ frames pops it without running its destructors.
// The first cases pin that mechanism down; the rest are one per shape the
// audit found, each an error that used to be raised with something to destroy
// alive - a heap buffer, a started child, a scope guard on the shell - and is
// not any more. Every case is clean under LeakSanitizer, and in a build with
// asserts the unwind canary (substrate/unwind_canary.h) aborts any protected
// call a raise reached across a scope guard.

namespace {

using namespace lesh::leshper;
namespace prompt = lesh::ui::prompt;
namespace unwind_canary = lesh::unwind_canary;

// --- the mechanism -----------------------------------------------------------------

int g_destroyed = 0;

struct counted {
	counted() noexcept = default;
	counted(const counted&) = delete;
	counted& operator=(const counted&) = delete;
	~counted() { ++g_destroyed; }
};

// The object is alive when the error is raised.
int raises_with_an_object_alive(lua_State* L) {
	const counted alive;
	(void)alive;
	return luaL_error(L, "raised with an object alive");
}

// The rule's shape: the object's scope ends before the raising call.
int raises_after_the_object_is_gone(lua_State* L) {
	{
		const counted gone;
		(void)gone;
	}
	return luaL_error(L, "raised after the object is gone");
}

class lua_state {
public:
	lua_state() : L(luaL_newstate()) { luaL_openlibs(L); }
	~lua_state() { lua_close(L); }
	lua_state(const lua_state&) = delete;
	lua_state& operator=(const lua_state&) = delete;
	lua_State* const L;
};

TEST(LuaUnwind, AnErrorSkipsTheDestructorsOfTheCFrameItCrosses) {
	lua_state state;
	lua_State* const L = state.L;

	g_destroyed = 0;
	lua_pushcfunction(L, raises_with_an_object_alive);
	ASSERT_NE(lua_pcall(L, 0, 0, 0), 0);
	EXPECT_STREQ(lua_tostring(L, -1), "raised with an object alive");
	lua_settop(L, 0);
	EXPECT_EQ(g_destroyed, 0) << "the frame was popped without its destructor";

	g_destroyed = 0;
	lua_pushcfunction(L, raises_after_the_object_is_gone);
	ASSERT_NE(lua_pcall(L, 0, 0, 0), 0);
	lua_settop(L, 0);
	EXPECT_EQ(g_destroyed, 1);
}

TEST(LuaUnwind, AnErrorCaughtByLuasOwnPcallSkipsThemToo) {
	lua_state state;
	lua_State* const L = state.L;
	lua_register(L, "alive", raises_with_an_object_alive);
	lua_register(L, "gone", raises_after_the_object_is_gone);

	g_destroyed = 0;
	ASSERT_EQ(luaL_dostring(L, "local ok, err = pcall(alive)\n"
	                           "assert(not ok and err:find('alive', 1, true), err)"),
	          0)
		<< lua_tostring(L, -1);
	EXPECT_EQ(g_destroyed, 0);

	g_destroyed = 0;
	ASSERT_EQ(luaL_dostring(L, "assert(not pcall(gone))"), 0) << lua_tostring(L, -1);
	EXPECT_EQ(g_destroyed, 1);
}

// --- the unwind canary ---------------------------------------------------------------

#ifdef LESH_ENABLE_ASSERTS

int raises_with_a_guard_alive(lua_State* L) {
	const unwind_canary::guard held;
	(void)held;
	return luaL_error(L, "raised with a guard alive");
}

TEST(LuaUnwind, TheCanaryCountsTheGuardAnErrorSkipped) {
	lua_state state;
	// A count of its own, so the guard this leaves counted stays here.
	std::uint32_t mine = 0;
	std::uint32_t* const outer = unwind_canary::enter(&mine);
	lua_pushcfunction(state.L, raises_with_a_guard_alive);
	const int rc = lua_pcall(state.L, 0, 0, 0);
	unwind_canary::enter(outer);
	EXPECT_NE(rc, 0);
	EXPECT_EQ(mine, 1u) << "the guard's destructor never ran";
}

void a_protected_call_that_crosses_a_guard() {
	lua_state state;
	lua_pushcfunction(state.L, raises_with_a_guard_alive);
	(void)lesh::lua::protected_call(state.L, 0, 0);
}

TEST(LuaUnwind, AProtectedCallThatCatchesAnErrorAcrossAGuardAborts) {
	EXPECT_DEATH(a_protected_call_that_crosses_a_guard(), "crossed 1 scope guard.*#361");
}

// A binding's phase 2 marks itself with `no_raise`: one that raises anyway is
// caught at the pcall, whatever it held.
int raises_in_phase_two(lua_State* L) {
	const lesh::lua::no_raise phase_two;
	(void)phase_two;
	return luaL_error(L, "phase two raised");
}

void a_phase_two_that_raises() {
	lua_state state;
	lua_pushcfunction(state.L, raises_in_phase_two);
	(void)lesh::lua::protected_call(state.L, 0, 0);
}

TEST(LuaUnwind, APhaseTwoThatRaisesAborts) {
	EXPECT_DEATH(a_phase_two_that_raises(), "crossed 1 scope guard.*#361");
}

#endif

TEST(LuaUnwind, AProtectedCallWhoseGuardsAllEndedPasses) {
	lua_state state;
	lua_pushcfunction(state.L, raises_after_the_object_is_gone);
	const std::uint32_t before = unwind_canary::live();
	EXPECT_NE(lesh::lua::protected_call(state.L, 0, 0), 0);
	EXPECT_EQ(unwind_canary::live(), before);
}

// --- the audit's shapes, against a real shell ------------------------------------------

constexpr lesh::lua::prompt_abi kVerbs{
	&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg, &lesh_prompt_last_status,
	&lesh_prompt_set_surfaces, &lesh_prompt_save_surface, &lesh_prompt_save_module, &lesh_prompt_restore,
	&lesh_prompt_discard,
};

constexpr char32_t ctrl_g = 0x07;

class lua_unwind : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	state s;
	prompt::engine engine;

	void SetUp() override {
		lua.set_reporting(false);
		context_of(s).actions().host_prompt = &engine;
		lua.attach_editor(&context_of(s).actions(), nullptr);
		lua.attach_prompt(&kVerbs);
	}

	void TearDown() override {
		EXPECT_EQ(unwind_canary::live(), 0u) << "a scope guard outlived the case";
		EXPECT_EQ(shell.retired_alias_bodies(), 0u) << "an alias_hold was never released";
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	void file(std::string_view relative, std::string_view code) {
		const std::string path = dir.file("config/lesh/" + std::string{relative});
		std::filesystem::create_directories(std::filesystem::path{path}.parent_path());
		std::ofstream{path} << code;
	}

	void press(char32_t codepoint) { (void)step(s, key_event::of(codepoint, {})); }

	std::string render() {
		prompt::state facts;
		facts.pwd = "/";
		facts.home = "/home/u";
		engine.render_full(facts);
		return std::string{engine.output(prompt::surface_id::left)};
	}

	template <typename F>
	std::string stderr_during(F&& f) {
		::testing::internal::CaptureStderr();
		f();
		return ::testing::internal::GetCapturedStderr();
	}
};

using LuaUnwindShell = lua_unwind;

// A Lua entry the shell makes from inside a command - here a lazy command's
// load - read the globals table with `lua_getglobal`. Under a "strict" globals
// metatable that raised, on the lazy loader's thread, outside its pcall: the
// error unwound the executor's frames, `alias_hold` among them, to the
// `lesh.cmd` caller's pcall. The hold count never came back to zero, so the
// alias body retired inside it was never swept.
TEST_F(LuaUnwindShell, ALazyLoadUnderAStrictGlobalsTableCrossesNoAliasHold) {
	file("lua/strictmod.lua", "return {}");
	bool ran = false;
	const std::string err = stderr_during([&] {
		ran = run("lesh.lazy{ module = 'strictmod', commands = { 'lazycmd' } }\n"
		          "lesh.cmd('set -o leshnici')\n"
		          "lesh.cmd([[alias x='alias x=true; lazycmd']])\n"
		          "rawset(_G, 'require', nil)\n"
		          "setmetatable(_G, { __index = function(_, k) error('strict: ' .. k, 2) end })\n"
		          "status = lesh.cmd('x')\n"
		          "setmetatable(_G, nil)");
	});
	ASSERT_TRUE(ran) << lua.last_error();
	EXPECT_NE(err.find("lazy module 'strictmod': strict: require"), std::string::npos) << err;
	EXPECT_TRUE(run("assert(status == 127, status)")) << lua.last_error();
}

// `lesh.run`'s options were read with `lua_getfield`, so an `__index` on them
// raised while the blocking run's spec - its argv on the heap - was alive.
TEST_F(LuaUnwindShell, RunReadsItsOptionsRawWhileItsSpecIsAlive) {
	ASSERT_TRUE(run("local opts = setmetatable({}, { __index = function(_, k) error('opts: ' .. k) end })\n"
	                "r = lesh.api.run({ '/bin/sh', '-c', 'exit 3 # an argument too long to be inline' }, opts)"))
		<< lua.last_error();
	EXPECT_TRUE(run("assert(r.code == 3, r.code)")) << lua.last_error();
}

// `lesh.job` read `stdout`, `stderr`, `on_exit` and `lines` after the child
// had started: an `__index` raising there left a running child whose record had
// no handle, and the dispatch that later settled it raised outside any pcall.
TEST_F(LuaUnwindShell, AJobReadsItsOptionsRawAndBeforeItStarts) {
	ASSERT_TRUE(run("local opts = setmetatable({}, { __index = function(_, k)\n"
	                "  if k == 'lines' or k == 'on_exit' then error('late: ' .. k) end end })\n"
	                "h = lesh.api.job({ 'true' }, opts)\n"
	                "assert(h and h.pid > 0, tostring(h))"))
		<< lua.last_error();
	lesh::lua::jobs& jobs = *lua.shell_jobs();
	const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
	while (jobs.active() != 0 && std::chrono::steady_clock::now() < until) {
		jobs.service();
		std::this_thread::sleep_for(std::chrono::milliseconds{2});
	}
	jobs.dispatch();
	EXPECT_EQ(jobs.active(), 0u);
	EXPECT_TRUE(run("assert(not h:running())")) << lua.last_error();
}

// A hook's event table is the handler's to keep, metatable and all. The fields
// were refreshed with `lua_setfield`, so a `__newindex` on a field the handler
// had cleared raised outside the pcall, from inside the shell's hook dispatch.
TEST_F(LuaUnwindShell, AHookEventTableIsRefreshedRaw) {
	ASSERT_TRUE(run("calls = 0\n"
	                "lesh.on('chpwd', function(e)\n"
	                "  calls = calls + 1\n"
	                "  last = e.new\n"
	                "  e.old = nil\n"
	                "  setmetatable(e, { __newindex = function() error('hook table') end })\n"
	                "end)"))
		<< lua.last_error();
	lesh_hook_event cd{};
	cd.event = LESH_HOOK_CHPWD;
	cd.old_dir = "/a";
	cd.old_dir_len = 2;
	cd.new_dir = "/b";
	cd.new_dir_len = 2;
	shell.run_hooks(cd);
	shell.run_hooks(cd);
	EXPECT_TRUE(run("assert(calls == 2 and last == '/b', calls)")) << lua.last_error();
}

// The same for a prompt module's context: `arg` is nil without an argument, so
// the second render's write of it reached the module's `__newindex` - from
// inside the prompt engine, with its rendering mark set.
TEST_F(LuaUnwindShell, APromptModulesContextIsRefreshedRaw) {
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "local m = P.module('sealed', function(ctx)\n"
	                "  setmetatable(ctx, { __newindex = function() error('ctx') end })\n"
	                "  return 'ok'\n"
	                "end)\n"
	                "P.set(P(m()))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "ok");
	EXPECT_EQ(render(), "ok");
	EXPECT_EQ(lua.shell_callbacks()->module_errors("sealed"), 0u);
}

// And for a key binding's invocation table, whose `count` is nil without a
// numeric argument.
TEST_F(LuaUnwindShell, AKeyBindingsInvocationTableIsRefreshedRaw) {
	ASSERT_TRUE(run("presses = 0\n"
	                "lesh.keymap.set('emacs', 'ctrl+g', function(buf, inv)\n"
	                "  presses = presses + 1\n"
	                "  setmetatable(inv, { __newindex = function() error('inv') end })\n"
	                "end)"))
		<< lua.last_error();
	press(ctrl_g);
	press(ctrl_g);
	EXPECT_TRUE(run("assert(presses == 2, presses)")) << lua.last_error();
}

// And for a timer's event table.
TEST_F(LuaUnwindShell, ATimersEventTableIsRefreshedRaw) {
	ASSERT_TRUE(run("fired = 0\n"
	                "lesh.timer(1000, function(ev)\n"
	                "  fired = fired + 1\n"
	                "  ev.missed = nil\n"
	                "  setmetatable(ev, { __newindex = function() error('timer table') end })\n"
	                "end)"))
		<< lua.last_error();
	(void)context_of(s).loop().invoke(s, "lua_timer_0", {});
	(void)context_of(s).loop().invoke(s, "lua_timer_0", {});
	EXPECT_TRUE(run("assert(fired == 2, fired)")) << lua.last_error();
}

// `lesh.reload` marks `lesh.api.reload_undo` before the file runs. With
// `lua_setfield`, an `__newindex` on `lesh.api` raised inside `runtime::reload`:
// the journal on its stack was never destroyed and stayed attached to the key
// bindings, so the next journalled write went to a dead frame.
TEST_F(LuaUnwindShell, AReloadMarksTheApiTableRaw) {
	file("init.lua", "lesh.var.LOADED = 'yes'");
	ASSERT_TRUE(lua.run_init());
	// From a key binding: a config that is loading cannot reload.
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function()\n"
	                "  setmetatable(lesh.api, { __newindex = function() error('frozen api') end })\n"
	                "  ok, err = lesh.reload()\n"
	                "  setmetatable(lesh.api, nil)\n"
	                "end)"))
		<< lua.last_error();
	press(ctrl_g);
	EXPECT_TRUE(run("assert(ok, err)")) << lua.last_error();
	EXPECT_EQ(lua.bindings()->reload_journal(), nullptr);
	EXPECT_EQ(lua.config_generation(), 2u);
	EXPECT_TRUE(run("lesh.alias.ll = 'ls -l'")) << lua.last_error();
}

// A lazy load inside a reload asks `package.loaded` whether the module was
// there before. With `lua_getfield`, an `__index` on it raised outside the
// loader's pcall, across the executor's frames under `lesh.cmd`.
TEST_F(LuaUnwindShell, ALazyLoadInAReloadReadsPackageLoadedRaw) {
	file("lua/late.lua", "lesh.var.LATE = 'loaded'");
	file("init.lua", "lesh.lazy{ module = 'late', commands = { 'latecmd' } }");
	ASSERT_TRUE(lua.run_init());
	file("init.lua", "lesh.lazy{ module = 'late', commands = { 'latecmd' } }\n"
	                 "setmetatable(package.loaded, { __index = function(_, k)\n"
	                 "  if k == 'late' then error('loaded: ' .. k) end end })\n"
	                 "lesh.cmd('set -o leshnici; latecmd')\n"
	                 "setmetatable(package.loaded, nil)\n");
	lesh::tl::small_string error;
	(void)stderr_during([&] { EXPECT_NE(lua.reload(error, false), 2) << error; });
	EXPECT_EQ(lua.bindings()->reload_journal(), nullptr);
}

} // namespace
