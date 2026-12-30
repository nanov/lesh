#pragma once

// The event loop: `poll(2)`, four topics, and quiesce (#129; #128's resolution;
// architecture spec §4 and §4.1; ADR-0011).
//
// THE HOST'S. This file drives leshper; it is not part of it. The editor is
// `step(state, event, now) -> effects` and knows no thread, fd, poll, timer or
// mailbox; everything on this side of that sentence - the loop, the tty, the
// reactor fibers, the timers, the shell handoff - is the host, which sends events
// in and performs the effects that come back. `lesh_ui` links both `lesh_leshper`
// and `lesh_runtime`, so the arrow that used to be a rule about includes is a
// rule about which target a file is compiled into.
//
// ONE BACKEND, AND NO SEAM FOR A SECOND. `poll(2)`, POSIX, one file. #115
// measured wake-to-callback at 1.8-2.4 us on every backend with the run-to-run
// spread wider than the backend spread, so what was left to decide was not
// latency: libuv costs +57 KiB stripped and spawns four threadpool threads that
// survive `uv_loop_close` with no API to park them, sitting exactly on #91's
// quiesce hazard. There is no kqueue here, no epoll, and no `EVFILT_TIMER` -
// the last of those specifically, because XNU doubles its slack and #115
// measured the 2:1 timer gap that came of it.
//
// TOPICS ARE THE VOCABULARY (the owner's word), and the fd is each one's
// implementation detail:
//
//   `tty`     bytes from the terminal, decoded by #111's `input_decoder`.
//   `signal`  a self-pipe. The handler saves errno, bumps a counter, writes one
//             byte, and does nothing else that could be unsafe.
//   `timer`   no fd at all: the poll timeout is `min(deadlines) - now` on a
//             monotonic clock, and `lesh_timer_start` is the public door.
//   `watch`   §8's `fd-readable` hook (#195). A descriptor somebody else owns
//             plus a callback the loop runs inside the turn when it is readable.
//             Its one user is the history's directory watch (ADR-0010 §Locking
//             and staleness), which is `inotify` on Linux and a `kqueue` on
//             macOS, and which the loop deliberately knows nothing about: what
//             it holds is an int and a function pointer.
//
// THAT IS WHAT "TOPIC" BOUGHT over "a list of descriptors": one arrives as two
// members and three lines in `turn`, and one leaves the same way, without
// anything that reasons about the tty having to learn about it.
//
// A TURN: a reactor slice each -> poll -> drain the topics into events ->
// `editor.step` each -> a reactor slice each -> `lay_out` ->
// `blit.update(previous, desired)` -> write. The loop keeps the previous
// surface, because #112's blitter deliberately keeps no "actual screen" of its
// own that could drift out of step with the terminal.
//
// THE REACTOR SLICES ARE THE TICK (ADR-0011). This loop owns a
// `fiber::scheduler` and gives every registered reactor a long-lived fiber in
// the `emitters` group; the poll timeout is 0 while any of them is still
// runnable. CANCELLATION IS THE BUFFER-CHANGE GENERATION BUMP and nothing else
// (#90's rule, unchanged): a cursor move that leaves the buffer alone cancels
// nothing, and a reactor mid-walk notices the send at its next cancellation
// poll - which is also the point at which it yields. A SLICE IS BOUNDED BY THE
// REACTOR'S OWN POLL, not by the host.
//
// THE CORE IS A FUNCTION OVER FDS PASSED IN. Nothing here opens `/dev/tty` or
// assumes `STDIN_FILENO`: the tests drive it over pipes and `openpty` pairs,
// never over the process's own terminal, and the N-3 replay file goes through
// the identical path. That is the test contract #128 wrote, and it is the
// reason the terminal rules live in tty.h where they can be exercised alone.
//
// THIS LOOP RUNS ON MAIN, AND MAIN IS THE ONLY THREAD. `run()` is what
// `ui/session.cpp` calls. The loop owns editor state and the terminal, the shell
// owns `shell_state`, and the loop reaches the shell by CALLING
// `shell_side::execute` and `shell_side::port_call`. The highlighter and the
// autosuggester run here too, each on a fiber of its own, so the process has no
// helper threads and no locks at all.
//
// QUIESCE. `quiesce()` is the emitters group parked plus the terminal restored
// and given up; the fork then happens inside the `execute` this loop calls, on
// this thread, from a process that is single-threaded by construction. What
// parking the group buys is F-22's rule: at accept every emitter is superseded
// and its group is parked, so nothing computes for a line that has already run
// and nothing it computed is applied. The exec lanes take fish's
// async-signal-safe discipline anyway, and that half lives in
// substrate/fork_guard.h.
//
// ALLOCATION (N-2, and tests/unit/allocation_tests.cpp is the gate). Everything
// a turn touches is a member that keeps its capacity: the read buffer, the
// event vector, each reactor lane's two snapshots and its batch, the blitter's
// output string, the pollfd array. A warm turn allocates nothing - which is why
// a lane owns TWO snapshots and swaps them at `recv` rather than moving one
// through the slot: a moved-from string has given its capacity away.

#include "leshper/blit.h"
#include "leshtl/clock.h"
#include "leshper/decode.h"
#include "leshper/editor.h"
#include "leshper/chrome_setting.h"
#include "leshper/layout.h"
#include "leshper/host.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "leshper/surface.h"
#include "fiber/scheduler.h"
#include "fiber/slot.h"
#include "lua/jobs.h"
#include "lua/key_bindings.h"
#include "lua/run.h"
#include "lua/runtime.h"
#include "lua/terminal.h"
#include "runtime/cooperation.h"
#include "ui/consoles.h"
#include "ui/reactor_call.h"
#include "ui/shell_knowledge.h"
#include "ui/shell_side.h"
#include "ui/terminal_caps.h"
#include "ui/tty.h"
#include "substrate/grapheme.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include "leshtl/heap.h"
#include <optional>
#include <poll.h>
#include <span>
#include <string_view>

namespace lesh::ui {

namespace rex {
class save_under;
} // namespace rex

// ---------------------------------------------------------------------------
// The signal topic.
// ---------------------------------------------------------------------------

// Signal numbers this tracks. 32 spans every named signal on macOS and every
// non-real-time signal on Linux, which is every signal a shell's editor has a
// disposition for. It sizes an array a HANDLER writes, so it must be a
// compile-time constant and can never become a container (`runtime/signals.h`
// carries the same rule for the same reason).
inline constexpr int kMaxTrackedSignal = 32;

// MAIN TAKES NO SIGNAL MASK, and pays for it with an EINTR out of `poll` that
// `turn` has always handled: the wakeup it acts on is the self-pipe byte, never
// the EINTR. What a future background thread owes instead is ADR-0011's
// background-thread contract.

// The self-pipe, the pending set, and the resize counter.
//
// INSTANTIABLE, and only `install()` is process-global. A signal handler cannot
// take a context pointer, so exactly one hub at a time may own the
// dispositions - but the pipe and the counters are ordinary members, which is
// what lets a test build a hub, call `deliver()` on it (the handler's entire
// body) and drive the loop's signal topic with no `sigaction` anywhere near the
// test binary's real dispositions.
//
// THE HANDLER'S DISCIPLINE, and every clause of it is one of #128's traps:
//
//   errno is saved and restored. A handler that clobbers errno turns the
//   interrupted `read` into a lie.
//
//   `getpid() != main_pid` IS CHECKED FIRST, before anything else, and a child
//   resets the disposition to SIG_DFL and re-raises. NEVER an atfork flag for
//   this - fish's own comment: "Don't use is_forked_child: it relies on atfork
//   handlers which may have not yet run." substrate/fork_guard.h's flag exists
//   and is deliberately not consulted here.
//
//   The body is atomics and one `write`. No allocation, no lock, no formatting.
//
//   SIGWINCH BUMPS A COUNTER, it does not queue. #128's trap 12: the counter is
//   read by the loop BEFORE the `TIOCGWINSZ` ioctl, so a resize landing between
//   the two leaves the counter ahead and the next turn re-queries, where the
//   other order would swallow it.
class signal_hub {
public:
	signal_hub();
	~signal_hub();

	signal_hub(const signal_hub&) = delete;
	signal_hub& operator=(const signal_hub&) = delete;

	// The fd the loop's `signal` topic polls.
	[[nodiscard]] int wakeup_fd() const noexcept { return _read_fd; }

	// Installs the dispositions #128 fixed, saving what was there:
	//
	//   SIGINT   caught, WITHOUT SA_RESTART - so the `poll` is interrupted and
	//            Ctrl-C reaches the editor as an event within the turn.
	//   SIGCHLD  caught, WITH SA_RESTART - "we want SIGCHLD to not interrupt
	//            restartable syscalls" (fish `signal.cpp`).
	//   SIGWINCH caught, with SA_RESTART; the counter is the payload.
	//   SIGPIPE, SIGQUIT, SIGTSTP, SIGTTOU, SIGTTIN ignored. fish's words on the
	//            last three: "We are a shell, we know what is best for the user."
	//
	// EACH ONE ONLY WHERE THE KERNEL SAYS IT IS OURS TO TAKE - see `reassert`,
	// whose rules `install` is the first application of, not a special case.
	//
	// SIGHUP ONLY WHERE THE SHELL RECORDS IT (#460), chained like the others.
	// The session has the runtime record one it neither traps nor ignores
	// (signal_state::set_catches_hangup); the hub adds the wake, and the loop
	// leaves. A user's `trap 'cmd' HUP` is not taken and fires at the next
	// command boundary, and `nohup`'s SIG_IGN stands. A terminal that goes away
	// is also the TTY's to say: `drain_tty` turns its end into
	// `signal_event{SIGHUP}` plus `_exiting`.
	//
	// Answers false if any `sigaction` failed. `uninstall()` puts back exactly
	// what was saved, which is what lets a test install and restore without
	// disturbing the rest of the binary (`tests/unit/interactive_signal_guard.h`
	// is the same discipline for the shell's own dispositions).
	bool install() noexcept;
	void uninstall() noexcept;
	[[nodiscard]] bool installed() const noexcept { return _installed; }

	// Takes the dispositions again - ASKING THE KERNEL, per signal, first.
	//
	// #134's resolution of the ownership question #129 returned. The shell's own
	// `trap` machinery (`runtime/signals.cpp`) installs a handler of its own the
	// moment a user types `trap ... INT` at the prompt, and that `sigaction`
	// silently replaces ours - after which Ctrl-C sets `g_pending` and rings no
	// pipe, so the editor never hears it. The wiring site therefore re-asserts at
	// every read entry and after every command, which is where a `trap` can have
	// run.
	//
	// TWO SAVED SLOTS PER SIGNAL, and separating them is what #142 fixed. The
	// old single save served two purposes at once - the thing `uninstall` puts
	// back AND the thing `deliver` chains to - and one slot cannot be both: a
	// save that is once-per-signal keeps `uninstall` honest but leaves the chain
	// pointing at a disposition from before the user's `trap` existed, and a save
	// that re-runs keeps the chain fresh but loses the entry-time original (or
	// records our own handler, an infinite chain). So:
	//
	//   `_saved`  written AT MOST ONCE per signal, read only by `uninstall`.
	//   `_chain`  retargeted at every take, read only by `deliver`.
	//
	// THE RULES, applied per signal at `install()` and at every `reassert()`
	// alike, from the kernel's own answer to `sigaction(signo, nullptr, &now)`:
	//
	//   1. It is already our handler -> held. Nothing to do, and self-chaining
	//      is excluded here rather than guarded against downstream.
	//   2. SIG_DFL -> take it (catch or ignore per the table above), with no
	//      chain: there was no handler, so there is nothing to call.
	//   3. SIG_IGN -> LEAVE IT. The newest ignore stands, whoever set it -
	//      `nohup`'s before exec, or `trap '' SIG` a moment ago. This is what
	//      used to be a SIGHUP-shaped special case, generalized into the rule.
	//      It makes `trap '' INT` mean what it means in bash: Ctrl-C inert at
	//      the prompt. That is intended.
	//   4. Any other real handler - in a lesh process that is only ever
	//      `runtime/signals.cpp`'s `record_signal`, installed by a `trap`:
	//        - caught set (INT, CHLD, WINCH): TAKE IT AND RETARGET `_chain` to
	//          it. The wakeup is genuinely ours - a job notice has to reach a
	//          loop blocked in `poll` - and the user's trap still runs because
	//          `deliver` calls through afterwards. Without the retarget the
	//          chain points at whatever was there before the trap and
	//          `g_pending` is never set, which is exactly how `trap 'cmd' CHLD`
	//          was silently dead.
	//        - ignored set (PIPE, QUIT, TSTP, TTOU, TTIN): LEAVE IT. The hub
	//          never consumed these; its SIG_IGN was only "better than the
	//          default", and a user's trap outranks "we are a shell, we know
	//          what is best".
	//
	// THE SHELL SIDE IS THE ONLY WRITER, and this call belongs to it (#142's
	// second amendment). `install`, `reassert` and `uninstall` all `sigaction`,
	// which is process-wide state, and the trap builtin writes the same state - so
	// the writer, the other writer and the handler are one thread. That is why what
	// the LOOP does with the hub is only READING it: `drain`, `resize_count`, and
	// the byte in the pipe (`TheLoopNeverWritesADisposition`).
	//
	// The chain slots are atomic anyway (see `_chain`): a `sigprocmask` fence
	// would have been no fence at all, because it masks the calling thread and
	// says nothing about delivery elsewhere, and one lock-free pointer store
	// costs nothing and keeps the handler-versus-mainline race benign.
	bool reassert() noexcept;

	// THE HANDLER'S WHOLE BODY, async-signal-safe, exposed so a test can deliver
	// a signal to this hub without one being raised at the process.
	//
	// Public because a free-function handler must reach it, and named for what
	// it is: a signal has been delivered to this hub.
	//
	// AND THEN IT CHAINS (#134). After the self-pipe work - and only after, so a
	// previous handler that never returns cannot cost us the wakeup - the
	// handler in `_chain[signo]` is called, when one is there and it is a real
	// function rather than SIG_DFL or SIG_IGN. That is what keeps the shell's
	// `g_pending` being set while the editor owns the dispositions, so a user's
	// `trap INT` still fires (#98 decision 3, the zsh way) - during editing AND
	// during a command, when this thread is inside `run_input` and nothing of the
	// editor's is running at all.
	//
	// `_chain`, NOT `_saved` (#142). The chain target is whatever the kernel had
	// at the LAST take, so a `trap` typed five commands into the session is the
	// thing called; `_saved` is the entry-time disposition and belongs to
	// `uninstall` alone. See `reassert` for why one slot could not be both.
	//
	// A previous handler installed with SA_SIGINFO is NOT chained: this entry
	// point has only a signal number, and inventing a `siginfo_t` to pass it
	// would be worse than saying so. The runtime's own SIGINT handler has a
	// plain recorder behind it, and that is chained (#458); the sanitizers'
	// handlers are for signals this hub never takes.
	void deliver(int signo) noexcept;

