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

// WHAT IS WANTED OF THE LUA THAT RUNS. The hook follows from these (`settle`).
// All of it is written inside a `section` only.
volatile sig_atomic_t g_interrupt = 0;    // Ctrl-C came
volatile sig_atomic_t g_interrupted = 0;  // and stops it: its grace is over
volatile sig_atomic_t g_keyboard = 0;     // the keyboard is to be told
guarded_slice* volatile g_slice = nullptr;
binding_host* volatile g_host = nullptr;
volatile sig_atomic_t g_host_ticks = 0;

// The hook is ours, and `g_kept` what was there: a hook of the user's
// (`debug.sethook`) steps aside for as long.
volatile sig_atomic_t g_held = 0;
struct {
	lua_Hook hook;
	int mask;
	int count;
} g_kept{};
lua_State* volatile g_state = nullptr;

void fence() noexcept { std::atomic_signal_fence(std::memory_order_seq_cst); }

// The calling thread's CPU time, user and system.
std::chrono::nanoseconds thread_cpu_now() noexcept {
	timespec at{};
	(void)::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &at);
	return std::chrono::seconds{at.tv_sec} + std::chrono::nanoseconds{at.tv_nsec};
}

void stop_hook(lua_State* L, lua_Debug*);
void on_tick() noexcept;

// Where a test puts a signal.
void seam() noexcept {
#ifndef NDEBUG
	if (g_guard_seam != nullptr)
		g_guard_seam();
#endif
}

// How many instructions until the hook looks; 0 for no hook.
int wanted() noexcept {
	const guarded_slice* const s = g_slice;
	if (g_interrupted != 0 || g_keyboard != 0 || (s != nullptr && s->expired))
		return 1;
	if (g_interrupt != 0)
		return kGrace;
	return s != nullptr && s->polled ? kPolled : 0;
}

// The hook as `wanted` says. Taken off first when it is there already: a handler
// that came in the middle of LuaJIT's own change of its dispatch table may have
// had its change undone, and the same mask again would change nothing.
void settle() noexcept {
	lua_State* const L = g_state;
	const int count = wanted();
	if (count == 0) {
		if (g_held == 0)
			return;
		(void)lua_sethook(L, g_kept.hook, g_kept.mask, g_kept.count);
		seam();
		g_held = 0;
		return;
	}
	if (g_held == 0) {
		g_kept = {lua_gethook(L), lua_gethookmask(L), lua_gethookcount(L)};
		seam();
		g_held = 1;
	}
	(void)lua_sethook(L, nullptr, 0, 0);
	seam();
	(void)lua_sethook(L, &stop_hook, LUA_MASKCOUNT, count);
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

void tick() noexcept {
	bool more = false;
	if (guarded_slice* const s = g_slice; s != nullptr) {
		// On until it has stopped: a hook lost to a race is set again.
		more = !s->stopped;
		if (!s->stopped && look_at(*s))
			settle();
	}
	if (g_host != nullptr && g_host_ticks < kKeyboardTicks) {
		g_host_ticks = g_host_ticks + 1;
		if (g_host_ticks < kKeyboardTicks) {
			more = true;
		} else {
			g_keyboard = 1;
			settle();
		}
	}
	// Nothing to watch, no more ticks: an idle shell has none.
	if (more)
		(void)lesh::runtime::arm_cpu_tick(&on_tick, kTickMicroseconds);
}

void interrupt() noexcept {
	// Taken back since it was put off: the Lua it was for is over.
	if (lesh::runtime::g_on_interrupt == nullptr || g_interrupted != 0)
		return;
	g_interrupt = 1;
	settle();
}

// ONE OF US AT A TIME: the shell's own code, SIGINT's handler and SIGPROF's all
// write the state above, and either handler can come at any point of the other
// two. One that finds a section open leaves a note, and the section acts on it
// as it closes. They run on one thread, each to its end, so this is no lock.
// Not nested, and nothing raises in one.
volatile sig_atomic_t g_in_section = 0;
volatile sig_atomic_t g_late_tick = 0;
volatile sig_atomic_t g_late_interrupt = 0;

class section {
public:
	section() noexcept {
		g_in_section = 1;
		fence();
		seam();
	}
	~section() {
		for (;;) {
			seam();
			if (g_late_tick != 0) [[unlikely]] {
				g_late_tick = 0;
				tick();
			}
			if (g_late_interrupt != 0) [[unlikely]] {
				g_late_interrupt = 0;
				interrupt();
			}
			seam();
			fence();
			g_in_section = 0;
			fence();
			// One that came between the looks and the line above.
			if (g_late_tick == 0 && g_late_interrupt == 0) [[likely]]
				return;
			g_in_section = 1;
			fence();
		}
	}
	section(const section&) = delete;
	section& operator=(const section&) = delete;
};

void on_tick() noexcept {
	if (g_in_section != 0) {
		g_late_tick = 1;
		return;
	}
	const section one;
	tick();
}

void on_interrupt() noexcept {
	if (g_in_section != 0) {
		g_late_interrupt = 1;
		return;
	}
	const section one;
	interrupt();
}

void stop_hook(lua_State* L, lua_Debug* ar) {
	if (g_keyboard != 0) {
		if (binding_host* const host = g_host; host != nullptr)
			host->send_interrupts();
		const section one;
		g_keyboard = 0;
		settle();
		return;
	}
	// FROM THE FIRST RAISE ON EVERY INSTRUCTION RAISES, so a `pcall` that
	// catches the error cannot carry on looping. `luaL_error` would name nothing:
	// a hook adds no frame, so level 0 is the function it stopped.
	if (g_interrupt != 0) {
		if (g_interrupted == 0) {
			const section one;
			g_interrupted = 1;
			settle();
		}
		if (lua_getinfo(L, "Sl", ar) != 0 && ar->currentline > 0)
			lua_pushfstring(L, "%s:%d: interrupted", ar->short_src, ar->currentline);
		else
			lua_pushliteral(L, "interrupted");
		lua_error(L);
	}
	guarded_slice* const s = g_slice;
	if (s == nullptr)
		return;
	{
		const section one;
		if (!s->expired && !look_at(*s))
			return;
		if (!s->stopped) {
			s->stopped = true;
			settle();
		}
	}
	lua_pushfstring(L, s->message, static_cast<int>(s->budget.count()));
	lua_error(L);
}

} // namespace

