#include "lua/cache.h"
#include "lua/key_bindings.h"
#include "lua/locations.h"
#include "lua/runaway_guard.h"
#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/builtins.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// The extension runtime (#258, ADR-0012): the lazy `lua_State`, init.lua, the
// bytecode cache and the first `lesh` bindings. In-process, against a real
// `shell_state` and executor; what a real session does with them is UiPty's.

namespace {

using lesh::lua::locations;
namespace cache = lesh::lua::cache;

void write(const std::string& path, std::string_view text) {
	std::filesystem::create_directories(std::filesystem::path{path}.parent_path());
	std::ofstream out{path, std::ios::binary | std::ios::trunc};
	out << text;
}

// A config directory, a cache directory, and a shell to bind to.
class lua_fixture : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state state;
	lesh::runtime::tree_walking_executor executor{pool, state};

	[[nodiscard]] locations where() const { return {dir.file("config/lesh"), dir.file("cache/luac")}; }
	[[nodiscard]] std::string init() const { return where().init_file(); }
	[[nodiscard]] std::string module(std::string_view relative) const {
		return where().module_root() + "/" + std::string{relative};
	}

	// One fresh runtime per call: what a fresh shell process would see.
	bool run_init(std::string* error = nullptr) {
		lesh::lua::runtime lua{state, executor, where()};
		lua.set_reporting(false);
		const bool ran = lua.run_init();
		if (error != nullptr)
			*error = lua.last_error();
		return ran && lua.last_error().empty();
	}

	[[nodiscard]] std::string var(std::string_view name) const {
		std::string_view value;
		return state.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}

	[[nodiscard]] std::vector<std::string> cache_files() const {
		std::vector<std::string> out;
		std::error_code ec;
		for (const auto& e : std::filesystem::directory_iterator(where().cache.view(), ec))
			out.push_back(e.path().filename().string());
		return out;
	}
};

// --- the runtime ------------------------------------------------------------

using LuaRuntime = lua_fixture;

TEST_F(LuaRuntime, NoInitLuaCreatesNoState) {
	lesh::lua::runtime lua{state, executor, where()};
	EXPECT_FALSE(lua.run_init());
	EXPECT_FALSE(lua.started());
}

TEST_F(LuaRuntime, NoConfigDirectoryMeansNoInitLua) {
	lesh::lua::runtime lua{state, executor, locations{}};
	EXPECT_FALSE(lua.run_init());
	EXPECT_FALSE(lua.started());
}

TEST_F(LuaRuntime, InitLuaRuns) {
	write(init(), "lesh.var.from_init = 'yes'\n");
	ASSERT_TRUE(run_init());
	EXPECT_EQ(var("from_init"), "yes");
}

TEST_F(LuaRuntime, ASyntaxErrorIsOneDiagnosticNamingTheFileAndLine) {
	write(init(), "lesh.var.a = 'one'\nlocal x = = 2\n");
	std::string error;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(error.rfind("init.lua:2:", 0), 0u) << error;
	EXPECT_EQ(error.find('\n'), std::string::npos) << error;
	// Nothing ran: a chunk that does not parse is not half-executed.
	EXPECT_EQ(var("a"), "<unset>");
}

TEST_F(LuaRuntime, ARuntimeErrorIsReportedAndTheStateLivesOn) {
	write(init(), "lesh.var.before = '1'\nerror('boom')\n");
	std::string error;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(error, "init.lua:2: boom");
	EXPECT_EQ(var("before"), "1");

	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	EXPECT_FALSE(lua.run_string("error('again')", "t"));
	EXPECT_TRUE(lua.run_string("lesh.var.after = '2'", "t"));
	EXPECT_EQ(var("after"), "2");
}

TEST_F(LuaRuntime, ARuntimeErrorFromCachedBytecodeKeepsItsLineNumber) {
	// The cache keeps debug info (#258 decision 2), so the second start - a hit -
	// reports the same line as the first, which parsed. A module's too.
	write(module("m.lua"), "local t = {}\n\nreturn t.missing.field\n");
	write(init(), "local x = 1\nerror('boom')\n");
	std::string error;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(error, "init.lua:2: boom");
	const uint64_t parses = cache::stats().parses;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(cache::stats().parses, parses) << "the second start was not a hit";
	EXPECT_EQ(error, "init.lua:2: boom");

	write(init(), "require('m')\n");
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(error.rfind("lua/m.lua:3:", 0), 0u) << error;
	const uint64_t warm = cache::stats().parses;
	EXPECT_FALSE(run_init(&error));
	EXPECT_EQ(cache::stats().parses, warm);
	EXPECT_EQ(error.rfind("lua/m.lua:3:", 0), 0u) << error;
}

TEST_F(LuaRuntime, ANonStringErrorStillReportsSomething) {
	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	EXPECT_FALSE(lua.run_string("error({})", "t"));
	EXPECT_EQ(lua.last_error(), "t: (error object is a table value)");
}

TEST_F(LuaRuntime, AConfigLoadIsInterpreted) {
	// #261: the engine runs, and nothing a load runs compiles unless `lesh.jit`
	// opts it in. A trace that STOPS is a compiled one; a hot loop in a marked chunk - the
	// one `run_string` loaded, a `load`ed one, a `require`d module - starts
	// none, while the same loop behind `lesh.jit` does.
	write(module("hot.lua"), "return function() local s = 0 for i = 1, 100000 do s = s + i end return s end\n");
	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	EXPECT_TRUE(lua.run_string(
		"assert(jit.status() == true)\n"
		"TRACES = 0\n"
		"jit.attach(function(what) if what == 'stop' then TRACES = TRACES + 1 end end, 'trace')\n"
		"local function hot() local s = 0 for i = 1, 100000 do s = s + i end return s end\n"
		"hot()\n"
		"load('local s = 0 for i = 1, 100000 do s = s + i end')()\n"
		"require('hot')()\n"
		"assert(TRACES == 0, 'a marked chunk compiled: ' .. TRACES)\n"
		"lesh.jit(hot)()\n"
		"assert(TRACES > 0, 'lesh.jit compiled nothing')",
		"t"))
		<< lua.last_error();
}

// #423: once the load is over, a callback compiles, and so does what it calls: a
// local helper, a module's function, a chunk it loads itself. What the config
// turned off with `jit.off` stays off.
TEST_F(LuaRuntime, WhatACallbackRunsIsCompiled) {
	write(module("hot.lua"), "return function() local s = 0 for i = 1, 1000 do s = s + i end return s end\n");
	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	ASSERT_TRUE(lua.run_string(
		"TRACES = 0\n"
		"H = function(what) if what == 'stop' then TRACES = TRACES + 1 end end\n"
		"jit.attach(H, 'trace')\n"
		"local module = require('hot')\n"
		"local function helper() local s = 0 for i = 1, 1000 do s = s + i end return s end\n"
		"local function off() local s = 0 for i = 1, 1000 do s = s + i end return s end\n"
		"jit.off(off)\n"
		"local function parent() return function() for i = 1, 1000 do end end end\n"
		"jit.off(parent, true)\n"
		"local itself = function() jit.off(true, true) return function() for i = 1, 1000 do end end end\n"
		"local inner = itself()\n"
		"local what = { helper = helper, module = module, off = off, child = parent(), inner = inner,\n"
		"  loaded = function() load('for i = 1, 1000 do end')() end }\n"
		"lesh.on('chpwd', function(ev)\n"
		"  local before = TRACES what[lesh.var.which]() lesh.var.made = TRACES - before\n"
		"end)\n"
		"module() helper()\n"
		"assert(TRACES == 0, TRACES)",
		"t"))
		<< lua.last_error();
	const auto traces = [&](const std::string& which) {
		EXPECT_TRUE(lua.run_string("lesh.var.which = '" + which + "'", "t"));
		lesh_hook_event ev{};
		ev.event = LESH_HOOK_CHPWD;
		state.run_hooks(ev);
		return std::stoi(var("made"));
	};
	EXPECT_GT(traces("helper"), 0);
	EXPECT_GT(traces("module"), 0);
	EXPECT_GT(traces("loaded"), 0);
	EXPECT_EQ(traces("off"), 0);
	EXPECT_EQ(traces("child"), 0);
	EXPECT_EQ(traces("inner"), 0);
}

// Marking a chunk allocates, below no Lua: an allocation that fails there is the
// load's error, and not a panic that ends the shell.
TEST_F(LuaRuntime, ALoadThatRunsOutOfMemoryIsAnError) {
	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	ASSERT_TRUE(lua.run_string("x = 0", "t"));
	struct failing {
		lua_Alloc real;
		void* data;
		int left;
	} at{nullptr, nullptr, 0};
	at.real = lua_getallocf(lua.lua(), &at.data);
	const lua_Alloc fails = [](void* ud, void* block, std::size_t had, std::size_t want) -> void* {
		auto& self = *static_cast<failing*>(ud);
		if (want > had && --self.left == 0)
			return nullptr;
		return self.real(self.data, block, had, want);
	};
	int refused = 0;
	for (int nth = 1; nth < 200; ++nth) {
		at.left = nth;
		lua_setallocf(lua.lua(), fails, &at);
		const bool ran = lua.run_string("local function f() end x = x + 1", "t");
		lua_setallocf(lua.lua(), at.real, at.data);
		refused += static_cast<int>(!ran);
		if (at.left > 0)
			break;
	}
	EXPECT_GT(refused, 5);
	EXPECT_TRUE(lua.run_string("assert(x > 0)", "t")) << lua.last_error();
}

// --- stopping Lua (#423) ---------------------------------------------------------

class LuaGuard : public lua_fixture {
protected:
	LuaGuard() { lua.set_reporting(false); }
	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	lesh::lua::runtime lua{state, executor, where()};
};

