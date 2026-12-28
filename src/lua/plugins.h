#pragma once

// `lesh.plugins{ "git", "docker", git = { except = { "g" } } }` (#519): the alias
// packs of runtime/alias_packs.h by name.
//
// THE CALL ONLY MARKS THEM. It is one C function without the prelude, `lesh.term`'s
// way: it reads its table twice, once to find every mistake and once to set the
// marks, so a wrong call changes nothing. No alias is made and nothing is kept in
// Lua. A pack named again adds to what `except` leaves out.
//
// A LAZY ROOT KEY: nothing here exists until a config says `lesh.plugins`.

struct lua_State;

namespace lesh::runtime {
class shell_state;
}

namespace lesh::lua {

class key_bindings;

// Pushes the function.
void push_plugins(lua_State* L, ::lesh::runtime::shell_state& shell, key_bindings& bindings);

} // namespace lesh::lua