	// WHETHER THIS HUB CURRENTLY HOLDS `signo` - ASKED OF THE KERNEL, not read off
	// a member (#208). The question is "will a delivery of this signal ring my
	// pipe", and only the kernel knows: a `trap '' CHLD` inside the command that
	// is running RIGHT NOW has already replaced the disposition, and the next
	// `reassert` (which is on the way out of that command) has not happened yet.
	//
	// The one caller is `event_loop::await_child`, which parks a fiber on a
	// SIGCHLD it will never get if the answer is no - see the note there. One
	// `sigaction` query per foreground command, which is nowhere near a keystroke.
	[[nodiscard]] bool catches(int signo) const noexcept;

	// One byte, no signal. What `event_loop::stop()` rings to wake a loop that
	// is blocked in `poll` with nothing else to say.
	void poke() noexcept;

	// The SIGWINCH counter. READ THIS BEFORE THE ioctl, never after.
	[[nodiscard]] unsigned resize_count() const noexcept;
	// The counter itself, for the shell's builtin context (#433): it re-reads
	// the terminal size when this has moved since it last looked.
	[[nodiscard]] const volatile sig_atomic_t* resize_counter() const noexcept { return &_resizes; }

	// Consumes the wakeup byte and moves the pending signal numbers into `out`.
	// SIGWINCH is NOT among them - it is the counter, and a queue of resizes
	// would be a queue of stale sizes.
	std::size_t drain(tl::vector<int>& out) noexcept;
	// Whether `signo` is waiting, and it no longer is. One load when it is not.
	bool take(int signo) noexcept;
	// AROUND A READ OF THE KEYS (#544). `end_read`: whether a Ctrl-C came during it, and
	// so before the key it gave: the driver throws away what is unread, so a key behind
	// it is all that the read can have found. Two stores and a load.
	void begin_read() noexcept {
		_interrupted_read = 0;
		_reading = 1;
	}
	[[nodiscard]] bool end_read() noexcept {
		_reading = 0;
		return _interrupted_read != 0;
	}

private:
	// The body `install` and `reassert` share: ask the kernel, then catch,
	// ignore or stand aside per the rules on `reassert`.
	bool take_dispositions() noexcept;

	int _read_fd = -1;
	int _write_fd = -1;
	bool _installed = false;

	// Written by the handler, read by the loop. `volatile sig_atomic_t` is what
	// the C standard permits a handler to touch, and the array is fixed for the
	// same reason `runtime/signals.h`'s is.
	volatile sig_atomic_t _pending[kMaxTrackedSignal]{};
	volatile sig_atomic_t _resizes = 0;
	volatile sig_atomic_t _reading = 0;
	volatile sig_atomic_t _interrupted_read = 0;

	// What was installed before us the FIRST time we took this signal, put back
	// by `uninstall` and read by nothing else.
	struct sigaction _saved[kMaxTrackedSignal]{};
	bool _saved_valid[kMaxTrackedSignal]{};

	// What `deliver` chains to: the handler the kernel had at the LAST take, or
	// null for "nothing to call".
	//
	// A LOCK-FREE ATOMIC POINTER, and nothing bigger. `take_dispositions` writes
	// these and the handler reads them, so the store must be un-tearable - and it
	// cannot be fenced with `sigprocmask`, which masks the CALLING THREAD only
	// and says nothing about delivery to another. One pointer-sized relaxed store
	// against one relaxed load is the whole synchronisation: the race is benign
	// (an in-flight signal chains to the old target or the new one, both of which
	// are real handlers) and the value is never half-written.
	//
	// A `struct sigaction` will not do here for that reason; the flags it carried
	// are consumed at the STORE instead - an SA_SIGINFO handler is stored as null,
	// because this entry point has only a signal number to give it.
	std::atomic<void (*)(int)> _chain[kMaxTrackedSignal]{};
	static_assert(std::atomic<void (*)(int)>::is_always_lock_free,
	              "the chain slot is read from a signal handler and must never lock");
};

// ---------------------------------------------------------------------------
// The loop.
// ---------------------------------------------------------------------------

// The loop's inputs, by name. The fd behind one is its implementation detail,
// and `timer` has none at all.
enum class topic : std::uint8_t {
	tty,
	signal,
	timer,
	watch,
	count_,
};

[[nodiscard]] const char* name_of(topic which) noexcept;

// The descriptors the core is a function over. Passed in, never opened here.
struct loop_fds {
	int input = -1;
	int output = -1;
};

// HOW AN ACCEPTED LINE IS RUN (#208, and the owner's requirement on it).
//
// Both are first-class and both are tested. The choice is the HOST's, made once
// per `execute`, and nothing below `event_loop` can tell which was taken: the
// runtime sees `cooperation`, and `cooperation` sees `scheduler::block_or_park`,
// which is where the one branch lives.
enum class execution_mode : std::uint8_t {
	// The default. `execute` runs on the execution fiber, so the foreground wait
	// at the bottom of the interpreter can park and the loop stays alive: signals
	// are drained, the history's watch is polled, and #209's awaits have somewhere
	// to land.
	on_a_fiber,
	// `execute` on the host stack, `current() == nullptr` throughout, every wait a
	// blocking `::waitpid`. Kept because it is the honest fallback if a fiber stack
	// ever turns out to be the wrong place to fork from - and because a path that
	// is not exercised is a path that does not work.
	inline_,
};

struct loop_options {
	// The left prompt (F-40). A provider (#94) supplies it later; until then the
	// caller does, which is the same seam.
	tl::small_string prompt = "$ ";
	tl::small_string continuation;
	// The right prompt (#370, #516): drawn at the right edge, `right_indent` columns
	// short of it, of the line the input starts on while the input leaves room for it;
	// `right_continuation` on each later line of the input. Empty is none. A transient
	// one is not in the last frame of a line.
	tl::small_string right_prompt;
	tl::small_string right_continuation;
	std::uint16_t right_indent = 1;
	bool transient_right_prompt = false;
	bool transient_right_continuation = false;

	std::chrono::milliseconds escape_timeout = leshper::default_escape_timeout;
	leshper::terminal_capabilities capabilities = leshper::terminal_capabilities::floor();
	grapheme::width_policy width{};
	leshper::style prompt_pen{};
	leshper::style text_pen{};

	// The reactor that READS SHELL STATE (ADR-0009's keystone), NAMED FOR WHAT THE
	// NAME DECIDES. Every reactor runs on this thread - there is no other - so what
	// is left is the whole of what it ever decided: WHOSE HOST is stamped on the
	// token. A name rather than an ABI flag, because #93's registration tuple is
	// fixed and adding a bit to it for one built-in would be the side door the
	// whole registry design exists to prevent.
	tl::small_string host_stamped_reactor = "highlighter";

	// WHAT THE SCHEDULER'S WATCHDOG DOES when ANY slice runs 50 ms without
	// yielding (#198) - it is the scheduler's, not a reactor's. `log` for a shell,
	// where a frozen prompt is bad and a dead prompt is worse; the fiber-facing
	// tests pass `abort_` because in a test a slice that never checks in is the
	// defect under study.
	fiber::watchdog_action watchdog = fiber::watchdog_action::log;

	// What a SIGINT at the prompt runs (#98 decision 2). A name, so Ctrl-C is
	// rebindable exactly as a key is (F-13), and dispatched by the loop rather
	// than by the keymap because Ctrl-C never arrives as a byte: ISIG stays on,
	// so the driver turns it into a signal before any decoder could see it.
	// Empty means the loop does nothing with SIGINT but note it, which is what
	// the editor-only tests want.
	tl::small_string interrupt_action = "cancel_line";

	// Whether the loop owns the terminal's modes and foreground group. False in
	// the tests that drive it over a plain pipe, where there is nothing to own.
	bool manage_terminal = true;

	// WHAT THE TERMINAL DID TO THE FRAME ALREADY ON SCREEN WHEN IT WAS RESIZED
	// (#185, F-38). A repaint has to walk back up to that frame's top row before
	// it erases and redraws, and how far up that is depends on the terminal:
	//
	//   true  - a REFLOWING terminal rewrapped the frame's soft-wrapped rows at
	//           the new width, so the frame's top is now
	//           `lay_out(previous input, NEW width).screen.cursor().row` rows
	//           above the cursor. iTerm2, kitty, WezTerm, VTE (GNOME Terminal,
	//           Tilix), Windows Terminal and tmux's own panes all do this.
	//   false - a NON-REFLOWING terminal left the rows where they were, so the
	//           frame's top is `_previous.screen.cursor().row` rows above the
	//           cursor - the count from BEFORE the resize. xterm and macOS
	//           Terminal.app.
	//
	// Reflow is the default because it is what the terminals people use do, and
	// because #97 forbids asking the terminal anything at start-up - there is no
	// capability that answers this, so it is a setting rather than a probe. A
	// wrong answer costs one frame's worth of stale rows above the repaint, not
	// a corrupted screen: `\r` plus ESC[J still leave the terminal in a state
	// the next frame is painted correctly into.
	//
	// IT IS ONLY ABOUT THE TERMINAL (#189). The blitter writes soft rows through
	// the wrap, so `true` is correct BY CONSTRUCTION on a terminal that reflows;
	// the setting stays because the other kind still exists - on xterm and
	// Terminal.app a soft-wrapped row is still where it was, and the old row count
	// is still the answer.
	bool assume_reflow = true;

	// THE TERMINAL INTEGRATION (#405): OSC 133 marks, OSC 7, the title and
	// the cursor's shape, as `lesh.terminal{}` sets them - read at every
	// prompt, so a change applies from the next one. Written only when the
	// loop manages a terminal that is one, never over a pipe. (`TERM=dumb`
	// never gets here: the shell refuses to edit on it.)
	lua::terminal_settings terminal{};

	// WHICH OF THE TWO WAYS AN ACCEPTED LINE IS RUN (#208). `LESH_EXECUTION=inline`
	// picks the other one at the wiring site; every `UiLoop*` and `UiPty*` case
	// that touches the accept path runs both.
	execution_mode execution = execution_mode::on_a_fiber;

	// THE MODE EVERY FRESH LINE STARTS IN (#262), or empty to leave the mode as
	// the last line left it. `set -o vi` makes it `vi_insert`, as zsh starts each
	// line in viins; a view of a constant, so setting it allocates nothing.
	std::string_view line_mode;

	// The paste rule (#128's trap 4, fish's `read_normal_chars`): keep reading
	// while a zero-timeout poll says the fd is still readable, so a paste is one
	// edit and one repaint while a typed character paints now. The cap keeps a
	// process piping a gigabyte into the editor from being read in one turn.
	std::size_t readahead_limit = 64 * 1024;
};

// WHERE THE SESSION IS, AND WHICH FIBERS MAY RUN (#202; #145's grilling record).
//
// Written at exactly two places - `quiesce()`, which is the accept path's park,
// and `resume_after_execution()`, which is what runs when `execute` returns -
// and read by nothing that decides anything: which groups are runnable is
// derived from it rather than tracked beside it. `editing` and `executing` are
// the two states a session is ever observed in; `boundary` exists for the
// instant between them, where the history append has already happened inside
// `session::execute` and the prompt is refreshed before the editor comes back.
enum class phase : std::uint8_t {
	editing,     // the emitters are runnable and the terminal is ours
	executing,   // a command is running: the emitters group is parked
	boundary,    // `execute` has returned; the prompt is being put back
};

[[nodiscard]] const char* name_of(phase which) noexcept;

// THE SCHEDULER'S LANES, NAMED. `fiber::scheduler` is deliberately agnostic
// about what its eight group indices mean (#200); these are the host's names for
// the two the design has.
//
// `observers` HAS NO MEMBERS YET and the id is reserved on purpose: the owner's
// framing of the two reactor kinds puts history persistence and telemetry there,
// they are fed by an ordered `queue<T,N>` rather than by a conflating `slot`, and
// they are the group that stays runnable through `boundary`. Naming the id here
// is what keeps `emitters` from silently meaning "all fibers".
enum class fiber_group : std::uint8_t {
	emitters = 0,
	observers = 1,
	// THE EXECUTION LANE (#208), AND IT IS NEVER PARKED BY PHASE. Every other
	// lane's bit is derived from where the session is; this one is what the phase
	// is ABOUT, so deriving it would be circular - `executing` means "the
	// execution fiber is the thing that may run". It holds exactly one fiber, and
	// only in `execution_mode::on_a_fiber`.
	execution = 2,
	// IDLE WORK (#356): the one fiber that runs `set_idle_work`'s step after a
	// frame is on the screen. Parked with the emitters while a command runs.
	idle = 3,
	// THE POPUP'S SAVE-UNDER (#406): the one fiber that reads the screen back
	// from Rex. Parked with the emitters while a command runs.
	save_under = 4,
};

[[nodiscard]] inline constexpr std::uint8_t group_index(fiber_group which) noexcept {
	return static_cast<std::uint8_t>(which);
}

[[nodiscard]] inline constexpr std::uint8_t group_mask(fiber_group which) noexcept {
	return fiber::group_mask_of(group_index(which));
}

// One registered reactor's fiber, its slot, and the storage its compute serves
// out of. Defined in loop.cpp - nothing outside it needs the shape, and holding
// it behind a `unique_ptr` is what makes a lane's address stable for the life of
// the loop, which the fiber's userdata and the slot's parked-receiver pointer
// both require.
struct reactor_lane;

// How long typing rests before the automatic popup OPENS (#453, #457): an IDE's
// 100 ms. A run of keys from a fast typist (60-80 ms apart) asks the completer
// once, when it stops.
inline constexpr std::chrono::milliseconds popup_open_pause{100};
// And before an OPEN popup that could not follow the key is asked about again
// (#457): a `/`, a Lua function's rows. Its rows are an earlier word's until
// then, so this one is short.
inline constexpr std::chrono::milliseconds popup_refresh_pause{50};
// How long a completion waits for a source that is still working (#475) before its
// list is made without it. `git status` needs 160 ms for 50,000 files; much longer
// than this and Tab looks as if it did nothing.
inline constexpr std::chrono::milliseconds completion_patience{400};

// What one turn did. A value rather than a log line, so a test can assert on it.
struct turn_result {
	std::size_t events = 0;         // events fed to editor.step
	std::size_t topics_drained = 0; // topics that had something to say
	bool rendered = false;
	bool timed_out = false;         // poll expired with nothing ready
	bool exiting = false;           // the loop is done: EOF, an exit action, stop()
};

// The port's answer, for the action blocked on it (#92's contract: synchronous
// from the action's point of view).
struct port_result {
	std::int32_t status = LESH_OK;
	bool answered = false;
};

class event_loop {
public:
	event_loop(loop_fds fds, loop_options options = {});
	~event_loop();

	event_loop(const event_loop&) = delete;
	event_loop& operator=(const event_loop&) = delete;

