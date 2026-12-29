#include "runtime/signals.h"
#include "runtime/cooperation.h"

#include "substrate/numeric.h"
#include "substrate/process_room.h"
#include "leshtl/decimal.h"

#include "substrate/lazy_symbol.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>
#include <cstdlib>
#include <iterator>
#include <sys/stat.h>
#include <utility>
#if defined(__APPLE__)
#include <AvailabilityMacros.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#if __MAC_OS_X_VERSION_MIN_REQUIRED >= 140400
#include <os/clock.h>
#include <os/os_sync_wait_on_address.h>
#endif
#endif

// Each platform publishes its own signal names somewhere different, and neither
// spelling is portable, so the probe is here rather than inline: glibc 2.32 added
// sigabbrev_np, and the BSDs have had sys_signame[] forever.
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 32)
#include <cstring>  // sigabbrev_np
#define LESH_LIBRARY_SIGNAL_NAMES 1
#endif
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
      defined(__OpenBSD__) || defined(__DragonFly__)
#define LESH_LIBRARY_SIGNAL_NAMES 2
#endif
#ifndef LESH_LIBRARY_SIGNAL_NAMES
// No library source. The roster below still covers everything such a platform
// defines; what is lost is only the safety net for a name nobody has listed.
#define LESH_LIBRARY_SIGNAL_NAMES 0
#endif

namespace lesh::runtime {

volatile sig_atomic_t g_pending[kMaxSignal] = {};
volatile sig_atomic_t g_any_pending = 0;
volatile sig_atomic_t g_prompt_wake = -1;
volatile sig_atomic_t g_wakes_prompt_of = 0;
volatile sig_atomic_t g_pipe_owned = 0;
volatile sig_atomic_t g_pipe_caught = 0;
volatile sig_atomic_t g_key_stop = 0;
void (*volatile g_on_interrupt)() noexcept = nullptr;

namespace {
void (*volatile g_cpu_tick)() noexcept = nullptr;
volatile sig_atomic_t g_cpu_tick_armed = 0;
bool g_catches_cpu_tick = false;
// #458. Which of the keyboard's signals arrived and are nobody's yet, by
// signal; whether they are being held for a job about to start; and where to
// send them once it has: its group, negative, as kill(2) names one.
volatile sig_atomic_t g_key_interrupt = 0;
volatile sig_atomic_t g_relay_holds = 0;
// #483: a Ctrl-Z typed ahead of the job was read, or may be on the terminal;
// and the terminal is being asked, so a SIGTSTP or a SIGQUIT is its answer. Only
// Darwin's answers (look_for_stop_key). A Ctrl-\\ was read (#545).
bool g_stop_noted = false;
bool g_quit_noted = false;
#if defined(__APPLE__)
bool g_stop_sought = false;
#endif
volatile sig_atomic_t g_stop_asking = 0;
// The same for a Ctrl-\\. And whether a line typed at the prompt is running, so
// that a key no job has yet is the next one's; whether SIGTSTP is caught for
// that line; and whether SIGTSTP is the shell's to change (no trap, no ignore).
volatile sig_atomic_t g_key_quit = 0;
volatile sig_atomic_t g_line_open = 0;
bool g_line_stops = false;
bool g_stop_is_ours = true;
// SIGQUIT is ignored for the shell alone, and not caught yet.
bool g_quit_is_ours = false;
// Which signals the shell ignores for itself alone, as g_caught has them: what
// a child that stops before it has reset them must not keep (stop_before_start).
uint64_t g_shells_ignores = 0;
volatile sig_atomic_t g_relay_to = 0;
#if defined(__APPLE__)
// The terminal, and the second (CLOCK_MONOTONIC) the job began.
volatile sig_atomic_t g_relay_tty = -1;
volatile sig_atomic_t g_relay_since = 0;
#endif
// In a subshell, the shell that forked it: a key that shell passes on is one
// here too. 0 in the shell itself.
volatile sig_atomic_t g_relay_above = 0;
// Whether SIGTSTP is caught for the relay, and the process that installed the
// handlers: in any other they are a fork's leftovers.
volatile sig_atomic_t g_relay_stops = 0;
volatile sig_atomic_t g_handlers_of = 0;
#if defined(__APPLE__)
// fork_for_keys is letting go of what it held: Darwin says of none who sent it.
volatile sig_atomic_t g_letting_go = 0;
#endif
volatile sig_atomic_t g_hung_up = 0;
volatile sig_atomic_t g_catches_hangup = 0;

// utility_window: the four signals, and whether a window is open.
constexpr int kEndSignals[] = {SIGINT, SIGQUIT, SIGTERM, SIGHUP};
volatile sig_atomic_t g_utility_open = 0;

constexpr uint64_t caught_bit(int signo) noexcept {
	return signo > 0 && signo <= 64 ? uint64_t{1} << (signo - 1) : 0;
}

constexpr uint64_t end_mask() noexcept {
	uint64_t mask = 0;
	for (const int signo : kEndSignals)
		mask |= caught_bit(signo);
	return mask;
}

// The innermost interruptible_wait.
interruptible_wait* volatile g_wait = nullptr;
// #484: the offer nobody has taken yet, and the window of the reader that did.
const stoppable_reader* g_offered = nullptr;
utility_window* volatile g_stoppable = nullptr;
}  // namespace

volatile sig_atomic_t g_utility_ended = 0;
// Written by install, the one place that gives the kernel a handler.
uint64_t g_caught = 0;
#ifndef NDEBUG
void (*g_before_blocking)() = nullptr;
#endif

bool ends_a_utility(int signo) noexcept { return (caught_bit(signo) & end_mask()) != 0; }

// --- interruptible_wait (#472) ------------------------------------------------

void interruptible_wait::arm(int fd, char* path) noexcept {
	_fd = fd;
	_path = path;
	_first = path != nullptr ? *path : '\0';
	_outer = g_wait;
	_armed = true;
	// The handler runs on this thread, so the order it sees is the compiler's.
	std::atomic_signal_fence(std::memory_order_seq_cst);
	g_wait = this;
	std::atomic_signal_fence(std::memory_order_seq_cst);
}

void interruptible_wait::disarm() noexcept {
	g_wait = _outer;
	std::atomic_signal_fence(std::memory_order_seq_cst);
	_armed = false;
	if (_cut == 0)
		return;
	if (_path != nullptr) {
		*_path = _first;
	} else if (_saved >= 0) {
		const int saved_errno = errno;
		(void)::dup2(_saved, _fd);
		if ((_flags & FD_CLOEXEC) != 0)
			(void)::fcntl(_fd, F_SETFD, FD_CLOEXEC);
		::close(_saved);
		_saved = -1;
		errno = saved_errno;
	}
}

// What take_away calls is bound by dlsym at its first call (lazy_libsystem.c),
// and a handler must not be that: each is called once, to fail, before one that
// may use it is installed.
static void fill_the_handlers_calls() noexcept {
#if defined(__APPLE__)
	static bool filled = false;
	if (std::exchange(filled, true))
		return;
	const int saved = errno;
	(void)::fcntl(-1, F_GETFD);
	(void)::dup2(-1, -1);
	(void)::close(::open("", O_RDONLY));
	errno = saved;
#endif
}

// In the handler. A second signal may arrive in the middle of it, and finds it
// done as far as it is concerned: the first goes on before anything waits.
void interruptible_wait::take_away() noexcept {
	if (__atomic_exchange_n(&_cut, 1, __ATOMIC_RELAXED) != 0)
		return;
	if (_path != nullptr) {
		*static_cast<char volatile*>(_path) = '\0';
		return;
	}
	const int saved = ::fcntl(_fd, F_DUPFD_CLOEXEC, 10);
	const int dead = saved < 0 ? -1 : ::open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (dead < 0) {
		if (saved >= 0)
			::close(saved);
		return;
	}
	_flags = ::fcntl(_fd, F_GETFD);
	_saved = saved;
	(void)::dup2(dead, _fd);
	::close(dead);
}

// A utility's reads, the shell's under them not: a window's own wait is the last.
void cut_waits(bool ends_utility) noexcept {
	for (interruptible_wait* w = g_wait; w != nullptr; w = w->_outer) {
		if (w->_window) {
			if (ends_utility)
				w->take_away();
			break;
		}
		w->take_away();
	}
}

// --- the last stage at a prompt (#523) ----------------------------------------

volatile sig_atomic_t g_stage_watch = 0;
volatile sig_atomic_t g_stage_news = 0;
volatile sig_atomic_t g_stage_beside = 0;
static stage_watch* volatile g_watch = nullptr;  // the innermost

void note_stage_news() noexcept {
	// In this order: see take_pending.
	g_stage_news = 1;
	g_any_pending = 1;
	if (g_utility_open != 0 && g_utility_ended == 0)
		g_utility_ended = kAskStage;
	if (g_stage_beside == 0 || g_on_interrupt != nullptr) {
		const int saved = errno;
		stage_watch::look();
		errno = saved;
	}
	if (g_wait != nullptr) {
		const int saved = errno;
		cut_waits(/*ends_utility=*/false);
		errno = saved;
	}
}

void stage_watch::look() noexcept {
	bool one_runs = false;
	bool key = false;
	int tty = -1;
	for (const stage_watch* at = g_watch; at != nullptr; at = at->_outer_watch) {
		tty = at->_tty;
		for (const pid_t pid : at->_pids) {
			siginfo_t info{};
			// One that the shell has waited for is over as well.
			if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0)
				continue;
			one_runs = one_runs || info.si_pid == 0;
			key = key || (info.si_pid == pid && info.si_code == CLD_KILLED && info.si_status == SIGINT);
		}
	}
	if (!one_runs && g_stage_beside == 0 && tty >= 0)
		(void)::tcsetpgrp(tty, ::getpgrp());
	if (!key || g_on_interrupt == nullptr)
		return;
	g_pending[SIGINT] = 1;
	g_on_interrupt();
}

static int (*g_stage_ends_utility)(void*) = nullptr;
static void* g_stage_executor = nullptr;

[[gnu::cold, gnu::noinline]] bool stage_ends_utility() noexcept {
	g_utility_ended = 0;  // before the look, or a key during it is lost
	const int signo = g_stage_ends_utility(g_stage_executor);
	if (signo != 0)
		g_utility_ended = signo;
	return signo != 0;
}

bool take_key_stop() noexcept { return std::exchange(g_key_stop, 0) != 0; }
bool take_key_quit() noexcept { return std::exchange(g_key_quit, 0) != 0; }

void forget_pending_signals() noexcept {
	g_stage_watch = 0;
	g_stage_news = 0;
	g_stage_beside = 0;
	g_watch = nullptr;
	g_hung_up = 0;
	g_catches_hangup = 0;
	g_relay_above = 0;
	g_key_interrupt = 0;
	g_key_stop = 0;
	g_key_quit = 0;
	g_line_open = 0;
	g_line_stops = false;
	g_stop_is_ours = true;
	g_quit_is_ours = false;
	g_relay_holds = 0;
	g_relay_to = 0;
	g_relay_stops = 0;
	(void)forget_stop_key();
	for (int signo = 0; signo < kMaxSignal; ++signo)
		g_pending[signo] = 0;
	g_any_pending = 0;
	g_pipe_owned = 0;
	g_pipe_caught = 0;
	g_caught = 0;
	g_wait = nullptr;
	g_on_interrupt = nullptr;
	g_cpu_tick_armed = 0;
	g_catches_cpu_tick = false;
}

void die_of(int signo) noexcept {
	// Inside the handler the signal is blocked, so the raise stays pending and is
	// delivered - now with SIG_DFL - the moment the handler returns; from
	// ordinary code the unblock makes it immediate. Both calls are on POSIX's
	// async-signal-safe list. The `_exit` is unreachable unless the kernel
	// refused all of it, and then it is still the status a parent would read.
	struct sigaction dfl {};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	(void)::sigaction(signo, &dfl, nullptr);
	sigset_t only;
	sigemptyset(&only);
	sigaddset(&only, signo);
	(void)::raise(signo);
	(void)::pthread_sigmask(SIG_UNBLOCK, &only, nullptr);
	::_exit(128 + signo);
}

void die_of_sigpipe() noexcept { die_of(SIGPIPE); }

