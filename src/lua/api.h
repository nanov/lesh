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

class callbacks;
class key_bindings;
class timers;
class jobs;
class lazy;
struct run_outcome;

// Pushes a new `lesh.api` table whose functions act on `shell` and, for the
// editor's verbs (#259), on `bindings`' registry.
// The hook, builtin and prompt verbs (#260) act through `shell_callbacks`.
// The timers, `lesh.sleep` and `lesh.async` (#261) act through `shell_timers`
// and `bindings`' tasks.
// `lesh.lazy` (#277) through `lazy_modules`.
// Above the table it pushes `lesh.var`'s and `lesh.env`'s `__index` (#446),
// which are the prelude's and not verbs: three values in all.
void push_api(lua_State* L, lesh_shell* shell, key_bindings& bindings, callbacks& shell_callbacks,
              timers& shell_timers, jobs& shell_jobs, lazy& lazy_modules);

struct run_spec;

// `run(argv, opts)`'s reading half, shared with `lesh.job` (#261): argv at
// index 1, the options at 2. The prelude has checked every type.
void read_run_spec(lua_State* L, run_spec& spec) noexcept;

// `lesh.run`'s answer: the result table, or `nil, err` when the program never
// started. Answers how many values it pushed.
int push_run_answer(lua_State* L, const run_outcome& outcome);

} // namespace lesh::lua