	// THE EDITOR STATE, owned here. ADR-0009: the loop owns it, and nothing else
	// may touch it while the loop is running.
	[[nodiscard]] leshper::state& editor() noexcept { return _state; }
	[[nodiscard]] const leshper::state& editor() const noexcept { return _state; }

	[[nodiscard]] const loop_options& options() const noexcept { return _options; }
	[[nodiscard]] loop_options& options() noexcept { return _options; }
	[[nodiscard]] terminal& tty() noexcept { return _terminal; }

	// --- Attachment ---------------------------------------------------------
	//
	// Each is optional and each adds a topic. An editor with nothing attached is
	// still a working editor over `tty`, `signal` and `timer`, which is what the
	// smallest tests drive.

	// The `signal` topic, which always exists: the loop builds its own hub, so
	// `stop()` has a pipe to ring even in a process that installed no handler.
	// `attach_signals` repoints it at one the caller owns.
	[[nodiscard]] signal_hub& signals() noexcept { return *_signals; }

	// The registry, which is what gives the loop reactors to spawn fibers for: a
	// reactor is a fiber in this loop's own scheduler, spawned when the dispatch
	// table is built.
	void attach_registry(leshper::registry& reg) noexcept;

	// THE SHELL, CALLED DIRECTLY. `execute` and `port_call` are made from
	// `accept_current_line`, `finish_cancelled_line` and `call_port`, on this
	// thread.
	//
	// `host` is the door to what the shell KNOWS (`leshper::host`), stamped on
	// every token the host-stamped reactor is given - and it is a PARAMETER rather
	// than a second attachment for the reason #151 wrote: a field that has to be
	// filled in somewhere else is a field that can be forgotten there, and that
	// one was, for a whole wave. Null is legal and means "no host attached" -
	// every name classifies as LESH_COMMAND_UNKNOWN - but it has to be WRITTEN.
	//
	// `executing` is ADR-0009's tripwire, raised around the two calls. Null means
	// the loop keeps raising its OWN, which nothing reads - the same arrangement
	// `_own_signals` makes for the hub, and what lets the raise itself be
	// unconditional (#211 §1.7).
	//
	// `knowledge` is what the LOOP ITSELF reads the shell through (#216), as
	// distinct from `host`, which is what a REACTOR reads it through. The theme's
	// `LESH_COLOR_*` overrides are resolved on the render path, which is the
	// loop's own code and has no request token to reach a host with. Null is legal
	// and means the loop paints the default theme and nothing else - which is what
	// every test that drives a bare loop wants, and is why it is a parameter here
	// rather than an attachment that could be forgotten (#151's argument for
	// `host`, applied again).
	//
	// None of the four is owned and all must outlive the loop.
	void attach_shell(shell_side& shell, const leshper::host* host = nullptr,
	                  shell_executing_flag* executing = nullptr,
	                  const shell_knowledge* knowledge = nullptr) noexcept;

	// What every token this loop mints for the shell-thread reactor reads through.
	// Exposed so the wiring site can assert the loop and the registry are looking
	// at one object, which is the assertion #151 left behind.
	[[nodiscard]] const leshper::host* shell_host() const noexcept { return _shell_host; }

	// And the loop's own read of the same shell (#216), exposed on the same terms
	// and for the same reason: the wiring site asserts it arrived.
	[[nodiscard]] const shell_knowledge* shell_knowledge_read() const noexcept {
		return _shell_knowledge;
	}

	// Times a `LESH_COLOR_*` value has been handed to the grammar (#216).
	//
	// A COUNTER BECAUSE THE CLAIM IS OTHERWISE UNOBSERVABLE, and it is the claim
	// that keeps the live read affordable: a value is parsed when it CHANGES and
	// never again, so a spec the grammar refuses - the one a typo leaves sitting
	// in `~/.leshrc` - costs one parse and not one per frame. Neither the picture
	// nor the allocation count can see the difference (`parse_style` is
	// `constexpr` and touches no heap, and re-assigning a warm string does not
	// either), so the number is the only honest instrument. It is the same kind of
	// thing as `watch_drains` and `applied_batches` above: what the loop DID,
	// exposed so a test can assert it did it once.
	[[nodiscard]] std::size_t theme_specs_parsed() const noexcept { return _theme_parses; }
	// How many times the theme was RESOLVED (links followed, derived colours
	// evaluated), and the chrome variables parsed: the instruments for "once
	// per change, never per key" (#381 follow-up).
	[[nodiscard]] std::uint64_t theme_resolutions() const noexcept { return _theme.resolutions(); }
	[[nodiscard]] std::size_t chrome_specs_parsed() const noexcept { return _chrome_parses; }
	// The chrome a component wears now, as the last paint made it.
	[[nodiscard]] const leshper::panel_chrome& component_chrome(leshper::ui_component c) const noexcept {
		return _component_chrome[static_cast<std::size_t>(c)];
	}

	void attach_signals(signal_hub& hub) noexcept;

	// THE `watch` TOPIC (#195), which is §8's fd-readable hook and is one
	// attachment like the four above.
	//
	// A FUNCTION POINTER AND A `void*`, NOT A `std::function`, and it is the
	// same trade #93's reactor tuple makes: a `std::function` built from a
	// capturing lambda heap-allocates at the attachment site and hides an
	// indirect call behind a type nothing here can name. The one call site is a
	// captureless lambda plus the owner's address, which is three lines there
	// and no allocation anywhere.
	//
	// `on_readable` RUNS INSIDE THE TURN, on the one thread, and is responsible
	// for CONSUMING what made the fd readable - a hook that leaves its descriptor
	// readable turns the poll into a spin. It must not block; the history's drain is a
	// non-blocking read, a `stat` and a pointer swap.
	//
	// The descriptor is BORROWED. The loop never closes it and never reads it;
	// whoever attached it owns it and must detach before it dies.
	//
	// A LIST OF REGISTRATIONS, KEYED BY CONSUMER (#247). `userdata` is the
	// consumer's identity: attaching again with the same one REPLACES that
	// consumer's descriptor and hook - which is how a consumer re-targets, since
	// re-opening its `file_watch` may hand it a different descriptor number - and
	// a new one takes a free slot. Each consumer owns its own `file_watch`, so a
	// drain needs no demultiplexing: `file_watch::drain` says what KIND of thing
	// changed and never which entry, and one kernel instance shared by two
	// consumers could not tell them which of them it was about. ADR-0011 §The
	// watch topic has the alternative that was weighed.
	//
	// `kMaxWatches` SLOTS, FIXED, and no allocation anywhere: not at attach, not
	// per turn, not on a drain. False when every slot is taken by somebody else -
	// a refusal is the same degradation a kernel that will not give out an
	// instance already forces on every consumer.
	//
	// A descriptor below zero or a null hook DETACHES that consumer, the
	// both-or-neither rule: a descriptor with nothing to consume it would be
	// polled forever and never drained.
	static constexpr std::size_t kMaxWatches = 4;
	// `zle -F`'s descriptors in one poll; more wait their turn.
	static constexpr std::size_t kMaxDescriptorWatches = 8;
	bool attach_watch(int fd, void (*on_readable)(void* userdata), void* userdata) noexcept;
	// Idempotent; a consumer that never attached is a no-op. Safe from inside a
	// hook, including the consumer's own.
	void detach_watch(const void* userdata) noexcept;
	// The consumer's descriptor, or -1 when it has none.
	[[nodiscard]] int watch_fd(const void* userdata) const noexcept;
	[[nodiscard]] std::size_t watch_count() const noexcept;
	// Times any `watch` hook has been run, over every consumer. A test waits on
	// this.
	[[nodiscard]] std::size_t watch_drains() const noexcept { return _watch_drains; }

	// --- The read entry (#98, fish #9181) -----------------------------------

	// Everything that must happen every time the editor starts reading:
	// SIGTTOU ignored, the foreground group RECLAIMED unconditionally, raw mode
	// re-asserted, and the winsize re-queried - which is what makes a missed
	// resize during a command structurally impossible rather than handled.
	void enter_read();

	// The first half of `enter_read`, and the part that is not about the editor:
	// SIGTTOU and SIGTTIN ignored, then the foreground group reclaimed. No modes,
	// no size. A no-op when the loop does not manage the terminal.
	//
	// PUBLIC FOR THE SESSION'S STARTUP (#236). The rc file runs before the first
	// read, and every external command in it hands the terminal to its own group
	// with `tcsetpgrp` from a background group - legal only while the inherited
	// SIGTTOU ignore stands. Without this the kernel stopped every one of them
	// before its exec. bash (`initialize_job_control`) and zsh (`init_io`) take the
	// terminal and ignore the job-control signals before any startup file is read;
	// this is the same take, made at the same point.
	void take_terminal();

	// THE SESSION'S FIRST TAKE (#243), once, before the rc file - what bash's
	// `initialize_job_control` and zsh's `acquire_pgrp` do at interactive
	// startup, in their order:
	//
	//   1. wait until this process's group is the foreground one - a `lesh &`
	//      stops itself until `fg` rather than fighting the job that has it;
	//   2. SIGTSTP ignored with SIGTTOU and SIGTTIN, so a Ctrl-Z during the rc
	//      cannot stop the shell (the hub ignores it too, but only after the rc);
	//   3. a process group of its own when it is not already a leader, with the
	//      terminal handed to it, the group that had it remembered;
	//   4. `take_terminal`.
	//
	// A no-op when the loop does not manage the terminal.
	void start_job_control();

	// The other half, after the session's last command: the terminal and the
	// process back to the group `start_job_control` took them from, if it took
	// them from one. A no-op otherwise.
	void end_job_control();

	// Gives the terminal back: cooked modes, bracketed paste off, held input
	// dropped. What `quiesce` calls, and what the caller calls when the editor
	// is finished for good.
	void leave_read();

	// --- Turns ---------------------------------------------------------------

	// One poll and everything that follows from it. `timeout_ms` is the caller's
	// - a test passes 0 for "whatever is ready now" - and the no-argument form
	// computes it from the deadlines, which is what `run()` uses.
	turn_result turn(int timeout_ms);
	turn_result turn();

	// `min(deadlines) - now`, in milliseconds, or -1 when nothing is waiting on
	// time. The `timer` topic IS this number: there is no timer fd.
	[[nodiscard]] int poll_timeout_ms() const noexcept;

	// Turns until the editor exits or `request_stop()` is called. THE READ, whole:
	// `enter_read`, the first paint, turns, `leave_read`. On the caller's thread,
	// which is main; there is nothing to start and nothing to join.
	void run();

	// Asks `run` to leave after the turn it is in. Set by Ctrl-D, by an `exit`
	// the shell just ran (`session::execute`, from inside the `execute` call this
	// loop made) and by a hangup; read by `run`'s own `while` and by
	// `accept_current_line` immediately after the call returns.
	void request_stop() noexcept;

	// --- Quiesce (#91, #128, ADR-0011) --------------------------------------

	// The emitters superseded and their group parked, the terminal restored and
	// given up, the decoder's held bytes dropped. After this returns, a fork on
	// this thread is legal.
	//
	// AND IT IS ONE OF THE TWO PHASE WRITERS (#202): this is the accept path's
	// park, so it is where `editing` becomes `executing`. The supersede is F-22's
	// rule - at accept whatever is still computing is abandoned, the highlight having
	// been settled before the last frame (#462) - and it is what makes
	// "an emission computed for the dead line is never applied" a fact rather
	// than a hope: the flag is up, so the fiber's own poll abandons the walk, and
	// the receiver declines to apply a batch whose token was superseded.
	//
	// IDEMPOTENT, AND NOTHING NESTS. The two callers are `accept_current_line` and
	// `finish_cancelled_line`, neither reachable from inside the other, and the
	// nested case - `vared` running the editor from inside a command - is phase 2's
	// nested await and not a second park. So a second call is a no-op and one
	// resume is owed, which `resume_after_execution` asserts.
	// `runs`: a line that runs something, whose job a Ctrl-Z is for.
	void quiesce(bool runs = true, bool typed_line = false);

	// The other end, and the SECOND phase writer: `executing` becomes `boundary`
	// the moment `execute` has returned - the history append already happened
	// inside `session::execute` and the prompt is refreshed here - and `boundary`
	// becomes `editing` when the terminal, the modes and the size are back and the
	// emitters group is resumed. The next render is a full repaint: the screen is
	// whatever the command left, so there is no `previous` to diff against.
	void resume_after_execution();

	// The debug assertion every fork-and-continue site carries (#91), and it
	// asserts the two things that are not already a store two lines up: NO EMITTER
	// IS MID-SLICE, and the terminal is out of raw mode. The first is structurally
	// true - the host is the only resumer, and nothing a reactor can reach forks -
	// and is asserted anyway, because "structurally true" is a sentence and an
	// assertion is a test; the second is the half only the loop can check.
	void assert_quiesced() const noexcept;
	[[nodiscard]] bool quiesced() const noexcept { return _quiesced; }

	// --- Accept, and the port ------------------------------------------------

	// The whole accept path: park, restore the terminal, CALL `execute`, then
	// reclaim, re-assert, resume and redraw with a fresh line.
	//
	// Answers the status the shell reported, or nothing when no shell is
	// attached - in which case the line is still finished and cleared, which is
	// what the editor-only tests exercise.
	std::optional<std::int32_t> accept_current_line();

	// The other half of `cancel_line`: the shell sets `$?` = 130 and runs the
	// user's INT trap (#98 decision 3). Delivered as an EMPTY LINE through the
	// same `execute` an accepted line takes, on the same park-restore path,
	// because a trap body may fork. A no-op with no shell attached.
	void finish_cancelled_line();

	// `bind -x` (#186): the `run_shell_function` effect, performed. The accept
	// path with a different call in the middle - the frame is erased, the
	// editor quiesced, the function run through `run_the_line` (so on the
	// execution fiber, or inline under `LESH_EXECUTION=inline`, exactly as a line
	// would be), and the editor resumed. What the function wrote to `$BUFFER` and
	// friends comes back as ONE `set_buffer` event for `step`, and the line is
	// repainted in full whether it wrote anything or not.
	void run_bound_function(const leshper::run_shell_function& request);
	// `zle -F` (#486): the handlers of the descriptors the turn's poll found
	// readable, from `first` in the poll set, each run as a bound function is.
	void run_descriptor_handlers(int first, int count);
	// `sched` (#347): whether a command of its list may run now - at the prompt,
	// and not in the middle of a key sequence or a paste - and the run of one
	// whose time has come.
	[[nodiscard]] bool may_run_scheduled() const noexcept;
	void run_scheduled();

