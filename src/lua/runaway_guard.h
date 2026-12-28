#pragma once

// STOPPING LUA THAT RUNS (#309, #423): a budget for a bounded run - a reactor's
// slice between two polls (`reactors.cpp`), a completion function asked on a
// pause in the typing (#453, `providers.cpp`) - and Ctrl-C for every other entry
// (`lua_running`, inside `entered`).
//
// THE HOOK IS SET WHEN LUA IS TO STOP, NOT BEFORE. A compiled loop looks at
// LuaJIT's hook mask once an iteration (`LUAJIT_ENABLE_CHECKHOOK`: three
// instructions) and leaves its trace when a count hook is set; the interpreter
// then calls the hook, which raises. So a hook that is always there would leave
// nothing compiled. It is set by a signal handler, as `lua_sethook` allows:
// SIGINT's for Ctrl-C, and for a budget the CPU tick's
// (`runtime::arm_cpu_tick`).
//
// WHAT NEITHER REACHES, compiled or not: one long call into C (`string.find` on
// a pathological pattern, a read that blocks), and a `__gc` function, where
// LuaJIT calls no hook.

#include <chrono>

struct lua_State;

namespace lesh::lua {

class binding_host;

// One bounded run. Reused: `guard_arm` starts it over.
struct guarded_slice {
	std::chrono::milliseconds budget;
	// What the raised error says, with one `%d` for the budget.
	const char* message;
	// On the thread's CPU clock; `timed` once it has been read off it.
	std::chrono::nanoseconds deadline{};
	bool timed = false;
	bool expired = false;
	bool stopped = false;
	// Watched by a hook that stays, for want of a tick.
	bool polled = false;
};

// Between these two, Lua on `L`'s state that runs past `slice.budget` of the
// thread's CPU time raises: at the first tick past it, so up to two ticks late.
// `guard_disarm` answers whether it did. Not nested: `guard_arm` answers false
// and guards nothing while another slice is armed.
bool guard_arm(lua_State* L, guarded_slice& slice) noexcept;
bool guard_disarm(guarded_slice& slice) noexcept;

#ifndef NDEBUG
// Tests only: called between the writes a signal could come between.
extern void (*g_guard_seam)();
#endif

// THE LUA OF ONE ENTRY RUNS, and Ctrl-C stops it: `interrupted` is raised, and
// again at every instruction, so no `pcall` keeps it, until the entry returns.
// Lua that returns by itself within `kGrace` instructions of the Ctrl-C is left
// alone, so a short callback the key happens to meet does its work. The SIGINT
// stays pending in the shell, as a command's does.
//
// `host`: where the terminal sends Ctrl-C as a key (the kitty protocol), it is
// asked to have it sent as a signal once the entry has run for a while.
class lua_running {
public:
	lua_running(lua_State* main, binding_host* host) noexcept;
	~lua_running();
	lua_running(const lua_running&) = delete;
	lua_running& operator=(const lua_running&) = delete;

	// Whether Ctrl-C stopped it.
	[[nodiscard]] static bool interrupted() noexcept;

private:
	void (*_outer)() noexcept;
	binding_host* _outer_host;
};

// SHELL CODE, A PROGRAM OR A READ RUNS INSIDE THE ENTRY, and Ctrl-C is theirs
// to answer. After one that ended them the Lua has its grace and ends too:
// a loop around `lesh.run` ends at the second one cut.
class lua_waiting {
public:
	lua_waiting() noexcept;
	~lua_waiting();
	lua_waiting(const lua_waiting&) = delete;
	lua_waiting& operator=(const lua_waiting&) = delete;

	// Ctrl-C came before it: the Lua ends at once, and shell code that did start
	// would run to its end first.
	[[nodiscard]] bool refused() const noexcept { return _was_asked; }
	// The shell code took a Ctrl-C itself, and the line around it ends.
	void given_up() noexcept { _given_up = true; }

private:
	void (*_outer)() noexcept;
	bool _was_pending;
	bool _was_asked;
	bool _given_up = false;
};

} // namespace lesh::lua
