#include "substrate/version.h"
#include "lua/bindings.h"
#include "lua/builtin_input.h"
#include "leshtl/small_string.h"

#include "lua/api.h"
#include "lua/callbacks.h"
#include "lua/check.h"
#include "lua/context.h"
#include "lua/key_bindings.h"
#include "lua/abbr.h"
#include "lua/plugins.h"
#include "lua/prelude.h"
#include "lua/protected.h"
#include "lua/runtime.h"
#include "lua/sound.h"
#include "lua/term.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "luajit.h"
}

#include <algorithm>
#include <iterator>
#include <string_view>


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
// 9: one handle shape, :close() and :alive(), on hooks, timers, jobs, builtins
//    and reactors; :off, :stop and :running are gone (#316).
// 10: lesh.source (#486).
// 11: lesh.plugins (#519).
// 12: lesh.abbr (#383).
constexpr int kApiLevel = 12;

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
	if (self.bindings() != nullptr)
		refuse_unless_allowed(L, self.bindings()->current(), needs::fork, "lesh.cmd");
	// A CHECK RUNS NO SHELL CODE (ADR-0013): counted, and answered 0.
	if (check_counts* const counts = self.bindings() != nullptr ? self.bindings()->check() : nullptr;
	    counts != nullptr) {
		++counts->commands;
		lua_pushinteger(L, 0);
		return 1;
	}
	// FROM A TASK AT THE PROMPT (#316) the editor's frame is on the screen and
	// the terminal is raw: the task yields, and the host runs the command as it
	// runs `bind -x` - frame erased, terminal handed over - and resumes the task
	// with the status. Elsewhere it runs here.
	if (self.bindings() != nullptr && self.bindings()->suspend_command(L, source))
		return lua_yield(L, 0);
	builtin_input::release_here();
	lua_pushinteger(L, self.run_command(source));
	return 1;
}

// --- lesh.source (#486) -------------------------------------------------------
//
// `source(path) -> true` or `false, reason`: a shell file, run at the shell's
// top level. `lesh.cmd`'s rules and its suspension.

int source(lua_State* L) {
	const std::string_view path = check_string(L, 1);
	runtime& self = owner(L);
	if (self.bindings() != nullptr) {
		refuse_unless_allowed(L, self.bindings()->current(), needs::fork, "lesh.source");
		if (check_counts* const counts = self.bindings()->check(); counts != nullptr) {
			++counts->sources;
			lua_pushboolean(L, 1);
			return 1;
		}
		if (self.bindings()->suspend_command(L, path, true))
			return lua_yield(L, 0);
	}
	// The reason from the runtime's buffer: nothing in this frame has a
	// destructor.
	builtin_input::release_here();
	const bool ran = self.source_for_lua(path);
	lua_pushboolean(L, static_cast<int>(ran));
	if (ran)
		return 1;
	const tl::small_string& error = self.source_error();
	lua_pushlstring(L, error.data(), error.size());
	return 2;
}

// --- lesh.in_subshell (#433) -------------------------------------------------
//
// `in_subshell() -> boolean`: whether the code runs in a subshell - a `$( )` or
// `( )` the shell runs in itself, or a forked child. Read off the running Lua
// command's builtin context, or, outside one, off the shell's prepared
// context: one field either way. A Lua command can tell `x=$(mycmd)` from
// `mycmd` without a fork to tell it, because there is none.

int in_subshell(lua_State* L) {
	runtime& self = owner(L);
	const callbacks* const calls = self.shell_callbacks();
	const lesh_builtin_context* ctx = calls != nullptr ? calls->builtin_context() : nullptr;
	if (ctx == nullptr)
		ctx = &self.shell().builtin_context_for_call();
	lua_pushboolean(L, ctx->in_subshell != 0);
	return 1;
}

// --- lesh.reload (#277) -----------------------------------------------------
//
// Not a `lesh.api` verb either, for `lesh.cmd`'s reason: it runs a file, which
// no shell-state verb does.

int reload(lua_State* L) {
	runtime& self = owner(L);
	if (self.bindings() != nullptr)
		refuse_unless_allowed(L, self.bindings()->current(), needs::reload, "lesh.reload");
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
	self.loaded(L);
	push_api(L, lesh::runtime::abi_handle(self.shell()), *self.bindings(), *self.shell_callbacks(),
	         *self.shell_timers(), *self.shell_jobs(), *self.lazy_modules());
	lua_getfield(L, LUA_REGISTRYINDEX, "lesh.getinfo");
	lua_pushboolean(L, self.bindings()->check() != nullptr ? 1 : 0);
	lua_call(L, 5, 2);
	lua_setfield(L, LUA_REGISTRYINDEX, "lesh.unregistered_modules");   // false but in a check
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
	} else if (key == "source") {
		lua_pushlightuserdata(L, &self);
		lua_pushcclosure(L, source, 1);
	} else if (key == "reload") {
		lua_pushlightuserdata(L, &self);
		lua_pushcclosure(L, reload, 1);
	} else if (key == "in_subshell") {
		lua_pushlightuserdata(L, &self);
		lua_pushcclosure(L, in_subshell, 1);
	} else if (key == "abbr") {
		push_abbr(L, self.shell(), *self.bindings());
	} else if (key == "plugins") {
		// `lesh.plugins` (#519): built in C, without the prelude.
		push_plugins(L, self.shell(), *self.bindings());
	} else if (std::ranges::find(kPreludeNames, key) != std::end(kPreludeNames)) {
		push_prelude(L, self);
		lua_pushvalue(L, 2);
		lua_rawget(L, -2);
		lua_remove(L, -2);
	} else if (key == "term") {
		// `lesh.term` (#410): built in C, without the prelude.
		push_term(L, *self.bindings());
	} else if (key == "sound") {
		// `require("lesh.sound")` under its alias (#416): the same table.
		push_sound(L);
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
