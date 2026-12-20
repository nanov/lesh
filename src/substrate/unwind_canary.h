#pragma once

// THE UNWIND CANARY (#361, ADR-0019 "Lua errors and C++ frames"). Live wherever
// LESH_ASSERT is: Debug and RelWithDebInfo.
//
// lesh builds without exceptions, so its frames carry no landing pads. A Lua
// error is raised with the system unwinder (LuaJIT on macOS) or a longjmp, and
// either way a C++ frame it crosses on the way to its `lua_pcall` is popped
// without its destructors. A scope guard that puts shell state back - an
// `alias_hold`, a loop depth, a zsh frame - is then never undone.
//
// So each such guard derives from `unwind_canary::guard`, which counts the
// guards alive on the current stack, and every protected call lesh makes
// (`lesh::lua::protected_call`, `protected_resume`) asserts the count is the
// same after the call as before it. A raise that skipped a guard leaves the
// count one higher, and the debug build aborts at the pcall that caught it,
// naming #361 - in the test that exercised it rather than as a wrong answer
// commands later.
//
// ONE COUNT PER STACK. A fiber that parks inside a pcall lets the host and the
// other fibers make and drop guards of their own before it comes back, so one
// global count would move under the pcall without anything being wrong. The
// fiber scheduler points `g_current` at the resumed fiber's own count for its
// slice and back at the host's after it (`scheduler::run_one_slice`).
//
// In a Release build the guard is an empty base, so a guard class keeps its
// size and the base costs no instruction; `live()` answers 0 and the check is
// compiled out with it.

#include <cstdint>

namespace lesh::unwind_canary {

#ifdef LESH_ENABLE_ASSERTS
// The host stack's count, and the count of whichever stack is running now.
inline std::uint32_t g_host = 0;
inline std::uint32_t* g_current = &g_host;
#endif

// The guards alive on the current stack.
[[nodiscard]] inline std::uint32_t live() noexcept {
#ifdef LESH_ENABLE_ASSERTS
	return *g_current;
#else
	return 0;
#endif
}

// Points the count at `count` - a fiber's own, for its slice - and answers the
// one it replaced, for the scheduler to put back.
inline std::uint32_t* enter(std::uint32_t* count) noexcept {
#ifdef LESH_ENABLE_ASSERTS
	std::uint32_t* const outer = g_current;
	g_current = count;
	return outer;
#else
	(void)count;
	return nullptr;
#endif
}

// The count a fresh image starts with: the host's, at zero. For a forked child
// that abandons every frame it was forked in and starts a new lesh (#330).
inline void reset_to_fresh_image() noexcept {
#ifdef LESH_ENABLE_ASSERTS
	g_host = 0;
	g_current = &g_host;
#endif
}

// A base for a scope guard that restores state: counted while it is alive.
// Derive privately. In a Release build it is empty and adds no size.
class guard {
public:
#ifdef LESH_ENABLE_ASSERTS
	guard() noexcept : _count(g_current) { ++*_count; }
	~guard() { --*_count; }
#else
	guard() noexcept = default;
#endif
	guard(const guard&) = delete;
	guard& operator=(const guard&) = delete;

#ifdef LESH_ENABLE_ASSERTS
private:
	// The stack it was made on: a guard dies on that stack, and the pointer
	// keeps the count right even if it did not.
	std::uint32_t* _count;
#endif
};

} // namespace lesh::unwind_canary