#ifndef NDEBUG
void (*g_guard_seam)() = nullptr;
#endif

bool guard_arm(lua_State* L, guarded_slice& slice) noexcept {
	if (g_slice != nullptr)
		return false;
	const section one;
	slice.timed = slice.expired = slice.stopped = slice.polled = false;
	g_state = L;
	seam();
	g_slice = &slice;
	// ONE CALL OF THE KERNEL for as many slices as fit into a tick, and a few
	// stores for each of the rest: setting and clearing the hook around every
	// slice cost 37 ns, more than an empty run (18).
	if (lesh::runtime::cpu_tick_armed())
		return true;
	seam();
	(void)look_at(slice);
	// SIGPROF is the user's (`trap ... PROF`): the hook looks at the clock then,
	// and what is compiled runs as slowly as the interpreter for the slice.
	if (!lesh::runtime::arm_cpu_tick(&on_tick, kTickMicroseconds)) [[unlikely]] {
		slice.polled = true;
		settle();
	}
	return true;
}

bool guard_disarm(guarded_slice& slice) noexcept {
	if (g_slice != &slice)
		return false;
	const section one;
	g_slice = nullptr;
	if (g_held != 0) [[unlikely]]
		settle();
	return slice.stopped;
}

lua_running::lua_running(lua_State* main, binding_host* host) noexcept
	: _outer(lesh::runtime::g_on_interrupt), _outer_host(g_host) {
	g_state = main;
	fence();
	lesh::runtime::g_on_interrupt = &on_interrupt;
	if (host != nullptr && host->interrupt_is_a_key()) [[unlikely]] {
		const section one;
		g_host_ticks = 0;
		g_host = host;
		if (!lesh::runtime::cpu_tick_armed())
			(void)lesh::runtime::arm_cpu_tick(&on_tick, kTickMicroseconds);
	}
}

lua_running::~lua_running() {
	lesh::runtime::g_on_interrupt = _outer;
	g_host = _outer_host;
	fence();
	seam();
	// Nothing is asked of this entry past here, but for the one around it.
	if (g_held == 0 && g_interrupt == 0 && g_keyboard == 0) [[likely]]
		return;
	const section one;
	g_keyboard = 0;
	// The Lua that made this entry stops too, unless it waits for shell code.
	if (_outer == nullptr) {
		g_interrupt = 0;
		g_interrupted = 0;
	}
	settle();
}

bool lua_running::interrupted() noexcept { return g_interrupted != 0; }

lua_waiting::lua_waiting() noexcept
	: _outer(lesh::runtime::g_on_interrupt),
	  _was_pending(lesh::runtime::g_pending[SIGINT] != 0),
	  _was_asked(g_interrupt != 0) {
	seam();
	lesh::runtime::g_on_interrupt = nullptr;
}

lua_waiting::~lua_waiting() {
	lesh::runtime::g_on_interrupt = _outer;
	fence();
	seam();
	if (_outer == nullptr)
		return;
	const bool cut = _given_up || (!_was_pending && lesh::runtime::g_pending[SIGINT] != 0);
	if (!cut && !_was_asked) [[likely]]
		return;
	const section one;
	// Set again: a Lua entry inside has cleared it. And a wait begun after the
	// Ctrl-C is a loop's, which has had its grace.
	g_interrupt = 1;
	if (_was_asked)
		g_interrupted = 1;
	settle();
}

} // namespace lesh::lua