namespace {

// The ONLY thing that runs in signal context. Writing a sig_atomic_t is the one
// operation the standard guarantees here; anything else - allocating, printing,
// taking a lock - is undefined and will eventually deadlock or corrupt.
extern "C" void record_signal(int signo) {
	if (signo > 0 && signo < kMaxSignal) {
		// The slot BEFORE the summary: see g_any_pending. Both are volatile, so
		// the compiler keeps the order, and the handler runs on the thread that
		// reads them, so nothing else can reorder it.
		g_pending[signo] = 1;
		g_any_pending = 1;
		if (signo == SIGINT && g_on_interrupt != nullptr)
			g_on_interrupt();
		if (signo == SIGCHLD)
			stage_child_changed();
		if (g_prompt_wake >= 0 && ::getpid() == g_wakes_prompt_of) {
			const int saved = errno;
			(void)!::write(g_prompt_wake, "", 1);
			errno = saved;
		}
		const bool ends = g_utility_open != 0 && ends_a_utility(signo);
		if (ends && g_utility_ended <= 0)
			g_utility_ended = signo;
		if (g_wait != nullptr) {
			const int saved = errno;
			cut_waits(ends);
			errno = saved;
		}
	}
}

extern "C" void record_hangup(int signo) {
	g_hung_up = signo;
	record_signal(signo);
}

bool default_in_fork(int signo) noexcept;

// signal_state::exit_signals. The first is the one. Lua that runs is stopped as by a
// Ctrl-C: nothing else would end its loop.
extern "C" void record_end(int signo) {
	if (default_in_fork(signo))
		return;
	if (signo == SIGPIPE && g_pipe_owned != 0) {
		g_pipe_caught = 1;
		return;
	}
	if (g_hung_up == 0)
		g_hung_up = signo;
	record_signal(signo);
	if (g_on_interrupt != nullptr)
		g_on_interrupt();
}

extern "C" void already_leaving(int) {}

extern "C" void take_cpu_tick(int) {
	const int saved = errno;
	g_cpu_tick_armed = 0;
	g_cpu_tick();
	errno = saved;
}

void stop_cpu_tick() noexcept {
	if (g_cpu_tick_armed == 0)
		return;
	const struct itimerval none {};
	(void)::setitimer(ITIMER_PROF, &none, nullptr);
	g_cpu_tick_armed = 0;
}

// Whether the siginfo names a sender. Darwin's may not: the slot an earlier
// delivery of the same batch took (#442), or one that a child's exit, stop or
// continue wrote over (#445).
bool names_a_sender(pid_t sender, int code) noexcept {
#if defined(__APPLE__)
	return !(sender == 0 && code == 0) && !(code >= CLD_EXITED && code <= CLD_CONTINUED);
#else
	(void)sender;
	(void)code;
	return true;
#endif
}

#if defined(__APPLE__)
using sysctl_fn = int (*)(int*, u_int, void*, size_t*, void*, size_t);
// Not a stub of lazy_libsystem.c: a handler's functions are filled there at the
// first sigaction, which every run makes, and only a handler that asks who sent
// a signal needs this one. Filled before such a handler is installed.
sysctl_fn g_sysctl = nullptr;
sysctl_fn find_sysctl() noexcept {
	if (g_sysctl == nullptr)
		g_sysctl = reinterpret_cast<sysctl_fn>(lesh_lazy_symbol("sysctl"));
	return g_sysctl;
}

bool process_of(pid_t pid, struct kinfo_proc& info) noexcept {
	const sysctl_fn fn = find_sysctl();
	int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, static_cast<int>(pid)};
	size_t size = sizeof info;
	return fn != nullptr && pid > 0 && fn(mib, 4, &info, &size, nullptr, 0) == 0 && size != 0;
}

// Whether `sender` can be what writes this terminal's keys. See keyboard_relay.
bool may_be_the_emulator(pid_t sender) noexcept {
	const pid_t self = ::getpid();
	struct kinfo_proc its;  // not cleared: that is a call to memset
	struct kinfo_proc own;
	if (sender == self || !process_of(sender, its) || !process_of(self, own))
		return false;
	if (its.kp_eproc.e_tdev == own.kp_eproc.e_tdev)
		return false;
	if (its.kp_eproc.e_tdev == NODEV)
		return true;
	pid_t at = own.kp_eproc.e_ppid;
	for (int depth = 0; at > 1 && depth < 64; ++depth) {
		if (at == sender)
			return true;
		at = parent_of(at);
	}
	return false;
}
#endif

#if defined(__APPLE__)
// Whether a key could have signalled this process: it has a terminal, whose
// foreground group it is in - or was, when a job has just taken it.
bool a_key_reaches_us() noexcept {
	struct kinfo_proc own;  // not cleared: that is a call to memset
	return process_of(::getpid(), own) && own.kp_eproc.e_tdev != NODEV &&
	       (g_relay_holds != 0 || own.kp_eproc.e_tpgid == own.kp_eproc.e_pgid);
}
#endif

bool from_the_keyboard(const siginfo_t* info) noexcept {
	if (info == nullptr)
		return false;
	if (g_relay_holds != 0 && g_relay_above != 0 && info->si_pid == g_relay_above)
		return true;
#if defined(__APPLE__)
	// A slot another signal emptied, or one held over a fork: a key's, as far
	// as anybody can tell. One a child's exit wrote over is taken for a kill by
	// that child.
	if (info->si_pid == 0 ||
	    (g_letting_go != 0 && !names_a_sender(info->si_pid, info->si_code)))
		return a_key_reaches_us();
	if (!names_a_sender(info->si_pid, info->si_code) || !may_be_the_emulator(info->si_pid))
		return false;
	// A job that has had the terminal for a while gets its keys itself.
	const int tty = static_cast<int>(g_relay_tty);
	struct timespec now {};
	return g_relay_to == 0 || ::clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
	       now.tv_sec - g_relay_since <= keyboard_relay::kHandoffBound ||
	       ::tcgetpgrp(tty) == ::getpgrp();
#else
	return info->si_code == SI_KERNEL;
#endif
}

// A CHILD THAT HAS NOT STARTED ITS COMMAND still has the shell's handler, and a
// signal recorded there would be forgotten at the exec: it gets what the
// command would have got. True when that is what this is.
bool default_in_fork(int signo) noexcept {
	if (::getpid() == g_handlers_of)
		return false;
	struct sigaction dfl {};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	(void)::sigaction(signo, &dfl, nullptr);
	(void)::raise(signo);  // held until the handler returns
	return true;
}

extern "C" void record_interrupt(int signo, siginfo_t* info, void*) {
	const int saved = errno;
	if (!default_in_fork(signo) && !relay_interrupt(info))
		record_signal(signo);
	errno = saved;
}

// A subshell's, whose SIGINT is at its default, while its keyboard_relay lives:
// the key is the job's, and any other is still its end.
extern "C" void relay_or_die(int signo, siginfo_t* info, void*) {
	const int saved = errno;
	if (!default_in_fork(signo) && !relay_interrupt(info)) {
		g_handlers_of = 0;
		(void)default_in_fork(signo);
	}
	errno = saved;
}

// A Ctrl-Z or Ctrl-\\ that came to the shell: the job's, or the next one's of
// the line. With neither it is ignored, and so it is in a fork that is no
// foreground job: `cmd &` before its own group.
void relay_key(int signo, const siginfo_t* info, volatile sig_atomic_t& held) noexcept {
	if (g_relay_holds == 0 &&
	    ((g_line_open == 0 && g_stage_watch == 0) || ::getpid() != g_handlers_of))
		return;
	const int saved = errno;
	if (!default_in_fork(signo) &&
	    (g_stop_asking != 0 || from_the_keyboard(info))) {
		if (g_relay_to != 0)
			(void)::kill(static_cast<pid_t>(g_relay_to), signo);
		else {
			held = 1;
			if (signo == SIGTSTP && g_stoppable != nullptr)
				cut_waits(/*ends_utility=*/false);  // a write goes on
			if (g_stage_watch != 0)
				note_stage_news();
		}
	}
	errno = saved;
}

// Caught while a keyboard_relay lives or a line runs; the shell itself never
// stops.
extern "C" void relay_stop(int signo, siginfo_t* info, void*) {
	relay_key(signo, info, g_key_stop);
}

// In place of an interactive shell's own ignore, from the first line typed at a
// prompt: every child has SIGQUIT at its default, so none has to be told.
extern "C" void relay_quit(int signo, siginfo_t* info, void*) {
	relay_key(signo, info, g_key_quit);
}

// SIGPIPE's DEFAULT ACTION, kept answerable (#233): see g_pipe_owned. Outside a
// leshnici builtin this is SIG_DFL with one more step - the process dies of the
// signal at once, exactly as it would have, so `kill -PIPE $$` and `echo` into a
// dead pipe end the shell with the same 141 a parent has always read.
extern "C" void catch_broken_pipe(int) {
	if (g_pipe_owned != 0) {
		g_pipe_caught = 1;
		return;
	}
	die_of_sigpipe();
}

struct name_entry {
	tl::string name;
	int number;
	// False for a spelling that resolves as INPUT but is never printed back:
	// SIGIOT and SIGABRT are one number, and `kill -l` must name it once.
	bool canonical;
};

// The name the C library itself has for a signal number, uppercased and without
// the SIG prefix, or empty when it has none.
//
// This is the LAST resort in the table below, and the reason the table cannot go
// stale again: a signal this file has never heard of is still nameable, because
// the platform is asked directly.
tl::string library_signal_name(int signo) {
#if LESH_LIBRARY_SIGNAL_NAMES == 1
	// glibc hands back "HUP" - already uppercase and unprefixed.
	if (const char* abbrev = ::sigabbrev_np(signo))
		return tl::string{std::string_view{abbrev}};
#elif LESH_LIBRARY_SIGNAL_NAMES == 2
	// The BSDs, macOS among them, publish sys_signame[] - lowercase, unprefixed.
	// Looked up on macOS, not named: a table is data, which dyld would bind at
	// every launch (#435).
#if defined(__APPLE__)
	static const auto* const names =
		static_cast<const char* const*>(lesh_lazy_symbol("sys_signame"));
	if (names == nullptr)
		return {};
#else
	const char* const* const names = sys_signame;
#endif
	if (signo > 0 && signo < kMaxSignal)
		if (const char* lower = names[signo]) {
			tl::string name{std::string_view{lower}};
			for (size_t i = 0; i < name.size(); ++i)
				name.data()[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(name[i])));
			return name;
		}
#endif
	(void)signo;
	return {};
}