// Nothing a reactor or a provider may call enters Lua again (context.h refuses
// what would), but the slice does not rest on that: an entry inside that ends
// after the slice has expired does not take the hook away.
TEST_F(LuaGuard, AnEntryInsideAnExpiredSliceLeavesItsHook) {
	lua_State* const L = lua.lua();
	lua_pushlightuserdata(L, &lua);
	lua_pushcclosure(L, [](lua_State* at) -> int {
		(void)static_cast<lesh::lua::runtime*>(lua_touserdata(at, lua_upvalueindex(1)))
			->run_string("local t = os.clock() while os.clock() - t < 0.03 do end", "inner");
		return 0;
	}, 1);
	lua_setglobal(L, "inner");
	ASSERT_EQ(luaL_loadstring(L, "calls = 0 for i = 1, 20 do calls = calls + 1 inner() end"), 0);
	lesh::lua::guarded_slice slice{std::chrono::milliseconds{5}, "ran %d ms"};
	ASSERT_TRUE(lesh::lua::guard_arm(L, slice));
	EXPECT_NE(lua_pcall(L, 0, 0, 0), 0);
	EXPECT_TRUE(lesh::lua::guard_disarm(slice));
	lua_settop(L, 0);
	EXPECT_TRUE(run("assert(calls == 1, calls) assert(debug.gethook() == nil)")) << lua.last_error();
}

#ifndef NDEBUG

// SIGINT and SIGPROF at every point between two writes of the guard, and at the
// points of each other's handlers.
class signals_at {
public:
	signals_at(int first, int nth, int second, int after) {
		_signo[0] = first;
		_signo[1] = second;
		_left[0] = nth;
		_left[1] = after;
		_at = 0;
		lesh::lua::g_guard_seam = &here;
	}
	~signals_at() { lesh::lua::g_guard_seam = nullptr; }
	signals_at(const signals_at&) = delete;
	signals_at& operator=(const signals_at&) = delete;
	[[nodiscard]] static bool first_raised() { return _at > 0; }

private:
	static void here() {
		if (_at > 1 || --_left[_at] > 0)
			return;
		const int signo = _signo[_at++];
		struct sigaction now {};
		if (::sigaction(signo, nullptr, &now) == 0 && now.sa_handler != SIG_DFL)
			(void)::raise(signo);
	}
	static inline int _signo[2];
	static inline int _left[2];
	static inline int _at = 2;
};

class key_host final : public lesh::lua::binding_host {
public:
	[[nodiscard]] bool kitty_keyboard() const noexcept override { return true; }
	[[nodiscard]] bool interrupt_is_a_key() const noexcept override { return true; }
	void send_interrupts() noexcept override { ++asked; }
	void binding_suspended() noexcept override {}
	int asked = 0;
};

TEST_F(LuaGuard, ASignalBetweenAnyTwoWritesLeavesNoHook) {
	key_host host;
	ASSERT_TRUE(run("lesh.cmd('trap : INT')\n"
	                "function burn(s) local t = os.clock() while os.clock() - t < s do end end"))
		<< lua.last_error();
	const auto slice_around = [&](std::string_view code) {
		lesh::lua::guarded_slice slice{std::chrono::milliseconds{1}, "ran %d ms"};
		(void)lesh::lua::guard_arm(lua.lua(), slice);
		(void)run(code);
		(void)lesh::lua::guard_disarm(slice);
	};
	struct scenario {
		const char* name;
		bool kitty;
		bool trapped;
		bool slice;
		const char* code;
	};
	for (const scenario& one : {
		     scenario{"entry", false, false, false, "burn(0.0005)"},
		     scenario{"keyboard", true, false, false, "burn(0.03)"},
		     scenario{"slice", false, false, true, "burn(0.012)"},
		     scenario{"slice in time", false, false, true, "burn(0)"},
		     scenario{"slice and keyboard", true, false, true, "burn(0.012)"},
		     scenario{"polled slice", false, true, true, "burn(0.003)"},
		     scenario{"wait", false, false, false, "burn(0) lesh.cmd(':') burn(0) lesh.cmd(':')"},
	     }) {
		SCOPED_TRACE(one.name);
		ASSERT_TRUE(run(one.trapped ? "lesh.cmd('trap : PROF')" : "lesh.cmd('trap - PROF')"));
		lua.attach_editor(nullptr, one.kitty ? &host : nullptr);
		for (const int first : {SIGINT, SIGPROF}) {
			for (int after = 1; after <= 4; ++after) {
				for (int nth = 1; nth < 200; ++nth) {
					{
						const signals_at at{first, nth, first == SIGINT ? SIGPROF : SIGINT, after};
						if (one.slice)
							slice_around(one.code);
						else
							(void)run(one.code);
						if (!signals_at::first_raised())
							break;
					}
					state.signals().discard_pending(SIGINT);
					ASSERT_TRUE(run("assert(debug.gethook() == nil) for i = 1, 150000 do end"))
						<< "signal " << first << " at " << nth << ", the other " << after
						<< " later: " << lua.last_error();
				}
			}
		}
	}
	EXPECT_GT(host.asked, 0);
	lua.attach_editor(nullptr, nullptr);
	EXPECT_TRUE(run("lesh.cmd('trap - PROF INT')"));
}

#endif

TEST_F(LuaRuntime, LeshJitIsTheIdentityAndRefusesACFunction) {
	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	EXPECT_TRUE(lua.run_string("local f = function() end\nassert(lesh.jit(f) == f)", "t")) << lua.last_error();
	EXPECT_FALSE(lua.run_string("lesh.jit(print)", "t"));
	EXPECT_NE(lua.last_error().find("not a C function"), std::string::npos) << lua.last_error();
}

TEST_F(LuaRuntime, RequireFindsAModuleFileAndAPackageDirectory) {
	write(module("alpha.lua"), "return { name = 'alpha' }\n");
	write(module("beta/init.lua"), "return { name = 'beta' }\n");
	write(module("beta/gamma.lua"), "return { name = 'beta.gamma' }\n");
	write(init(),
	      "lesh.var.a = require('alpha').name\n"
	      "lesh.var.b = require('beta').name\n"
	      "lesh.var.c = require('beta.gamma').name\n");
	std::string error;
	ASSERT_TRUE(run_init(&error)) << error;
	EXPECT_EQ(var("a"), "alpha");
	EXPECT_EQ(var("b"), "beta");
	EXPECT_EQ(var("c"), "beta.gamma");
}

TEST_F(LuaRuntime, RequireSearchesOnlyTheConfigDirectory) {
	lesh::lua::runtime lua{state, executor, where()};
	lua.set_reporting(false);
	EXPECT_TRUE(lua.run_string(
		"assert(package.path == '" + where().module_root() + "/?.lua;" + where().module_root()
			+ "/?/init.lua')\nassert(package.cpath == nil and package.loadlib == nil)",
		"t"))
		<< lua.last_error();
	EXPECT_FALSE(lua.run_string("require('nowhere')", "t"));
	EXPECT_NE(lua.last_error().find("module 'nowhere' not found"), std::string::npos)
		<< lua.last_error();
}

// --- the standard libraries (#362) ---------------------------------------------
//
// LuaJIT's base, table, string, math, debug, bit and jit; lesh's own os, io and
// package, over calls the shell already imports.

class LuaStdlib : public lua_fixture {
protected:
	bool run(const std::string& code) {
		if (!_lua) {
			_lua = std::make_unique<lesh::lua::runtime>(state, executor, where());
			_lua->set_reporting(false);
		}
		return _lua->run_string(code, "t");
	}
	[[nodiscard]] std::string error() const { return _lua ? std::string{_lua->last_error().view()} : ""; }

private:
	std::unique_ptr<lesh::lua::runtime> _lua;
};

TEST_F(LuaStdlib, TheLibrariesOpenedAndTheOnesThatAreNot) {
	EXPECT_TRUE(run("for _, n in ipairs{'string', 'table', 'math', 'debug', 'bit', 'jit', 'coroutine',\n"
	                "                     'os', 'io', 'package'} do\n"
	                "  assert(type(_G[n]) == 'table', n)\n"
	                "  assert(package.loaded[n] == _G[n], n)\n"
	                "end\n"
	                "assert(type(require('table.new')) == 'function')\n"
	                "assert(type(require('string.buffer')) == 'table')\n"
	                "assert(not pcall(require, 'ffi'))\n"
	                "assert(not pcall(require, 'jit.profile'))\n"
	                "assert(module == nil and package.loadlib == nil and package.cpath == nil)\n"
	                "assert(os.setlocale == nil and os.tmpname == nil and io.popen ~= nil)"))
		<< error();
}

TEST_F(LuaStdlib, OsDateInUtcIsTheCalendar) {
	EXPECT_TRUE(run("assert(os.date('!%Y-%m-%d %H:%M:%S', 0) == '1970-01-01 00:00:00')\n"
	                "assert(os.date('!%Y-%m-%d %H:%M:%S', -1) == '1969-12-31 23:59:59')\n"
	                "assert(os.date('!%Y-%m-%d %a', 951782400) == '2000-02-29 Tue')\n"
	                "assert(os.date('!%Y-%m-%d', 4107542400) == '2100-03-01')\n"
	                "assert(os.date('!%Z', 0) == 'UTC')\n"
	                "local t = os.date('!*t', 951782400 + 3723)\n"
	                "assert(t.year == 2000 and t.month == 2 and t.day == 29 and t.hour == 1)\n"
	                "assert(t.min == 2 and t.sec == 3 and t.wday == 3 and t.yday == 60)\n"
	                "assert(t.isdst == false)\n"
	                "assert(os.date('') == '')"))
		<< error();
}