	// THE NESTED PICK (#251): a COMMAND asking for the editor's picker. `zi` is
	// the one caller - a builtin that, like zoxide's `zi` running fzf, takes the
	// terminal mid-command, shows a list, and returns what was chosen.
	//
	// Called from INSIDE `run_the_line` - on the execution fiber, or on this
	// stack under `LESH_EXECUTION=inline` - with the loop quiesced. It takes the
	// terminal back into raw mode, saves the editor state, opens a picker over
	// `source` with `query` on a frame of its own (`prompt` before the query),
	// and turns the loop until the picker closes: the turns read the tty and
	// render while `_picking` is up, as they do at a prompt. The fiber parks on
	// the waiter table meanwhile; inline, this frame turns the loop itself. Then
	// the frame is erased, the editor state put back exactly as it was - a
	// `directory_picker` key run from a half-typed line finds its line again -
	// and the terminal handed back cooked.
	//
	// WHAT WAS PICKED IS THE HOST'S, not the loop's: the editor's closing
	// question names the accepted match, and the host that answers the source
	// keeps it (`editor_host::take_directory_choice`). The loop says only how the
	// picker ended. While it is open, a line accept, a cancel, an end of file and
	// a bound function are dropped: there is no line of the user's to act on.
	enum class pick_end : std::uint8_t {
		closed,        // an accept or a cancel; the host knows which
		interrupted,   // SIGINT while it was open
		unavailable,   // no terminal, a forked child, already picking, no source
	};
	pick_end pick(std::uint32_t source, std::string_view query, std::string_view prompt);
	[[nodiscard]] bool picking() const noexcept { return _picking; }

	// The console `$BUFFER`, `$LBUFFER`, `$RBUFFER` and `$CURSOR` resolve
	// through (#186). The session installs it on `shell_state`; it is open only
	// while `run_bound_function` is running one.
	[[nodiscard]] buffer_console& editor_console() noexcept { return _editor_console; }

	// --- The widgets zsh's editor runs by itself (#488, line_hooks.cpp) -------

	// Where `zle -N` keeps the widgets. Null, the default, is no hooks.
	void attach_widgets(const leshper_binding_console* widgets) noexcept {
		_widgets = widgets;
		_line_hooks = widgets != nullptr ? &widgets->line_hooks() : &no_line_hooks;
	}
	// The running call is a hook's, not a pressed key's.
	[[nodiscard]] bool in_line_hook() const noexcept { return _in_hook; }
	// The widget the last key ran, by its zsh name.
	[[nodiscard]] std::string_view last_widget(tl::small_string& scratch) const;
	// `zle reset-prompt` made the prompt during the call that just ended.
	[[nodiscard]] bool prompt_was_reset() const noexcept { return _prompt_reset; }
	// `vared` is reading: Enter ends it whatever the text looks like.
	[[nodiscard]] bool editing_value() const noexcept { return _editing_value; }

	// #92's port, from the loop's side: call `shell_side::port_call` and answer
	// what it said. The action sees a synchronous call because it IS one; the
	// terminal keeps the EDITOR's modes throughout (fish #7770 - an action's shell
	// code never gets ECHO back).
	port_result call_port(std::string_view code);

	// --- The foreground wait (#208) -----------------------------------------

	// WHAT `cooperation::wait_child` BECOMES ON AN INTERACTIVE HOST, and the only
	// thing in this class the runtime can reach. `loop_cooperation` below is the
	// adapter; this is the implementation, and it is short because
	// `scheduler::block_or_park` owns the one decision:
	//
	//   nobody to park (inline mode, an action's `port_call`, the EXIT trap after
	//   `run()` has returned) -> a blocking `::waitpid`, exactly as before;
	//   on the execution fiber -> the waiter goes into `_awaits`, the fiber parks,
	//   and the SIGCHLD wake reaps it.
	//
	// ONLY AWAITED PIDS ARE EVER REAPED, never `-1`: a background child stays a
	// zombie until `wait` asks for it, exactly as today, so no job-control
	// semantics move in this ticket.
	pid_t await_child(pid_t pid, int flags, int* status) noexcept;

	// --- The input wait (#209) ----------------------------------------------

	// WHAT `cooperation::await_readable` BECOMES ON AN INTERACTIVE HOST, and the
	// sibling of `await_child` in every respect that matters: the same primitive
	// owns the same one decision, the entry lives on the awaiting fiber's own
	// frame, and this function is five lines because of it.
	//
	//   nobody to park -> nothing at all; the caller's `::read` blocks as today;
	//   on the execution fiber -> the fd goes into `_awaits`, it joins the poll
	//   set for exactly as long as the wait lasts, the fiber parks, and the
	//   readiness wakes it.
	//
	// AND IT IS THE TTY'S WAY BACK INTO THE POLL SET WHILE A COMMAND RUNS. #208
	// took the tty TOPIC out during `executing` - the bytes a user types belong to
	// the command, not to an editor that is not on screen - and this puts the same
	// descriptor back, as an INTEREST rather than as a topic: nothing drains it,
	// nothing decodes it, and the byte that made the poll return is still in the
	// kernel for the builtin's own `::read` to take. A key that arrives while
	// nothing awaits the tty does exactly what it did before: nothing. It waits in
	// the kernel buffer for the next `read` or for the next prompt.
	//
	// AND A KEYBOARD INTERRUPT THAT ABANDONS THE COMMAND ENDS IT (#242). A Ctrl-C
	// at `read x` is the shell's to answer, and the builtin can only answer it
	// if its fiber wakes to look - so a drained signal ends the wait when
	// `shell_knowledge::interrupt_abandons_command` says so, and only then. Any
	// other signal (a SIGCHLD, a SIGINT with an INT trap) leaves the fiber
	// parked: the verb still answers nothing, so a fiber it woke goes straight
	// into `::read`, and that read must not block the loop.
	void await_readable(int fd) noexcept;

	// --- The timed wait (#179) ----------------------------------------------

	// WHAT `cooperation::await_deadline` BECOMES ON AN INTERACTIVE HOST, the third
	// entry in the same table and the third five-line function over the same
	// primitive:
	//
	//   nobody to park -> `::poll(nullptr, 0, ms)`, the no-op's own sleep;
	//   on the execution fiber -> an entry with a due instant and no descriptor,
	//   the turn's poll timeout bounded by it, and the fiber parked until either
	//   the instant passes or a signal byte is drained.
	//
	// THE SIGNAL HALF IS WHAT MAKES Ctrl-C WORK, and it is the no-op's EINTR said
	// in this loop's words. `poll` with no descriptors is never restarted, so a
	// script's `tail -f` wakes the moment SIGINT's handler has run and finds it
	// pending; here the same SIGINT rings the hub's pipe, `drain_signal_topic`
	// counts it, and the wait is over on that turn rather than at the interval's
	// end. What the woken caller does with the wake is the caller's - the verb
	// answers nothing, as `await_readable` answers nothing.
	//
	// AND A DESCRIPTOR MAY END IT TOO (#217): `wake_on` joins the poll set for
	// the length of the wait exactly as `await_readable`'s descriptor does, and
	// the probe asks each with the same readiness rule. `ms < 0` is no deadline,
	// so a `tail -f` on a watch parks until its file changes and the loop's poll
	// has no timeout of its own to wake for.
	void await_deadline(int ms, std::span<const int> wake_on = {}) noexcept;

	// WHAT `cooperation::on_directory_changed` BECOMES (#405): the shell's
	// `cd` moved, and the terminal hears OSC 7 at once rather than at the
	// next prompt, so a split opened while `cd x && make` runs opens in `x`.
	void report_directory(std::string_view pwd) noexcept;

	void before_exec() noexcept {
		if (_shell != nullptr)
			_shell->before_exec();
	}

	// --- Rendering -----------------------------------------------------------

	// Lays out and blits. `previous` is kept here, and a full repaint is what
	// happens when the sizes disagree or the screen's contents are unknown.
	void render();

	// THE LAST FRAME OF A LINE (#462), accepted, cancelled or left by Ctrl-D: the
	// prompt and the final text in the highlighter's answer to that text, and
	// nothing else - no suggestion, hint, popup, menu, panel or reserve - with the
	// cursor at the text's end, so what is written next starts below all of it.
	// A transient right prompt goes too (#516), and any that `written_behind`, which
	// the caller writes at the cursor, would reach.
	void settle_line(std::string_view written_behind = {});
	void settle_marks();
	// Forgets `previous`, so the next render repaints everything.
	void invalidate() noexcept { _have_previous = false; }
	// What the terminal can show (#377), recomputed by the session at a
	// command boundary when TERM, COLORTERM or NO_COLOR was written. The next
	// line is painted with it; cells of a frame already on the screen that the
	// next diff leaves alone keep the pens they had.
	void set_capabilities(leshper::terminal_capabilities caps) noexcept {
		_options.capabilities = caps;
		_blitter.set_capabilities(caps);
		// A derived colour is stored as truecolor or quantized once, by depth.
		note_terminal_colors();
	}
	// The terminal's colours and depth into the theme (#381 follow-up).
	void note_terminal_colors() noexcept;
	// The terminal's query writes so far: the startup batch, a later palette.
	[[nodiscard]] unsigned terminal_query_writes() const noexcept { return _terminal.query_writes(); }
	// Reads the next OSC 10/11 answer as colours, as after the loop's own
	// query: what lets a test over a pipe, where no query is written, feed
	// the answer through the decoder the real one takes.
	void expect_terminal_colors() noexcept { _decoder.expect_replies(); }
	// Option-Left and Option-Right as `ESC b` and `ESC f` (#539).
	void read_as_arrows(bool escape_b, bool escape_f) noexcept {
		_decoder.read_as_arrows(escape_b, escape_f);
	}
	// WHAT THE TERMINAL IS AND TAKES (#410): the environment's answer from the
	// start, the probe's as its replies arrive. Nothing waits on it.
	[[nodiscard]] const ui::terminal_caps& terminal_caps() const noexcept { return _caps; }
	// The terminal's mode stack (#410), for the tests' byte assertions.
	[[nodiscard]] const mode_stack& terminal_modes() const noexcept { return _terminal.modes(); }

	// --- Idle work (#356) ----------------------------------------------------
	//
	// WORK THAT MAY WAIT FOR THE PROMPT, and the prompt must not wait for it: the
	// `$PATH` warm and the history open. One job per loop, run as a STEP
	// FUNCTION on a fiber of its own (`fiber_group::idle`) that yields after
	// every step, so a key typed meanwhile waits for one step and not for the
	// whole job. `step` answers true when nothing is left.
	//
	// OWED, THEN WOKEN BY A FRAME. `owe_idle_work` only marks it; the fiber is
	// woken at the end of the next `render` at the prompt, which is what puts the
	// work AFTER the prompt's bytes and never before them. The first `turn`
	// after that frame gives it its first slice before it polls the terminal.
	// While a command runs the group is parked with the emitters, so a step never
	// lands inside a command, and an owe made at the command boundary waits for
	// the frame that follows it.
	//
	// The fiber is spawned at the first frame that finds work owed, so a loop
	// that never owes any (most tests) reserves no stack.
	using idle_step_fn = bool (*)(void* userdata);
	void set_idle_work(idle_step_fn step, void* userdata) noexcept {
		_idle_step = step;
		_idle_userdata = userdata;
	}
	void owe_idle_work() noexcept { _idle_owed = true; }
	[[nodiscard]] bool idle_work_owed() const noexcept { return _idle_owed; }
	// --- A program run aside (#464) -----------------------------------------
	//
	// ONE AT A TIME ON EACH LANE, for the shell's own questions to other programs: the turns
	// go on, the poll set has its pipe, and `done` is called from a turn once it
	// is over - reaped, or killed with its group when `spec.timeout` ran out.
	// `done` may run the next one. False when one is running or this one did not
	// start. What still runs when the loop goes is killed, and `done` not called.
	//
	// THE PROMPT HAS A LANE OF ITS OWN (#515), so that a slow `git status` holds up no
	// completion. It is served at the prompt only: `done` changes what is drawn there.
	enum class aside_lane : std::uint8_t { questions, prompt, count_ };
	using aside_done_fn = void (*)(void* userdata, const lua::run_outcome& outcome);
	bool run_aside(const lua::run_spec& spec, runtime::shell_state& shell, aside_done_fn done,
	               void* userdata, aside_lane lane = aside_lane::questions);
	// `done` is not called. The next turn that does not hold up a line kills it.
	void stop_aside(aside_lane lane) noexcept {
		_asides[static_cast<std::size_t>(lane)].child.drop();
	}
	[[nodiscard]] bool aside_active(aside_lane lane = aside_lane::questions) const noexcept {
		return _asides[static_cast<std::size_t>(lane)].child.active();
	}
	[[nodiscard]] pid_t aside_pid(aside_lane lane = aside_lane::questions) const noexcept {
		return _asides[static_cast<std::size_t>(lane)].child.pid();
	}
	// The prompt's text in `options()` is another one: a frame at the end of the turn.
	void prompt_changed() noexcept { _needs_render = true; }
	// A job ended and the CHLD trap it is owed has not run yet.
	[[nodiscard]] bool job_trap_due() const noexcept { return _job_ended || _traps_for_job; }
	// The source a completion waits for is done (#475).
	void completion_source_done() noexcept {
		if (_completion_due.has_value() || _completion_late)
			_completion_due = clock::time_point::min();
	}
	void set_completion_patience_for_tests(std::chrono::milliseconds patience) noexcept {
		_completion_patience = patience;
	}
	// --- The popup's save-under (#406) ------------------------------------
	//
	// INTERNAL. The constructor installs one by itself when `rex::detect_rex`
	// finds a Rex terminal under a loop that manages its terminal; there is no
	// setting. This is the test seam: a test hands in one over a fake transport
	// (or null, to take the detected one away). Not for anything else.
	void install_save_under(tl::unique<rex::save_under> made) noexcept;
	[[nodiscard]] rex::save_under* save_under_for_tests() const noexcept { return _save_under.get(); }
	[[nodiscard]] const fiber::fiber* save_under_fiber() const noexcept { return _save_under_fiber; }

	// The idle fiber, or null before the first frame that found work owed.
	[[nodiscard]] const fiber::fiber* idle_fiber() const noexcept { return _idle; }
	// A full repaint on this turn: for idle work that had to write to the
	// terminal (a warning), so the frame is drawn again below it.
	void repaint_all() noexcept {
		_have_previous = false;
		_needs_render = true;
	}
	// A full repaint of the frame the terminal is STILL SHOWING (#426): new
	// pens, nothing written under it. Not `repaint_all`, whose paint starts
	// wherever the cursor is because it assumes something was written below
	// the frame; here the cursor is inside the frame, at its own cursor cell,
	// and a paint from there draws a second prompt below the first.
	void repaint_in_place() noexcept {
		_repaint_in_place = true;
		_needs_render = true;
	}

	// --- What the loop learned -----------------------------------------------