// ISSUE #38. This table used to be a hand-typed array of 20 names, and anything
// missing from it was not merely unnamed but UNREACHABLE: `kill -s URG $$` and
// `trap '' URG` both answered "bad signal", which cost 336 conformance
// assertions across sigurg1/2-p.tst. Typing a longer array would have set the
// same trap for the next name nobody thought of, so the table is now derived
// from three sources, in descending order of authority:
//
//   1. the #ifdef-guarded roster below - every signal name POSIX, XSI, or a live
//      BSD or Linux platform is known to define, compiled in only where the macro
//      actually exists. This fixes the SPELLING of the POSIX set, so `kill -l`
//      says ABRT and not IOT wherever those share a number;
//   2. SIGRTMIN..SIGRTMAX, which on glibc are function calls rather than
//      constants and so can only be enumerated at run time;
//   3. library_signal_name() for every number the first two left unnamed.
//
// What is deliberately NOT here is any attempt to invent a name for a signal the
// platform lacks. macOS has no real-time signals, and `trap : RTMAX RTMIN` must
// keep failing there, because signal.sh in the suite probes exactly that and
// skips its real-time cases on rejection.
//
// ON THE STOP SIGNALS. STOP, TSTP, TTIN and TTOU are named here and accepted by
// `trap` and `kill`, and that is the whole of it: their JOB-CONTROL behaviour is
// out of scope per ADR-0001, and tools/conformance.py excludes the files that
// test it. Naming them is not a promise to implement it. The stop is the
// kernel's default action, which is why kill3-p.tst's `kill -s STOP $$` passes
// with no job-control code anywhere: the suite's own subshell sends the SIGCONT.
tl::vector<name_entry> build_signal_table() {
	tl::vector<name_entry> table;
	table.reserve(kMaxSignal + 8);
	// Which numbers already have a printable name, so the later sources only fill
	// gaps instead of shadowing the POSIX spelling.
	char named[kMaxSignal] = {};

	// EXIT is condition 0, not a signal. It resolves as input for `trap EXIT` and
	// never appears in `kill -l`, which is why it is not canonical.
	table.push_back({tl::string{std::string_view{"EXIT"}}, kExitTrap, false});

	const auto primary = [&](std::string_view name, int number) {
		if (number <= 0 || number >= kMaxSignal || named[static_cast<size_t>(number)])
			return;
		named[static_cast<size_t>(number)] = 1;
		table.push_back({tl::string{name}, number, true});
	};
	const auto alias = [&](std::string_view name, int number) {
		if (number <= 0 || number >= kMaxSignal)
			return;
		table.push_back({tl::string{name}, number, false});
	};

	// The spelling and the macro come from one token, so `LESH_SIGNAL(URG)` cannot
	// register the name of one signal against the number of another.
#define LESH_SIGNAL(NAME) primary(#NAME, SIG##NAME)

	// POSIX.1-2024's required set first, in numeric order on every platform seen,
	// so `kill -l` reads the way dash's does.
#ifdef SIGHUP
	LESH_SIGNAL(HUP);
#endif
#ifdef SIGINT
	LESH_SIGNAL(INT);
#endif
#ifdef SIGQUIT
	LESH_SIGNAL(QUIT);
#endif
#ifdef SIGILL
	LESH_SIGNAL(ILL);
#endif
#ifdef SIGTRAP
	LESH_SIGNAL(TRAP);
#endif
#ifdef SIGABRT
	LESH_SIGNAL(ABRT);
#endif
#ifdef SIGEMT
	LESH_SIGNAL(EMT);
#endif
#ifdef SIGFPE
	LESH_SIGNAL(FPE);
#endif
#ifdef SIGKILL
	LESH_SIGNAL(KILL);
#endif
#ifdef SIGBUS
	LESH_SIGNAL(BUS);
#endif
#ifdef SIGSEGV
	LESH_SIGNAL(SEGV);
#endif
#ifdef SIGSYS
	LESH_SIGNAL(SYS);
#endif
#ifdef SIGPIPE
	LESH_SIGNAL(PIPE);
#endif
#ifdef SIGALRM
	LESH_SIGNAL(ALRM);
#endif
#ifdef SIGTERM
	LESH_SIGNAL(TERM);
#endif
#ifdef SIGURG
	LESH_SIGNAL(URG);
#endif
#ifdef SIGSTOP
	LESH_SIGNAL(STOP);
#endif
#ifdef SIGTSTP
	LESH_SIGNAL(TSTP);
#endif
#ifdef SIGCONT
	LESH_SIGNAL(CONT);
#endif
#ifdef SIGCHLD
	LESH_SIGNAL(CHLD);
#endif
#ifdef SIGTTIN
	LESH_SIGNAL(TTIN);
#endif
#ifdef SIGTTOU
	LESH_SIGNAL(TTOU);
#endif
#ifdef SIGIO
	LESH_SIGNAL(IO);
#endif
#ifdef SIGXCPU
	LESH_SIGNAL(XCPU);
#endif
#ifdef SIGXFSZ
	LESH_SIGNAL(XFSZ);
#endif
#ifdef SIGVTALRM
	LESH_SIGNAL(VTALRM);
#endif
#ifdef SIGPROF
	LESH_SIGNAL(PROF);
#endif
#ifdef SIGWINCH
	LESH_SIGNAL(WINCH);
#endif
#ifdef SIGINFO
	LESH_SIGNAL(INFO);
#endif
#ifdef SIGUSR1
	LESH_SIGNAL(USR1);
#endif
#ifdef SIGUSR2
	LESH_SIGNAL(USR2);
#endif
	// Platform-specific, past the POSIX set.
#ifdef SIGSTKFLT
	LESH_SIGNAL(STKFLT);
#endif
#ifdef SIGPWR
	LESH_SIGNAL(PWR);
#endif
#ifdef SIGTHR
	LESH_SIGNAL(THR);
#endif
#ifdef SIGLIBRT
	LESH_SIGNAL(LIBRT);
#endif

#undef LESH_SIGNAL

	// Historical spellings that share a number with one of the above. They must
	// resolve as input - `trap : SIGCLD` is real code on old systems - without
	// competing for the printed name.
#ifdef SIGIOT
	alias("IOT", SIGIOT);
#endif
#ifdef SIGCLD
	alias("CLD", SIGCLD);
#endif
#ifdef SIGPOLL
	alias("POLL", SIGPOLL);
#endif
#ifdef SIGUNUSED
	alias("UNUSED", SIGUNUSED);
#endif

#if defined(SIGRTMIN) && defined(SIGRTMAX)
	// Real-time signals. glibc spells SIGRTMIN as __libc_current_sigrtmin(), a
	// call, so these cannot live in a constant table at all - which is half of why
	// the table is built rather than declared. Both spellings of the interior
	// signals are accepted because that is what every shell that has them accepts.
	{
		const int rtmin = SIGRTMIN;
		const int rtmax = SIGRTMAX;
		primary("RTMIN", rtmin);
		primary("RTMAX", rtmax);
		for (int n = rtmin + 1; n < rtmax; ++n) {
			primary(tl::concat("RTMIN+", tl::decimal{n - rtmin}), n);
			alias(tl::concat("RTMAX-", tl::decimal{rtmax - n}), n);
		}
	}
#endif

	for (int n = 1; n < kMaxSignal; ++n)
		if (!named[static_cast<size_t>(n)])
			if (const tl::string name = library_signal_name(n); !name.empty())
				primary(name, n);

	return table;
}

// Built once, on first use, and never mutated afterwards. It is read only from
// ordinary shell context - never from the signal handler, which touches nothing
// but g_pending.
const tl::vector<name_entry>& signal_table() {
	static const tl::vector<name_entry> table = build_signal_table();
	return table;
}

} // namespace

bool process_is_exiting(pid_t pid) noexcept {
#if defined(__APPLE__)
	struct kinfo_proc its;  // not cleared: that is a call to memset
	return process_of(pid, its) && (its.kp_proc.p_flag & P_WEXIT) != 0;
#else
	// Field 9 of /proc/PID/stat, after a name that may hold anything.
	char path[32];
	char text[512];
	(void)std::snprintf(path, sizeof path, "/proc/%d/stat", static_cast<int>(pid));
	const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	const ssize_t got = ::read(fd, text, sizeof text - 1);
	(void)::close(fd);
	text[got > 0 ? got : 0] = '\0';
	const char* at = std::strrchr(text, ')');
	for (int field = 0; at != nullptr && field < 7; ++field)
		at = std::strchr(at + 1, ' ');
	const uint64_t flags = at == nullptr ? 0 : scan_digits(at + 1, 10, UINT32_MAX).value;
	return (flags & 4U) != 0;  // PF_EXITING
#endif
}

signal_state::signal_state() {
	// A passed memory limit is looked at where a signal is (#493).
	tl::memory_limit::g_wake = &g_any_pending;
	_entries.resize(kTrapConditions);
	// ISSUE #37. Which signals arrived already ignored has to be captured HERE, and
	// nowhere later: install() is the only thing that changes a disposition, and it
	// is reachable only through set_trap / set_ignore / reset, which need a running
	// `trap` - so this constructor is provably earlier than any of them. shell_state
	// holds this as a member, so it is also earlier than the executor exists.
	//
	// sigaction with a null ACT only reports, so this asks the kernel what it
	// inherited without disturbing anything. Signals the platform will not admit to
	// (the numbers glibc reserves for its threading library) fail the call and stay
	// false, which is right: nothing can send them.
	for (int signo = 1; signo < kMaxSignal; ++signo) {
		struct sigaction current{};
		if (sigaction(signo, nullptr, &current) == 0) {
			_entries[signo].ignored_on_entry = current.sa_handler == SIG_IGN;
			// Nothing has replaced it yet, by construction: install() is the only thing
			// that writes a disposition and it has not run.
			_entries[signo].inherited_ignore_stands = _entries[signo].ignored_on_entry;
		}
	}
	// SIGPIPE's default action is the answerable one from the start (#233) - see
	// g_pipe_owned. Not over an ignore given on entry, which #37 says stands.
	if (!_entries[SIGPIPE].ignored_on_entry)
		install(SIGPIPE);
}

// The seam between the two halves above, asserted rather than assumed: the policy
// table admits everything an `int` can hold, and this is the check that a platform
// whose NSIG outgrew that would not pass silently.
static_assert(kMaxSignal <= policy_for(numeric_site::trap_signal_number).high,
              "the signal policy range must cover every signal number NSIG allows");

int signal_state::signal_number(std::string_view name) {
	if (name.empty())
		return -1;

	// A bare number is accepted, which is how `trap - 2` works.
	if (name[0] >= '0' && name[0] <= '9') {
		// THE MECHANISM STOPS THE OVERFLOW; THE MEANING STAYS HERE (#63). The policy
		// table's range for this site is what an `int` can hold, because NSIG is a
		// platform constant the substrate layer must not include; kMaxSignal is the
		// real ceiling and it is applied right here, where the shell knows it.
		//
		// Both failures answer the same way, and that is the decision rather than a
		// shortcut: `trap - 99999999999999999999` gets exactly what `trap - 99`
		// already gets - `bad signal`, status 1, which is dash's `bad trap` at
		// status 1 - instead of overflowing an int on the way to it (#62).
		//
		// NOT SATURATED, unlike an arithmetic literal (#59): a clamped signal number
		// would name a REAL SIGNAL, so `trap '' 99999999999999999999` would install
		// a handler for whatever sits at the ceiling. There is no value here that
		// "too large" can safely become.
		const numeric_result parsed = parse_integer(name, numeric_site::trap_signal_number);
		if (parsed.status != numeric_parse::ok || parsed.value >= kMaxSignal)
			return -1;
		return static_cast<int>(parsed.value);
	}

	std::string_view bare = name;
	if (bare.size() > 3 && bare.substr(0, 3) == "SIG")
		bare.remove_prefix(3);
	for (const auto& e : signal_table())
		if (e.name == bare)
			return e.number;
	return -1;
}

std::string_view signal_state::signal_name(int signo) {
	for (const auto& e : signal_table())
		if (e.canonical && e.number == signo)
			return e.name;
	// Number 0 is the one non-signal condition, and `trap` has to print it.
	if (signo == kExitTrap)
		return "EXIT";
	return {};
}

int signal_state::trap_condition_number(std::string_view name) {
	if (name == "ZERR" || name == "ERR")
		return kZerrTrap;
	if (name == "DEBUG")
		return kDebugTrap;
	return signal_number(name);
}

std::string_view signal_state::trap_condition_name(int signo) const {
	if (signo == kZerrTrap)
		return _err_spelling ? "ERR" : "ZERR";
	if (signo == kDebugTrap)
		return "DEBUG";
	if (signo == kReturnTrap)
		return "RETURN";
	return signal_name(signo);
}

bool arm_cpu_tick(void (*tick)() noexcept, long microseconds) noexcept {
	if (!g_catches_cpu_tick) {
		struct sigaction action {};
		if (::sigaction(SIGPROF, nullptr, &action) != 0 || (action.sa_flags & SA_SIGINFO) != 0 ||
		    action.sa_handler != SIG_DFL)
			return false;
		action.sa_handler = take_cpu_tick;
		sigemptyset(&action.sa_mask);
		action.sa_flags = SA_RESTART;
		g_cpu_tick = tick;
		if (::sigaction(SIGPROF, &action, nullptr) != 0)
			return false;
		g_catches_cpu_tick = true;
	}
	g_cpu_tick = tick;
	struct itimerval in {};
	in.it_value.tv_usec = static_cast<suseconds_t>(microseconds);
	g_cpu_tick_armed = 1;
	if (::setitimer(ITIMER_PROF, &in, nullptr) == 0)
		return true;
	g_cpu_tick_armed = 0;
	return false;
}

