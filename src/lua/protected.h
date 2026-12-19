#pragma once

// lesh's protected entries into Lua (#361, ADR-0019 "Lua errors and C++
// frames"). Every `lua_pcall` and `lua_resume` in src/ goes through one of
// these. They are the two calls themselves, plus, wherever LESH_ASSERT is live,
// the unwind canary's check (substrate/unwind_canary.h): the scope guards alive
// on this stack are the same number after the call as before it. A Lua error
// that crossed a guard without running its destructor fails that check, and
// the process aborts here, naming #361.

#include "substrate/unwind_canary.h"

struct lua_State;

namespace lesh::lua {

// THE THREE PHASES (ADR-0019 "Lua errors and C++ frames"). A `lua_CFunction`
// (1) reads and checks its arguments while nothing with a destructor exists,
// (2) calls a C ABI verb or a `noexcept` C++ helper that returns a status and
// never raises, inside which every C++ object lives and dies, and (3) pushes
// the answer, or raises from the status, with nothing left alive.
//
// A phase-2 helper names a `no_raise` as its first statement. To the unwind
// canary it is a scope guard, so a Lua error raised anywhere under the helper
// - its own code, or Lua code something below it ran unprotected - skips it,
// and the pcall that catches the error aborts, naming #361. Nothing in Release.
class [[maybe_unused]] no_raise : unwind_canary::guard {
public:
	no_raise() noexcept = default;
};

// `lua_pcall(L, nargs, nresults, 0)`.
int protected_call(lua_State* L, int nargs, int nresults);

// `lua_resume(co, nargs)`.
int protected_resume(lua_State* co, int nargs);

// A TABLE THE USER CAN REACH is read and written raw by code that holds
// something to destroy, or that runs outside any pcall (ADR-0019, #361):
// `lua_getfield` and `lua_setfield` call `__index` and `__newindex`, and a
// metamethod is Lua code that can raise. These are the raw forms. `t` may be
// relative.

// Pushes `t[key]`.
void raw_get_field(lua_State* L, int t, const char* key);

// `t[key] = v`, `v` the value on top, which it pops.
void raw_set_field(lua_State* L, int t, const char* key);

// The check alone, for a test: aborts when `live_before` is not the canary's
// count now. Nothing in a release build.
void check_unwind_canary(unsigned live_before, const char* where);

} // namespace lesh::lua