	// What each reactor last said, applied under the generation drop rule, is
	// `editor().marks` and `editor().proposals` - the painted half and the half
	// an accepting action reads - and is not accessible from anywhere else. #129
	// left a `decorations()` accessor here standing in for `state::decorations`
	// while that was still a placeholder, and said that when it gained a type the
	// application would land in `take_batch` and the accessor would go with it.
	// #141 gave it a type and #144 gave the proposals one beside it; what is left
	// here is a COUNT, which is what a test waits on.
	[[nodiscard]] std::size_t applied_batches() const noexcept { return _applied; }
	// Batches dropped because their generation had moved on (N-4, counted).
	[[nodiscard]] std::size_t dropped_batches() const noexcept { return _dropped; }
	[[nodiscard]] std::size_t timer_dispatches() const noexcept { return _timer_dispatches; }
	// THE REACTORS' RERUNS (#424). The one deadline every pending
	// `lesh_request_wake_in` and `lesh_reactor_wake` is folded into, as a tick
	// of the virtual clock (`ui/virtual_clock.h`), or 0 when none is pending -
	// and then the poll timeout does not hear of reactors at all. `reactor_wake_at`
	// is one reactor's own pending tick, 0 for none; `reactor_reruns` counts the
	// LESH_EVENT_TIMER sends it has had.
	[[nodiscard]] std::uint64_t reactor_wake_deadline() const noexcept { return _reactor_wake_next; }
	[[nodiscard]] std::uint64_t reactor_wake_at(std::string_view reactor) const noexcept;
	[[nodiscard]] std::size_t reactor_reruns(std::string_view reactor) const noexcept;

	// --- The reactor fibers (#202) -------------------------------------------

	[[nodiscard]] phase session_phase() const noexcept { return _phase; }
	// Whether the execution fiber has been spawned. Null until the first line is
	// accepted, and null for ever in `execution_mode::inline_` - which is what a
	// test asserts to know which of the two paths it is on.
	[[nodiscard]] bool has_execution_fiber() const noexcept { return _execution != nullptr; }
	// WHETHER A COMMAND IS ON THAT FIBER RIGHT NOW, which is the one state this
	// loop may never be destroyed in: `~scheduler` unmaps a parked stack without
	// unwinding it, so an abandoned `execute` leaks the executor's frames, leaves
	// its redirection fds open, orphans its child and never unwinds
	// `shell_executing_flag::scope`. Between commands the fiber is parked in
	// `recv` on its inbox, and the inbox's waiter is the whole of the evidence.
	[[nodiscard]] bool has_execution_fiber_mid_command() const noexcept {
		return _execution != nullptr && !_exec_inbox.has_waiter();
	}
	// THE ONLY WAY A TEST CAN REACH THE FATAL-POLL PATH. `poll(2)` answers
	// POLLNVAL in `revents` for a closed descriptor and returns -1 only for
	// conditions a test cannot arrange with a real fd, so the next `n` polls in
	// `turn` answer -1 with EBADF instead - which is what a terminal that has gone
	// away looks like from here. Zero, the default, is every shell.
	void fail_next_polls(int n) noexcept { _fail_polls = n; }
	// Slices the execution fiber has been given, and waits outstanding right now -
	// a child's or a descriptor's, because since #211 §1.1 there is one table and
	// it does not distinguish. Both are counters a test reads; neither decides
	// anything, and a table that is not empty when a wait is over is a pointer
	// into a frame that has returned.
	[[nodiscard]] std::size_t execution_slices() const noexcept;
	[[nodiscard]] std::size_t awaited() const noexcept { return _await_count; }
	// THE SCHEDULER, and it is named for what it is: it holds the execution fiber
	// as well, and `reactors()` had not been true of it since #208.
	[[nodiscard]] const fiber::scheduler& scheduler() const noexcept { return _sched; }
	// Lanes, which is one per reactor the dispatch table has ever held.
	[[nodiscard]] std::size_t lanes() const noexcept { return _lanes.size(); }

	// Per-reactor counters, by name; zero for a name with no fiber. `slices` is
	// the scheduler's own count of resumes, which is what "a slice before AND
	// after the UI part" is asserted with; `computes` counts `recv`s served,
	// `abandoned` counts batches a supersede kept from being applied, and
	// `yields` counts the mid-compute yields the cancellation poll performed.
	[[nodiscard]] std::size_t reactor_slices(std::string_view reactor) const noexcept;
	[[nodiscard]] std::size_t reactor_computes(std::string_view reactor) const noexcept;
	[[nodiscard]] std::size_t reactor_abandoned(std::string_view reactor) const noexcept;
	[[nodiscard]] std::size_t reactor_yields(std::string_view reactor) const noexcept;
	// Sends into this reactor's slot, and the subset of them that dropped a
	// notification nobody had picked up - `slot`'s own debug counters (#198).
	[[nodiscard]] std::uint64_t reactor_sends(std::string_view reactor) const noexcept;
	[[nodiscard]] std::size_t reactor_superseded_sends(std::string_view reactor) const noexcept;
	[[nodiscard]] bool exiting() const noexcept { return _exiting; }
	[[nodiscard]] std::int32_t exit_status() const noexcept { return _exit_status; }

	// What the terminal said about the kitty keyboard protocol (#278): `kitty`
	// once it answered the first prompt's query, `legacy` once it answered DA1
	// without, `unknown` before either - or forever, on a terminal that answers
	// nothing, and on a loop that does not manage one. #259's bind-time warning
	// reads this: a binding only the protocol can deliver is worth a warning when
	// the answer is not `kitty`.
	[[nodiscard]] terminal::keyboard_protocol keyboard_protocol() const noexcept {
		return _terminal.keyboard();
	}

	// --- Lua key bindings (#259) ---------------------------------------------
	//
	// A binding that calls `lesh.run` yields, and the program runs as a Lua job
	// its task waits on (#316) while the loop goes on reading keys and
	// painting: the job's pipes join the poll set, its deadline the timeout,
	// and when it is over the binding is resumed through the `lua_resume`
	// action, dispatched as a timer expiry is - an event `step` runs against a
	// live editor. `tty = true` is the other path: the frame is erased, the
	// terminal handed over as a bound function's is, and the loop waits for the
	// child before it comes back.
	//
	// Ctrl-C while any run is pending cancels the runs - SIGINT to each child's
	// process group, the binding abandoned - and not the line.
	//
	// `lua` is the session's runtime; null (the default) is no Lua at all.
	void attach_lua(lua::runtime* lua) noexcept { _lua = lua; }
	[[nodiscard]] lua::binding_host& lua_host() noexcept { return _lua_host; }
	// OSC 52 (#410) where `write_osc` puts an osc, for `lesh.term.clipboard`.
	// Nothing is written with no terminal, over `kClipboardLimit`, or when the
	// terminal refuses (ui/clipboard.h).
	lua::clipboard_outcome write_clipboard(std::string_view text);

private:
	using clock = tl::steady_clock;

	class lua_binding_host final : public lua::binding_host {
	public:
		explicit lua_binding_host(event_loop& on) noexcept : _loop(&on) {}
		[[nodiscard]] bool kitty_keyboard() const noexcept override {
			return _loop->_terminal.keyboard() == terminal::keyboard_protocol::kitty;
		}
		// #281: unanswered only while a query is still to come back - a loop that
		// manages a real terminal and has not heard from it. One that manages
		// none will never ask, and its answer is legacy now.
		[[nodiscard]] bool keyboard_answered() const noexcept override {
			return _loop->_terminal.keyboard() != terminal::keyboard_protocol::unknown
			       || !_loop->_options.manage_terminal || !_loop->_terminal.is_terminal();
		}
		[[nodiscard]] bool interrupt_is_a_key() const noexcept override {
			return _loop->_terminal.keyboard_pushed();
		}
		void send_interrupts() noexcept override { _loop->_terminal.pause_keyboard(); }
		void binding_suspended() noexcept override { _loop->_lua_requested = true; }
		// `lesh.term` (#410): the probe's answer, live, and the loop's writer.
		[[nodiscard]] const ui::terminal_caps* terminal_caps() const noexcept override {
			return &_loop->_caps;
		}
		bool write_osc(std::uint32_t n, std::string_view text) override {
			return _loop->write_osc(n, text);
		}
		void hook_subscribed(std::uint32_t event, std::size_t seq) noexcept override {
			_loop->hook_subscribed(event, seq);
		}
		lua::clipboard_outcome write_clipboard(std::string_view text) override {
			return _loop->write_clipboard(text);
		}
		bool write_notification(std::string_view title, std::string_view body) override {
			return _loop->write_notification(title, body);
		}
		bool write_progress(std::uint8_t state, int percent) override {
			return _loop->write_progress(state, percent);
		}
		void before_report() override { _loop->make_room(); }

	private:
		event_loop* _loop;
	};
	[[nodiscard]] lua::key_bindings* lua_bindings() const noexcept;
	[[nodiscard]] lua::jobs* lua_jobs() const noexcept;
	void start_lua_runs();
	void run_lua_on_tty(std::uint32_t slot, const lua::run_spec& spec);
	void owe_lua_resumes();
	bool interrupt_lua_runs();

	// The terminal's, and the probe's clock when that asked (#500).
	bool enter_raw();
	void drain_tty(leshper::input_instant now, turn_result& result);
	// Reads the keys that are there, and nothing behind one that may start a
	// command (#264, #500). True for a hangup.
	[[nodiscard]] bool read_keys(leshper::input_instant now);
	// A tty read failed with `error`: whether to read again rather than treat it
	// as a hangup (#454). EIO with another group in the foreground is a stolen
	// terminal: taken back, the modes asserted and the frame owed again.
	[[nodiscard]] bool tty_read_recovered(int error);
	// A read of the terminal returned 0: is that its end, or only no key?
	[[nodiscard]] bool input_ended() const noexcept;
	void after_tty_feed(std::size_t from);
	// #278's three. The decoder's reports handed to the terminal; a command about
	// to be handed a terminal whose answer is still in flight waits for it, for
	// what is left of the bound; and Ctrl-C, which the protocol delivers as a key
	// where the driver used to make it a signal, made a signal again.
	void note_terminal_reports(unsigned reports) noexcept;
	// THE TERMINAL'S EVENTS (#410). `term_caps` is owed once when DA1 closes
	// the probe, and to a handler subscribed after that (from its `seq` on);
	// `color_scheme` on each DSR 997 that changed the scheme, `focus` on each
	// CSI I / CSI O that changed the focus. Delivered at the
	// end of a turn at the prompt, before its render, so what a handler
	// changes is drawn by that render.
	void hook_subscribed(std::uint32_t event, std::size_t seq) noexcept;
	[[nodiscard]] bool terminal_events_owed() const noexcept {
		return _term_caps_owed || _color_scheme_owed || _focus_owed
		       || _term_caps_late != kNoLateHandler;
	}
	void deliver_terminal_events();
	// The modes an event needs (2031 for `color_scheme`, 1004 for `focus`),
	// wanted or not as the handlers stand: at the read entry and on the way
	// back from every command, so the last handler gone turns its mode off.
	void want_event_modes() noexcept;
	// `lesh.term.osc` (#410): with the next frame at the prompt, at once
	// otherwise.
	bool write_osc(std::uint32_t n, std::string_view text);
	// THE OTHER SIGNALS (#409, ui/loop_signals.cpp). `lesh.term.notify` and
	// `lesh.term.progress`, where `write_osc` puts an osc, gated by the host.
	bool write_notification(std::string_view title, std::string_view body);
	bool write_progress(std::uint8_t state, int percent);
	// `bytes` with the next frame at the prompt, at once otherwise.
	bool write_signal(std::string_view bytes);
	// `lesh.terminal.notify` on for a host whose notification needs the
	// focus known (every form but kitty's): 1004 while editing.
	[[nodiscard]] bool notify_wants_focus() const noexcept;
	// The protocol layer's switch (#410) applied to the probe, 2026 and 2027;
	// `repaint` redraws a frame on screen whose width model it changed.
	void apply_protocols(bool repaint) noexcept;
	// What a prompt owes after `begin_prompt_integration`'s marks: OSC 7501
	// idle or error, the 9;4 bar cleared, OSC 7577 reported again, the
	// notification after a long command.
	void append_prompt_signals(tl::small_string& out, bool ran, int status);
	// What an accepted line owes: OSC 7501 working, 9;4 busy.
	void append_command_signals(tl::small_string& out);
	// On the way out of a session the user ended (not a hangup): the status
	// record and the resume record cleared.
	void append_goodbye_signals(tl::small_string& out);
	// The theme follows a light/dark switch (#409): mode 2031 while the theme
	// derives from the terminal's colours, and the colours asked again on a
	// switch.
	[[nodiscard]] bool theme_follows_scheme() const noexcept;
	void scheme_switched() noexcept;
	void settle_keyboard_query(bool runs);
	void interrupt_from_keys(tl::vector<leshper::event>& events, std::size_t from,
	                         bool ahead = false) noexcept;
	// Whether a SIGINT that has arrived still has something to interrupt.
	// A trap to run at the prompt, now.
	[[nodiscard]] bool trap_owed() const;
	[[nodiscard]] bool interrupt_owed() const;
	// Puts a SIGINT among `_events`, behind the keys read before it.
	void interrupt_among_keys(leshper::input_instant now);
	void end_begun_sequence(leshper::input_instant now);
	// A SIGINT behind the keys in hand: the pick is over, and they are nobody's.
	void interrupt_the_pick() noexcept;
	// Takes the Ctrl-Z or Ctrl-\\ out of keys nobody can put back, for the job (#483).
	void note_stop_among(tl::vector<leshper::event>& keys, std::size_t from);
	void drain_signal_topic(turn_result& result);
	void drain_watch_topic(std::size_t slot, int polled_fd, turn_result& result);
	void fire_timers(leshper::input_instant now, turn_result& result);
	// THE REACTORS' RERUNS (#424), the timer topic's second half. `lesh_reactor_wake`
	// calls taken off the registry become reruns due now; then every lane whose
	// tick has come is sent LESH_EVENT_TIMER and the one deadline is recomputed.
	// At the prompt only, as a timer is: while a command runs they wait.
	void fire_reactor_wakes(leshper::input_instant now);
	// One lane's rerun due at `tick`, folded into the one deadline.
	void schedule_rerun(reactor_lane& lane, std::uint64_t tick) noexcept;
	// The earliest pending rerun over every lane, into `_reactor_wake_next`.
	void recompute_reactor_wake() noexcept;
	// Every pending rerun dropped, the registry's wake flags with them: the line
	// they were asked for is accepted or cancelled.
	void cancel_reactor_wakes() noexcept;
	// One send to one lane, with the snapshot the send carries. What a keystroke's
	// fan-out does per reactor and what a rerun does; `kinds` is the event kind.
	void send_to_lane(reactor_lane& lane, std::uint32_t kinds, bool host_stamped,
	                  std::uint64_t tick);
	// The dispatch table, rebuilt if the registry moved under it.
	void ensure_dispatch_table();