bool cpu_tick_armed() noexcept { return g_cpu_tick_armed != 0; }

void release_cpu_tick() noexcept {
	stop_cpu_tick();
	if (g_catches_cpu_tick)
		(void)::signal(SIGPROF, SIG_DFL);
	g_catches_cpu_tick = false;
}

void signal_state::install(int signo) {
	if (signo == kExitTrap || signo <= 0 || signo >= kMaxSignal)
		return;  // EXIT is not a real signal; there is nothing to install

	// Whatever the kernel was given on entry is gone from here on, and the
	// interactive default has to know: see entry::inherited_ignore_stands.
	_entries[signo].inherited_ignore_stands = false;

	// ISSUE #52. The interactive default is COMPUTED rather than stored, so `trap`
	// keeps reporting the disposition this shell actually asked for - which for
	// these three is the default action, and prints nothing. Storing it as a
	// disposition would have made `trap` list an ignore the user never set, and an
	// explicit `trap` would have had to fight it back out.
	disposition effective = _entries[signo].how;
	if (effective == disposition::default_action && interactive_default(signo))
		// SIGQUIT and SIGTERM are ignored outright; SIGINT is CAUGHT, because POSIX
		// has the shell abandon the current command and prompt again rather than
		// discard the interrupt. What "prompt again" means with a script on stdin is
		// tree_walking_executor::run_pending_traps.
		effective = signo == SIGINT || signo == SIGHUP ? disposition::handler
		                                               : disposition::ignore;
	if (signo == SIGQUIT)
		g_quit_is_ours = effective == disposition::ignore &&
		                 _entries[signo].how == disposition::default_action;
	if (signo == SIGTSTP) {
		g_stop_is_ours = effective == disposition::default_action;
		g_relay_stops = 0;  // the handler, if it stood, is gone
	}
	if (signo == SIGPROF) {
		stop_cpu_tick();
		g_catches_cpu_tick = false;  // the next arm_cpu_tick looks again
	}
	const bool ends = effective == disposition::default_action && (_armed & caught_bit(signo)) != 0;
	if (ends)
		effective = signo == SIGQUIT ? disposition::ignore : disposition::handler;
	const bool hangup = signo == SIGHUP && !ends && effective == disposition::handler &&
	                    _entries[signo].how == disposition::default_action;

	struct sigaction sa{};
	switch (effective) {
		case disposition::default_action:
			sa.sa_handler = signo == SIGPIPE ? catch_broken_pipe : SIG_DFL;
			break;
		case disposition::ignore:         sa.sa_handler = SIG_IGN; break;
		case disposition::handler:
			g_handlers_of = ::getpid();
			fill_the_handlers_calls();
			if (signo == SIGINT) {
#if defined(__APPLE__)
				(void)find_sysctl();
#endif
				sa.sa_sigaction = record_interrupt;
			} else
				sa.sa_handler = hangup ? record_hangup : ends ? record_end : record_signal;
			break;
	}
	sigemptyset(&sa.sa_mask);
	// SA_RESTART so a signal with a handler does not turn every blocking read
	// into EINTR that callers would have to retry by hand - except while `wait`
	// blocks, which a trapped signal must interrupt (set_restart).
	// A hang-up ends every wait (reap, drain_capture).
	sa.sa_flags = (_restart_off && effective == disposition::handler) || hangup ||
	                      (ends && signo != SIGINT)
	                  ? 0
	                  : SA_RESTART;
	if (signo == SIGINT && effective == disposition::handler)
		sa.sa_flags |= SA_SIGINFO;  // whose it is: see keyboard_relay
	g_caught = effective == disposition::handler ? g_caught | caught_bit(signo)
	                                             : g_caught & ~caught_bit(signo);
	sigaction(signo, &sa, nullptr);
}

bool signal_state::ignored_for_itself(int signo) const noexcept {
	return interactive_default(signo) && _entries[signo].how == disposition::default_action;
}

bool signal_state::interactive_default(int signo) const {
	if (!_interactive_defaults)
		return false;
	// The three POSIX names and nothing else. SIGHUP does terminate an interactive
	// shell and SIGURG is discarded whatever the mode, which is why sighup5/6-p.tst
	// and sigurg5/6-p.tst were already 180/180 and are the canaries for over-reach.
	// Except in a session on a terminal, which has jobs to tell first (#460).
	return signo == SIGINT || signo == SIGQUIT || signo == SIGTERM ||
	       (signo == SIGHUP && _catches_hangup);
}

void signal_state::set_interactive_defaults(bool on) {
	if (_interactive_defaults == on)
		return;  // nothing installed, so nothing to undo
	_interactive_defaults = on;
	for (const int signo : {SIGINT, SIGQUIT, SIGTERM, SIGHUP}) {
		if (signo == SIGHUP && !_catches_hangup)
			continue;
		// The one case that must be left alone. An inherited SIG_IGN this shell has
		// never replaced already spares it, so the interactive default has nothing to
		// add - and must not overwrite it, because SIG_IGN is the ONE disposition a
		// child inherits across fork and execve. Writing SIG_DFL here would kill the
		// subshell and the child shell in sigterm6-p.tst's `keep -> keep`, which
		// POSIX says survive, and it is #37's rule that makes them survive.
		if (_entries[signo].inherited_ignore_stands)
			continue;
		install(signo);
	}
}

void signal_state::set_catches_hangup() {
	if (!_interactive_defaults || _catches_hangup)
		return;
	_catches_hangup = true;
	g_catches_hangup = 1;
	if (!_entries[SIGHUP].inherited_ignore_stands)
		install(SIGHUP);
}

bool hung_up() noexcept { return g_hung_up != 0; }
int hung_up_by() noexcept { return g_hung_up; }
bool signal_state::hung_up_now() noexcept { return g_hung_up != 0; }

// --- the signals that end a script (#536) ---------------------------------------

namespace {
constexpr uint64_t bits_of(std::initializer_list<int> signals) noexcept {
	uint64_t bits = 0;
	for (const int signo : signals)
		bits |= caught_bit(signo);
	return bits;
}
constexpr uint64_t kZshEnds = bits_of({SIGHUP, SIGQUIT});
constexpr uint64_t kBashEnds = bits_of({SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGALRM, SIGTERM, SIGXCPU,
                                        SIGXFSZ, SIGVTALRM, SIGUSR1, SIGUSR2});
}  // namespace

[[gnu::cold, gnu::noinline]] void signal_state::arm_exit_signals(bool armed) noexcept {
	// A layer's EXIT trap arms the process, which stays the parent; what goes back
	// goes back when the layer is left.
	if (_table_only && !armed)
		return;
	const uint64_t now = !armed ? 0 : _exit_signals == exit_signals::all ? kBashEnds : kZshEnds;
	const uint64_t was = _armed;
	_armed = _table_only ? was | now : now;
	const uint64_t changed = was ^ _armed;
	for (int signo = 1; signo < kMaxSignal && signo <= 64; ++signo) {
		const entry& e = _entries[signo];
		if ((changed & caught_bit(signo)) == 0 || e.how != disposition::default_action ||
		    e.inherited_ignore_stands)
			continue;
		// The parent's trap, which the layer's table does not show.
		if (_table_only && (g_caught & caught_bit(signo)) != 0)
			continue;
		install(signo);
	}
}

int signal_state::ended_by() const noexcept { return _armed != 0 ? g_hung_up : 0; }

bool signal_state::interrupt_ends_shell() const noexcept {
	return (_armed & caught_bit(SIGINT)) != 0 &&
	       _entries[SIGINT].how == disposition::default_action;
}

void signal_state::end_by_interrupt() noexcept {
	if (g_hung_up == 0)
		g_hung_up = SIGINT;
}

void signal_state::take_end() noexcept {
	arm_exit_signals(false);
	g_hung_up = 0;
}

int signal_state::hold_end() noexcept { return std::exchange(g_hung_up, 0); }

void signal_state::resume_end(int signo) noexcept {
	g_hung_up = signo;
	note_pending(signo);
}

void hangup_taken() noexcept {
	struct sigaction current {};
	if (std::exchange(g_hung_up, 0) == 0 && (::sigaction(SIGHUP, nullptr, &current) != 0 ||
	                                         !records_hangup(current)))
		return;
	g_pending[SIGHUP] = 0;
	struct sigaction leaving {};
	leaving.sa_handler = already_leaving;
	sigemptyset(&leaving.sa_mask);
	leaving.sa_flags = SA_RESTART;
	(void)::sigaction(SIGHUP, &leaving, nullptr);
}

bool records_hangup(const struct sigaction& current) noexcept {
	return (current.sa_flags & SA_SIGINFO) == 0 && current.sa_handler == record_hangup;
}

void signal_state::set_interactive(bool v) {
	_interactive = v;
	if (_table_only)
		_interactive_defaults = v;
	else
		set_interactive_defaults(v);
}

void signal_state::drop_interactive_defaults() {
	stop_cpu_tick();
	set_interactive_defaults(false);
	if (_armed != 0) [[unlikely]]
		arm_exit_signals(false);
}

void signal_state::restore_interactive_defaults() {
	set_interactive_defaults(_interactive);
	sync_exit_signals();
}

bool signal_state::interrupts_command(int signo) const {
	// A trap WINS: the disposition has to still be the default action for the
	// interactive default to be what answers the signal. The suite's `command ->
	// command` cases assert exactly that, and they passed before this rule existed.
	return signo == SIGINT && _entries[signo].how == disposition::default_action &&
	       (interactive_default(signo) || interrupt_ends_shell());
}

bool signal_state::catches(int signo) const {
	if (signo <= 0 || signo >= kMaxSignal)
		return false;
	const disposition how = _entries[signo].how;
	return how == disposition::handler ||
	       (how == disposition::default_action && interactive_default(signo));
}

bool signal_state::ignore_reaches_command(int signo) const {
	if (signo <= 0 || signo >= kMaxSignal)
		return false;
	// `inherited_ignore_stands` and not `ignored_on_entry`: an interactive shell may
	// `trap - PIPE` over an ignore it was given (#37 is lifted there), and after
	// that the command gets the default exactly as the shell asked.
	return _entries[signo].how == disposition::ignore || _entries[signo].inherited_ignore_stands;
}

void signal_state::command_defaults(sigset_t& out) const {
	sigemptyset(&out);
	// `drop_interactive_defaults` reinstalls each of the three whose inherited
	// ignore does not stand, at its own disposition: an ignore stays, a handler
	// is reset by exec, and the default action is SIG_DFL. That is "not an
	// ignore that reaches the command", which is the one predicate here.
	if (_interactive_defaults)
		for (const int signo : {SIGINT, SIGQUIT, SIGTERM})
			if (!ignore_reaches_command(signo))
				sigaddset(&out, signo);
	if (!ignore_reaches_command(SIGPIPE))
		sigaddset(&out, SIGPIPE);
	if (_armed != 0 && !ignore_reaches_command(SIGQUIT)) [[unlikely]]
		sigaddset(&out, SIGQUIT);
}

bool signal_state::cannot_be_trapped(int signo) const {
	if (signo <= 0 || signo >= kMaxSignal)
		return false;  // EXIT is a condition, not an inherited disposition
	// The rule is scoped to a NON-interactive shell, and that scoping is load
	// bearing rather than pedantry. dash and bash both apply the rule to an
	// interactive shell as well, and the conformance suite says they are wrong to:
	// sigurg6-p.tst runs the testee as `sh -i` with SIGURG already ignored and
	// requires `trap 'echo trapped' URG` to FIRE. Dropping this term would trade
	// the four sig*2 files for the four sig*6 ones.
	// An ignore the shell replaced while zsh's rule held is gone, and with it
	// the reason to refuse.
	return _entry_ignores_stay && _entries[signo].inherited_ignore_stands && !_interactive;
}

void signal_state::set_trap(int signo, std::string_view command) {
	if (signo < 0 || signo >= kTrapConditions)
		return;
	if (cannot_be_trapped(signo)) {
		_entries[signo].command.assign(command);
		_entries[signo].refused_ignore = false;
		return;
	}
	_entries[signo].how = disposition::handler;
	_entries[signo].hidden = false;
	_entries[signo].command.assign(command);
	_entries[signo].function = false;
	_entries[signo].level = 0;
	if (!_table_only)
		install(signo);
	if (signo == SIGCHLD && reap_host_child != nullptr) [[unlikely]]
		silence_host_children();
	if (signo == kExitTrap)
		sync_exit_signals();
	sync_debug();
	if (signo == kDebugTrap)
		note_debug_set();
}

