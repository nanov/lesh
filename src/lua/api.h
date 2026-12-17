#pragma once

// `lesh.api` (#276, ADR-0013): one lua_CFunction per shell-state verb
// (runtime/abi.h), each a thin 1:1 call. The ergonomic `lesh.*` layer is Lua
// (prelude.lua) and reaches C only through this table.
//
// lua_CFunctions and not FFI casts of a function table, MEASURED (#276, ADR-0013
// "Two layers"): with the JIT off, as lesh ships, an FFI call goes through the
// interpreter's generic C-call path - 75-88 ns for an option get against 10 ns
// as a lua_CFunction, and 10.5 us against 2.9 us for a 100-entry alias batch,
// release build, arm64 macOS. Strings still cross as borrowed (pointer, length)
// views: `lua_tolstring` hands back the Lua string's own bytes.

struct lua_State;
typedef struct lesh_shell lesh_shell;

namespace lesh::lua {

class key_bindings;
struct run_outcome;

// Pushes a new `lesh.api` table whose functions act on `shell` and, for the
// editor's verbs (#259), on `bindings`' registry.
void push_api(lua_State* L, lesh_shell* shell, key_bindings& bindings);

// `lesh.run`'s answer: the result table, or `nil, err` when the program never
// started. Answers how many values it pushed.
int push_run_answer(lua_State* L, const run_outcome& outcome);

} // namespace lesh::lua