	void handle(const leshper::event& incoming, turn_result& result);
	// Everything a turn's effects ask for, and the ONE place any of it happens
	// (#168): the repaint flag, the timer table, and the line outcomes that used
	// to be pulled off the editor as a latch.
	void carry_out(const leshper::effects& produced);
	// The effects an ABI verb queued on the registry with no dispatch to return
	// them through - `lesh_timer_start` from the wiring site is the whole of it
	// today. Taken at the top of a turn.
	void drain_registry_effects();
	// A buffer change, a cursor move or a selection change, SENT to every reactor
	// whose mask asked for it. The send is the cancellation (#90's rule): it bumps
	// the slot's counter, raises the lane's flag, and wakes the fiber.
	void notify_reactors(std::uint32_t kinds);
	// One slice for every runnable emitter, plus the batches those slices left.
	// Called twice per turn - the "before and after the UI part" the owner asked
	// for - and once more per pass while anything is still runnable.
	//
	// AND FOR THE EXECUTION FIBER TOO (#208), because the two sets are never
	// runnable at the same time and the scheduler already skips a parked group:
	// while a command runs the emitters' bit is down, and while a line is being
	// edited the execution fiber is parked on its inbox. One tick, one mask.
	//
	// `void`, because `tick`'s answer - "is anything still runnable" - is a
	// question the two call sites ask the scheduler for themselves, one turn later
	// and with the mask in hand.
	void tick_fibers();
	// The lanes this loop ever gives a slice to. Not derived from the phase - the
	// scheduler's own park bit is - so it is a constant, and it is a name only so
	// that the three places that need it cannot disagree.
	static constexpr std::uint8_t sliced_lanes =
		static_cast<std::uint8_t>(group_mask(fiber_group::emitters)
		                          | group_mask(fiber_group::execution)
		                          | group_mask(fiber_group::idle)
		                          | group_mask(fiber_group::save_under));
	// Rebuilds `_dispatch_table` from the registry's reactor map. Called only
	// when the cheap staleness check in `notify_reactors` says the copy is out of
	// date; the steady state never reaches it.
	void refresh_dispatch_table();
	// A fresh line's mode, `loop_options::line_mode` (#262).
	void start_line_mode();
	// Applies one batch under the drop rule. Answers whether it was applied AND
	// could have changed the picture (#270): an empty batch on an empty layer is
	// neither repainted nor announced.
	bool take_batch(leshper::reactor_batch& answer);

	// --- The reactor fibers (#202) -------------------------------------------

	// The lane for `name`, created and its fiber spawned on first use. Lanes are
	// never removed: a fiber cannot be cancelled in v1 (destroying a parked one
	// does not unwind its stack), and a reactor is never unregistered, so a
	// rebuilt dispatch table re-points at the lanes it already has.
	reactor_lane& lane_for(std::string_view name);
	// THE FIBER BODY: `for(;;){ recv; run_reactor_here; apply }`. A static member
	// because `fiber::entry_fn` is a plain function pointer and a `void*`, which
	// is the same shape `lesh_reactor_fn` has, and for the same reason.
	static void reactor_body(fiber::scheduler& on, void* userdata);
	// What the reactor's cancellation poll yields to. See
	// `lesh_request::cooperate`.
	static void reactor_yield(void* userdata);
	// The receiver's half of the drop rule: apply the batch unless the token it
	// was computed under has been superseded.
	void apply_reactor_batch(reactor_lane& lane);
	// The lane whose name is `reactor`, or null.
	[[nodiscard]] const reactor_lane* lane_named(std::string_view reactor) const noexcept;
	// Every emitter superseded, and every one of them run out to its next poll so
	// that no fiber is left mid-compute. What the destructor calls, and the reason
	// it is not optional: a stack unmapped mid-compute takes whatever that stack
	// owned with it, which the leak gate would report and be right to.
	void drain_emitters();
	void refresh_size_from_terminal();

	// --- The execution fiber and the waiter table (#208) ---------------------

	// The two ways to run an accepted line, and the ONE place the choice is made.
	// `accept_current_line` and `finish_cancelled_line` both call this and neither
	// knows which it got.
	//
	// AND A BOUND FUNCTION (#186): `as_function` sends `line` as a function's
	// name, for `shell_side::run_function` instead of `execute`. One door, so a
	// key bound with `bind -x` cannot run its function any other way than an
	// accepted line runs.
	std::int32_t run_the_line(std::string_view line, bool as_function = false);
	// THE FIBER BODY: `for(;;){ line = inbox.recv(); done.send(shell.execute(line)); }`.
	// A static member for the reason `reactor_body` is one: `fiber::entry_fn` is a
	// plain function pointer and a `void*`.
	static void execution_body(fiber::scheduler& on, void* userdata);
	// THE IDLE FIBER'S BODY (#356): park until a frame wakes it, then step the
	// owed work, yielding after each step, until it says it is done.
	static void idle_body(fiber::scheduler& on, void* userdata);
	// After a frame at the prompt: wakes (or spawns) the idle fiber when work is
	// owed.
	void start_idle_work();
	// THE SAVE-UNDER'S HALF OF A FRAME (#406): the frame's facts in, the popup
	// painted over the output or taken off it, a read owed when one is due.
	void paint_save_under(const leshper::layout& desired);
	void consider_save_under();
	void wake_save_under();
	// Before the line ends: a popup still over the output is put back, the
	// verification read driven to its end on this stack for at most its budget.
	void settle_save_under();
	static void save_under_body(fiber::scheduler& on, void* userdata);
	static void save_under_write(void* context, std::string_view bytes) noexcept;
	// ONE OUTSTANDING WAIT, ON THE WAITING FIBER'S OWN STACK - AND ONE TABLE FOR
	// EVERY KIND OF WAIT (#208, #209; made one by #211 §1.1). The entry is a local
	// in `await_child`'s or `await_readable`'s frame and the table holds its
	// address, which is safe for precisely the length of the wait: the fiber is
	// parked, so the frame is frozen, and the entry is removed before `complete`
	// lets it run again. (coost's `io_event` shape, and the reason the table needs
	// no allocation and no ownership rule.)
	//
	// WHAT IS BEING WAITED FOR LIVES IN THE CALLER'S OWN FRAME AND NOT HERE: a
	// pid, its flags and the executor's `wait_status`; or a descriptor. What this
	// loop keeps is a function that answers "has it happened, and with what" and
	// the `void*` to ask it about - the same trade `lesh_reactor_fn` and the
	// `watch` topic already make. It is what kept the second verb from being a
	// second table, a second servicer, a second accessor and a second guard in
	// `turn`, and it is what keeps the third from being those things either.
	struct awaiter {
		bool (*ready)(void* self, std::intptr_t& answer) noexcept = nullptr;
		void* self = nullptr;
		// The descriptors this wait needs in the turn's poll set, -1 for none: a
		// child's wake arrives some other way, as the SIGCHLD byte on the signal
		// topic; a read needs one; a deadline that a watch may end (#217) needs
		// the watch and, when it is a pipe, the caller's output. Every
		// construction site writes all of them, because a defaulted 0 would be
		// the terminal.
		std::array<int, runtime::cooperation::kMaxWakeDescriptors> fds;
		fiber::await_slot slot;
		// The instant this wait is over whether or not anything happens, for a
		// wait that has one (#179's `await_deadline`); `time_point::max()` for one
		// that does not. The turn's poll timeout is bounded by the soonest of them,
		// which is the whole of what the table learns about time.
		clock::time_point due = clock::time_point::max();
	};

	// One entry into the table, and the probe that follows it. The `enlist` half of
	// both verbs, so the capacity check and the ask-once are written once.
	void enlist(awaiter& waiting) noexcept;

	// Every outstanding wait asked whether it is over, and every one that is
	// removed and its waiter woken. Run when the poll comes back - whatever made
	// it come back - and once more from inside each verb's own `enlist`, which is
	// how a thing that has ALREADY happened is noticed without a wake: the child
	// that exited turns ago, the regular file that is always readable.
	void service_awaits() noexcept;

	// A FIXED CAPACITY AND AN ASSERT, because both verbs are reached through a
	// `noexcept` interface and must not allocate on the way. EIGHT, where one is
	// what today's shapes can produce: the execution fiber waits for one thing at
	// a time and nothing else waits at all. The spare are for the nested read
	// `vared` will want and the providers phase 2 will add; an overflow asserts and
	// then DEGRADES to the no-op - the caller blocks, which is what it did before
	// either verb existed - rather than writing past the end of the table.
	static constexpr std::size_t kMaxAwaits = 8;

	// The frame the terminal is showing, as the repaint that replaces it needs it
	// described (#185, #231): how far above the cursor its top sits, and how many
	// rows of it are on screen - the blitter's licence for ESC[B, beyond which a
	// grown frame's rows are brought into existence with `\n` instead.
	struct replaced_frame {
		leshper::cursor_placement top;
		std::uint16_t rows = 0;
	};

	// Both facts about that frame (#185). `loop_options::assume_reflow` picks the
	// model; the reflowing one re-lays `_previous_input` at the current size and
	// reads the cursor row and the row count off it. Only ever asked on the
	// repaint path, which is a resize or a frame that changed height and not a
	// keystroke, so the layout it mints is not on N-1's hot path.
	[[nodiscard]] replaced_frame frame_top_above_cursor();

	// The frame on screen, gone: up to its top row, then erase to the end of the
	// screen, and nothing left to diff against. What a bound function (#186) and
	// a pick (#251) do before and after they draw over where the prompt was.
	void erase_frame();
	void append_frame_erase(tl::small_string& out);
	// The frame gone, when the editor has one on screen, and owed again: what is
	// written now stands above the line being typed (#540).
	void make_room();
	// A job's `[1]  + done  make` above the line being typed (#275).
	void tell_of_jobs();
	// THE TERMINAL INTEGRATION (#405). `begin_prompt_integration` stages what
	// a new prompt owes the terminal - D for the command before it, OSC 7,
	// the title - into `_integration_owed`, which the next frame's write
	// carries. `integrating` is whether anything is written at all.
	[[nodiscard]] bool integrating() const noexcept { return _integrate; }
	void begin_prompt_integration();
	void append_cwd(tl::small_string& out);
	// `gethostname`, asked once.
	[[nodiscard]] std::string_view hostname();
	// The outer walk's events after the one being handled, moved onto the end
	// of `into` and gone from the walk. Nothing when no outer walk is running.
	void take_walk_tail(tl::vector<leshper::event>& into);
	// The same for the walk that is running, a nested read's included.
	void take_this_walks_tail(tl::vector<leshper::event>& into);

	// The user's `LESH_COLOR_*` over the default theme, re-read every repaint
	// (#216). `names` is the registry's own style vector, whose index IS the id -
	// the same argument `style_table::sync` is given, and this runs directly after
	// it so that a name interned this frame has its default in place before its
	// override is asked about.
	// The theme caught up: synced with the registry, the variables bound, and
	// again while a spec named a role nobody had interned.
	void refresh_theme();
	void apply_theme_overrides(const tl::vector<tl::small_string>& names);
	// `LESH_UI_CHROME` and the components' `LESH_<SCOPE>_CHROME`, into
	// `_component_chrome` when one changed.
	void apply_chrome_settings();

	loop_fds _fds;
	loop_options _options;

	leshper::state _state;
	terminal _terminal;
	leshper::input_decoder _decoder;
	// When the keyboard query's answer stops being worth waiting for (#278).
	clock::time_point _keyboard_query_deadline{};
	leshper::cluster_pool _pool;
	leshper::blitter _blitter;
	// THE DOUBLE BUFFER (#293). `render` lays out into `_next`, diffs it
	// against `_previous`, then swaps the two - so each frame is drawn into the
	// cells of the frame before last, and a warm repaint reaches no heap.
	// `_next` holds nothing anybody reads between repaints: `lay_out` overwrites
	// every field of it before it is diffed. `_reflowed` is the same reuse for
	// the re-layout `frame_top_above_cursor` asks for on a resize.
	leshper::layout _previous;
	leshper::layout _next;
	leshper::layout _reflowed;
	bool _have_previous = false;
	bool _child_changed = false;  // a SIGCHLD since the last tell_of_jobs
	bool _job_ended = false;      // a job had news, and no trap has run since
	bool _traps_for_job = false;  // the traps that run now may be a job's
	// The next render paints the frame whole, IN PLACE (#426): `_previous` is
	// still what the terminal shows, so the paint walks back to its top first.
	// Read only while `_have_previous` holds; every render clears it.
	bool _repaint_in_place = false;
	// True for the one repaint `settle_line` makes.
	bool _last_frame = false;
	// The right prompts that are not to be drawn: bit 0 the first line's, bit 1 the
	// continuation's.
	std::uint8_t _right_hidden = 0;
	// Columns behind the text that the last frame of a line keeps free (`^C`).
	std::uint8_t _columns_after = 0;
	// The reserve this line made for the completion popup (#381), handed back
	// to every layout until the line ends.
	std::uint16_t _line_reserve = 0;
	// THE FRAME'S SCREEN ROW (#381, ADR-0023 B15): asked once per prompt with
	// DECXCPR when `menu = "popup"`, and only then. `_frame_top` is the row of
	// the frame's top, `no_frame_top` until an answer arrives. The answer names
	// the row the cursor was on when the query was written, so the cursor's
	// frame row then is kept, with the tallest frame painted since: a frame
	// that grew past the bottom scrolled the screen.
	bool _ask_position = false;
	bool _position_asked = false;
	// Whether this prompt asked, or will: a popup opened by an action asks at
	// its first paint when the prompt did not (#381).
	bool _position_tried = false;
	std::uint16_t _position_cursor_row = 0;
	std::uint16_t _rows_since_ask = 0;
	std::uint16_t _frame_top = leshper::no_frame_top;
	void note_position(unsigned row) noexcept;

	// THE PREVIOUS FRAME'S INPUT, kept beside the previous frame itself (#185).
	//
	// `_previous` says what was painted at the OLD width, and after a resize
	// that is no longer what the terminal is showing - a reflowing terminal has
	// rewrapped it. Re-laying the same input at the new width is the only way to
	// ask where that frame's top row has moved to, and re-laying needs the input
	// rather than the picture. Only the part `lay_out` reads from an owner is
	// here: `marks`, `theme` and `pager` are borrowed pointers into state that
	// has since moved on, and none of the three changes the GEOMETRY the start
	// row is read off - a span colours a cell, it does not move it.
	//
	// OWNING STRINGS, ASSIGNED IN PLACE. `layout_input` borrows views into the
	// editor's buffer and the caller's prompt, which are both gone by the time a
	// resize arrives. Assigning into strings that keep their capacity is what
	// stops N-2's per-render allocation pin from growing a term: the repaint
	// path is not per-keystroke, but this retention is.
	struct retained_input {
		tl::small_string prompt;
		tl::small_string continuation;
		tl::small_string buffer;
		leshper::position cursor;
		grapheme::width_policy width{};
		leshper::style prompt_pen{};
		leshper::style text_pen{};
		std::uint16_t rows = 0;
	};
	retained_input _previous_input;

