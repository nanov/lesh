#pragma once

// THE RUNAWAY GUARD (#309): stops Lua that spins inside a bounded run. A
// reactor's slice between two polls (`reactors.cpp`) and a completion function
// asked on a pause in the typing (#453, `providers.cpp`) are the two.

#include <chrono>

struct lua_State;

namespace lesh::lua {

// One bounded run. Reused: `guard_arm` starts it over.
struct guarded_slice {
	std::chrono::milliseconds budget;
	// What the raised error says, with one `%d` for the budget.
	const char* message;
	// On the thread's CPU clock; `timed` once it has been read off it.
	std::chrono::nanoseconds deadline{};
	bool timed = false;
	bool expired = false;
};

// Between these two, Lua on `L`'s state that runs past `slice.budget` of the
// thread's CPU time raises. `guard_disarm` answers whether it did. Not nested:
// `guard_arm` answers false and guards nothing while another slice is armed.
bool guard_arm(lua_State* L, guarded_slice& slice) noexcept;
bool guard_disarm(lua_State* L, guarded_slice& slice) noexcept;

} // namespace lesh::lua
