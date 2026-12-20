#include "lua/bindings.h"
#include "leshtl/small_string.h"

#include "lua/api.h"
#include "lua/callbacks.h"
#include "lua/check.h"
#include "lua/key_bindings.h"
#include "lua/prelude.h"
#include "lua/protected.h"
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
// 8: lesh.reload (#277).
constexpr int kApiLevel = 8;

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
	// Phase 2 is the shell itself: every entry it makes back into Lua is
	// protected, so nothing raises out of it (#361).
	int status = 0;
	{
		const no_raise phase_two;
		status = self.executor().run_eval(source);
		self.shell().set_last_status(status);
	}
	lua_pushinteger(L, status);
	return 1;
}

// --- lesh.reload (#277) -----------------------------------------------------
//
// Not a `lesh.api` verb either, for `lesh.cmd`'s reason: it runs a file, which
// no shell-state verb does.

// Raises `message` at the Lua caller's file:line.
int raise_at_caller(lua_State* L, const char* message) {
	lua_Debug ar;
	if (lua_getstack(L, 1, &ar) != 0 && lua_getinfo(L, "Sl", &ar) != 0 && ar.currentline > 0)
		lua_pushfstring(L, "%s:%d: %s", ar.short_src, ar.currentline, message);
	else
		lua_pushstring(L, message);
	return lua_error(L);
}

int reload(lua_State* L) {
	runtime& self = owner(L);
	if (self.shell_callbacks() != nullptr && self.shell_callbacks()->in_module())
		return raise_at_caller(L, "lesh.reload is not available in a prompt module");
	if (self.bindings() != nullptr && self.bindings()->in_reactor(L))
		return raise_at_caller(L, "lesh.reload is not available in a reactor");
	if (self.bindings() != nullptr && self.bindings()->in_config())
		return raise_at_caller(L, "lesh.reload: not while a config is loading");
	// Phase 2, and phase 3 from the runtime's buffer: nothing in this frame
	// has a destructor.
	if (self.reload_for_lua() == 2) {
		const tl::small_string& error = self.reload_error();
		lua_pushnil(L);
		lua_pushlstring(L, error.data(), error.size());
		return 2;
	}
	lua_pushboolean(L, 1);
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
	// Loaded in the middle of a reload: its tables are the reload's too.
	if (self.bindings()->reload_journal() != nullptr)
		prelude_undo_begin(L);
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
	} else if (key == "reload") {
		lua_pushlightuserdata(L, &self);
		lua_pushcclosure(L, reload, 1);
	} else if (key == "api" || key == "opt" || key == "var" || key == "env" || key == "alias"
	           || key == "keys" || key == "actions" || key == "keymaps" || key == "keymap"
	           || key == "action" || key == "theme" || key == "run" || key == "on"
	           || key == "builtin" || key == "prompt" || key == "styles" || key == "timer"
	           || key == "sleep" || key == "async" || key == "job" || key == "reactor" || key == "jit"
	           || key == "complete" || key == "banner"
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

namespace {

// Pushes `lesh.api`, or nothing and false when the prelude is not loaded.
// Raw, as everything that touches it below is (#361): `lesh.api` is a table
// the user can give a metatable, and `runtime::reload` calls these with its
// journal on the stack.
bool push_loaded_api(lua_State* L) {
	lua_getfield(L, LUA_REGISTRYINDEX, "lesh.prelude");
	if (!lua_istable(L, -1)) {
		lua_pop(L, 1);
		return false;
	}
	raw_get_field(L, -1, "api");
	lua_remove(L, -2);
	if (!lua_istable(L, -1)) {
		lua_pop(L, 1);
		return false;
	}
	return true;
}

} // namespace

void prelude_undo_begin(lua_State* L) {
	if (!push_loaded_api(L))
		return;
	lua_newtable(L);
	raw_set_field(L, -2, "reload_undo");
	lua_pop(L, 1);
}

void prelude_undo_end(lua_State* L, bool rollback) {
	if (L == nullptr || !push_loaded_api(L))
		return;
	const int api = lua_gettop(L);
	raw_get_field(L, api, "reload_undo");
	const int undo = lua_gettop(L);
	if (rollback && lua_istable(L, undo)) {
		raw_get_field(L, undo, "n");
		const auto n = static_cast<int>(lua_tointeger(L, -1));
		lua_pop(L, 1);
		for (int at = n - 2; at >= 1; at -= 3) {
			lua_rawgeti(L, undo, at);       // the table
			lua_rawgeti(L, undo, at + 1);   // the key
			lua_rawgeti(L, undo, at + 2);   // the value, or the list for nil
			if (lua_rawequal(L, -1, undo) != 0) {
				lua_pop(L, 1);
				lua_pushnil(L);
			}
			lua_rawset(L, -3);
			lua_pop(L, 1);
		}
	}
	lua_pushnil(L);
	raw_set_field(L, api, "reload_undo");
	lua_settop(L, api - 1);
}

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