	// What a span's interned semantic id looks like (#124, #141). Held by the
	// loop rather than by the state, for the reason #118 kept the registries
	// out: a theme is ENVIRONMENT - what the user has configured - and a copied
	// state must not fork it nor N-3's equality compare it. Refreshed from the
	// registry's intern table on the render path, where it costs a size
	// comparison once the names have stopped arriving.
	leshper::style_table _theme;
	// Each component's pens (`panel.*`, `popup.*`, `history.*`, `dirs.*`),
	// resolved when the theme's generation moves and never otherwise.
	std::array<leshper::panel_pens, leshper::ui_component_count> _component_pens{};
	// The shell's count of UI setting writes the theme pass last saw (see
	// `shell_knowledge::ui_settings_generation`), and how many ids it read.
	std::uint64_t _theme_seen = 0;
	bool _theme_seen_valid = false;
	std::size_t _theme_scanned = 0;
	// THE CHROME: each scope's variable as last parsed, and each component's
	// chrome made from them. Never moved: a chrome's glyph views point into
	// its scope's setting.
	struct chrome_row {
		tl::small_string last;
		bool present = false;
		leshper::chrome_setting setting;
	};
	std::array<chrome_row, leshper::ui_component_count> _chrome_rows{};
	std::array<leshper::panel_chrome, leshper::ui_component_count> _component_chrome{};
	bool _chrome_made = false;
	std::uint64_t _chrome_seen = 0;
	bool _chrome_seen_valid = false;
	std::size_t _chrome_parses = 0;
	// The menu below the line's (`menu`, `menu.selection`, `menu.header`).
	std::array<std::uint32_t, 5> _menu_ids{};
	leshper::pager_pens _menu_pens{};
	std::uint64_t _menu_pens_generation = ~std::uint64_t{0};
	std::array<std::uint64_t, leshper::ui_component_count> _component_pens_generation = [] {
		std::array<std::uint64_t, leshper::ui_component_count> never{};
		never.fill(~std::uint64_t{0});
		return never;
	}();

	// THE USER'S OVERRIDES, RIDING THE SAME INCREMENTAL INDEX AS `sync` (#216).
	//
	// One row per interned style id, appended when the id first appears, exactly
	// as `style_table::sync` appends a pen - so a binding that interns a name
	// mid-session costs the new names and nothing else, and the steady-state
	// repaint costs a lookup and a `string_view` compare per id.
	//
	// WHY EACH FIELD EXISTS.
	//
	// `name` is `LESH_COLOR_` plus the interned name, derived ONCE, here, because
	// deriving it per repaint would be a string built per id per frame - the exact
	// term the repaint pin in allocation_tests.cpp exists to keep out.
	//
	// An `unset` restores the catalogue's default (`style_table::restore`): the
	// role's pen or link and its adaptive spec, or for a name the catalogue has
	// no row for - a plugin's `rainbow.sparkle` - "the table has no opinion",
	// which is theme.h's degradation and not a pen.
	//
	// `last`/`present` are the change detector. The value is copied only when it
	// CHANGES; while it is held constant - which is every repaint of an ordinary
	// session, the variable having been set once in `~/.leshrc` - the compare is
	// against a view into the shell's own storage and nothing is copied at all.
	// `present` is separate from `last.empty()` because an empty value is not an
	// absent one: `LESH_COLOR_KEYWORD=` is the grammar's legal no-styling, the
	// user's "uncolor this", and unset is the default coming back.
	//
	// A REFUSED SPEC IS REMEMBERED, not re-parsed. `last` holds the raw bytes
	// whether they parsed or not, so a typo the user leaves on screen costs one
	// parse and then nothing - and it stays silent, which is fish's behaviour and
	// the only one available on a path with no place to put a diagnostic.
	struct theme_override {
		tl::small_string name;
		tl::small_string last;
		bool present = false;
		// A literal pen's row (#310): no name, never overridden.
		bool literal = false;
	};
	tl::vector<theme_override> _theme_overrides;
	// See `theme_specs_parsed`: the instrument for the once-per-change rule.
	std::size_t _theme_parses = 0;

	leshper::registry* _registry = nullptr;
	shell_side* _shell = nullptr;
	// The executing shell's own door, stamped on every token the shell reactor is
	// given, and the flag raised around the two calls that write shell state.
	// Both arrive with the shell at `attach_shell`.
	const leshper::host* _shell_host = nullptr;
	// The loop's OWN read of the shell (#216) - the theme's variables, resolved on
	// the render path. Borrowed, null until `attach_shell` says otherwise, and read
	// only from `render`, which is outside `execute` and `port_call` by
	// construction and therefore inside ADR-0011's window.
	const shell_knowledge* _shell_knowledge = nullptr;
	// THE TRIPWIRE, AND THE LOOP ALWAYS HAS ONE. `_own_executing` when nothing
	// attached its own, exactly as `_own_signals` backs `_signals` - which is what
	// lets every raise be unconditional and `scope` take a reference (#211 §1.7).
	shell_executing_flag _own_executing;
	shell_executing_flag* _executing = &_own_executing;
	// THE SIGNAL TOPIC ALWAYS EXISTS, so this is never null: the constructor
	// builds `_own_signals` and points here at it, and `attach_signals` only ever
	// repoints. Nothing tests it.
	signal_hub* _signals = nullptr;
	// Set when this loop constructed its own hub, which is the ordinary case; an
	// attached one belongs to the caller.
	std::optional<signal_hub> _own_signals;

	// --- Reused storage. Every one of these is why a warm turn allocates. ---
	tl::vector<leshper::event> _events;
	// THE BATCH BEING WALKED, swapped out of `_events` (#162). `handle` pushes
	// onto `_events` while the walk holds a reference into it - a shell message
	// drained inside a blocked wait was the original, and the in-place shell
	// reactor's `worker_result` was the one #201 re-pinned it on - which
	// reallocates the vector out from under the walk. Swapping first means the
	// push lands in an empty `_events` and is walked by the next pass instead. A
	// member, so the capacity survives the turn and the steady state allocates
	// nothing.
	tl::vector<leshper::event> _carried_events;
	tl::vector<int> _signal_numbers;
	// THE SIGNAL NUMBERS THAT ARRIVED WHILE A COMMAND WAS RUNNING, replayed on the
	// first turn after it. The byte is consumed during the command - it is what
	// ends the foreground wait - so the numbers are held here and the next ordinary
	// turn makes exactly the events the byte would have made. What must NOT happen
	// is dispatching them while `executing`: a SIGINT turned into `cancel_line`
	// there would call `execute` from inside `execute`. DEDUPLICATED, because the
	// hub's own `_pending` is a level and not a count, so this is bounded by
	// `kMaxTrackedSignal` however long the command runs.
	tl::vector<int> _deferred_signals;
	// The foreground group `start_job_control` took the terminal from, for
	// `end_job_control` to give it back to; 0 when it took nothing (#243).
	pid_t _original_group = 0;
	// SIGNAL BYTES DRAINED, EVER - in either phase, counted before the executing
	// branch drops them. A deadline wait records it when it enlists and is over
	// the moment it moves (#179): that is how "a handler ran" reaches a fiber that
	// has no `poll` of its own to be interrupted.
	std::uint64_t _signals_drained = 0;
	tl::small_string _out;
	tl::small_string _accepted;
	// THE TERMINAL INTEGRATION'S STATE (#405). `_integrate`: decided at the
	// read entry, a tty this loop manages. `_integration_owed`: bytes the next
	// frame's write leads with - a clear-screen's too (#411), or the erase
	// before a bound function when no frame comes first. `_command_ran`/`_command_status`: whether a C
	// went out since the last prompt, and the status its D reports.
	// The DECSCUSR number last written is the mode stack's (#410), which puts
	// the terminal's own back on every restore. `_hostname`: `gethostname`, once. `_aid`: the pid every OSC 133
	// A and D carries, set at the read entry.
	bool _integrate = false;
	bool _prompted = false;
	bool _command_ran = false;
	ui::terminal_caps _caps;
	// MODE 2027'S ANSWER (#410): false once the terminal said it never
	// clusters (DECRPM 4), and every measurement takes per-codepoint widths.
	bool _terminal_clusters = true;
	int _command_status = 0;
	tl::small_string _integration_owed;
	// `lesh.term.osc`'s bytes, for the next frame's write (#410). Not cleared
	// at a read entry, as `_integration_owed` is: they were asked for.
	tl::small_string _osc_owed;
	static constexpr std::size_t kNoLateHandler = static_cast<std::size_t>(-1);
	bool _term_caps_owed = false;
	bool _color_scheme_owed = false;
	// FOCUS (#410): the last CSI I (1) or CSI O (2) while mode 1004 was on,
	// 0 before the first; owed to `focus` on a change.
	std::uint8_t _focus = 0;
	bool _focus_owed = false;
	std::size_t _term_caps_late = kNoLateHandler;
	// #409's state. `_line_ran`: the accepted line was not blank (the marks'
	// `_command_ran` is that AND marks on). `_status_sent`: the OSC 7501
	// state last written (`program_state`), so a blank line repeats no idle.
	// `_progress_shown`: a 9;4 bar is up. `_resume_reported`: an OSC 7577
	// record is ours to clear. `_hung_up`: the terminal went away, and nothing
	// is cleared - a restored pane is what the records are for.
	bool _line_ran = false;
	std::uint8_t _status_sent = 0;
	bool _progress_shown = false;
	bool _resume_reported = false;
	bool _hung_up = false;
	// `notify` (#409): the focus as the accepted line started - unfocused when
	// the last report before it was CSI O. 1004 is off while a command runs,
	// so this is all the loop can know of where the user was.
	bool _unfocused_at_start = false;
	tl::small_string _accept_bytes;
	tl::small_string _hostname;
	tl::small_string _aid;
	// `bind -x` (#186): the console and what a function left in it.
	class line_console final : public buffer_console {
	public:
		explicit line_console(event_loop& loop) noexcept : _loop(loop) {}
		[[nodiscard]] widget_facts facts() override;
		void set_region(std::size_t mark, bool active) override;
		void set_cut(std::string_view cut) override;
		outcome run_action(std::string_view action,
		                   std::optional<std::uint32_t> numeric) override;
		[[nodiscard]] std::string_view paste() override;
		bool use_keymap(std::string_view zsh_name) override;
		void type(std::string_view bytes) override;
		bool next_typed(tl::string& out) override;
		void show_message(std::string_view text) override;
		void redisplay(std::string_view text) override;
		void reset_prompt() override;
		void make_room() override;
		edited edit_value(tl::small_string& text, std::string_view prompt,
		                  std::string_view right_prompt, std::string_view keymap,
		                  bool eof_ends) override;
		[[nodiscard]] tl::small_string& typed() noexcept { return _typed; }

	private:
		// The function's writes so far, made the editor's.
		void commit();

		event_loop& _loop;
		tl::small_string _written;
		tl::small_string _typed;  // `zle -U`'s
	};
	line_console _editor_console{*this};
	tl::small_string _function_text;
	leshper::effects _function_effects;  // what its `zle WIDGET`s asked of the loop

	// THE HOOKS (#488). `_line_hooks` is read where one would run, and is a byte
	// of zeros in a loop that has none.
	static constexpr std::uint8_t no_line_hooks = 0;
	const std::uint8_t* _line_hooks = &no_line_hooks;
	const leshper_binding_console* _widgets = nullptr;
	bool _init_hook_owed = false;    // a new line whose first frame is there
	bool _redraw_hook_owed = false;  // a key since the last one; set only with a hook
	bool _in_hook = false;
	bool _hook_interrupted = false;
	bool _prompt_reset = false;
	std::size_t _keys_behind = 0;
	tl::small_string _hook_keys;  // the last key's bytes, while a hook is defined
	tl::small_string _message;  // `zle -M`'s, below the line until it ends
	bool _message_passes = false;  // `zle -R`'s: until the next one

	static constexpr fiber_group kQuietGroups[] = {fiber_group::emitters, fiber_group::idle,
	                                               fiber_group::save_under};
	struct line_mark {
		leshper::generation gen;
		leshper::position cursor;
		leshper::position anchor;
		bool region = false;
		std::size_t entry = 0;
	};
	struct function_answer {
		bool written = false;
		std::size_t cursor = 0;
		std::uint32_t moved = 0;  // LESH_EVENT_ bits of what already happened
		tl::vector<tl::small_string> then;
	};
	[[nodiscard]] line_mark mark_of_line() const noexcept;
	[[nodiscard]] bool has_line_hook(line_hook which) const noexcept {
		return (*_line_hooks & hook_bit(which)) != 0;
	}
	[[nodiscard]] std::string_view zsh_keymap() const noexcept;
	void open_line_console();
	[[nodiscard]] function_answer close_line_console(const line_mark& before);
	void keep_effects(leshper::effects&& made);
	void take_typed_by_function(tl::vector<leshper::event>& into);
	// Runs the hook if it is defined and applies what it left. True when it ran.
	bool run_line_hook(line_hook which, std::string_view argument, bool with_argument);
	[[nodiscard]] bool may_run_in_place() const noexcept;
	// The console's `call`, with the frame standing: a hook, or a key whose widget
	// is one of zsh's own (#488).
	enum class in_place : std::uint8_t { hook, finish, key, completion };
	void run_in_place(in_place what);
	// The line a function was interrupted in is cancelled, as Ctrl-C cancels one.
	void give_line_up();
	void forget_deferred_interrupt() noexcept;
	// zsh gives such a function no terminal to read: descriptor 0 is /dev/null
	// from the first one until the shell runs something else, and the editor
	// reads the terminal through a descriptor of its own. Not put back behind
	// every hook: closing a terminal's descriptor costs 48k instructions on macOS.
	void set_stdin_aside() noexcept;
	void give_stdin_back() noexcept;
	// A completion function writes to a file meanwhile (#487), and what it said is
	// put above the line afterwards.
	void set_output_aside() noexcept;
	void take_output_back();
	int _said = -1;  // the file, without a name
	int _saved_stdout = -1, _saved_stderr = -1;
	void run_completion_function(const leshper::completion_wait& wait);
	void run_hooks_after(const leshper::event& incoming, std::string_view keymap_before,
	                     std::size_t entry_before);
	void run_redraw_hook();
	// False when the line does not run after all.
	bool run_finish_hooks();
	void owe_init_hook();
	// Every reactor in the middle of an answer gives it up; those that still owe
	// one are asked again.
	void supersede_reactors() noexcept;
	void ask_reactors_again();
	void write_cursor_shape();
	void append_cursor_shape(tl::small_string& out);

