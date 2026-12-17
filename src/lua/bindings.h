#pragma once

// The `lesh` global (#258, ADR-0012): a table whose submodules are built the
// first time a script touches them, behind `__index` (ADR-0006's "attack
// environment construction"). An init.lua that sets one option builds `opt`
// and nothing else.
//
// The first slice:
//
//   lesh.cmd(source)  runs shell code in the session's environment, as `eval`
//                     would, and returns its exit status. Counts against the
//                     same 500-deep nesting limit as `eval` and `.`.
//   lesh.var.NAME     a SHELL variable: read gives the value or nil, assignment
//                     is `NAME=value` (the export flag is left as it was), nil
//                     unsets.
//   lesh.env.NAME     the ENVIRONMENT: read gives the value only when NAME is
//                     exported (nil otherwise), assignment is
//                     `export NAME=value`, nil unsets.
//   lesh.opt.NAME     a `set -o` option by its long name, as a boolean.
//   lesh.version      { lesh = "...", luajit = "LuaJIT 2.1.N", api = 1 }.
//
// A refused write (a readonly variable, an unknown option, a value of the
// wrong type) raises a Lua error, which the runtime's protected call reports.

struct lua_State;

namespace lesh::lua {

class runtime;

// Installs the `lesh` global on a fresh state. `owner` must outlive the state.
void install_lesh_global(lua_State* L, runtime& owner);

} // namespace lesh::lua
