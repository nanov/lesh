#include "lua/bindings.h"

#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "luajit.h"
}

#include <string>
#include <string_view>

#ifndef LESH_VERSION
#define LESH_VERSION "dev"
#endif

namespace lesh::lua {

namespace {

// Bumped when the `lesh` table's shape changes, so an init.lua can test for a
// binding before it uses one.
constexpr int kApiLevel = 1;

using lesh::runtime::shell_state;

runtime& owner(lua_State* L) {
	return *static_cast<runtime*>(lua_touserdata(L, lua_upvalueindex(1)));
}

std::string_view check_string(lua_State* L, int index) {
	size_t n = 0;
	const char* const s = luaL_checklstring(L, index, &n);
	return {s, n};
}

bool is_name(std::string_view name) {
	if (name.empty() || (name[0] >= '0' && name[0] <= '9'))
		return false;
	for (const char c : name)
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	return true;
}

// Each error builds its message BEFORE `luaL_error` unwinds, so no C++ object
// with a destructor is live across the raise.
[[noreturn]] int raise(lua_State* L, const std::string& message) {
	lua_pushlstring(L, message.data(), message.size());
	luaL_where(L, 1);
	lua_insert(L, -2);
	lua_concat(L, 2);
	lua_error(L);
	__builtin_unreachable();
}

// --- lesh.cmd ---------------------------------------------------------------

int cmd(lua_State* L) {
	const std::string_view source = check_string(L, 1);
	runtime& self = owner(L);
	const int status = self.executor().run_eval(source);
	self.shell().set_last_status(status);
	lua_pushinteger(L, status);
	return 1;
}

// --- lesh.var and lesh.env --------------------------------------------------

// Upvalue 2 is a boolean: true for `env`, which reads only exported names and
// writes with the export flag set.
int variable_index(lua_State* L) {
	const std::string_view name = check_string(L, 2);
	shell_state& state = owner(L).shell();
	const bool env = lua_toboolean(L, lua_upvalueindex(2)) != 0;
	std::string_view value;
	if (!state.lookup(name, value) || (env && !state.is_exported(name))) {
		lua_pushnil(L);
		return 1;
	}
	lua_pushlstring(L, value.data(), value.size());
	return 1;
}

int variable_newindex(lua_State* L) {
	const std::string_view name = check_string(L, 2);
	const bool env = lua_toboolean(L, lua_upvalueindex(2)) != 0;
	const char* const which = env ? "lesh.env" : "lesh.var";
	if (!is_name(name))
		raise(L, std::string{which} + ": " + std::string{name} + ": bad variable name");
	shell_state& state = owner(L).shell();
	bool ok = true;
	if (lua_isnil(L, 3)) {
		ok = state.unset(name);
	} else if (lua_type(L, 3) == LUA_TSTRING || lua_type(L, 3) == LUA_TNUMBER) {
		size_t n = 0;
		const char* const s = lua_tolstring(L, 3, &n);
		ok = env ? state.set_exported(name, {s, n}) : state.set(name, {s, n});
	} else {
		raise(L, std::string{which} + ": " + std::string{name} + ": value must be a string, a number or nil, not "
		             + luaL_typename(L, 3));
	}
	if (!ok)
		raise(L, std::string{which} + ": " + std::string{name} + ": is read only");
	return 0;
}

void push_variables(lua_State* L, runtime& self, bool env) {
	lua_newtable(L);
	lua_newtable(L);
	lua_pushlightuserdata(L, &self);
	lua_pushboolean(L, env ? 1 : 0);
	lua_pushcclosure(L, variable_index, 2);
	lua_setfield(L, -2, "__index");
	lua_pushlightuserdata(L, &self);
	lua_pushboolean(L, env ? 1 : 0);
	lua_pushcclosure(L, variable_newindex, 2);
	lua_setfield(L, -2, "__newindex");
	lua_setmetatable(L, -2);
}

// --- lesh.opt ---------------------------------------------------------------

const shell_state::option_descriptor* find_option(std::string_view name) {
	for (const auto& row : shell_state::option_table())
		if (!row.name.empty() && row.name == name)
			return &row;
	return nullptr;
}

int option_index(lua_State* L) {
	const std::string_view name = check_string(L, 2);
	const auto* const row = find_option(name);
	if (row == nullptr)
		raise(L, "lesh.opt: " + std::string{name} + ": no such option");
	lua_pushboolean(L, owner(L).shell().opts().*(row->field) ? 1 : 0);
	return 1;
}

int option_newindex(lua_State* L) {
	const std::string_view name = check_string(L, 2);
	if (find_option(name) == nullptr)
		raise(L, "lesh.opt: " + std::string{name} + ": no such option");
	if (lua_type(L, 3) != LUA_TBOOLEAN)
		raise(L, "lesh.opt: " + std::string{name} + ": value must be a boolean, not "
		             + luaL_typename(L, 3));
	// The same table `set -o` writes through, so the two cannot disagree.
	(void)shell_state::apply_option_name(owner(L).shell().opts(), name, lua_toboolean(L, 3) != 0);
	return 0;
}

void push_options(lua_State* L, runtime& self) {
	lua_newtable(L);
	lua_newtable(L);
	lua_pushlightuserdata(L, &self);
	lua_pushcclosure(L, option_index, 1);
	lua_setfield(L, -2, "__index");
	lua_pushlightuserdata(L, &self);
	lua_pushcclosure(L, option_newindex, 1);
	lua_setfield(L, -2, "__newindex");
	lua_setmetatable(L, -2);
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
	} else if (key == "var") {
		push_variables(L, self, false);
	} else if (key == "env") {
		push_variables(L, self, true);
	} else if (key == "opt") {
		push_options(L, self);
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
	lua_newtable(L);
	lua_newtable(L);
	lua_pushlightuserdata(L, &owner_);
	lua_pushcclosure(L, lesh_index, 1);
	lua_setfield(L, -2, "__index");
	lua_setmetatable(L, -2);
	lua_setglobal(L, "lesh");
}

} // namespace lesh::lua