	// `vared` (#488), read as `pick` reads.
	runtime::editor_console::edited edit_value(tl::small_string& text, std::string_view prompt,
	                                           std::string_view right_prompt,
	                                           std::string_view keymap, bool eof_ends);
	enum class value_end : std::uint8_t { open, accepted, ended };
	value_end _value_end = value_end::open;
	bool _value_eof_ends = false;
	bool _editing_value = false;
	bool _nested_was_raw = false;
	// `zle vi-delete` and its like in a function read the rest of the command:
	// the motion, or the character to find.
	runtime::editor_console::outcome read_rest_of(std::string_view action,
	                                              const leshper::invocation& how);
	[[nodiscard]] bool command_complete() const noexcept;
	bool _reading_command = false;
	std::size_t _command_depth = 0;
	// A function that runs while `vared` reads (#488). The execution fiber waits
	// inside `vared`, so it is woken for the function and waits again.
	struct function_in_read {
		tl::small_string name;
		std::int32_t status = 0;
		bool wanted = false;
		bool done = false;
		bool running = false;
	};
	function_in_read _in_read;
	std::int32_t run_in_read(std::string_view function);
	int _null_input = -1;
	int _saved_stdin = -1; // descriptor 0, while /dev/null is there
	[[nodiscard]] bool may_read_nested() const noexcept;
	void open_nested_read();
	void turn_nested();
	void close_nested_read();
	[[nodiscard]] bool nested_read_over() const noexcept {
		return _reading_command ? command_complete()
		       : _editing_value ? _value_end != value_end::open : !_state.picker.active;
	}
	leshper::effects _carried;         // what the registry queued, taken per turn

	// THE REACTOR TABLE, FLATTENED. `registry::reactors` is a red-black tree keyed
	// by name, and walking it per keystroke meant a string compare against
	// `host_stamped_reactor` per reactor. This is the same table contiguous, with
	// that comparison already made, rebuilt only when the registry's
	// `reactors_generation` moves (or the registry, or the host-stamped reactor's
	// name, changes underneath it). The steady state is three scalar comparisons
	// and a walk over a vector.
	//
	// `name` BORROWS the registry's map key, which is safe for the reason a
	// std::map key is: nodes are stable, and the only thing that adds one bumps
	// the generation that invalidates this.
	struct reactor_dispatch {
		std::string_view name;
		lesh_reactor_fn fn = nullptr;
		void* userdata = nullptr;
		std::uint32_t event_mask = 0;
		// Whether this reactor's tokens carry the shell's own host (#151), which
		// since there is one thread is the whole of what the name decides.
		bool host_stamped = false;
		// THE FIBER'S LANE (#202). Owned by `_lanes`, which only ever grows, so
		// this stays valid across every rebuild of the table above.
		reactor_lane* lane = nullptr;
	};
	tl::vector<reactor_dispatch> _dispatch_table;
	struct aside_run {
		lua::child_run child;
		lua::run_outcome outcome;
		aside_done_fn done = nullptr;
		void* userdata = nullptr;
	};
	std::array<aside_run, static_cast<std::size_t>(aside_lane::count_)> _asides;
	// Whether this one runs and is to be polled now.
	[[nodiscard]] bool serves(const aside_run& one) const noexcept {
		return one.child.active()
		       && (&one != &_asides[static_cast<std::size_t>(aside_lane::prompt)]
		           || (_phase == phase::editing && !_picking));
	}
	const leshper::registry* _dispatch_built_from = nullptr;
	std::uint64_t _dispatch_generation = 0;
	tl::small_string _dispatch_host_stamped_reactor;
	bool _dispatch_valid = false;
	// THE TOPICS AND THE INTERESTS SHARE ONE ARRAY (#209). A turn's poll set is
	// the fixed topics plus whatever descriptors `_awaits` names, so the array is
	// sized for both and `turn` fills as many of its slots as this turn needs.
	// The `watch` topic is one topic and up to `kMaxWatches` descriptors.
	// And three per Lua job (#261), a `lesh.run` among them (#316): stdout,
	// stderr and the stdin pipe.
	std::array<struct pollfd, static_cast<std::size_t>(topic::count_) + (kMaxWatches - 1) +
	                              kMaxAwaits * runtime::cooperation::kMaxWakeDescriptors
	                              + lua::jobs::kMaxJobs * 3
	                              + static_cast<std::size_t>(aside_lane::count_) * 2 + kMaxDescriptorWatches>
		_poll{};

	// One armed timer, WHOLE (#168), and the host owns it: an `arm_timer` effect
	// puts one here, a `disarm_timer` takes it away, and the registry keeps nothing
	// but the id. Split across the two - the declaration there and the due instant
	// here - arming was the loop diffing two tables on every turn.
	//
	// The action is the registry's INTERNED HANDLE and not its name, for the
	// reason the effect that delivered it carries one: nothing on the expiry path
	// allocates, and the driver has no use for the text except in a log line,
	// where it resolves it (`fire_timers`).
	struct timer_due {
		std::uint64_t id = 0;
		std::uint64_t interval_ms = 0;
		std::uint32_t action = 0;
		clock::time_point due{};
	};
	tl::vector<timer_due> _timers;

	// THE AUTOMATIC POPUP'S PAUSE (#453): one deadline, moved by each typed key,
	// and what the line was when it was set. Never armed while
	// `lesh.complete.auto` is off.
	std::optional<clock::time_point> _popup_due;
	leshper::popup_pause _popup_for;
	void fire_popup_pause(clock::time_point now, turn_result& result);

	// THE COMPLETION THAT WAITS (#475): what to run again, for which line, and by
	// when at the latest.
	std::optional<clock::time_point> _completion_due;
	leshper::completion_wait _completion_for;
	std::chrono::milliseconds _completion_patience = completion_patience;
	// It ran without waiting any longer (#407): what a source says from here on is late.
	bool _completion_late = false;
	void fire_waiting_completion(clock::time_point now, turn_result& result);
	[[nodiscard]] bool keys_waiting() const noexcept;

	// The `watch` topic (#195; a list since #247). A slot whose `fd` is -1 is
	// free, and all of them free means the topic does not exist this session -
	// the ordinary state of every test that does not attach one, and of a shell
	// whose data directory would not give out a notification descriptor.
	struct watch_registration {
		int fd = -1;
		void (*hook)(void*) = nullptr;
		void* userdata = nullptr;
	};
	std::array<watch_registration, kMaxWatches> _watches{};
	std::size_t _watch_drains = 0;

	unsigned _resizes_seen = 0;
	// PARKED, AND IT IS ONE BIT - see `quiesce` for why nothing nests. It is the
	// terminal handoff's bookkeeping and nothing else: the emitters group's own bit
	// is the scheduler's, derived from `_phase`.
	bool _quiesced = false;
	// THE NESTED PICK (#251), up while `pick` is waiting for its picker. It lets
	// the tty, the ESC deadline and the render back into a turn taken during a
	// command, and nothing else: timers, the emitters and the dropped signals
	// stay as `executing` has them.
	bool _picking = false;
	// SIGINT drained while picking: the pick ends on it.
	bool _pick_interrupted = false;
	// How deep the event walk is. A nested pick's turns walk events from inside
	// the outer walk - the line that ran `zi` was accepted from it - so the
	// inner walk takes `_nested_events` and never the vector the outer one holds.
	std::size_t _walk_depth = 0;
	tl::vector<leshper::event> _nested_events;
	// Where the OUTER walk is in `_carried_events`: the index of the event it is
	// handling. Read only while `_walk_depth` is up, by the two things that take
	// the outer walk's remaining events away from it - a pick and a bound
	// function (see `take_walk_tail`).
	std::size_t _walk_at = 0;
	std::size_t _nested_at = 0;  // the same for `_nested_events`
	// DECODED KEYS NO WALK HAS HANDLED YET, IN ORDER, for whatever reads the
	// terminal next (#251's review) - the kernel's tty buffer, modelled one
	// level up. A pick opens by taking the outer walk's remaining events here
	// (the keys typed after `zi`'s Enter are the picker's, as they are fzf's in
	// zoxide's `zi`), and its walk puts here whatever followed the picker's
	// closing key (they are the prompt's, after `zi` returns). The first turn
	// that reads the terminal - at a prompt, or a pick's - walks them before
	// anything it reads, and a turn during an ordinary command leaves them be.
	tl::vector<leshper::event> _typeahead;
	// `tty_read_recovered`'s bound: recoveries since the last read that worked.
	int _tty_recoveries = 0;
	// A registry drain in progress; a nested turn leaves the queue to it.
	bool _carrying_registry = false;
	std::size_t _applied = 0;
	std::size_t _dropped = 0;
	std::size_t _timer_dispatches = 0;
	// The earliest tick any lane's rerun is due at, 0 for none (#424); and the
	// registry's `reactor_wakes` as this loop last took it.
	std::uint64_t _reactor_wake_next = 0;
	std::uint64_t _reactor_wakes_seen = 0;

	// THE SCHEDULER, AND THE FIBERS IN IT. Declared after everything a fiber's body
	// reaches through `this`, and BEFORE nothing - a fiber never outlives the loop,
	// because `drain_emitters()` runs every one of them out to its next poll before
	// this member is destroyed. A member and never a global: a scheduler is
	// per-thread by construction.
	fiber::scheduler _sched;
	// One per reactor, keyed by name, APPEND-ONLY. Behind a `unique_ptr` because a
	// lane's address is what the fiber's userdata and the slot's parked-receiver
	// pointer both hold, and a vector that grew would move it.
	tl::vector<tl::unique<reactor_lane>> _lanes;
	// Where the session is. Two writers, named on `quiesce` and
	// `resume_after_execution`.
	phase _phase = phase::editing;

	// THE EXECUTION FIBER (#208), SPAWNED ON THE FIRST LINE AND NEVER AGAIN. Null
	// until then, and null for ever in `execution_mode::inline_`: a loop that
	// never accepts a line - which is most of `ui_loop_tests.cpp` - reserves no
	// stack at all.
	fiber::fiber* _execution = nullptr;
	// THE IDLE FIBER (#356) and its one job. Null until a frame finds work owed.
	fiber::fiber* _idle = nullptr;
	// THE SAVE-UNDER (#406): null unless a Rex terminal was detected, and its fiber
	// null until the first snapshot is owed.
	tl::unique<rex::save_under> _save_under;
	fiber::fiber* _save_under_fiber = nullptr;
	// Raised by the destructor: every wait of the read in flight answers "give up".
	bool _save_under_cancel = false;
	bool _save_under_parked = false;
	idle_step_fn _idle_step = nullptr;
	void* _idle_userdata = nullptr;
	bool _idle_owed = false;
	// The two channels, and they are the only ones. `inbox` carries THE LINE
	// ITSELF and not a view of `_accepted` (#211 §2.3): a view into a member that
	// the next accept reassigns is safe only while `accept_current_line` cannot
	// re-enter, which is an unwritten rule `vared`'s nested read is going to
	// break. One move per accepted line, at human frequency, buys a message that
	// owns what it carries - which is ADR-0007's rule and what `slot` is for.
	// `done` carries the status back, and the host takes it with `try_recv`
	// because the host cannot park.
	//
	// A REQUEST AND NOT A BARE LINE since #186: the same fiber runs a `bind -x`
	// function, and `function` is which verb of the shell side it calls.
	struct execution_request {
		tl::small_string text;
		bool function = false;
	};
	fiber::slot<execution_request> _exec_inbox{_sched};
	fiber::slot<std::int32_t> _exec_done{_sched};
	// WHO IS WAITING FOR WHAT. Pointers into the awaiting fibers' own frames - see
	// `awaiter` - in a fixed array, because both verbs are reached through a
	// `noexcept` interface with no constructor to reserve in. Nearly always empty,
	// which is the fast path: a turn with nothing outstanding builds the poll set
	// it always built and asks nobody anything.
	std::array<awaiter*, kMaxAwaits> _awaits{};
	std::size_t _await_count = 0;

	// THE POLL HAS FAILED AND A COMMAND IS STILL RUNNING (#211 §4.1). Set once,
	// never cleared: the turns that follow keep only the signal topic - the
	// SIGCHLD byte is what ends the foreground wait - and the loop leaves as soon
	// as the fiber has given the status back. See `turn` and `run_the_line`.
	bool _poll_failed = false;
	// Polls a test has asked to fail; see `fail_next_polls`.
	int _fail_polls = 0;

	bool _exiting = false;
	std::int32_t _exit_status = 0;
	bool _needs_render = false;
	bool _stopping = false;

	// #259. See `attach_lua`.
	lua::runtime* _lua = nullptr;
	lua_binding_host _lua_host{*this};
	// A binding suspended during this event's dispatch.
	bool _lua_requested = false;
	// Runs that are over and whose bindings wait for a `lua_resume` the loop has
	// not dispatched yet - held while a command or a pick has the terminal.
	std::size_t _lua_resumes_owed = 0;
	std::uint32_t _lua_resume_action = 0;
};

// THE RUNTIME'S HOST, AND THE WHOLE OF WHAT THE EXECUTOR LEARNS.
//
// The executor says `wait_child` because it has nothing to do until a child does
// something, this hands the question to the loop, and the loop hands the DECISION
// to `scheduler::block_or_park`. Nothing on this path branches on whether there
// is a fiber; exactly one place in the tree does.
//
// A SEPARATE CLASS RATHER THAN `event_loop : public cooperation`, because the
// direction of the dependency is the point: `src/runtime/` must be able to name
// this interface without naming a loop, a scheduler or a topic, and a loop that
// WAS a `cooperation` would put the runtime's vocabulary on the host's own
// public surface. It is also what keeps the seam swappable - a cord, a replay
// harness or a test can install a different one against the same `shell_state`.
//
// INSTALLED BY THE SESSION AND REMOVED BY IT (`session`'s constructor and
// destructor). `enter_subshell` puts the no-op back in every forked child, which
// is why a `( )`, a `$( )` and a non-exec pipeline stage all wait with a plain
// `::waitpid` on their own stack and never touch a scheduler that is not theirs.
class loop_cooperation final : public runtime::cooperation {
public:
	explicit loop_cooperation(event_loop& on) noexcept : _loop(&on) {}

	// STILL EMPTY, deliberately (ADR-0011 §Deferred: "reactors running during
	// execution (do not flip the bit)"). The boundary is the yield point the door
	// is priced against; opening it is a later ticket, and doing it here would
	// make this one about two things.
	void on_command_boundary() noexcept override {}

	pid_t wait_child(pid_t pid, int flags, int* status) noexcept override {
		return _loop->await_child(pid, flags, status);
	}

	// THE SECOND FIVE-LINE ADAPTER (#209), and it reads as the first one does on
	// purpose: the verb hands the question to the loop, and the loop hands the
	// DECISION to `scheduler::block_or_park`. Two verbs, one branch, one place.
	void await_readable(int fd) noexcept override { _loop->await_readable(fd); }

	// AND THE THIRD (#179), the same five lines again.
	void await_deadline(int ms, std::span<const int> wake_on) noexcept override {
		_loop->await_deadline(ms, wake_on);
	}

	// AND `cd`'s (#405): the terminal hears the new directory.
	void on_directory_changed(std::string_view pwd) noexcept override {
		_loop->report_directory(pwd);
	}

	void on_exec() noexcept override { _loop->before_exec(); }

private:
	event_loop* _loop;
};

} // namespace lesh::ui