TEST_F(LuaStdlib, OsTimeOfOsDateIsTheSameInstant) {
	EXPECT_TRUE(run("for _, t in ipairs{0, 86399, 951782400, 1700000000, 1711846800, 1729990800,\n"
	                "                     1710054000, 1730595600, 2000000000} do\n"
	                "  local back = os.time(os.date('*t', t))\n"
	                "  assert(back == t, t .. ' came back as ' .. tostring(back))\n"
	                "end\n"
	                "assert(os.time{year = 2024, month = 13, day = 1, hour = 0}\n"
	                "       == os.time{year = 2025, month = 1, day = 1, hour = 0})\n"
	                "assert(os.time{year = 2024, month = 3, day = 0} == os.time{year = 2024, month = 2, day = 29})\n"
	                "assert(os.time{year = 2024, month = 1, day = 1} - os.time{year = 2024, month = 1, day = 1, hour = 0}\n"
	                "       == 12 * 3600)\n"
	                "assert(math.abs(os.time() - os.time(os.date('*t'))) <= 1)\n"
	                "assert(os.difftime(5, 2) == 3 and os.difftime(5) == 5)\n"
	                "local c = os.clock() assert(type(c) == 'number' and c >= 0)"))
		<< error();
	EXPECT_FALSE(run("os.time{year = 2024, month = 1}"));
	EXPECT_NE(error().find("field 'day' missing in date table"), std::string::npos) << error();
}

TEST_F(LuaStdlib, OsGetenvRemoveAndRename) {
	ASSERT_TRUE(state.set_exported("LESH_STDLIB_PROBE", "here"));
	const std::string a = dir.file("a.txt"), b = dir.file("b.txt");
	write(a, "x");
	EXPECT_TRUE(run("assert(os.getenv('LESH_STDLIB_PROBE') == 'here')\n"
	                "assert(os.getenv('LESH_STDLIB_NOT_SET') == nil)\n"
	                "assert(os.rename('" + a + "', '" + b + "'))\n"
	                "assert(io.open('" + a + "') == nil)\n"
	                "assert(os.remove('" + b + "'))\n"
	                "local ok, msg, code = os.remove('" + b + "')\n"
	                "assert(ok == nil and msg:find('b.txt: ', 1, true) and type(code) == 'number')"))
		<< error();
	::unsetenv("LESH_STDLIB_PROBE");
}

TEST_F(LuaStdlib, FilesReadWriteAndClose) {
	const std::string path = dir.file("f.txt");
	EXPECT_TRUE(run("local f = assert(io.open('" + path + "', 'w'))\n"
	                "assert(io.type(f) == 'file' and tostring(f):find('^file %('))\n"
	                "assert(f:write('one\\n', 2, '\\nthree') == f)\n"
	                "assert(f:close())\n"
	                "assert(io.type(f) == 'closed file' and tostring(f) == 'file (closed)')\n"
	                "assert(not pcall(f.write, f, 'x'))\n"
	                "f = assert(io.open('" + path + "', 'rb'))\n"
	                "assert(f:read() == 'one')\n"
	                "assert(f:read('*L') == '2\\n')\n"
	                "assert(f:read(2) == 'th' and f:read(0) == '')\n"
	                "assert(f:read('a') == 'ree')\n"
	                "assert(f:read('l') == nil and f:read('*a') == '' and f:read(1) == nil)\n"
	                "f:close()\n"
	                "local lines = {}\n"
	                "f = io.open('" + path + "')\n"
	                "for l in f:lines() do lines[#lines + 1] = l end\n"
	                "f:close()\n"
	                "for l in io.lines('" + path + "') do lines[#lines + 1] = l end\n"
	                "assert(table.concat(lines, ',') == 'one,2,three,one,2,three')\n"
	                "local none, msg, code = io.open('" + dir.file("missing") + "')\n"
	                "assert(none == nil and msg:find('missing: ', 1, true) and type(code) == 'number')\n"
	                "assert(not pcall(io.open, '" + path + "', 'rw'))\n"
	                "assert(not pcall(io.lines, '" + dir.file("missing") + "'))\n"
	                "assert(io.type(42) == nil and io.type(io.stdout) == 'file')\n"
	                "local ok, why = io.stdout:close()\n"
	                "assert(ok == nil and why == 'cannot close standard file')\n"
	                "assert(io.close() == nil)\n"
	                "assert(io.write() == io.stdout and io.stderr:write() == io.stderr)\n"
	                "assert(io.flush() and io.stdout:flush())"))
		<< error();
	EXPECT_FALSE(run("io.open('" + path + "'):read('n')"));
	EXPECT_NE(error().find("invalid format"), std::string::npos) << error();
}

TEST_F(LuaStdlib, RequireUsesPreloadLoadersAndCatchesALoop) {
	write(module("loop.lua"), "return require('loop')\n");
	write(module("quiet.lua"), "QUIET = (QUIET or 0) + 1\n");
	EXPECT_TRUE(run("package.preload.pre = function(name) return { name = name } end\n"
	                "assert(require('pre').name == 'pre' and require('pre') == require('pre'))\n"
	                "assert(require('quiet') == true and require('quiet') == true and QUIET == 1)\n"
	                "table.insert(package.loaders, function(name)\n"
	                "  if name == 'made' then return function() return 'made' end end\n"
	                "  return '\\n\\tnot made'\n"
	                "end)\n"
	                "assert(require('made') == 'made')\n"
	                "local ok, err = pcall(require, 'nowhere')\n"
	                "assert(not ok and err:find(\"no field package.preload['nowhere']\", 1, true)\n"
	                "       and err:find('nowhere.lua', 1, true) and err:find('not made', 1, true), err)\n"
	                "ok, err = pcall(require, 'loop')\n"
	                "assert(not ok and err:find(\"loop or previous error loading module 'loop'\", 1, true), err)"))
		<< error();
}

TEST_F(LuaRuntime, AModuleSyntaxErrorNamesTheModuleFile) {
	write(module("broken.lua"), "return (\n");
	write(init(), "require('broken')\n");
	std::string error;
	EXPECT_FALSE(run_init(&error));
	EXPECT_NE(error.find("lua/broken.lua:"), std::string::npos) << error;
}

// --- the bytecode cache -----------------------------------------------------

using LuaCache = lua_fixture;

TEST_F(LuaCache, TheSecondStartIsAHitAndSkipsTheParser) {
	write(init(), "lesh.var.n = tostring((tonumber(lesh.var.n) or 0) + 1)\n");
	const cache::counters before = cache::stats();
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, before.parses + 1);
	EXPECT_EQ(cache::stats().writes, before.writes + 1);
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, before.parses + 1) << "a hit went through the parser";
	EXPECT_EQ(cache::stats().hits, before.hits + 1);
	EXPECT_EQ(var("n"), "2");
	EXPECT_EQ(cache_files().size(), 1u);
}

TEST_F(LuaCache, AChangedMtimeIsAMiss) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	// Same bytes, same size; only the nanoseconds move.
	struct stat st{};
	ASSERT_EQ(::stat(init().c_str(), &st), 0);
	struct timespec times[2];
	times[0].tv_sec = 0;
	times[0].tv_nsec = UTIME_OMIT;
	times[1].tv_sec = 1'000'000'000;
	times[1].tv_nsec = 123;
	ASSERT_EQ(::utimensat(AT_FDCWD, init().c_str(), times, 0), 0);
	const uint64_t parses = cache::stats().parses;
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, parses + 1);
	// And the rewritten entry is a hit again.
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, parses + 1);
}

TEST_F(LuaCache, AChangedSizeIsAMiss) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	struct stat st{};
	ASSERT_EQ(::stat(init().c_str(), &st), 0);
	write(init(), "lesh.var.v = 'bb'\n");
	// Back to the old mtime, so only the size can tell them apart.
#if defined(__APPLE__)
	const struct timespec times[2] = {st.st_atimespec, st.st_mtimespec};
#else
	const struct timespec times[2] = {st.st_atim, st.st_mtim};
#endif
	ASSERT_EQ(::utimensat(AT_FDCWD, init().c_str(), times, 0), 0);
	const uint64_t parses = cache::stats().parses;
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, parses + 1);
	EXPECT_EQ(var("v"), "bb");
}

TEST_F(LuaCache, AnotherBuildIdIsAMiss) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	const std::string entry = cache::entry_path(where().cache, init());
	ASSERT_FALSE(entry.empty());
	std::string bytes;
	{
		std::ifstream in{entry, std::ios::binary};
		bytes.assign(std::istreambuf_iterator<char>{in}, {});
	}
	const size_t id = bytes.find(cache::build_id());
	ASSERT_NE(id, std::string::npos);
	bytes[id + 1] = bytes[id + 1] == 'X' ? 'Y' : 'X';
	write(entry, bytes);
	const uint64_t parses = cache::stats().parses;
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, parses + 1);
	EXPECT_EQ(var("v"), "a");
}

TEST_F(LuaCache, ACorruptEntryIsAMissNotAnError) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	const std::string entry = cache::entry_path(where().cache, init());
	std::string bytes;
	{
		std::ifstream in{entry, std::ios::binary};
		bytes.assign(std::istreambuf_iterator<char>{in}, {});
	}
	// The header intact, the bytecode cut in half.
	write(entry, bytes.substr(0, bytes.size() - (bytes.size() - bytes.find("\x1bLJ")) / 2));
	std::string error;
	EXPECT_TRUE(run_init(&error)) << error;
	EXPECT_EQ(var("v"), "a");
}

