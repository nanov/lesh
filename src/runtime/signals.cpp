#include "runtime/signals.h"

#include "substrate/numeric.h"
#include "leshtl/decimal.h"

#include <cctype>
#include <csignal>
#include <pthread.h>
#include <unistd.h>
#include <cstdlib>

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
volatile sig_atomic_t g_pipe_owned = 0;
volatile sig_atomic_t g_pipe_caught = 0;

void forget_pending_signals() noexcept {
	for (int signo = 0; signo < kMaxSignal; ++signo)
		g_pending[signo] = 0;
	g_any_pending = 0;
	g_pipe_owned = 0;
	g_pipe_caught = 0;
}

void die_of_sigpipe() noexcept {
	// Inside the handler SIGPIPE is blocked, so the raise stays pending and is
	// delivered - now with SIG_DFL - the moment the handler returns; from
	// ordinary code the unblock makes it immediate. Both calls are on POSIX's
	// async-signal-safe list. The `_exit` is unreachable unless the kernel
	// refused all of it, and then it is still the status a parent would read.
	struct sigaction dfl {};
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	(void)::sigaction(SIGPIPE, &dfl, nullptr);
	sigset_t pipe_only;
	sigemptyset(&pipe_only);
	sigaddset(&pipe_only, SIGPIPE);
	(void)::raise(SIGPIPE);
	(void)::pthread_sigmask(SIG_UNBLOCK, &pipe_only, nullptr);
	::_exit(128 + SIGPIPE);
}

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
	}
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
	if (signo > 0 && signo < kMaxSignal)
		if (const char* lower = sys_signame[signo]) {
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

signal_state::signal_state() {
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
	return signal_number(name);
}

std::string_view signal_state::trap_condition_name(int signo) const {
	if (signo == kZerrTrap)
		return _err_spelling ? "ERR" : "ZERR";
	return signal_name(signo);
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
		effective = signo == SIGINT ? disposition::handler : disposition::ignore;

	struct sigaction sa{};
	switch (effective) {
		case disposition::default_action:
			sa.sa_handler = signo == SIGPIPE ? catch_broken_pipe : SIG_DFL;
			break;
		case disposition::ignore:         sa.sa_handler = SIG_IGN; break;
		case disposition::handler:        sa.sa_handler = record_signal; break;
	}
	sigemptyset(&sa.sa_mask);
	// SA_RESTART so a signal with a handler does not turn every blocking read
	// into EINTR that callers would have to retry by hand - except while `wait`
	// blocks, which a trapped signal must interrupt (set_restart).
	sa.sa_flags = _restart_off && effective == disposition::handler ? 0 : SA_RESTART;
	sigaction(signo, &sa, nullptr);
}

bool signal_state::interactive_default(int signo) const {
	if (!_interactive_defaults)
		return false;
	// The three POSIX names and nothing else. SIGHUP does terminate an interactive
	// shell and SIGURG is discarded whatever the mode, which is why sighup5/6-p.tst
	// and sigurg5/6-p.tst were already 180/180 and are the canaries for over-reach.
	return signo == SIGINT || signo == SIGQUIT || signo == SIGTERM;
}

void signal_state::set_interactive_defaults(bool on) {
	if (_interactive_defaults == on)
		return;  // nothing installed, so nothing to undo
	_interactive_defaults = on;
	for (const int signo : {SIGINT, SIGQUIT, SIGTERM}) {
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

void signal_state::set_interactive(bool v) {
	_interactive = v;
	set_interactive_defaults(v);
}

void signal_state::drop_interactive_defaults() { set_interactive_defaults(false); }

void signal_state::restore_interactive_defaults() { set_interactive_defaults(_interactive); }

bool signal_state::interrupts_command(int signo) const {
	// A trap WINS: the disposition has to still be the default action for the
	// interactive default to be what answers the signal. The suite's `command ->
	// command` cases assert exactly that, and they passed before this rule existed.
	return signo == SIGINT && _entries[signo].how == disposition::default_action &&
	       interactive_default(signo);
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
	return _entries[signo].ignored_on_entry && !_interactive;
}

void signal_state::set_trap(int signo, std::string_view command) {
	if (signo < 0 || signo >= kTrapConditions || cannot_be_trapped(signo))
		return;
	_entries[signo].how = disposition::handler;
	_entries[signo].command.assign(command);
	_entries[signo].function = false;
	_entries[signo].level = 0;
	if (!_table_only)
		install(signo);
}

void signal_state::set_function_trap(int signo) {
	if (signo < 0 || signo >= kTrapConditions || cannot_be_trapped(signo))
		return;
	_entries[signo].how = disposition::handler;
	_entries[signo].command.clear();
	_entries[signo].function = true;
	_entries[signo].level = 0;
	if (!_table_only)
		install(signo);
}

bool signal_state::any_signal_handler() const {
	for (int signo = 1; signo < kMaxSignal; ++signo)
		if (_entries[signo].how == disposition::handler)
			return true;
	return false;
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
	// `trap '' SIG` asks for the state such a signal is already in, so refusing it
	// changes no behaviour - only what `trap` lists afterwards, which is the point:
	// the listing must not name a disposition this shell set, because it did not.
	if (signo < 0 || signo >= kTrapConditions || cannot_be_trapped(signo))
		return;
	_entries[signo].how = disposition::ignore;
	_entries[signo].command.clear();
	_entries[signo].function = false;
	_entries[signo].level = 0;
	if (!_table_only)
		install(signo);
}

void signal_state::reset(int signo) {
	// The half of the rule that KILLS a shell when it is missing: `trap - INT` in a
	// script whose parent ignored SIGINT restored the default action, so the next
	// `kill -s INT $$` - or a keyboard interrupt aimed at the parent's whole
	// process group - terminated a shell POSIX says must survive.
	if (signo < 0 || signo >= kTrapConditions || cannot_be_trapped(signo))
		return;
	_entries[signo].how = disposition::default_action;
	_entries[signo].command.clear();
	_entries[signo].function = false;
	_entries[signo].level = 0;
	if (!_table_only)
		install(signo);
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

bool signal_state::pending(int signo) const {
	return signo > 0 && signo < kMaxSignal && g_pending[signo] != 0;
}

void signal_state::note_pending(int signo) {
	if (signo > 0 && signo < kMaxSignal) {
		g_pending[signo] = 1;
		g_any_pending = 1;
	}
}

void signal_state::discard_pending(int signo) {
	if (signo > 0 && signo < kMaxSignal)
		g_pending[signo] = 0;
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
		found = i;
	}
	if (found == 0)
		return false;
	signo = found;
	return true;
}

void signal_state::reset_for_subshell() {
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
	// A signal ignored on entry needs nothing here and gets nothing: set_trap can
	// never have made it a handler, so the loop below cannot reach it, and the
	// kernel disposition it arrived with is still SIG_IGN. That is also how a CHILD
	// shell learns the same fact - SIG_IGN survives execve, so the child's own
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
	}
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
	// reset_for_subshell's SIGPIPE rule (#233).
	if (_entries[SIGPIPE].how == disposition::default_action &&
	    !_entries[SIGPIPE].inherited_ignore_stands)
		install(SIGPIPE);
	g_any_pending = 0;
	for (int i = 0; i < kMaxSignal; ++i)
		g_pending[i] = 0;
	g_pipe_owned = 0;
	g_pipe_caught = 0;
}

void signal_state::reset_handlers_in_table() noexcept {
	// The same entries reset_for_subshell reverts - EXIT through the last
	// signal, ZERR left alone - and nothing it does to the process.
	for (int i = 0; i < kMaxSignal; ++i)
		if (_entries[i].how == disposition::handler)
			_entries[i].how = disposition::default_action;
}

void signal_state::restore(saved_table& saved) noexcept {
	for (int i = 0; i < kTrapConditions; ++i)
		_entries[i] = std::move(saved._entries[i]);
	saved._entries.clear();
}

void signal_state::ignore_interrupts_for_async() {
	set_ignore(SIGINT);
	set_ignore(SIGQUIT);
}

} // namespace lesh::runtime