// THE TRAP'S HANDLER STANDS ALREADY. The SIGCHLD may come after the reap (see
// await_sigchld), so a reap in front of the handler would let the trap hear of it. What
// is thrown away with it is older than the trap. A child that died before the handler
// stood costs await_sigchld's bound.
void signal_state::silence_host_children() {
	const auto reap = std::exchange(reap_host_child, nullptr);
	while (reap()) {
		await_sigchld();
		discard_pending(SIGCHLD);
	}
}

void signal_state::set_function_trap(int signo) {
	if (signo < 0 || signo >= kTrapConditions || cannot_be_trapped(signo))
		return;
	_entries[signo].how = disposition::handler;
	_entries[signo].hidden = false;
	_entries[signo].command.clear();
	_entries[signo].function = true;
	_entries[signo].level = 0;
	if (!_table_only)
		install(signo);
	if (signo == SIGCHLD && reap_host_child != nullptr) [[unlikely]]
		silence_host_children();
	if (signo == kExitTrap)
		sync_exit_signals();
	sync_debug();
	if (signo == kDebugTrap)
		note_debug_set();
}

bool signal_state::any_signal_handler() const {
	for (int signo = 1; signo < kMaxSignal; ++signo)
		if (_entries[signo].how == disposition::handler)
			return true;
	return false;
}

uint64_t signal_state::reset_by_subshell() const noexcept {
	uint64_t caught = 0;
	for (int signo = 1; signo < kMaxSignal && signo < 64; ++signo) {
		const entry& e = _entries[signo];
		if (e.how == disposition::handler ||
		    (e.how == disposition::default_action && interactive_default(signo) &&
		     !e.inherited_ignore_stands))
			caught |= uint64_t{1} << signo;
	}
	if (caught != 0 && needs_a_subshell())
		caught |= kNeedsASubshell;
	return caught;
}

bool signal_state::needs_a_subshell() const noexcept {
	return any_signal_handler();
}

void signal_state::set_restart(bool on) {
	_restart_off = !on;
	// A layer's table is not the kernel's (set_table_only).
	if (_table_only)
		return;
	for (int signo = 1; signo < kMaxSignal; ++signo)
		if (_entries[signo].how == disposition::handler)
			install(signo);
}

void signal_state::set_ignore(int signo) {
	if (signo < 0 || signo >= kTrapConditions)
		return;
	// `trap '' SIG` asks for the state such a signal is already in, so refusing it
	// changes only what `trap` lists.
	if (cannot_be_trapped(signo)) {
		_entries[signo].command.clear();
		_entries[signo].refused_ignore = true;
		return;
	}
	_entries[signo].how = disposition::ignore;
	_entries[signo].command.clear();
	_entries[signo].function = false;
	_entries[signo].level = 0;
	if (!_table_only)
		install(signo);
	if (signo == kExitTrap)
		sync_exit_signals();
	sync_debug();
}

void signal_state::reset(int signo) {
	// The half of the rule that KILLS a shell when it is missing: `trap - INT` in a
	// script whose parent ignored SIGINT restored the default action, so the next
	// `kill -s INT $$` - or a keyboard interrupt aimed at the parent's whole
	// process group - terminated a shell POSIX says must survive.
	if (signo < 0 || signo >= kTrapConditions)
		return;
	if (cannot_be_trapped(signo)) {
		_entries[signo].command.clear();
		_entries[signo].refused_ignore = false;
		return;
	}
	_entries[signo].how = disposition::default_action;
	_entries[signo].command.clear();
	_entries[signo].function = false;
	_entries[signo].level = 0;
	if (!_table_only)
		install(signo);
	if (signo == kExitTrap)
		sync_exit_signals();
	sync_debug();
}

disposition signal_state::disposition_of(int signo) const {
	if (signo < 0 || signo >= kTrapConditions)
		return disposition::default_action;
	return _entries[signo].how;
}

std::string_view signal_state::trap_command(int signo) const {
	if (signo < 0 || signo >= kTrapConditions)
		return {};
	return _entries[signo].command;
}

bool signal_state::any_handler() const {
	for (const entry& e : _entries)
		if (e.how == disposition::handler)
			return true;
	return false;
}

bool signal_state::any_pending() const {
	return g_any_pending != 0;
}

bool signal_state::trap_owed(bool child) const {
	if (g_any_pending == 0)
		return false;
	for (int signo = 1; signo < kMaxSignal; ++signo)
		if (g_pending[signo] != 0 && signo != SIGINT && (child || signo != SIGCHLD) &&
		    _entries[signo].how == disposition::handler)
			return true;
	return false;
}

bool signal_state::pending(int signo) const {
	return signo > 0 && signo < kMaxSignal && g_pending[signo] != 0;
}

void signal_state::note_pending(int signo) {
	if (signo > 0 && signo < kMaxSignal) {
		g_pending[signo] = 1;
		g_any_pending = 1;
	}
}

void signal_state::defer_pending(int signo) {
	if (signo <= 0 || signo >= kMaxSignal)
		return;
	// Not over one that has arrived since it was taken.
	sig_atomic_t none = 0;
	(void)__atomic_compare_exchange_n(&g_pending[signo], &none, 2, false, __ATOMIC_RELAXED,
	                                  __ATOMIC_RELAXED);
	g_any_pending = 1;
}

bool signal_state::fresh(int signo) const {
	return signo > 0 && signo < kMaxSignal && g_pending[signo] == 1;
}

void signal_state::discard_pending(int signo) {
	if (signo > 0 && signo < kMaxSignal)
		g_pending[signo] = 0;
	if (signo == SIGINT)
		g_key_interrupt = 0;
}

bool signal_state::take_pending(int& signo) {
	if (g_any_pending == 0)
		return false;
	// The summary is cleared BEFORE the slots are read (#327). A delivery that
	// lands after this store sets its slot and then the summary again, so it is
	// either found by the scan below or seen by the next any_pending; clearing
	// AFTER the scan would wipe the summary of a slot the scan had already
	// passed, and that signal would wait for an unrelated one to be noticed.
	g_any_pending = 0;
	if (g_stage_news != 0) [[unlikely]]
		g_any_pending = 1;  // not a signal to take: look_at_stages'
	int found = 0;
	for (int i = 1; i < kMaxSignal; ++i) {
		if (g_pending[i] == 0)
			continue;
		if (found != 0) {
			// A second one: the drain is not over.
			g_any_pending = 1;
			break;
		}
		g_pending[i] = 0;
		if (i == SIGINT)
			g_key_interrupt = 0;  // the shell's own from here on
		found = i;
	}
	if (found == 0)
		return false;
	signo = found;
	return true;
}

// In a child: the signal came to its parent before the fork. A session's hang-up
// stays, as it did.
void signal_state::forget_end() noexcept {
	if (_exit_signals != exit_signals::none && !_interactive)
		g_hung_up = 0;
}

void signal_state::reset_for_subshell(bool pipeline_stage) {
	// POSIX: a subshell resets traps to default, EXCEPT those set to ignore, which
	// remain ignored. The asymmetry exists so `trap '' INT` genuinely protects a
	// whole subtree, while a handler belongs to the shell that set it.
	//
	// The command TEXT is kept even though the disposition goes back to default.
	// Those are two different things, and conflating them made both halves wrong:
	// `trap` in a subshell must still report the traps it INHERITED - that is the
	// only portable way to save and restore them, `saved=$(trap)`, and POSIX.1-2024
	// requires it - while the actions themselves must no longer be taken. dash
	// reports nothing here and is behind the standard on it.
	//
	// A signal ignored on entry and never trapped needs nothing here and gets
	// nothing: the kernel disposition it arrived with is still SIG_IGN. (zsh's
	// `( )` and `$( )` put such signals back at their defaults, so a hangup ends a
	// subshell of a script nohup started; lesh keeps the ignore.) That is also how
	// a CHILD shell learns the same fact - SIG_IGN survives execve, so the child's own
	// constructor rediscovers it rather than being told (issue #37).
	//
	// ISSUE #52, and it is the whole reason the interactive default is a separate
	// axis. A subshell is not the process that reads commands and has a prompt to
	// return to, so it takes the DEFAULT ACTION for SIGINT, SIGQUIT and SIGTERM
	// again - while it keeps being allowed to trap a signal ignored on entry,
	// because that permission is about being an interactive SHELL. sigint5-p.tst
	// requires both halves of that split in the one file: the same `kill` spares the
	// shell in `main` context and kills it in `subshell`.
	//
	// Before the loop below, so a handler being reverted here is installed once, as
	// the plain default action rather than as the interactive one.
	drop_interactive_defaults();
	for (int i = 0; i < kMaxSignal; ++i) {
		if (_entries[i].how == disposition::handler) {
			_entries[i].how = disposition::default_action;
			install(i);  // the text stays; only the action reverts
		}
		_entries[i].hidden = !pipeline_stage || i == 0 || _entries[i].hidden;  // 0 is EXIT
	}
	relay_ends_in_child();
	reset_debug_for_subshell();
	forget_end();
	// SIGPIPE'S DEFAULT IS PUT BACK EXPLICITLY (#233), handler or not: a child of
	// the interactive host forks holding the host's own SIG_IGN, which the trap
	// table never saw, and a builtin running there must still die of a dead pipe
	// - `while :; do echo y; done | head -1` typed at the prompt has to end, as it
	// does in bash, zsh and dash. A user's ignore, or one given on entry that
	// still stands, is left exactly where it is.
	if (_entries[SIGPIPE].how == disposition::default_action &&
	    !_entries[SIGPIPE].inherited_ignore_stands)
		install(SIGPIPE);
	// Pending signals do not carry into a subshell either.
	g_any_pending = 0;
	for (int i = 0; i < kMaxSignal; ++i)
		g_pending[i] = 0;
	g_pipe_owned = 0;
	g_pipe_caught = 0;
}

void signal_state::adopt_table_in_child(const saved_table* before) {
	// The kernel holds what it held when the outermost layer opened: the
	// parent's table then (`before`, when a layer saved it), the interactive
	// defaults, and nothing the layers changed, since they changed the table
	// only. Each signal whose entry differs is put as the table now says:
	// the handlers the layer reset go back to the default action as
	// reset_for_subshell's do, and the body's own ignores and resets arrive.
	// Signals the shell never set keep what they had, as a forked child's do.
	drop_interactive_defaults();
	if (before != nullptr && before->taken())
		for (int i = 1; i < kMaxSignal; ++i)
			if (before->_entries[i].how != _entries[i].how)
				install(i);
	relay_ends_in_child();
	// reset_for_subshell's SIGPIPE rule (#233).
	if (_entries[SIGPIPE].how == disposition::default_action &&
	    !_entries[SIGPIPE].inherited_ignore_stands)
		install(SIGPIPE);
	forget_end();
	sync_exit_signals();
	g_any_pending = 0;
	for (int i = 0; i < kMaxSignal; ++i)
		g_pending[i] = 0;
	g_pipe_owned = 0;
	g_pipe_caught = 0;
}

void signal_state::reset_handlers_in_table() noexcept {
	// The same entries reset_for_subshell reverts - EXIT through the last
	// signal, ZERR left alone, DEBUG by the preset - and nothing it does to
	// the process.
	for (int i = 0; i < kMaxSignal; ++i) {
		if (_entries[i].how == disposition::handler)
			_entries[i].how = disposition::default_action;
		_entries[i].hidden = true;
	}
	reset_debug_for_subshell();
}

void signal_state::note_debug_set() noexcept {
	_debug_set = true;
	g_any_pending = 1;
}

void signal_state::reset_debug_for_subshell() noexcept {
	// zsh keeps DEBUG in a subshell, as it keeps ZERR; bash does not without
	// `set -T`, and lists it there all the same, as a reset handler's text.
	// ERR and RETURN are the same there, ERR's option being `set -E`.
	for (const uint8_t bit : {kCallDebug, kCallErr, kCallReturn})
		if ((_call_traps & ~_inherited & bit) != 0)
			_entries[call_trap_condition(bit)].how = disposition::default_action;
	sync_debug();
}

