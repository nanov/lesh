#include "lua/bindings.h"

#include "lua/api.h"
#include "lua/callbacks.h"
#include "lua/check.h"
#include "lua/key_bindings.h"
#include "lua/prelude.h"
#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "luajit.h"
}

#include <string_view>

#ifndef LESH_VERSION
#define LESH_VERSION "dev"
#endif

namespace lesh::lua {

namespace {

// Bumped when the `lesh` table's shape changes, so an init.lua can test for a
// binding before it uses one. 2: lesh.api, lesh.alias and the table forms (#276).
// 3: keys, actions, keymaps, the theme and lesh.run (#259).
// 4: lesh.on, lesh.builtin, lesh.prompt and lesh.styles (#260).
// 5: lesh.timer, lesh.sleep, lesh.async, lesh.job and lesh.reactor (#261).
// 6: lesh.opt.vi, .emacs, .autosuggest and .highlight as real settings (#262).
// 7: lesh.keymap.list, lesh.action.list, lesh.hooks.list and lesh.lazy (#277).
constexpr int kApiLevel = 7;

runtime& owner(lua_State* L) {
	return *static_cast<runtime*>(lua_touserdata(L, lua_upvalueindex(1)));
}

std::string_view check_string(lua_State* L, int index) {
	size_t n = 0;
	const char* const s = luaL_checklstring(L, index, &n);
	return {s, n};
}

// --- lesh.cmd ---------------------------------------------------------------
//
// Not a `lesh.api` verb: it runs shell code through the executor, which the
// shell-state verbs do not reach, and shell code will be able to call back
// into Lua (#260's hooks and builtins), which a lua_CFunction may do.

int cmd(lua_State* L) {
	const std::string_view source = check_string(L, 1);
	runtime& self = owner(L);
	if (self.shell_callbacks() != nullptr && self.shell_callbacks()->in_module())
		luaL_error(L, "lesh.cmd is not available in a prompt module: it must not fork or wait");
	if (self.bindings() != nullptr && self.bindings()->in_reactor(L))
		luaL_error(L, "lesh.cmd is not available in a reactor: it must not fork or wait");
	// A CHECK RUNS NO SHELL CODE (ADR-0013): counted, and answered 0.
	if (check_counts* const counts = self.bindings() != nullptr ? self.bindings()->check() : nullptr;
	    counts != nullptr) {
		++counts->commands;
		lua_pushinteger(L, 0);
		return 1;
	}
	const int status = self.executor().run_eval(source);
	self.shell().set_last_status(status);
	lua_pushinteger(L, status);
	return 1;
}

// --- lesh.api and the prelude (#276) -----------------------------------------

// Pushes the prelude's module table, loading it on the first call: `lesh.api`
// (api.cpp, lua_CFunctions over the shell-state verbs) and the `lesh.*` half
// written in Lua over it. `debug.getinfo` was captured when the state was
// created, so a script that replaced `debug` before its first touch does not
// break it.
void push_prelude(lua_State* L, runtime& self) {
	lua_getfield(L, LUA_REGISTRYINDEX, "lesh.prelude");
	if (!lua_isnil(L, -1))
		return;
	lua_pop(L, 1);
	if (luaL_loadbuffer(L, kPrelude.data(), kPrelude.size(), "=lesh") != 0)
		lua_error(L);
	interpret_only(L);
	push_api(L, lesh::runtime::abi_handle(self.shell()), *self.bindings(), *self.shell_callbacks(),
	         *self.shell_timers(), *self.shell_jobs(), *self.lazy_modules());
	lua_getfield(L, LUA_REGISTRYINDEX, "lesh.getinfo");
	lua_call(L, 2, 1);
	lua_pushvalue(L, -1);
	lua_setfield(L, LUA_REGISTRYINDEX, "lesh.prelude");
}

// --- the lazy root ----------------------------------------------------------

// `lesh.<key>`, built on first touch and then stored in the table itself, so
// the second touch is a plain table read that never reaches here.
int lesh_index(lua_State* L) {
	const std::string_view key = check_string(L, 2);
	runtime& self = owner(L);
	if (key == "cmd") {
		lua_pushlightuserdata(L, &self);
		lua_pushcclosure(L, cmd, 1);
	} else if (key == "api" || key == "opt" || key == "var" || key == "env" || key == "alias"
	           || key == "keys" || key == "actions" || key == "keymaps" || key == "keymap"
	           || key == "action" || key == "theme" || key == "run" || key == "on"
	           || key == "builtin" || key == "prompt" || key == "styles" || key == "timer"
	           || key == "sleep" || key == "async" || key == "job" || key == "reactor" || key == "jit"
	           || key == "hooks" || key == "lazy") {
		push_prelude(L, self);
		lua_pushvalue(L, 2);
		lua_rawget(L, -2);
		lua_remove(L, -2);
	} else if (key == "version") {
		lua_createtable(L, 0, 3);
		lua_pushliteral(L, LESH_VERSION);
		lua_setfield(L, -2, "lesh");
		lua_pushliteral(L, LUAJIT_VERSION);
		lua_setfield(L, -2, "luajit");
		lua_pushinteger(L, kApiLevel);
		lua_setfield(L, -2, "api");
	} else {
		lua_pushnil(L);
		return 1;
	}
	lua_pushvalue(L, 2);
	lua_pushvalue(L, -2);
	lua_rawset(L, 1);
	return 1;
}

} // namespace

void install_lesh_global(lua_State* L, runtime& owner_) {
	// What the prelude needs from the standard library, taken before user code
	// can replace it. A reference costs nothing; the prelude itself loads only
	// when a script first touches what it defines.
	lua_getglobal(L, "debug");
	lua_getfield(L, -1, "getinfo");
	lua_setfield(L, LUA_REGISTRYINDEX, "lesh.getinfo");
	lua_pop(L, 1);

	lua_newtable(L);
	lua_newtable(L);
	lua_pushlightuserdata(L, &owner_);
	lua_pushcclosure(L, lesh_index, 1);
	lua_setfield(L, -2, "__index");
	lua_setmetatable(L, -2);
	lua_setglobal(L, "lesh");
}

} // namespace lesh::lua
