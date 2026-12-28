#include "lua/runaway_guard.h"

#include "lua/key_bindings.h"
#include "runtime/signals.h"

extern "C" {
#include "lua.h"
}

#include <atomic>
#include <csignal>
#include <ctime>

namespace lesh::lua {

namespace {

// CPU time between two looks at a slice.
constexpr long kTickMicroseconds = 5000;
// Ticks an entry runs before the keyboard is told (`lua_running`).
constexpr int kKeyboardTicks = 4;
// Instructions Lua may still run after a Ctrl-C: some milliseconds.
constexpr int kGrace = 100000;
// Instructions between two looks where there is no tick.
constexpr int kPolled = 10000;

enum : sig_atomic_t { ask_interrupt = 1, ask_keyboard = 2 };

// The handlers run on this thread; what they share with it is below.
volatile sig_atomic_t g_asked = 0;
volatile sig_atomic_t g_interrupted = 0;
// The hook is ours, and `g_kept` what was there: a hook of the user's
// (`debug.sethook`) steps aside for as long.
volatile sig_atomic_t g_held = 0;
struct {
	lua_Hook hook;
	int mask;
	int count;
} g_kept{};
lua_State* volatile g_state = nullptr;
guarded_slice* volatile g_slice = nullptr;
binding_host* volatile g_host = nullptr;
volatile sig_atomic_t g_host_ticks = 0;

void fence() noexcept { std::atomic_signal_fence(std::memory_order_seq_cst); }

// The calling thread's CPU time, user and system.
std::chrono::nanoseconds thread_cpu_now() noexcept {
	timespec at{};
	(void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &at);
	return std::chrono::seconds{at.tv_sec} + std::chrono::nanoseconds{at.tv_nsec};
}

void stop_hook(lua_State* L, lua_Debug*);

// Also in a handler. Taken off first when it is there already: a handler that
// came in the middle of LuaJIT's own change of its dispatch table may have had
// its change undone, and the same mask again would change nothing.
void hold_hook(int count) noexcept {
	lua_State* const L = g_state;
	if (g_held == 0) {
		g_kept = {lua_gethook(L), lua_gethookmask(L), lua_gethookcount(L)};
		g_held = 1;
	} else {
		(void)lua_sethook(L, nullptr, 0, 0);
	}
	(void)lua_sethook(L, &stop_hook, LUA_MASKCOUNT, count);
}

void let_go(lua_State* L) noexcept {
	if (g_held == 0)
		return;
	fence();
	(void)lua_sethook(L, g_kept.hook, g_kept.mask, g_kept.count);
	g_held = 0;
}

// Whether the slice is over; starts its clock if nothing has.
bool look_at(guarded_slice& s) noexcept {
	const auto now = thread_cpu_now();
	if (!s.timed) {
		s.deadline = now + s.budget;
		s.timed = true;
	} else if (now >= s.deadline) {
		s.expired = true;
	}
	return s.expired;
}

void on_tick() noexcept {
	bool more = false;
	if (guarded_slice* const s = g_slice; s != nullptr && !s->expired) {
		if (look_at(*s))
			hold_hook(1);
		else
			more = true;
	}
	if (g_host != nullptr && g_host_ticks < kKeyboardTicks) {
		g_host_ticks = g_host_ticks + 1;
		if (g_host_ticks < kKeyboardTicks) {
			more = true;
		} else {
			g_asked = g_asked | ask_keyboard;
			hold_hook(1);
		}
	}
	// Nothing to watch, no more ticks: an idle shell has none.
	if (more)
		(void)lesh::runtime::arm_cpu_tick(&on_tick, kTickMicroseconds);
}

// In SIGINT's handler.
void on_interrupt() noexcept {
	if (g_interrupted != 0)
		return;
	g_asked = g_asked | ask_interrupt;
	hold_hook(kGrace);
}

void stop_hook(lua_State* L, lua_Debug* ar) {
	if ((g_asked & ask_keyboard) != 0) {
		g_asked = g_asked & ~ask_keyboard;
		if (binding_host* const host = g_host; host != nullptr)
			host->send_interrupts();
		if (g_asked == 0 && g_slice == nullptr) {
			let_go(L);
			return;
		}
		(void)lua_sethook(L, &stop_hook, LUA_MASKCOUNT, g_asked != 0 ? kGrace : kPolled);
		if (g_asked != 0)
			return;
	}
	// FROM THE FIRST RAISE ON EVERY INSTRUCTION RAISES, so a `pcall` that
	// catches the error cannot carry on looping. `luaL_error` would name nothing:
	// a hook adds no frame, so level 0 is the function it stopped.
	if ((g_asked & ask_interrupt) != 0) {
		if (g_interrupted == 0) {
			g_interrupted = 1;
			(void)lua_sethook(L, &stop_hook, LUA_MASKCOUNT, 1);
		}
		if (lua_getinfo(L, "Sl", ar) != 0 && ar->currentline > 0)
			lua_pushfstring(L, "%s:%d: interrupted", ar->short_src, ar->currentline);
		else
			lua_pushliteral(L, "interrupted");
		lua_error(L);
	}
	guarded_slice* const s = g_slice;
	if (s == nullptr || (!s->expired && !look_at(*s)))
		return;
	if (!s->stopped) {
		s->stopped = true;
		(void)lua_sethook(L, &stop_hook, LUA_MASKCOUNT, 1);
	}
	lua_pushfstring(L, s->message, static_cast<int>(s->budget.count()));
	lua_error(L);
}

} // namespace

bool guard_arm(lua_State* L, guarded_slice& slice) noexcept {
	if (g_slice != nullptr)
		return false;
	slice.timed = slice.expired = slice.stopped = false;
	g_state = L;
	const bool ticking = lesh::runtime::cpu_tick_armed();
	if (!ticking)
		(void)look_at(slice);
	fence();
	g_slice = &slice;
	fence();
	// ONE CALL OF THE KERNEL for as many slices as fit into a tick, and two
	// stores for each of the rest: setting and clearing the hook around every
	// slice cost 37 ns, more than an empty run (18).
	//
	// SIGPROF is the user's (`trap ... PROF`): the hook looks at the clock then,
	// and what is compiled runs as slowly as the interpreter for the slice.
	if (!ticking && !lesh::runtime::arm_cpu_tick(&on_tick, kTickMicroseconds)) [[unlikely]]
		hold_hook(kPolled);
	return true;
}

bool guard_disarm(lua_State* L, guarded_slice& slice) noexcept {
	if (g_slice != &slice)
		return false;
	g_slice = nullptr;
	fence();
	if (g_held != 0 && g_asked == 0) [[unlikely]]
		let_go(L);
	return slice.stopped;
}

lua_running::lua_running(lua_State* main, binding_host* host) noexcept
	: _outer(lesh::runtime::g_on_interrupt), _outer_host(g_host) {
	g_state = main;
	fence();
	lesh::runtime::g_on_interrupt = &on_interrupt;
	if (host != nullptr && host->interrupt_is_a_key()) [[unlikely]] {
		g_host_ticks = 0;
		fence();
		g_host = host;
		if (!lesh::runtime::cpu_tick_armed())
			(void)lesh::runtime::arm_cpu_tick(&on_tick, kTickMicroseconds);
	}
}

lua_running::~lua_running() {
	lesh::runtime::g_on_interrupt = _outer;
	g_host = _outer_host;
	fence();
	if (g_held == 0) [[likely]]
		return;
	g_asked = g_asked & ~ask_keyboard;
	// The Lua that made this entry stops too, unless it waits for shell code.
	if (g_asked != 0 && _outer != nullptr)
		return;
	g_asked = 0;
	g_interrupted = 0;
	let_go(g_state);
}

bool lua_running::interrupted() noexcept { return g_interrupted != 0; }

lua_waiting::lua_waiting() noexcept
	: _outer(lesh::runtime::g_on_interrupt), _was_pending(lesh::runtime::g_pending[SIGINT] != 0) {
	lesh::runtime::g_on_interrupt = nullptr;
}

lua_waiting::~lua_waiting() {
	lesh::runtime::g_on_interrupt = _outer;
	fence();
	if (_outer == nullptr || lesh::runtime::g_pending[SIGINT] == 0) [[likely]]
		return;
	if (!_was_pending)
		on_interrupt();
	else if ((g_asked & ask_interrupt) != 0)
		hold_hook(1);  // the second wait the same Ctrl-C cut: it is a loop
}

} // namespace lesh::lua
