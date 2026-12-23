#include "lua/runaway_guard.h"

extern "C" {
#include "lua.h"
}

#include <ctime>

namespace lesh::lua {

namespace {

// Instructions between two clock reads. Interpreted LuaJIT runs one in about
// a nanosecond, so the deadline is read every ten microseconds or so. The read
// is a syscall, not a commpage load: 87 ns against CLOCK_MONOTONIC_RAW's 14 on
// this machine (#363), under 1% of the work between reads.
constexpr int kHookCount = 10000;

// The calling thread's CPU time, user and system. `clock_gettime` is already
// an import; `clock_gettime_nsec_np` and `thread_info` would be new ones, and
// `thread_info` costs 630 ns besides.
std::chrono::nanoseconds thread_cpu_now() noexcept {
	timespec at{};
	(void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &at);
	return std::chrono::seconds{at.tv_sec} + std::chrono::nanoseconds{at.tv_nsec};
}

// A COUNT HOOK THAT STAYS, AND A POINTER THAT SAYS WHOSE SLICE IS RUNNING.
// LuaJIT keeps one hook per state, not per thread, so it cannot sit on the
// reactor's thread alone. Setting it as each slice starts and clearing it as
// each ends was measured (release, `lesh_bench lua`): 18 -> 55 ns for an empty
// `run`, and 33 ns more for every `req:superseded()`, because each change
// rewrites LuaJIT's dispatch table. So the first reactor run installs it and it
// is never taken off. A slice boundary is two stores: `g_slice` names the
// slice running now - one thread runs every slice, so that is one pointer -
// and is null outside a slice, where the hook returns at once.
//
// WHAT THE STAYING HOOK COSTS THE REST: the interpreter's per-instruction hook
// dispatch, measured at 1-2% on 5000 interpreted fuzzy scores (5.07 against
// 5.15 ms), near the noise, and a call every `kHookCount` instructions that
// loads a null pointer. Compiled traces do not check it at all.
//
// THE CLOCK IS READ LAZILY: the first hook call of a slice starts its budget,
// so a run that finishes inside `kHookCount` instructions - most of them - never
// reads it. The budget starts at most that many instructions late.
//
// A HOOK THE USER SET (`debug.sethook`) IS LEFT ALONE: the guard is off while
// it is there, and comes back on the next run after it is cleared.
//
// Compiled code (`lesh.jit`) does not reach the hook; a compiled loop runs
// until it calls something that is not compiled.

guarded_slice* g_slice = nullptr;

void guard_hook(lua_State* L, lua_Debug*) {
	guarded_slice* const s = g_slice;
	if (s == nullptr)
		return;
	if (!s->expired) {
		const auto now = thread_cpu_now();
		if (!s->timed) {
			s->deadline = now + s->budget;
			s->timed = true;
			return;
		}
		if (now < s->deadline)
			return;
		// From here every instruction raises, so a `pcall` inside `run` that
		// catches the error cannot carry on looping. `guard_disarm` puts the count
		// back; the mask is unchanged, so neither call rewrites the dispatch.
		s->expired = true;
		lua_sethook(L, &guard_hook, LUA_MASKCOUNT, 1);
	}
	// No `luaL_error`: a hook adds no frame for `luaL_where` to name.
	lua_pushfstring(L, s->message, static_cast<int>(s->budget.count()));
	lua_error(L);
}

} // namespace

bool guard_arm(lua_State* L, guarded_slice& slice) noexcept {
	if (g_slice != nullptr)
		return false;
	if (lua_gethook(L) == nullptr)
		lua_sethook(L, &guard_hook, LUA_MASKCOUNT, kHookCount);
	slice.timed = false;
	slice.expired = false;
	g_slice = &slice;
	return true;
}

bool guard_disarm(lua_State* L, guarded_slice& slice) noexcept {
	if (g_slice != &slice)
		return false;
	g_slice = nullptr;
	if (!slice.expired)
		return false;
	slice.expired = false;
	lua_sethook(L, &guard_hook, LUA_MASKCOUNT, kHookCount);
	return true;
}

} // namespace lesh::lua
