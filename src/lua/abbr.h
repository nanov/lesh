#pragma once

// `lesh.abbr` (#383): the abbreviations of runtime/abbreviations.h from Lua, a table
// that can be called, as `lesh.alias` is.
//
//   lesh.abbr{ gco = "git checkout", L = { "| less", position = "anywhere" } }
//   lesh.abbr.co = { "checkout", command = "git" }
//
// Built in C without the prelude, and a lazy root key: nothing here exists until a
// config says `lesh.abbr`. A call reads its table twice, `lesh.plugins`'s way: once to
// find every mistake and once to write, so a wrong one changes nothing.
//
// Nothing is kept in Lua: `abbr` in a shell file and this write the same table, and a
// name read here is the row that was defined last.

struct lua_State;

namespace lesh::runtime {
class shell_state;
}

namespace lesh::lua {

class key_bindings;

// Pushes the table.
void push_abbr(lua_State* L, ::lesh::runtime::shell_state& shell, key_bindings& bindings);

} // namespace lesh::lua