void signal_state::hide_trap(int condition, hidden_trap& out) noexcept {
	entry& e = _entries[condition];
	out.how = e.how;
	out.command = std::move(e.command);
	out.function = e.function;
	e.how = disposition::default_action;
	e.command.clear();
	e.function = false;
	sync_debug();
}

void signal_state::unhide_trap(int condition, hidden_trap& in) noexcept {
	entry& e = _entries[condition];
	// A trap the body set, or ignored, is the one that stays.
	if (e.how == disposition::default_action) {
		e.how = in.how;
		e.command = std::move(in.command);
		e.function = in.function;
	}
	sync_debug();
}

void signal_state::restore(saved_table& saved) noexcept {
	for (int i = 0; i < kTrapConditions; ++i)
		_entries[i] = std::move(saved._entries[i]);
	saved._entries.clear();
	sync_debug();
}

void signal_state::ignore_interrupts_for_async() {
	set_ignore(SIGINT);
	set_ignore(SIGQUIT);
}

// --- utility_window (#470) ----------------------------------------------------

utility_window::utility_window() noexcept
    : _outer_open(g_utility_open), _outer_ended(g_utility_ended) {
	g_utility_ended = 0;
	if ((g_caught & end_mask()) != 0) [[unlikely]] {
		struct stat out {};
		const bool may_block = ::fstat(STDOUT_FILENO, &out) == 0 && !S_ISREG(out.st_mode);
		_stdout._window = true;
		_stdout.arm(may_block ? STDOUT_FILENO : -1, nullptr);
		for (unsigned i = 0; i < std::size(kEndSignals); ++i) {
			if ((g_caught & caught_bit(kEndSignals[i])) == 0 || ::sigaction(kEndSignals[i], nullptr, &_was[i]) != 0 ||
			    (_was[i].sa_flags & SA_RESTART) == 0)
				continue;
			struct sigaction now = _was[i];
			now.sa_flags &= ~SA_RESTART;
			if (::sigaction(kEndSignals[i], &now, nullptr) == 0)
				_changed |= 1U << i;
		}
		const stoppable_reader* const offered = std::exchange(g_offered, nullptr);
		_reader = offered;
		_outer_stoppable = g_stoppable;
		g_stoppable = offered != nullptr ? this : nullptr;
	}
	g_utility_open = 1;
	// News of a last stage's (#523) that nobody has looked at yet is this one's.
	if (g_stage_news != 0 && g_utility_ended == 0) [[unlikely]]
		g_utility_ended = kAskStage;
}

int utility_window::close() noexcept {
	if (!_open) [[unlikely]]
		return _in_job ? kInJob : 0;
	_open = false;
	// Closed before standard output is put back, or a signal in between would
	// take it away for good.
	g_utility_open = _outer_open;
	const int ended = g_utility_ended == kAskStage ? 0 : static_cast<int>(g_utility_ended);
	g_utility_ended = _outer_ended;
	for (unsigned i = 0; i < std::size(kEndSignals); ++i)
		if ((_changed >> i & 1) != 0)
			(void)::sigaction(kEndSignals[i], &_was[i], nullptr);
	if (_stdout._window) [[unlikely]]
		g_stoppable = _outer_stoppable;
	_stdout.finish();
	return ended;
}

void utility_window::leave(int status) const noexcept {
	_reader->leave(_reader->self, status);
	::_exit(status);
}

void offer_stop(const stoppable_reader* reader) noexcept { g_offered = reader; }

void stop_reader() noexcept {
	if (g_stoppable != nullptr)
		g_stoppable->_reader->stop(g_stoppable->_reader->self);
}

void goes_on_as_a_job() noexcept {
	// The handlers it would put back are the shell's; the job has the defaults.
	utility_window* const window = std::exchange(g_stoppable, nullptr);
	window->_open = false;
	window->_in_job = true;
	window->_stdout.finish();
	g_utility_open = 0;
	g_key_stop = 0;
}

void goes_on_in_a_stage() noexcept {
	g_stoppable->_changed = 0;
	g_utility_ended = 0;
}

bool reader_can_stop() noexcept { return g_stoppable != nullptr; }

void went_to_a_job() noexcept { g_utility_ended = SIGTSTP; }

bool process_is_leaving(pid_t pid) noexcept {
#if defined(__APPLE__)
	struct kinfo_proc its;
	return !process_of(pid, its) || its.kp_proc.p_stat == SZOMB ||
	       (its.kp_proc.p_flag & P_WEXIT) != 0;
#else
	// `pid (name) state ppid pgrp session tty tpgid flags`; the name may hold
	// anything, a `)` too.
	constexpr unsigned long kExiting = 0x4;  // PF_EXITING
	char path[32];
	char text[512];
	std::snprintf(path, sizeof path, "/proc/%d/stat", static_cast<int>(pid));
	const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return true;
	const ssize_t got = ::read(fd, text, sizeof text - 1);
	::close(fd);
	if (got <= 0)
		return true;
	text[got] = '\0';
	const char* const after = std::strrchr(text, ')');
	char state = 0;
	unsigned long flags = 0;
	return after != nullptr &&
	       std::sscanf(after + 1, " %c %*d %*d %*d %*d %*d %lu", &state, &flags) == 2 &&
	       (state == 'Z' || state == 'X' || (flags & kExiting) != 0);
#endif
}

// --- keyboard_relay (#458) ----------------------------------------------------

bool relay_interrupt(const siginfo_t* info) noexcept {
	if (!from_the_keyboard(info))
		return false;
	if (g_relay_to != 0)
		return ::kill(static_cast<pid_t>(g_relay_to), SIGINT) == 0;
	g_key_interrupt = 1;
	return g_relay_holds != 0;
}

void note_interrupt_key() noexcept { g_key_interrupt = 1; }

void note_stop_key() noexcept { g_stop_noted = true; }
void note_quit_key() noexcept { g_quit_noted = true; }
void look_for_stop_key() noexcept {
#if defined(__APPLE__)
	g_stop_sought = true;
#endif
}
bool forget_stop_key() noexcept {
#if defined(__APPLE__)
	g_stop_sought = false;
#endif
	g_quit_noted = false;
	return std::exchange(g_stop_noted, false);
}

namespace {

// `was` may be null. False when the kernel refused.
bool catch_stops(struct sigaction* was) noexcept {
	struct sigaction stop {};
	stop.sa_sigaction = relay_stop;
	sigemptyset(&stop.sa_mask);
	stop.sa_flags = SA_SIGINFO | SA_RESTART;
	g_relay_stops = 1;
	if (::sigaction(SIGTSTP, &stop, was) == 0)
		return true;
	g_relay_stops = 0;
	return false;
}

void ignore_stops() noexcept {
	g_relay_stops = 0;
	struct sigaction ignore {};
	ignore.sa_handler = SIG_IGN;
	sigemptyset(&ignore.sa_mask);
	(void)::sigaction(SIGTSTP, &ignore, nullptr);
}

} // namespace

void open_line_for_keys() noexcept {
	g_handlers_of = ::getpid();
#if defined(__APPLE__)
	(void)find_sysctl();
#endif
	g_key_stop = 0;
	g_key_quit = 0;
	g_line_open = 1;
	if (g_stop_is_ours && g_relay_stops == 0)
		g_line_stops = catch_stops(nullptr);
	if (std::exchange(g_quit_is_ours, false)) [[unlikely]] {
		struct sigaction quit {};
		quit.sa_sigaction = relay_quit;
		sigemptyset(&quit.sa_mask);
		quit.sa_flags = SA_SIGINFO | SA_RESTART;
		(void)::sigaction(SIGQUIT, &quit, nullptr);
	}
}

void close_line_for_keys() noexcept {
	g_line_open = 0;
	g_key_stop = 0;
	g_key_quit = 0;
}

void end_line_for_keys() noexcept {
	close_line_for_keys();
	if (std::exchange(g_line_stops, false) && g_relay_stops != 0)
		ignore_stops();
}

void (*recorder_behind(const struct sigaction& current) noexcept)(int) {
	return (current.sa_flags & SA_SIGINFO) != 0 && current.sa_sigaction == record_interrupt
	           ? record_signal
	           : nullptr;
}

stage_watch::stage_watch(const signal_state& signals, std::span<const pid_t> pids, int tty,
                         int (*ends_utility)(void* self), void* self) noexcept
    : _pids(pids), _tty(tty), _outer_watch(g_watch), _outer(g_stage_watch) {
	g_watch = this;
	if (_outer == 0)
		g_stage_beside = 0;
	g_stage_ends_utility = ends_utility;
	g_stage_executor = self;
	static bool filled = false;
	if (!std::exchange(filled, true)) {
		fill_the_handlers_calls();
		siginfo_t info{};  // and look's
		(void)::waitid(P_PID, 0, &info, WEXITED | WNOHANG | WNOWAIT);
		(void)::tcsetpgrp(-1, ::getpgrp());
	}
	_bit = (g_caught & caught_bit(SIGCHLD)) == 0;
	g_caught |= caught_bit(SIGCHLD);
	g_stage_watch = 1;
	// The keys come to the shell once the producers are over, and no relay is on.
	if (g_relay_stops == 0 && signals.disposition_of(SIGTSTP) == disposition::default_action)
		_stops = catch_stops(&_stop_was);
	// What ended before the watch began has sent its signal already.
	note_stage_news();
}

void stage_watch::stop() noexcept {
	if (!std::exchange(_on, false))
		return;
	g_stage_watch = _outer;
	g_watch = _outer_watch;
	if (_stops && g_relay_stops != 0) {
		g_relay_stops = 0;
		(void)::sigaction(SIGTSTP, &_stop_was, nullptr);
	}
	if (_bit)
		g_caught &= ~caught_bit(SIGCHLD);
	// The outer stage's may have come meanwhile.
	g_stage_news = _outer;
	if (_outer != 0)
		g_any_pending = 1;
}

void keyboard_relay::begin(const signal_state& signals, int tty) noexcept {
	if (_on || g_relay_holds != 0)
		return;
	_on = true;
	g_handlers_of = ::getpid();
	if (g_line_open == 0) {
		g_key_stop = 0;
		g_key_quit = 0;
	}
#if defined(__APPLE__)
	// The editor's SIGINT handler asks for the sender too, and it installs no
	// handler here.
	(void)find_sysctl();
	struct timespec now {};
	(void)::clock_gettime(CLOCK_MONOTONIC, &now);
	g_relay_since = static_cast<sig_atomic_t>(now.tv_sec);
	g_relay_tty = tty;
#else
	(void)tty;  // the kernel says there which signals are a key's
#endif
	g_relay_holds = 1;
	struct sigaction now_int {};
	if (g_relay_above != 0 && ::sigaction(SIGINT, nullptr, &now_int) == 0 &&
	    (now_int.sa_flags & SA_SIGINFO) == 0 && now_int.sa_handler == SIG_DFL) {
		struct sigaction pass {};
		pass.sa_sigaction = relay_or_die;
		sigemptyset(&pass.sa_mask);
		pass.sa_flags = SA_SIGINFO | SA_RESTART;
		_dies = ::sigaction(SIGINT, &pass, nullptr) == 0;
	}
	// One that came since the last command boundary is the job's as well.
	if (g_key_interrupt != 0)
		g_pending[SIGINT] = 0;
	// A user's trap or ignore of SIGTSTP is not the shell's ignore.
	// Caught already for a line typed at the prompt.
	if (g_relay_stops == 0 && signals.disposition_of(SIGTSTP) == disposition::default_action)
		_stops = catch_stops(&_stop_was);
	g_shells_ignores = 0;
	for (const int signo : {SIGQUIT, SIGTERM})
		if (signals.ignored_for_itself(signo))
			g_shells_ignores |= caught_bit(signo);
	// The line is over: a hook's job is not what it was typed behind.
	if (g_line_open == 0)
		return;
	if (g_stop_noted)
		g_key_stop = 1;
	else if (g_quit_noted)
		g_key_quit = 1;
#if defined(__APPLE__)
	else if (g_stop_sought && g_relay_stops != 0) {
		int queued = 0;
		g_stop_asking = 1;
		(void)::ioctl(tty, FIONREAD, &queued);
		g_stop_asking = 0;
	}
#endif
	(void)forget_stop_key();
}