TEST_F(LuaCache, AnUnwritableCacheRunsUncachedAndSilently) {
	if (::geteuid() == 0)
		GTEST_SKIP() << "root ignores directory permissions";
	write(init(), "lesh.var.v = 'a'\n");
	std::filesystem::create_directories(where().cache.view());
	ASSERT_EQ(::chmod(where().cache.c_str(), 0500), 0);
	const cache::counters before = cache::stats();
	std::string error;
	EXPECT_TRUE(run_init(&error)) << error;
	EXPECT_TRUE(run_init(&error)) << error;
	EXPECT_EQ(cache::stats().parses, before.parses + 2);
	EXPECT_EQ(cache::stats().writes, before.writes);
	EXPECT_TRUE(cache_files().empty());
	EXPECT_EQ(var("v"), "a");
	(void)::chmod(where().cache.c_str(), 0700);
}

TEST_F(LuaCache, NoCacheDirectoryRunsUncached) {
	write(init(), "lesh.var.v = 'a'\n");
	lesh::lua::runtime lua{state, executor, locations{where().config, ""}};
	lua.set_reporting(false);
	const uint64_t parses = cache::stats().parses;
	EXPECT_TRUE(lua.run_init());
	EXPECT_TRUE(lua.last_error().empty()) << lua.last_error();
	EXPECT_EQ(cache::stats().parses, parses + 1);
}

TEST_F(LuaCache, TheWriteIsAtomicTempAndRename) {
	write(init(), "lesh.var.v = 'a'\n");
	ASSERT_TRUE(run_init());
	const std::string entry = cache::entry_path(where().cache, init());
	// A reader holding the old entry open...
	const int held = ::open(entry.c_str(), O_RDONLY);
	ASSERT_GE(held, 0);
	struct stat old_st{};
	ASSERT_EQ(::fstat(held, &old_st), 0);
	write(init(), "lesh.var.v = 'changed'\n");
	ASSERT_TRUE(run_init());
	// ...still holds the old, whole file: the new one was renamed over the name,
	// never written into it.
	struct stat held_st{};
	ASSERT_EQ(::fstat(held, &held_st), 0);
	EXPECT_EQ(held_st.st_size, old_st.st_size);
	struct stat new_st{};
	ASSERT_EQ(::stat(entry.c_str(), &new_st), 0);
	EXPECT_NE(new_st.st_ino, old_st.st_ino);
	::close(held);
	// And no temp file is left beside it.
	EXPECT_EQ(cache_files().size(), 1u);
}

TEST_F(LuaCache, ASyntaxErrorIsNeverCached) {
	write(init(), "local = 1\n");
	EXPECT_FALSE(run_init());
	EXPECT_TRUE(cache_files().empty());
}

TEST_F(LuaCache, RequireIsCachedResolutionAndAll) {
	write(module("pkg/init.lua"), "return 'from-init'\n");
	write(init(), "lesh.var.m = require('pkg')\n");
	ASSERT_TRUE(run_init());
	const cache::counters warm = cache::stats();
	ASSERT_TRUE(run_init());
	EXPECT_EQ(cache::stats().parses, warm.parses);
	EXPECT_EQ(cache::stats().hits, warm.hits + 2);  // init.lua and the module
	EXPECT_EQ(var("m"), "from-init");
}

TEST_F(LuaCache, ACachedResolutionYieldsToAHigherPrecedenceFile) {
	write(module("pkg/init.lua"), "return 'from-init'\n");
	write(init(), "lesh.var.m = require('pkg')\n");
	ASSERT_TRUE(run_init());
	// `pkg.lua` comes before `pkg/init.lua`, and a fresh search would find it.
	write(module("pkg.lua"), "return 'from-file'\n");
	ASSERT_TRUE(run_init());
	EXPECT_EQ(var("m"), "from-file");
}

TEST_F(LuaCache, EntryNamesAreOneEncodedFileName) {
	const std::string entry = cache::entry_path("/c", "/home/u/.config/lesh/init.lua");
	EXPECT_EQ(entry, "/c/%2Fhome%2Fu%2F.config%2Flesh%2Finit.lua");
	EXPECT_TRUE(cache::entry_path("", "/x").empty());
	EXPECT_TRUE(cache::entry_path("/c", std::string(300, 'a')).empty());
}

// --- the bindings -----------------------------------------------------------

class LuaBindings : public lua_fixture {
protected:
	lesh::lua::runtime lua{state, executor, where()};
	void SetUp() override { lua.set_reporting(false); }
	bool run(std::string_view code) { return lua.run_string(code, "t"); }
};

TEST_F(LuaBindings, SubmodulesAreBuiltOnFirstTouch) {
	EXPECT_TRUE(run("assert(rawget(lesh, 'opt') == nil)\n"
	                "local o = lesh.opt\n"
	                "assert(rawget(lesh, 'opt') == o)\n"
	                "assert(rawget(lesh, 'var') == nil)\n"
	                "assert(lesh.nonsense == nil)"))
		<< lua.last_error();
}

TEST_F(LuaBindings, CmdRunsShellCodeHereAndReturnsItsStatus) {
	EXPECT_TRUE(run("assert(lesh.cmd('x=from_shell') == 0)\n"
	                "assert(lesh.cmd('false') == 1)\n"
	                "assert(lesh.cmd('f() { return 7; }; f') == 7)"))
		<< lua.last_error();
	EXPECT_EQ(var("x"), "from_shell");
	EXPECT_EQ(state.last_status(), 7);
	// A function defined from Lua belongs to the shell.
	EXPECT_TRUE(run("assert(lesh.cmd('f') == 7)")) << lua.last_error();
}

TEST_F(LuaBindings, CmdCountsAgainstTheEvalNestingLimit) {
	// `eval` that evals itself stops at the limit with status 1, as it does
	// typed; through `lesh.cmd` it is the same nesting.
	EXPECT_TRUE(run("local s = lesh.cmd([[e='eval \"$e\"'; eval \"$e\"]])\n"
	                "assert(s ~= 0, 'status ' .. s)"))
		<< lua.last_error();
}

TEST_F(LuaBindings, CmdWantsAString) {
	EXPECT_FALSE(run("lesh.cmd({})"));
	EXPECT_NE(lua.last_error().find("bad argument #1"), std::string::npos) << lua.last_error();
}

TEST_F(LuaBindings, SourceRunsAShellFileAtTheTopLevel) {
	write(dir.file("my rc"), "alias hi='echo hi'\nsaid=yes\ntypeset -A H=(a b)\nf() { return 7; }\nfalse\n");
	ASSERT_TRUE(state.set("HOME", dir.file("")));
	const std::string home{state.home_directory()};
	ASSERT_TRUE(run("local ok, why = lesh.source('~/my rc')\n"
	                "assert(ok == true and why == nil, why)\n"
	                "assert(lesh.alias.hi == 'echo hi')\n"
	                "assert(lesh.cmd('f') == 7)\n"
	                "assert(lesh.source('" + dir.file("my rc") + "') == true)"))
		<< lua.last_error();
	EXPECT_EQ(var("said"), "yes");
}

TEST_F(LuaBindings, SourceAnswersFalseAndTheReason) {
	write(dir.file("syntax"), "one=1\nif ( ; }\n");
	write(dir.file("aborts"), "typeset -r q=1\nq=2\nnever=1\n");
	// Only a file here: `.` would find this name on $PATH.
	write(dir.file("bin/onpath"), "never=1\n");
	ASSERT_TRUE(state.set("PATH", dir.file("bin")));
	ASSERT_TRUE(run("local function no(path, want)\n"
	                "  local ok, why = lesh.source(path)\n"
	                "  assert(ok == false and why:find(want, 1, true), path .. ': ' .. tostring(why))\n"
	                "end\n"
	                "no('" + dir.file("nosuch") + "', 'No such file or directory')\n"
	                "no('" + dir.file("bin") + "', 'Is a directory')\n"
	                "no('onpath', 'No such file or directory')\n"
	                "no('$HOME/x', '$HOME/x: No such file')\n"
	                "no('" + dir.file("syntax") + "', 'stopped by an error')\n"
	                "no('" + dir.file("aborts") + "', 'stopped by an error')\n"
	                "went_on = true"))
		<< lua.last_error();
	EXPECT_TRUE(run("assert(went_on)")) << lua.last_error();
	EXPECT_EQ(var("one"), "1");
	EXPECT_EQ(var("never"), "<unset>");
	EXPECT_FALSE(executor.exit_requested());
	EXPECT_FALSE(run("lesh.source({})"));
	EXPECT_NE(lua.last_error().find("bad argument #1"), std::string::npos) << lua.last_error();
}

TEST_F(LuaBindings, VarReadsAndWritesShellVariablesWithoutExporting) {
	ASSERT_TRUE(state.set("existing", "value"));
	EXPECT_TRUE(run("assert(lesh.var.existing == 'value')\n"
	                "assert(lesh.var.never_set == nil)\n"
	                "lesh.var.fresh = 'new'\n"
	                "lesh.var.number = 42"))
		<< lua.last_error();
	EXPECT_EQ(var("fresh"), "new");
	EXPECT_EQ(var("number"), "42");
	EXPECT_FALSE(state.is_exported("fresh"));
}

TEST_F(LuaBindings, VarKeepsAnExportedNameExported) {
	ASSERT_TRUE(state.set_exported("SHARED", "old"));
	EXPECT_TRUE(run("lesh.var.SHARED = 'new'")) << lua.last_error();
	EXPECT_EQ(var("SHARED"), "new");
	EXPECT_TRUE(state.is_exported("SHARED"));
}

