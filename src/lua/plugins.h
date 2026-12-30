#pragma once

// `lesh.plugins{ "git", "docker", git = { except = { "g" } } }` (#519): the alias
// packs of runtime/alias_packs.h by name.
//
// THE CALL ONLY MARKS THEM. It is one C function without the prelude, `lesh.term`'s
// way: it reads its table twice, once to find every mistake and once to set the
// marks, so a wrong call changes nothing. No alias is made and nothing is kept in
// Lua. A pack named again adds to what `except` leaves out.
//
// A PLUGIN OF THE USER'S OWN (#540) stands beside them, `mything = { keys = {
// "ctrl+t" } }`, and is the file `lua/plugins/mything.lua`. Which of the two an entry
// is: a bare string is a pack of lesh; so is a name that a pack has, and only `except`
// goes with it; any other name with a table is the user's own. Those go to the prelude,
// which a config with packs alone does not load, and from there to `lazy`, the loader
// that `lesh.lazy` uses.
//
// ONE MISTAKE DOES NOT RAISE: an own plugin named as a pack is. A new lesh may bring a
// pack of a name that the user's file has had for years, and that must not cut off the
// rest of his init.lua. It is reported, and neither of the two is turned on by it.
//
// A LAZY ROOT KEY: nothing here exists until a config says `lesh.plugins`.

struct lua_State;

namespace lesh::lua {

class runtime;

// Pushes the function.
void push_plugins(lua_State* L, runtime& owner);

} // namespace lesh::lua