void keyboard_relay::to(pid_t group) noexcept {
	if (!_on || group <= 0)
		return;
	// In this order: a signal between the two is sent by its handler, one before
	// them is found held, and neither is both.
	g_relay_to = -group;
	if (g_key_interrupt != 0) {
		g_key_interrupt = 0;
		(void)::kill(-group, SIGINT);
	}
	if (g_key_stop != 0) {
		g_key_stop = 0;
		(void)::kill(-group, SIGTSTP);
	}
	if (g_key_quit != 0) {
		g_key_quit = 0;
		(void)::kill(-group, SIGQUIT);
	}
}

void keyboard_relay::end() noexcept {
	if (!_on)
		return;
	_on = false;
	g_relay_to = 0;
	g_relay_holds = 0;
	if (std::exchange(_stops, false) && g_relay_stops != 0) {
		g_relay_stops = 0;
		(void)::sigaction(SIGTSTP, &_stop_was, nullptr);
	}
	if (_dies) {
		_dies = false;
		// Held across the change, as in fork_for_keys.
		sigset_t just_int;
		sigset_t was;
		sigemptyset(&just_int);
		sigaddset(&just_int, SIGINT);
		(void)::sigprocmask(SIG_BLOCK, &just_int, &was);
		struct sigaction dfl {};
		dfl.sa_handler = SIG_DFL;
		sigemptyset(&dfl.sa_mask);
		(void)::sigaction(SIGINT, &dfl, nullptr);
		if (g_key_interrupt != 0)
			(void)::raise(SIGINT);
		(void)::sigprocmask(SIG_SETMASK, &was, nullptr);
		return;
	}
	if (g_key_interrupt != 0) {
		g_pending[SIGINT] = 1;
		g_any_pending = 1;
	}
}