TEST_F(LuaBindings, EnvSeesOnlyExportedNamesAndWritesExported) {
	ASSERT_TRUE(state.set("local_only", "x"));
	ASSERT_TRUE(state.set_exported("EXPORTED", "y"));
	EXPECT_TRUE(run("assert(lesh.env.local_only == nil)\n"
	                "assert(lesh.var.local_only == 'x')\n"
	                "assert(lesh.env.EXPORTED == 'y')\n"
	                "lesh.env.NEW_ONE = 'z'"))
		<< lua.last_error();
	EXPECT_EQ(var("NEW_ONE"), "z");
	EXPECT_TRUE(state.is_exported("NEW_ONE"));
}

TEST_F(LuaBindings, NilUnsets) {
	ASSERT_TRUE(state.set_exported("GONE", "y"));
	ASSERT_TRUE(state.set("gone_too", "y"));
	EXPECT_TRUE(run("lesh.env.GONE = nil\nlesh.var.gone_too = nil")) << lua.last_error();
	EXPECT_EQ(var("GONE"), "<unset>");
	EXPECT_EQ(var("gone_too"), "<unset>");
}

TEST_F(LuaBindings, AReadonlyVariableRefusesWithALuaError) {
	ASSERT_TRUE(state.set("fixed", "1"));
	state.mark_readonly("fixed");
	EXPECT_FALSE(run("lesh.var.fixed = '2'"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.var: fixed: is read only");
	EXPECT_EQ(var("fixed"), "1");
	EXPECT_FALSE(run("lesh.env.fixed = nil"));
	EXPECT_EQ(var("fixed"), "1");
}

TEST_F(LuaBindings, ABadNameOrValueIsALuaError) {
	EXPECT_FALSE(run("lesh.var['not a name'] = 'x'"));
	EXPECT_NE(lua.last_error().find("bad variable name"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.var.ok = true"));
	EXPECT_NE(lua.last_error().find("must be a string"), std::string::npos) << lua.last_error();
}

TEST_F(LuaBindings, OptReadsAndWritesSetOptionsByName) {
	EXPECT_TRUE(run("assert(lesh.opt.errexit == false)\n"
	                "lesh.opt.errexit = true\n"
	                "lesh.opt.pipefail = true\n"
	                "assert(lesh.opt.errexit == true)"))
		<< lua.last_error();
	EXPECT_TRUE(state.opts().exit_on_error);
	EXPECT_TRUE(state.opts().pipefail);
	EXPECT_TRUE(run("lesh.opt.errexit = false")) << lua.last_error();
	EXPECT_FALSE(state.opts().exit_on_error);
}

TEST_F(LuaBindings, OptRaisesForANonBooleanAndAppliesNothing) {
	EXPECT_FALSE(run("lesh.opt.errexit = 1"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.opt: errexit: value must be a boolean, not number");
	EXPECT_FALSE(state.opts().exit_on_error);
}

TEST_F(LuaBindings, VersionNamesLeshLuaJitAndTheApiLevel) {
	EXPECT_TRUE(run("assert(type(lesh.version.lesh) == 'string')\n"
	                "assert(lesh.version.luajit:match('^LuaJIT 2%.1%.'))\n"
	                "assert(lesh.version.api == 11)"))
		<< lua.last_error();
}

// LUA 5.2 COMPATIBILITY IS ON (#316, owner 2026-12-21): the 5.2 table
// functions and metamethods a library may reach for are there.
TEST_F(LuaBindings, TheLua52CompatibilityLayerIsOn) {
	EXPECT_TRUE(run("local t = table.pack(1, nil, 3)\n"
	                "assert(t.n == 3 and select('#', table.unpack(t, 1, t.n)) == 3)\n"
	                "local seen = 0\n"
	                "for _ in pairs(setmetatable({}, { __pairs = function(s) return function(_, k)\n"
	                "  if not k then return 1, 1 end end, s, nil end })) do seen = seen + 1 end\n"
	                "assert(seen == 1, '__pairs')\n"
	                "assert(#setmetatable({}, { __len = function() return 7 end }) == 7, '__len')\n"
	                "local co, main = coroutine.running()\n"
	                "assert(co ~= nil and main == true, 'running on the main thread')"))
		<< lua.last_error();
}

// --- #276: the table forms, lesh.alias, warnings, lesh.api -----------------

// Runs `code` with stderr captured, and returns what it wrote.
class LuaConfig : public LuaBindings {
protected:
	std::string stderr_of(std::string_view code, bool* ok = nullptr) {
		::testing::internal::CaptureStderr();
		const bool ran = run(code);
		std::string err = ::testing::internal::GetCapturedStderr();
		if (ok != nullptr)
			*ok = ran;
		return err;
	}
	[[nodiscard]] std::string alias(std::string_view name) const {
		std::string_view value;
		return state.lookup_alias(name, value) ? std::string{value} : std::string{"<none>"};
	}
};

TEST_F(LuaConfig, AnUnknownOptionWarnsWithTheNearestNameAndLoadingContinues) {
	bool ok = false;
	const std::string err = stderr_of("lesh.opt.noclober = true\n"
	                                  "lesh.opt.pipefail = true\n",
	                                  &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_EQ(err, "lesh: t:1: unknown option 'noclober' (did you mean 'noclobber'?)\n");
	EXPECT_TRUE(state.opts().pipefail) << "the statement after the warning did not run";
	EXPECT_FALSE(state.opts().no_clobber);
}

// #262: the editor's settings are `set -o` rows, so each is one storage with two
// doors. A write through either is what the other reads back.
TEST_F(LuaConfig, TheEditorSettingsAreOneStorageWithTwoDoors) {
	EXPECT_TRUE(run("lesh.opt{ autosuggest = false, highlight = false, vi = true }"))
		<< lua.last_error();
	EXPECT_FALSE(state.opts().autosuggest);
	EXPECT_FALSE(state.opts().highlight);
	EXPECT_TRUE(state.opts().vi);
	EXPECT_FALSE(state.opts().emacs);

	EXPECT_TRUE(run("assert(lesh.cmd('set -o emacs -o autosuggest') == 0)\n"
	                "assert(lesh.opt.emacs == true)\n"
	                "assert(lesh.opt.vi == false, 'emacs turns vi off')\n"
	                "assert(lesh.opt.autosuggest == true)\n"
	                "assert(lesh.opt.highlight == false)"))
		<< lua.last_error();

	// The single form, and the exclusion through it.
	EXPECT_TRUE(run("lesh.opt.vi = true; lesh.opt.highlight = true")) << lua.last_error();
	EXPECT_TRUE(state.opts().vi);
	EXPECT_FALSE(state.opts().emacs);
	EXPECT_TRUE(state.opts().highlight);
}

TEST_F(LuaConfig, AMisspeltEditorSettingWarnsWithTheNearestName) {
	bool ok = false;
	const std::string err = stderr_of("lesh.opt.autosugest = false\n"
	                                  "lesh.opt{ higlight = false }\n",
	                                  &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_EQ(err, "lesh: t:1: unknown option 'autosugest' (did you mean 'autosuggest'?)\n"
	               "lesh: t:2: unknown option 'higlight' (did you mean 'highlight'?)\n");
	EXPECT_TRUE(state.opts().autosuggest);
	EXPECT_TRUE(state.opts().highlight);
}

TEST_F(LuaConfig, AnEditorSettingRaisesForANonBoolean) {
	EXPECT_FALSE(run("lesh.opt.autosuggest = 'no'"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.opt: autosuggest: value must be a boolean, not string");
	EXPECT_TRUE(state.opts().autosuggest);
}

// #262: the history variables stay variables, so `lesh.var` is their Lua
// door. A value that is not a count raises before the crossing, worded as the
// shell's refusal, and nothing in the table form applies.
TEST_F(LuaConfig, TheHistoryCountsAreVariablesThatTakeOnlyCounts) {
	EXPECT_TRUE(run("lesh.var{ SAVEHIST = 500, HISTSIZE = '20', LESH_HISTDIR = '/tmp/h' }"))
		<< lua.last_error();
	EXPECT_EQ(state.save_history(), 500u);
	EXPECT_EQ(var("HISTSIZE"), "20");
	EXPECT_EQ(var("LESH_HISTDIR"), "/tmp/h");

	EXPECT_FALSE(run("lesh.var.SAVEHIST = 'abc'"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.var: SAVEHIST: 'abc' is not a non-negative integer");
	EXPECT_FALSE(run("lesh.var{ x = 'applied?', HISTSIZE = -3 }"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.var: HISTSIZE: '-3' is not a non-negative integer");
	EXPECT_EQ(var("x"), "<unset>") << "the table form applied an entry before raising";
	EXPECT_EQ(state.save_history(), 500u);

	EXPECT_TRUE(run("lesh.var.SAVEHIST = false")) << lua.last_error();
	EXPECT_FALSE(state.save_history_set());
	// The shell's door reads what Lua wrote, and the other way round.
	EXPECT_TRUE(run("assert(lesh.cmd('SAVEHIST=0') == 0)\nassert(lesh.var.SAVEHIST == '0')"))
		<< lua.last_error();
	EXPECT_TRUE(state.save_history_set());
}

TEST_F(LuaConfig, AnUnknownOptionWithNothingCloseWarnsWithoutAGuess) {
	EXPECT_EQ(stderr_of("lesh.opt.zzzzzzzz = true"), "lesh: t:1: unknown option 'zzzzzzzz'\n");
}

TEST_F(LuaConfig, ReadingAnUnknownOptionWarnsAndReturnsNil) {
	bool ok = false;
	const std::string err = stderr_of("assert(lesh.opt.pipefial == nil)", &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_EQ(err, "lesh: t:1: unknown option 'pipefial' (did you mean 'pipefail'?)\n");
}

TEST_F(LuaConfig, TheOptionTableFormAppliesTheKnownAndWarnsPerUnknownName) {
	bool ok = false;
	const std::string err = stderr_of("\n"
	                                  "lesh.opt{ noclobber = true, pipefail = true, bogus = true, "
	                                  "errexti = false }\n",
	                                  &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_TRUE(state.opts().no_clobber);
	EXPECT_TRUE(state.opts().pipefail);
	// Sorted by name, each on the table form's own line.
	EXPECT_EQ(err, "lesh: t:2: unknown option 'bogus'\n"
	               "lesh: t:2: unknown option 'errexti' (did you mean 'errexit'?)\n");
}

TEST_F(LuaConfig, TheOptionTableFormRaisesForAWrongTypeBeforeApplyingAnything) {
	EXPECT_FALSE(run("lesh.opt{ noclobber = true, pipefail = 'yes' }"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.opt: pipefail: value must be a boolean, not string");
	EXPECT_FALSE(state.opts().no_clobber) << "an entry applied before the type error";
	EXPECT_FALSE(run("lesh.opt(true)"));
	EXPECT_NE(lua.last_error().find("expected a table"), std::string::npos) << lua.last_error();
}

// #415: every option `setopt` names, by zsh's rules - case and underscores do
// not count, and `no` turns an option around unless the whole word is one.
TEST_F(LuaConfig, OptTakesEverySetoptNameByZshsRules) {
	using lesh::runtime::zsh_opt::opt;
	EXPECT_TRUE(run("assert(lesh.opt.autocd == false)\n"
	                "lesh.opt.auto_cd = true\n"
	                "assert(lesh.opt.AUTOCD == true and lesh.opt.Auto_CD == true)\n"
	                "assert(lesh.opt.noautocd == false and lesh.opt.NO_AUTO_CD == false)"))
		<< lua.last_error();
	EXPECT_TRUE(state.opts().on(opt::autocd));
	EXPECT_TRUE(run("lesh.opt.noautocd = true\nassert(lesh.opt.autocd == false)")) << lua.last_error();
	EXPECT_FALSE(state.opts().on(opt::autocd));
	// `nomatch` and `notify` are options themselves; `nonomatch` is nomatch off.
	EXPECT_TRUE(run("assert(lesh.opt.nomatch == true and lesh.opt.notify == true)\n"
	                "lesh.opt{ extended_glob = true, NO_NOMATCH = true, nonotify = true }\n"
	                "assert(lesh.opt.nomatch == false and lesh.opt.nonomatch == true)"))
		<< lua.last_error();
	EXPECT_TRUE(state.opts().on(opt::extendedglob));
	EXPECT_FALSE(state.opts().on(opt::nomatch));
	EXPECT_FALSE(state.opts().notify);
	// zsh's `clobber` is lesh's `noclobber` turned around; an alias resolves.
	EXPECT_TRUE(run("lesh.opt.clobber = false\nassert(lesh.opt.noclobber == true)\n"
	                "lesh.opt.dot_glob = true\nassert(lesh.opt.globdots == true)"))
		<< lua.last_error();
	EXPECT_TRUE(state.opts().no_clobber);
	EXPECT_TRUE(state.opts().on(opt::globdots));
}

TEST_F(LuaConfig, AnOptionZshWillNotChangeWarnsAndChangesNothing) {
	bool ok = false;
	const std::string err = stderr_of("lesh.opt.interactive = true\n"
	                                  "assert(lesh.opt.interactive == false)",
	                                  &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_EQ(err, "lesh: t:1: can't change option 'interactive'\n");
}

TEST_F(LuaConfig, TheGuessForAnUnknownOptionComesFromEverySetoptName) {
	EXPECT_EQ(stderr_of("lesh.opt.auto_pushdd = true"),
	          "lesh: t:1: unknown option 'auto_pushdd' (did you mean 'autopushd'?)\n");
}

// THE STANDING RULE (#415, owner 2026-12-21): every option `setopt` or
// `set -o` names is `lesh.opt`'s too. Walks both tables, so a new row cannot
// land without its Lua side: each name reads a boolean, writes its opposite
// through the single form and back through the table form, and `[[ -o ]]`'s
// lookup - setopt's - agrees each time, as does its `no` form.
TEST_F(LuaConfig, EveryOptionRoundTripsThroughLeshOpt) {
	namespace zo = lesh::runtime::zsh_opt;
	std::vector<std::string> names;
	for (const auto& row : lesh::runtime::shell_state::option_table())
		if (!row.name.empty())
			names.emplace_back(row.name);
	for (size_t r = 0; r < zo::kRowCount; ++r)
		names.emplace_back(zo::at(r).name);
	const auto setopt_view = [&](const std::string& name) {
		return lesh::runtime::query_option(state, name);
	};
	using lesh::runtime::option_query;
	for (const std::string& name : names) {
		SCOPED_TRACE(name);
		const option_query before = setopt_view(name);
		ASSERT_NE(before, option_query::unknown);
		const bool was = before == option_query::on;
		const std::string lit = "'" + name + "'";
		const std::string wrote = was ? "false" : "true";
		ASSERT_EQ(stderr_of("assert(lesh.opt[" + lit + "] == " + (was ? "true" : "false") + ")\n"
		                    "assert(lesh.opt['no' .. " + lit + "] == not lesh.opt[" + lit + "])"),
		          "")
			<< lua.last_error();
		// The state options say what is true of the shell; zsh will not
		// change them, and neither does lesh.opt.
		if (name == "interactive" || name == "shinstdin" || name == "singlecommand" ||
		    name == "zle") {
			EXPECT_NE(stderr_of("lesh.opt[" + lit + "] = " + wrote), "");
			EXPECT_EQ(setopt_view(name), before);
			continue;
		}
		// Two `set -o` rows are POSIX's inert flags while setopt's word of the
		// same spelling is another thing: `set -o monitor` is the -m flag where
		// setopt's `monitor` is whether lesh does job control, and `set -o
		// nolog` is its own flag where setopt's `nolog` is zsh's alias for
		// histnofunctions. lesh.opt takes `set -o`'s, which is looked up first.
		const bool set_o_only = name == "monitor" || name == "nolog";
		ASSERT_EQ(stderr_of("lesh.opt[" + lit + "] = " + wrote + "\n"
		                    "assert(lesh.opt[" + lit + "] == " + wrote + ")"),
		          "")
			<< lua.last_error();
		if (!set_o_only)
			EXPECT_EQ(setopt_view(name), was ? option_query::off : option_query::on);
		ASSERT_EQ(stderr_of("lesh.opt{ [" + lit + "] = " + (was ? "true" : "false") + " }\n"
		                    "assert(lesh.opt[" + lit + "] == " + (was ? "true" : "false") + ")"),
		          "")
			<< lua.last_error();
		EXPECT_EQ(setopt_view(name), before);
	}
}

TEST_F(LuaConfig, AliasWritesStraightIntoTheAliasTable) {
	EXPECT_TRUE(run("lesh.alias.ll = 'ls -l'\n"
	                "assert(lesh.alias.ll == 'ls -l')\n"
	                "assert(lesh.alias.nothing == nil)"))
		<< lua.last_error();
	EXPECT_EQ(alias("ll"), "ls -l");
	EXPECT_TRUE(run("lesh.alias.ll = false")) << lua.last_error();
	EXPECT_EQ(alias("ll"), "<none>");
	EXPECT_TRUE(run("lesh.alias.gs = 'git status'\nlesh.alias.gs = nil")) << lua.last_error();
	EXPECT_EQ(alias("gs"), "<none>");
}

TEST_F(LuaConfig, TheAliasTableFormDefinesEveryEntry) {
	EXPECT_TRUE(run("lesh.alias{ a1 = 'echo one', a2 = 'echo two', ['g-'] = 'git -' }"))
		<< lua.last_error();
	EXPECT_EQ(alias("a1"), "echo one");
	EXPECT_EQ(alias("a2"), "echo two");
	EXPECT_EQ(alias("g-"), "git -");
	// And the parser sees them: the table the `alias` builtin uses.
	EXPECT_TRUE(run("assert(lesh.cmd('a1 >/dev/null') == 0)")) << lua.last_error();
}

TEST_F(LuaConfig, TheAliasTableFormRaisesBeforeApplyingAnything) {
	EXPECT_FALSE(run("lesh.alias{ ok = 'echo ok', bad = 42 }"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.alias: bad: value must be a string, false or nil, not number");
	EXPECT_EQ(alias("ok"), "<none>");
	EXPECT_FALSE(run("lesh.alias{ ['a=b'] = 'x' }"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.alias: a=b: bad alias name");
	EXPECT_FALSE(run("lesh.alias['two words'] = 'x'"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.alias: two words: bad alias name");
}

TEST_F(LuaConfig, RemovingAnAliasThatDoesNotExistWarns) {
	bool ok = false;
	const std::string err = stderr_of("lesh.alias{ keep = 'echo k', nope = false }\n"
	                                  "lesh.alias.never = false\n",
	                                  &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_EQ(alias("keep"), "echo k");
	EXPECT_EQ(err, "lesh: t:1: unknown alias 'nope'\nlesh: t:2: unknown alias 'never'\n");
}

TEST_F(LuaConfig, TheVariableAndEnvironmentTableForms) {
	ASSERT_TRUE(state.set("gone", "x"));
	ASSERT_TRUE(state.set_exported("ALSO_GONE", "y"));
	EXPECT_TRUE(run("lesh.var{ plain = 'p', count = 3, gone = false }\n"
	                "lesh.env{ EXPORTED = 'e', NUMBER = 1.5, ALSO_GONE = false }"))
		<< lua.last_error();
	EXPECT_EQ(var("plain"), "p");
	EXPECT_EQ(var("count"), "3");
	EXPECT_EQ(var("gone"), "<unset>");
	EXPECT_FALSE(state.is_exported("plain"));
	EXPECT_EQ(var("EXPORTED"), "e");
	EXPECT_EQ(var("NUMBER"), "1.5");
	EXPECT_TRUE(state.is_exported("EXPORTED"));
	EXPECT_EQ(var("ALSO_GONE"), "<unset>");
}

TEST_F(LuaConfig, FalseUnsetsInTheSingleFormToo) {
	ASSERT_TRUE(state.set("gone", "x"));
	EXPECT_TRUE(run("lesh.var.gone = false")) << lua.last_error();
	EXPECT_EQ(var("gone"), "<unset>");
}

TEST_F(LuaConfig, TheVariableTableFormRaisesForATypeOrNameBeforeApplyingAnything) {
	EXPECT_FALSE(run("lesh.var{ fine = 'x', bad = true }"));
	EXPECT_EQ(lua.last_error(),
	          "t:1: lesh.var: bad: value must be a string, a number, false or nil, not boolean");
	EXPECT_EQ(var("fine"), "<unset>");
	EXPECT_FALSE(run("lesh.env{ fine = 'x', ['1x'] = 'y' }"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.env: 1x: bad variable name");
	EXPECT_EQ(var("fine"), "<unset>");
}

TEST_F(LuaConfig, AReadonlyVariableInATableFormRaisesAndTheRestApply) {
	ASSERT_TRUE(state.set("fixed", "1"));
	state.mark_readonly("fixed");
	EXPECT_FALSE(run("lesh.var{ before = 'b', fixed = '2', after = 'a' }"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.var: fixed: is read only");
	EXPECT_EQ(var("fixed"), "1");
	EXPECT_EQ(var("before"), "b");
	EXPECT_EQ(var("after"), "a");
}

TEST_F(LuaConfig, ATableFormIsExactlyOneCrossing) {
	// Touched once first, so loading the prelude is not what is counted.
	ASSERT_TRUE(run("local _ = lesh.api")) << lua.last_error();
	for (const char* code : {
	         "lesh.alias{ a1 = 'echo 1', a2 = 'echo 2', a3 = 'echo 3', a4 = 'echo 4' }",
	         "lesh.opt{ noclobber = true, pipefail = true, nounset = false }",
	         "lesh.var{ v1 = 'a', v2 = 'b', v3 = 3, v4 = false }",
	         "lesh.env{ E1 = 'a', E2 = 'b', E3 = 'c' }",
	         "lesh.alias.single = 'echo s'",
	         "lesh.opt.xtrace = false",
	     }) {
		const uint64_t before = lesh::runtime::abi_crossings();
		ASSERT_TRUE(run(code)) << code << ": " << lua.last_error();
		EXPECT_EQ(lesh::runtime::abi_crossings() - before, 1u) << code;
	}
	// And a 600-entry table is still one.
	const uint64_t before = lesh::runtime::abi_crossings();
	ASSERT_TRUE(run("local t = {}\n"
	                "for i = 1, 600 do t['b' .. i] = 'echo ' .. i end\n"
	                "lesh.alias(t)"))
		<< lua.last_error();
	EXPECT_EQ(lesh::runtime::abi_crossings() - before, 1u);
	EXPECT_EQ(alias("b600"), "echo 600");
}

TEST_F(LuaConfig, EveryBindingRecordsTheFileAndLineThatMadeIt) {
	write(init(),
	      "-- line 1\n"
	      "lesh.alias{ ll = 'ls -l' }\n"
	      "lesh.var.EDITOR_NAME = 'vi'\n"
	      "lesh.env{ PAGER = 'less' }\n"
	      "lesh.opt.noclobber = true\n");
	std::string error;
	ASSERT_TRUE(run_init(&error)) << error;
	const auto check = [this](lesh::runtime::shell_state::origin where, uint32_t line) {
		EXPECT_EQ(state.origin_file(where), "init.lua");
		EXPECT_EQ(where.line, line);
	};
	check(state.alias_origin("ll"), 2);
	check(state.variable_origin("EDITOR_NAME"), 3);
	check(state.variable_origin("PAGER"), 4);
	check(state.option_origin("noclobber"), 5);
	// A name never written from Lua has none.
	EXPECT_EQ(state.option_origin("pipefail").file, 0u);
	EXPECT_EQ(state.variable_origin("HOME").file, 0u);
}

TEST_F(LuaConfig, TheApiLayerIsOneToOneWithNilAndAStatusName) {
	EXPECT_TRUE(run("local api = lesh.api\n"
	                "assert(api.option_name(0) == 'allexport')\n"
	                "local v, err = api.option_get('nonsense')\n"
	                "assert(v == nil and err == 'notfound', tostring(err))\n"
	                "assert(api.option_get('noclobber') == false)\n"
	                "local s, e2 = api.alias_get('missing')\n"
	                "assert(s == nil and e2 == 'notfound')\n"
	                "local n, failures = api.alias_set({ ok = 'x', nope = false })\n"
	                "assert(n == 1 and failures.nope == 'notfound' and failures.ok == nil)\n"
	                "assert(api.alias_get('ok') == 'x')\n"
	                "assert(api.var_set({ v = 'y' }) == 0)\n"
	                "assert(api.var_get('v') == 'y')\n"
	                "assert(api.env_get('v') == nil)\n"))
		<< lua.last_error();
	// A value longer than the binding's first scratch buffer: the TOOSMALL retry
	// happens inside, and never reaches Lua.
	EXPECT_TRUE(run("local long = string.rep('x', 5000)\n"
	                "lesh.var.long = long\n"
	                "assert(lesh.api.var_get('long') == long)\n"
	                "assert(lesh.var.long == long)"))
		<< lua.last_error();
	// An empty table is a batch of nothing, and still one call.
	EXPECT_TRUE(run("assert(lesh.api.alias_set({}) == 0)\nlesh.opt{}")) << lua.last_error();
	EXPECT_FALSE(run("lesh.api.var_get(42)"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.api.var_get: name must be a string, not number");
}

// --- variable reads (#446) --------------------------------------------------------

TEST_F(LuaConfig, GetenvAnswersAsLeshEnvDoesFromTheShellsTable) {
	::setenv("LESH_PROCESS_ONLY", "x", 1);
	EXPECT_TRUE(run(
		"local function both(want)\n"
		"  assert(os.getenv('GE') == want, tostring(os.getenv('GE')))\n"
		"  assert(lesh.env.GE == want, tostring(lesh.env.GE))\n"
		"end\n"
		"both(nil)\n"
		"lesh.cmd('GE=1') both(nil) assert(lesh.var.GE == '1')\n"
		"lesh.cmd('export GE') both('1')\n"
		"lesh.cmd('GE=2') both('2')\n"
		"lesh.cmd('typeset +x GE') both(nil) assert(lesh.var.GE == '2')\n"
		"lesh.cmd('export GE=3') both('3')\n"
		"lesh.cmd('unset GE') both(nil) assert(lesh.var.GE == nil)\n"
		"lesh.env{ GE = 'lua' } both('lua')\n"
		"lesh.env.GE = '' both('')\n"
		"lesh.env.GE = false both(nil)\n"
		// One value, as the C library's: `tostring(os.getenv(x))` must not raise.
		"assert(select('#', os.getenv('GE')) == 1 and select('#', os.getenv('HOME')) == 1)\n"
		"assert(os.getenv('LESH_PROCESS_ONLY') == nil)\n"))
		<< lua.last_error();
	::unsetenv("LESH_PROCESS_ONLY");
	EXPECT_FALSE(run("os.getenv()"));
	EXPECT_EQ(lua.last_error(), "t:1: bad argument #1 to 'getenv' (string expected, got no value)");
}

TEST_F(LuaConfig, AComputedOrLongOrArrayValueIsReadWhole) {
	EXPECT_TRUE(run("lesh.cmd('export LINENO')\n"
	                "lesh.cmd('f=(a b c)') assert(lesh.var.f == 'a b c' and lesh.env.f == nil)\n"
	                "lesh.cmd('typeset -A h; h[k]=v') assert(lesh.var.h == 'v')\n"
	                "lesh.cmd('path=(/a /b); export PATH')\n"
	                "assert(lesh.var.PATH == '/a:/b' and os.getenv('PATH') == '/a:/b')\n"
	                "assert(lesh.var.path == '/a /b')\n"
	                "lesh.cmd('false | true') assert(lesh.var.pipestatus == '1 0')\n"
	                "assert(lesh.var.options ~= nil)\n"
	                "lesh.cmd('readonly bare') assert(lesh.var.bare == nil or lesh.var.bare == '')\n"
	                "for _, n in ipairs{ 2047, 2048, 2049, 70000 } do\n"
	                "  local long = string.rep('x', n)\n"
	                "  lesh.env.LONG = long\n"
	                "  assert(lesh.var.LONG == long and lesh.env.LONG == long)\n"
	                "  assert(os.getenv('LONG') == long)\n"
	                "end\n"))
		<< lua.last_error();
	EXPECT_FALSE(run("return lesh.var[42]"));
	EXPECT_EQ(lua.last_error(), "t:1: lesh.var: variable name must be a string, not number");
	EXPECT_FALSE(run("local x\nx = lesh.env[true]"));
	EXPECT_EQ(lua.last_error(), "t:2: lesh.env: variable name must be a string, not boolean");
}

// `lua_pushlstring` steps the collector before it reads its argument, so a
// finalizer can replace the value being pushed. This fails when the bytes go in
// straight from the table.
TEST_F(LuaConfig, AFinalizerMayWriteTheVariableBeingRead) {
	// The restart, because the collector waits while a chunk loads (#279).
	EXPECT_TRUE(run("collectgarbage('restart')\n"
	                "local n = 0\n"
	                "local function arm()\n"
	                "  getmetatable(newproxy(true)).__gc = function()\n"
	                "    n = n + 1\n"
	                "    lesh.env.FV = string.rep(string.char(97 + n % 26), 300 + n % 5000)\n"
	                "    arm()\n"
	                "  end\n"
	                "end\n"
	                "lesh.env.FV = 'first'\n"
	                "for _ = 1, 50 do arm() end\n"
	                "for i = 1, 60000 do\n"
	                // Garbage whose own check comes before it is made, so the next
	                // step is the read's.
	                "  local garbage = { i, i, i, i }\n"
	                "  local v = i % 3 == 0 and lesh.env.FV or i % 3 == 1 and lesh.var.FV\n"
	                "    or os.getenv('FV')\n"
	                "  assert(v == 'first' or v == v:sub(1, 1):rep(#v))\n"
	                "end\n"
	                "assert(n > 100, tostring(n))\n"))
		<< lua.last_error();
}

TEST_F(LuaConfig, AScriptThatReplacedRequireAndDebugStillGetsTheApi) {
	EXPECT_TRUE(run("require = nil; debug = nil\n"
	                "lesh.alias.x = 'echo x'\n"))
		<< lua.last_error();
	EXPECT_EQ(alias("x"), "echo x");
}

TEST(LuaLocations, XdgWinsWhenAbsoluteAndHomeOtherwise) {
	const char* const saved[] = {std::getenv("HOME"), std::getenv("XDG_CONFIG_HOME"),
	                             std::getenv("XDG_CACHE_HOME")};
	const std::string keep[] = {saved[0] ? saved[0] : "", saved[1] ? saved[1] : "",
	                            saved[2] ? saved[2] : ""};
	::setenv("HOME", "/h", 1);
	::setenv("XDG_CONFIG_HOME", "/cfg", 1);
	::setenv("XDG_CACHE_HOME", "relative", 1);
	const locations a = locations::from_environment();
	EXPECT_EQ(a.config, "/cfg/lesh");
	EXPECT_EQ(a.init_file(), "/cfg/lesh/init.lua");
	EXPECT_EQ(a.module_root(), "/cfg/lesh/lua");
	EXPECT_EQ(a.cache, "/h/.cache/lesh/luac");
	::unsetenv("XDG_CONFIG_HOME");
	::unsetenv("XDG_CACHE_HOME");
	const locations b = locations::from_environment();
	EXPECT_EQ(b.config, "/h/.config/lesh");
	const char* names[] = {"HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME"};
	for (int i = 0; i < 3; ++i) {
		if (saved[i] != nullptr)
			::setenv(names[i], keep[i].c_str(), 1);
		else
			::unsetenv(names[i]);
	}
}


// --- what a config load leaves as garbage (#282) -----------------------------

class LuaCollection : public lua_fixture {
protected:
	std::optional<lesh::lua::runtime> lua;

	void SetUp() override {
		lua.emplace(state, executor, where());
		lua->set_reporting(false);
	}
	[[nodiscard]] int heap_kb() { return lua_gc(lua->lua(), LUA_GCCOUNT, 0); }
	// The slices there were; stops at 10,000, which no heap here comes near.
	int collect() {
		int slices = 0;
		while (slices < 10000 && lua->collect_slice())
			++slices;
		return slices;
	}
	// A load that drops `n` strings and the table that held them.
	static std::string garbage(int n) {
		return "local t = {} for i = 1, " + std::to_string(n) + " do t[i] = 'garbage number ' .. i end\n";
	}
};

TEST_F(LuaCollection, ALargeLoadsGarbageGoesInSlicesAndThenNothingIsOwed) {
	EXPECT_FALSE(lua->collect_slice());
	for (int n = 6000; n < 14000; n += 1371) {
		SetUp();
		write(init(), garbage(n) + "KEPT = 'kept' .. 1\n");
		ASSERT_TRUE(lua->run_init());
		ASSERT_EQ(lua->last_error(), "");
		ASSERT_GE(heap_kb(), 384) << n;
		EXPECT_GT(collect(), 1) << n;
		EXPECT_LT(heap_kb(), 250) << n;
		EXPECT_FALSE(lua->collect_slice());
	}
	ASSERT_TRUE(lua->run_string("lesh.var.KEPT = KEPT", "t"));
	EXPECT_EQ(var("KEPT"), "kept1");
}

TEST_F(LuaCollection, ALoadInTheMiddleOfACycleLosesItsGarbageToo) {
	// What the cycle had marked it keeps; a second one takes it.
	write(init(), "KEPT = {} for i = 1, 1000 do KEPT[i] = 'kept ' .. i end\n");
	ASSERT_TRUE(lua->run_init());
	(void)lua->run_string("GARBAGE = {} for i = 1, 8000 do GARBAGE[i] = 'garbage number ' .. i end", "t");
	(void)collect();
	const int with = heap_kb();
	write(init(), "GARBAGE = nil\n");
	for (int steps = 0; steps < 100; steps += 7) {
		ASSERT_TRUE(lua->run_string("GARBAGE = {} for i = 1, 8000 do GARBAGE[i] = 'garbage number ' .. i end", "t"));
		(void)lua_gc(lua->lua(), LUA_GCCOLLECT, 0);
		for (int i = 0; i < steps; ++i)
			(void)lua_gc(lua->lua(), LUA_GCSTEP, 0);
		lesh::tl::small_string error;
		ASSERT_EQ(lua->reload(error, false), 0) << error;
		EXPECT_GT(collect(), 1) << steps;
		EXPECT_LT(heap_kb(), with - 300) << steps;
	}
}

TEST_F(LuaCollection, ASmallConfigIsNotWorthACycle) {
	write(init(), "lesh.alias{ ll = 'ls -l' }\nlesh.on('chpwd', function() end)\n");
	ASSERT_TRUE(lua->run_init());
	EXPECT_FALSE(lua->collect_slice());
}

TEST_F(LuaCollection, ACollectorTheUserStoppedStaysStopped) {
	write(init(), "collectgarbage('stop')\n" + garbage(8000));
	ASSERT_TRUE(lua->run_init());
	const int before = heap_kb();
	EXPECT_FALSE(lua->collect_slice());
	EXPECT_EQ(heap_kb(), before);
	EXPECT_EQ(lua_gc(lua->lua(), LUA_GCISRUNNING, 0), 0);
}

TEST_F(LuaCollection, TheCollectorWaitsForALoadWithinABudget) {
	// 7 MB of garbage in 64 KB pieces: none of it is collected in the load. 40 MB:
	// the collector has begun again at 8, and the heap stays near that.
	const auto churn = [](int megabytes) {
		return "PEAK = 0\nfor i = 1, " + std::to_string(megabytes * 16) + " do\n"
			"  local s = ('x'):rep(65536 - i)\n"
			"  PEAK = math.max(PEAK, collectgarbage('count'))\n"
			"end\n"
			"lesh.var.PEAK = math.floor(PEAK / 1024)\n";
	};
	write(init(), churn(7));
	ASSERT_TRUE(lua->run_init());
	ASSERT_EQ(lua->last_error(), "");
	EXPECT_GE(std::stoi(var("PEAK")), 7);
	(void)collect();
	EXPECT_LT(heap_kb(), 384);
	// And not outside a load: the collector is in its normal mode again.
	ASSERT_TRUE(lua->run_string("lesh.opt.leshnici = true\nlesh.builtin('churn', function()\n" + churn(40) + "return 0 end)", "t"));
	ASSERT_EQ(lua->run_command("churn"), 0);
	EXPECT_LT(std::stoi(var("PEAK")), 6);
	write(init(), churn(40));
	lesh::tl::small_string error;
	ASSERT_EQ(lua->reload(error, false), 0) << error;
	EXPECT_GE(std::stoi(var("PEAK")), 7);
	EXPECT_LT(std::stoi(var("PEAK")), 25);
}

TEST_F(LuaCollection, AReloadsGarbageGoesTooAndAFailedOnesAsWell) {
	write(init(), "X = 1\n");
	ASSERT_TRUE(lua->run_init());
	EXPECT_FALSE(lua->collect_slice());
	lesh::tl::small_string error;
	for (const char* last : {"", "error('no')\n"}) {
		write(init(), garbage(8000) + last);
		EXPECT_EQ(lua->reload(error, false), *last == '\0' ? 0 : 2);
		EXPECT_GT(collect(), 1);
		EXPECT_LT(heap_kb(), 250);
	}
}

TEST_F(LuaCollection, AFinalizerInASliceMayNotRunACommand) {
	// It runs on the idle fiber, behind the prompt.
	write(init(), garbage(8000) +
		"local p = newproxy(true)\n"
		"getmetatable(p).__gc = function()\n"
		"  lesh.var.FINALIZED = 'yes'\n"
		"  local ok, why = pcall(lesh.cmd, 'RAN=yes')\n"
		"  lesh.var.WHY = tostring(why)\n"
		"  error('from the finalizer')\n"
		"end\n");
	ASSERT_TRUE(lua->run_init());
	::testing::internal::CaptureStderr();
	EXPECT_GT(collect(), 1);
	EXPECT_NE(::testing::internal::GetCapturedStderr().find("from the finalizer"), std::string::npos);
	EXPECT_EQ(var("FINALIZED"), "yes");
	EXPECT_EQ(var("RAN"), "<unset>");
	EXPECT_NE(var("WHY").find("must not fork or wait"), std::string::npos) << var("WHY");
	EXPECT_LT(heap_kb(), 384);
}

} // namespace