#if defined(__APPLE__)
namespace {

// WHAT THE CHILD SENDS MUST FIND THE PARENT LISTENING. A signal held gets no
// sender, so a `kill -INT $$` that came before the parent had the processor
// again read as a key, was passed on, and killed the child that sent it. The
// child waits, on a count in shared memory. In one fork of eight it is first, by
// some 50 us, so it waits in the kernel for the parent to wake it, and not for a
// length of time (#532). The parent calls the kernel only for a child that waits.
class let_go {
public:
	void prepare() noexcept {
		if (g_handlers_of != ::getpid())
			return;  // no handler of ours: nobody asks who sent it
		if (_owner != g_handlers_of) {
			// The page inherited is the parent's.
			void* const page =
				::mmap(nullptr, sizeof(shared), PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
			if (page == MAP_FAILED)
				return;
			if (_shared != nullptr)
				(void)::munmap(_shared, sizeof(shared));
			_shared = static_cast<shared*>(page);
			// Returns at once, as none is told yet. The child must find the function
			// bound (lazy_libsystem.c).
			wait_while(1);
			_owner = g_handlers_of;
			_forks = 0;
		}
		++_forks;
		_on = true;
	}
	void tell() noexcept {
		if (!std::exchange(_on, false))
			return;
		// Each side writes its own word before it reads the other's.
		_shared->told.store(_forks);
		if (_shared->waits.load() != 0) {
			_shared->waits.store(0);
			wake();
		}
	}
	void await(pid_t parent) noexcept {
		if (!std::exchange(_on, false))
			return;
		uint32_t told = 0;
		// At least this fork's number: the parent may have forked again since.
		const auto is_told = [&] {
			told = _shared->told.load();
			return static_cast<int32_t>(told - _forks) >= 0;
		};
		for (int looks = 0; looks < 1000; ++looks)
			if (is_told())
				return;
		_shared->waits.store(1);
		// A parent that is dead wakes nobody: it is looked for every millisecond.
		while (!is_told() && ::getppid() == parent)
			wait_while(told);
	}

private:
	struct shared {
		std::atomic<uint32_t> told;   // the last fork the parent is back from
		std::atomic<uint32_t> waits;  // a child does
	};
	// Not for longer than a millisecond.
	void wait_while(uint32_t told) noexcept {
#if __MAC_OS_X_VERSION_MIN_REQUIRED >= 140400
		(void)::os_sync_wait_on_address_with_timeout(
			&_shared->told, told, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_SHARED,
			OS_CLOCK_MACH_ABSOLUTE_TIME, 1'000'000);
#else
		(void)told;
		(void)::poll(nullptr, 0, 1);
#endif
	}
	void wake() noexcept {
#if __MAC_OS_X_VERSION_MIN_REQUIRED >= 140400
		(void)::os_sync_wake_by_address_all(&_shared->told, sizeof(uint32_t),
		                                    OS_SYNC_WAKE_BY_ADDRESS_SHARED);
#endif
	}
	shared* _shared = nullptr;
	uint32_t _forks = 0;
	sig_atomic_t _owner = 0;
	bool _on = false;
};
constinit let_go g_let_go;

}  // namespace
#endif

namespace {

// A child that a Ctrl-Z stops before it has done anything: it may be a while
// until it goes on, and `kill %1` must end it meanwhile. So the shell's own
// ignores and handlers go first; the child resets them all itself later on.
void stop_before_start() noexcept {
	struct sigaction dfl {};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	for (const int signo : {SIGHUP, SIGQUIT, SIGTERM, SIGUSR1, SIGUSR2}) {
		struct sigaction now {};
		if (::sigaction(signo, nullptr, &now) == 0 &&
		    ((now.sa_flags & SA_SIGINFO) != 0 || now.sa_handler != SIG_IGN ||
		     (g_shells_ignores & caught_bit(signo)) != 0))
			(void)::sigaction(signo, &dfl, nullptr);
	}
	(void)::raise(SIGTSTP);
}

} // namespace

constinit void (*g_drop_own_handlers)() noexcept = nullptr;

pid_t fork_shell() noexcept {
	work_begins();
	if (g_drop_own_handlers == nullptr) [[likely]] {
		const pid_t pid = ::fork();
		if (pid == 0) {
			g_cpu_tick_armed = 0;
			process_room::in_child();
		}
		return pid;
	}
	// Held over the fork, or one that came at once would run the handler here.
	sigset_t all;
	sigset_t was;
	sigfillset(&all);
	(void)::sigprocmask(SIG_BLOCK, &all, &was);
	const pid_t pid = ::fork();
	const int saved = errno;
	if (pid == 0) {
		g_drop_own_handlers();
		g_cpu_tick_armed = 0;
		process_room::in_child();
	}
	(void)::sigprocmask(SIG_SETMASK, &was, nullptr);
	errno = saved;
	return pid;
}

bool interrupt_key_held() noexcept { return g_key_interrupt != 0; }

pid_t fork_for_keys() noexcept {
	sigset_t keys;
	sigset_t was;
	sigemptyset(&keys);
	sigaddset(&keys, SIGINT);
	sigaddset(&keys, SIGTSTP);
	// Darwin's getpid() still answers with the parent's until fork() is through
	// in the child, whose handler would take itself for the shell's.
	sigaddset(&keys, SIGQUIT);
	const bool held = ::sigprocmask(SIG_BLOCK, &keys, &was) == 0;
#if defined(__APPLE__)
	const pid_t self = ::getpid();
	if (held)
		g_let_go.prepare();
#endif
	const pid_t pid = fork_shell();
	if (!held)
		return pid;
	if (pid == 0) {
		struct sigaction now {};
		struct sigaction dfl {};
		dfl.sa_handler = SIG_DFL;
		sigemptyset(&dfl.sa_mask);
		// An ignore is the command's to inherit.
		if (::sigaction(SIGINT, nullptr, &now) == 0 &&
		    ((now.sa_flags & SA_SIGINFO) != 0 || now.sa_handler != SIG_IGN))
			(void)::sigaction(SIGINT, &dfl, nullptr);
		// A key that came before this child: it is held for the whole job, but a
		// pipeline's first stage may be dead of it and its group gone, and then
		// nothing sent to that group finds the later ones.
		if (g_key_interrupt != 0)
			(void)::raise(SIGINT);
		if (g_relay_stops != 0 && g_relay_holds == 0) {
			ignore_stops();  // caught for the line: this child is no job of it
		} else if (g_relay_stops != 0) {
			(void)::sigaction(SIGTSTP, &dfl, nullptr);
			if (g_key_stop != 0)
				stop_before_start();
		}
	}
	const int saved = errno;
#if defined(__APPLE__)
	if (pid != 0)
		g_letting_go = 1;
	(void)::sigprocmask(SIG_SETMASK, &was, nullptr);
	g_letting_go = 0;
	if (pid != 0)
		g_let_go.tell();
	else
		g_let_go.await(self);
#else
	(void)::sigprocmask(SIG_SETMASK, &was, nullptr);
#endif
	errno = saved;
	return pid;
}

bool line_open_for_keys() noexcept { return g_line_open != 0; }

stop_ignored_for_spawn::stop_ignored_for_spawn() noexcept {
	if (g_relay_stops == 0) [[likely]]
		return;
	struct sigaction ignore {};
	ignore.sa_handler = SIG_IGN;
	sigemptyset(&ignore.sa_mask);
	_on = ::sigaction(SIGTSTP, &ignore, &_was) == 0;
}

stop_ignored_for_spawn::~stop_ignored_for_spawn() {
	if (_on)
		(void)::sigaction(SIGTSTP, &_was, nullptr);
}

void relay_ends_in_child(bool goes_on) noexcept {
	g_relay_to = 0;
	g_relay_holds = 0;
	g_key_interrupt = 0;
	g_line_stops = false;
	close_line_for_keys();
	g_relay_above = goes_on ? ::getppid() : 0;
	(void)forget_stop_key();
	if (std::exchange(g_relay_stops, 0) != 0 && goes_on)
		ignore_stops();
}

void pass_missed_interrupt(const pid_t* children, size_t count) noexcept {
	if (g_key_interrupt == 0) [[likely]]
		return;
	g_key_interrupt = 0;
	for (size_t i = 0; i < count; ++i)
		if (children[i] > 0)
			(void)::kill(children[i], SIGINT);
}

// --- spawn_signal_window (#434) ----------------------------------------------

namespace {

// What the recorder writes. Lock-free atomics, which a handler may touch; the
// slot index is taken with one fetch_add, so a recorder interrupted by another
// (SA_NODEFER, nothing blocked) only finds the next slot taken. A delivery
// past the ring still marks `g_window_arrived`, and close() then treats that
// signal as an outsider's: the trap runs, as it did before the window existed.
constexpr int kWindowRing = 16;
struct window_record {
	std::atomic<int> signo{0};
	std::atomic<int> pid{0};
	std::atomic<int> code{0};
	std::atomic<int> below{0};  // child_above(pid), when it was delivered
};
window_record g_window_ring[kWindowRing];
std::atomic<int> g_window_used{0};
std::atomic<uint64_t> g_window_arrived{0};
static_assert(std::atomic<int>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free,
              "the window's recorder needs lock-free atomics");
// Main-thread only: whether a window is open (spawn_signal_window's nesting).
bool g_window_active = false;

// This process, as the window that is open found it.
pid_t g_window_self = 0;

// WHICH CHILD OF THIS SHELL A SENDER IS BELOW, asked in the handler (#450):
// the delivery is the closest the shell ever gets to the kill, and a sender
// may be gone a moment later (`/bin/kill`, `pkill`). Walks its parents up to
// this process and answers the last before it.
constexpr int kSenderGone = -1;     // no such process any more
constexpr int kSenderElsewhere = 0;  // not below this shell, or unasked
int child_above(pid_t sender) noexcept {
	pid_t at = sender;
	// Deep enough for any real chain, and an end to a loop the kernel's answers
	// could form while processes come and go.
	for (int depth = 0; at != g_window_self && depth < 64; ++depth) {
		const pid_t up = parent_of(at);
		if (up < 0)
			return kSenderGone;
		if (up == g_window_self)
			return at;
		if (up <= 1)
			break;
		at = up;
	}
	return kSenderElsewhere;
}

extern "C" void record_in_window(int signo, siginfo_t* info, void*) {
	if (signo <= 0 || signo >= 64)
		return;
	const int saved_errno = errno;
	g_window_arrived.fetch_or(uint64_t{1} << signo, std::memory_order_relaxed);
	if (signo == SIGINT && from_the_keyboard(info))
		g_key_interrupt = 1;  // pass_missed_interrupt
	const int at = g_window_used.fetch_add(1, std::memory_order_relaxed);
	if (at < kWindowRing) {
		window_record& r = g_window_ring[at];
		const pid_t sender = info != nullptr ? info->si_pid : 0;
		const int code = info != nullptr ? info->si_code : 0;
		r.pid.store(sender, std::memory_order_relaxed);
		r.code.store(code, std::memory_order_relaxed);
		const bool named = signo != SIGCHLD && sender > 0 && names_a_sender(sender, code);
		const int below = named ? child_above(sender) : kSenderElsewhere;
		r.below.store(below, std::memory_order_relaxed);
		// A hang-up from outside ends the wait for the command now (#460), and
		// so does one with no sender, as a closed terminal's may be; close()
		// hands the signal on.
		if (signo == SIGHUP && (named ? below <= 0 : sender == 0) && g_catches_hangup != 0)
			g_hung_up = 1;
		// Last, so a reader that sees the signal sees its sender too.
		r.signo.store(signo, std::memory_order_release);
	}
	errno = saved_errno;
}

// The default action of `signo` in the subshell: true when it ends the
// process. The stop signals never get here (needs_a_subshell).
bool default_kills(int signo) noexcept {
	switch (signo) {
		case SIGCHLD:
		case SIGURG:
		case SIGWINCH:
		case SIGCONT:
		case SIGTSTP:
		case SIGTTIN:
		case SIGTTOU:
#ifdef SIGINFO
		case SIGINFO:
#endif
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || \
    defined(__DragonFly__)
		case SIGIO:  // the BSDs discard it; Linux's default action kills
#endif
			return false;
		default:
			return true;
	}
}

bool among(pid_t pid, const pid_t* children, size_t count) noexcept {
	for (size_t i = 0; i < count; ++i)
		if (children[i] > 0 && children[i] == pid)
			return true;
	return false;
}

// Whose a recorded signal is.
enum class sender_kind : uint8_t { command, outsider, gone, unknown };

sender_kind whose(const window_record& r, int signo, const pid_t* children, size_t count) noexcept {
	const auto sender = static_cast<pid_t>(r.pid.load(std::memory_order_relaxed));
	// Always the shell's: the subshell's own exit sent it one, which the
	// command's stands for, and one the command sent cannot be told from it.
	if (signo == SIGCHLD)
		return sender_kind::outsider;
	if (!names_a_sender(sender, r.code.load(std::memory_order_relaxed)))
		return sender_kind::unknown;
	const int below = r.below.load(std::memory_order_relaxed);
	if (among(sender, children, count) || among(below, children, count))
		return sender_kind::command;
	return below == kSenderGone ? sender_kind::gone : sender_kind::outsider;
}

} // namespace

long signals_children_heard() noexcept {
	struct rusage all {};
	return ::getrusage(RUSAGE_CHILDREN, &all) == 0 ? all.ru_nsignals : 0;
}

// Called from the recorder: async-signal-safe, and no libSystem function that
// lazy_libsystem.c has not filled by then.
pid_t parent_of(pid_t pid) noexcept {
	if (pid <= 0)
		return -1;
#if defined(__APPLE__)
	struct kinfo_proc info;  // not cleared: that is a call to memset
	return process_of(pid, info) ? info.kp_eproc.e_ppid : -1;
#else
	// /proc/<pid>/stat: "pid (comm) state ppid ...", comm may hold anything.
	char name[32] = "/proc/";
	char digits[12];
	int n = 0;
	for (pid_t rest = pid; rest > 0; rest /= 10)
		digits[n++] = static_cast<char>('0' + rest % 10);
	char* to = name + 6;
	while (n > 0)
		*to++ = digits[--n];
	for (const char* tail = "/stat"; (*to = *tail) != '\0'; ++to, ++tail) {
	}
	const int fd = ::open(name, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	char buffer[512];
	const ssize_t got = ::read(fd, buffer, sizeof buffer - 1);
	::close(fd);
	if (got <= 0)
		return -1;
	const std::string_view text{buffer, static_cast<size_t>(got)};
	const size_t close_paren = text.rfind(')');
	if (close_paren == std::string_view::npos || close_paren + 4 >= text.size())
		return -1;
	const digit_run ppid = scan_digits(text.substr(close_paren + 4), 10, INT32_MAX);
	return ppid.consumed == 0 ? -1 : static_cast<pid_t>(ppid.value);
#endif
}

bool signal_window_open() noexcept { return g_window_active; }

spawn_signal_window::spawn_signal_window(uint64_t caught) noexcept {
	caught &= ~signal_state::kNeedsASubshell;
	if (caught == 0 || g_window_active)
		return;
	g_window_active = true;
	_caught = caught;
	if ((caught >> SIGINT) & 1)
		_heard = signals_children_heard();
	g_window_self = ::getpid();
#if defined(__APPLE__)
	(void)find_sysctl();
#endif
	for (window_record& r : g_window_ring)
		r.signo.store(0, std::memory_order_relaxed);
	g_window_used.store(0, std::memory_order_relaxed);
	g_window_arrived.store(0, std::memory_order_relaxed);
#if defined(__APPLE__)
	// The order of sending, which the ring cannot tell once two signals were
	// pending together (#442). Registered before the recorder, so no signal
	// recorded is missing from it.
	if ((caught & (caught - 1)) != 0) {
		_order = ::kqueue();
		if (_order >= 0) {
			struct kevent64_s changes[64];
			int n = 0;
			for (int signo = 1; signo < 64; ++signo)
				if ((caught >> signo) & 1)
					EV_SET64(&changes[n++], static_cast<uint64_t>(signo), EVFILT_SIGNAL, EV_ADD, 0,
					         0, 0, 0, 0);
			if (::kevent64(_order, changes, n, nullptr, 0, 0, nullptr) != 0) {
				::close(_order);
				_order = -1;
			}
		}
	}
#endif
	struct sigaction recorder{};
	recorder.sa_sigaction = record_in_window;
	// SA_RESTART, but for a hang-up: the waits in the window go on, and read
	// EINTR where they do not. Nothing blocked while one is recorded: on Darwin a signal that
	// arrives held gets no sender (#442).
	sigemptyset(&recorder.sa_mask);
	for (int signo = 1; signo < 64; ++signo)
		if ((caught >> signo) & 1) {
			recorder.sa_flags = SA_SIGINFO | SA_NODEFER | (signo == SIGHUP ? 0 : SA_RESTART);
			(void)::sigaction(signo, &recorder, &_saved[signo]);
		}
}

// Left without close() - a launch that failed: every signal that arrived is
// re-delivered, as an outsider's would be.
spawn_signal_window::~spawn_signal_window() {
	if (_order >= 0)
		::close(_order);
	if (_caught == 0)
		return;
	for (int signo = 1; signo < 64; ++signo)
		if ((_caught >> signo) & 1)
			(void)::sigaction(signo, &_saved[signo], nullptr);
	_caught = 0;
	g_window_active = false;
	const uint64_t arrived = g_window_arrived.load(std::memory_order_relaxed);
	for (int signo = 1; signo < 64; ++signo)
		if ((arrived >> signo) & 1)
			(void)::raise(signo);
}

int spawn_signal_window::close(const pid_t* children, size_t count, const signal_state& table,
                               uint64_t died_of) noexcept {
	if (_caught == 0)
		return 0;
	for (int signo = 1; signo < 64; ++signo)
		if ((_caught >> signo) & 1)
			(void)::sigaction(signo, &_saved[signo], nullptr);
	// Every recorder call on this thread is over: the dispositions are back.
	// And a key's SIGINT has reached the command, or is pending below: the next
	// command must not be sent it.
	g_key_interrupt = 0;
	const int used = g_window_used.load(std::memory_order_acquire);
	// Two passes: who sent each, then the unknown ones are the command's when
	// anything in this window was (#442).
	sender_kind kinds[kWindowRing];
	bool any_command = false;
	int recorded = 0;
	for (; recorded < used && recorded < kWindowRing; ++recorded) {
		const window_record& r = g_window_ring[recorded];
		// Written last by the recorder: 0 is a slot taken and not yet filled.
		const int signo = r.signo.load(std::memory_order_acquire);
		if (signo <= 0)
			break;
		kinds[recorded] = whose(r, signo, children, count);
		if (kinds[recorded] == sender_kind::command)
			any_command = true;
	}
	uint64_t outside = 0;
	for (int i = 0; i < recorded; ++i) {
		const int signo = g_window_ring[i].signo.load(std::memory_order_relaxed);
		const bool nobody = !any_command &&
		                    (kinds[i] == sender_kind::unknown || kinds[i] == sender_kind::gone);
		if (kinds[i] != sender_kind::outsider)
			end_body(signo, table);
		// Nobody can say whose it was: both get it (#463). A SIGINT or a SIGHUP
		// is one the shell acts on. Where a child's exit wrote the sender over, a
		// command that heard none was not in the group a terminal signals, and
		// it was the command's own.
		const bool written_over =
			kinds[i] == sender_kind::unknown &&
			g_window_ring[i].pid.load(std::memory_order_relaxed) != 0;
		if (kinds[i] == sender_kind::outsider ||
		    (nobody && ((signo != SIGINT && signo != SIGHUP) || !written_over || signals_children_heard() != _heard)))
			outside |= uint64_t{1} << signo;
	}
	// A signal that also killed the command went to the process group (#445):
	// the subshell got its copy and the shell its own, whoever sent it.
	const uint64_t group = died_of & g_window_arrived.load(std::memory_order_relaxed);
	for (int signo = 1; group != 0 && signo < 64; ++signo)
		if ((group >> signo) & 1) {
			outside |= uint64_t{1} << signo;
			end_body(signo, table);
		}
	_caught = 0;
	g_window_active = false;
	int ends = _ends;
#if defined(__APPLE__)
	// The subshell died of the first one sent: the kqueue's order, which is
	// the order the kernel saw them in.
	if (_order >= 0 && (_command_kills & (_command_kills - 1)) != 0) {
		struct kevent64_s events[64];
		const struct timespec now{0, 0};
		const int got = ::kevent64(_order, nullptr, 0, events, 64, 0, &now);
		for (int i = 0; i < got; ++i) {
			const auto signo = static_cast<int>(events[i].ident);
			if (signo > 0 && signo < 64 && ((_command_kills >> signo) & 1)) {
				ends = signo;
				break;
			}
		}
	}
	if (_order >= 0) {
		::close(_order);
		_order = -1;
	}
#endif
	// Past the ring, or a slot taken and never written: whatever arrived is
	// treated as an outsider's, and the trap runs as it did before #434.
	if (used > recorded)
		outside |= g_window_arrived.load(std::memory_order_relaxed);
	for (int signo = 1; signo < 64; ++signo)
		if ((outside >> signo) & 1)
			(void)::raise(signo);
	return ends;
}

// The subshell got `signo`: what its default action, or an ignore it kept,
// makes of that.
void spawn_signal_window::end_body(int signo, const signal_state& table) noexcept {
	if (!default_kills(signo) || table.disposition_of(signo) == disposition::ignore)
		return;
	_command_kills |= uint64_t{1} << signo;
	if (_ends == 0)
		_ends = signo;
}

void await_sigchld() noexcept {
	const auto arrived = [] {
		return g_pending[SIGCHLD] != 0 ||
		       (g_window_active &&
		        ((g_window_arrived.load(std::memory_order_relaxed) >> SIGCHLD) & 1) != 0);
	};
	// The signal interrupts the poll; one between the test and the poll costs
	// the millisecond.
	for (int tries = 0; tries < 50; ++tries) {
		if (arrived())
			return;
		(void)::poll(nullptr, 0, 1);
	}
	if (!arrived()) {
		g_pending[SIGCHLD] = 1;
		g_any_pending = 1;
	}
}

} // namespace lesh::runtime
