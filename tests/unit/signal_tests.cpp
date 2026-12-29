#include "runtime/signals.h"

#include "interactive_signal_guard.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <poll.h>
#include <string>
#include <sys/wait.h>
#include <termios.h>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif
#include <unistd.h>

using namespace lesh::runtime;
using lesh::testing::interactive_disposition_guard;
using lesh::testing::saved_disposition;


TEST(Signals, NamesResolveWithAndWithoutPrefix) {
	EXPECT_EQ(signal_state::signal_number("INT"), SIGINT);
	EXPECT_EQ(signal_state::signal_number("SIGINT"), SIGINT);
	EXPECT_EQ(signal_state::signal_number("TERM"), SIGTERM);
	EXPECT_EQ(signal_state::signal_number("EXIT"), kExitTrap);
}

TEST(Signals, NumbersAreAccepted) {
	// `trap - 2` is legal, so a bare number must resolve.
	EXPECT_EQ(signal_state::signal_number("2"), 2);
	EXPECT_EQ(signal_state::signal_number("0"), kExitTrap);
}

TEST(Signals, ANumberPastTheCeilingIsRefusedRatherThanOverflowed) {
	// ISSUE #62. The accumulator was an unbounded `int`, so
	// `trap - 99999999999999999999` overflowed it - undefined behaviour, and an
	// abort under the debug preset's UBSan - on the way to an answer the ceiling
	// below already had. kMaxSignal bounds the whole valid set and the accumulator
	// only grows, so a number that has passed the ceiling can never come back under
	// it and the loop can stop there.
	EXPECT_EQ(signal_state::signal_number("99999999999999999999"), -1);
	EXPECT_EQ(signal_state::signal_number("9223372036854775808"), -1);
	EXPECT_EQ(signal_state::signal_number(std::to_string(kMaxSignal)), -1);

	// THE WRAP WAS NOT MERELY UNDEFINED, it landed on real signals. 2^32 wraps an
	// int to 0, which is kExitTrap, so `trap - 4294967296` used to CLEAR THE EXIT
	// TRAP; 2^32 + 2 wraps to SIGINT. A saturating answer would have had the same
	// defect in a tidier form - clamping to the ceiling names whatever signal sits
	// there - which is why this site refuses instead of clamping.
	EXPECT_EQ(signal_state::signal_number("4294967296"), -1)
		<< "wrapping an int landed on the EXIT condition";
	EXPECT_EQ(signal_state::signal_number("4294967298"), -1)
		<< "wrapping an int landed on SIGINT";

	// The ceiling is the only thing that moved: every number below it still
	// resolves, leading zeros included.
	EXPECT_EQ(signal_state::signal_number(std::to_string(kMaxSignal - 1)), kMaxSignal - 1);
	EXPECT_EQ(signal_state::signal_number("0000000002"), 2);
	EXPECT_EQ(signal_state::signal_number("00"), kExitTrap);
}

TEST(Signals, UnknownNamesAreRejectedRatherThanGuessed) {
	EXPECT_EQ(signal_state::signal_number("NOSUCH"), -1);
	EXPECT_EQ(signal_state::signal_number(""), -1);
	EXPECT_EQ(signal_state::signal_number("12x"), -1);
}

TEST(Signals, EverySignalThePlatformHasIsReachable) {
	// ISSUE #38. The table was a hand-typed array of 20 names and everything
	// outside it was unreachable, not merely unnamed: `kill -s URG` and
	// `trap '' URG` both said "bad signal", which cost 336 assertions in
	// sigurg1/2-p.tst. This asserts the property, not a list - a name is required
	// for every number the platform can actually deliver, so a longer hand-typed
	// list cannot pass it by accident.
	for (int signo = 1; signo < kMaxSignal; ++signo) {
#if defined(SIGRTMIN)
		// glibc reserves a few numbers below SIGRTMIN for its own threading use and
		// gives them no name at all; nothing can send them, so nothing needs one.
		if (signo >= 32 && signo < SIGRTMIN)
			continue;
#endif
		const std::string_view name = signal_state::signal_name(signo);
		ASSERT_FALSE(name.empty()) << "signal " << signo << " has no name";
		EXPECT_EQ(signal_state::signal_number(name), signo)
			<< "the name of signal " << signo << " does not resolve back to it";
	}
}

TEST(Signals, TheNamesIssue38WasAboutResolve) {
	// The exact names dash lists and lesh did not. SIGURG is the one the ticket is
	// named for; the rest were missing the same way and for the same reason.
	EXPECT_EQ(signal_state::signal_number("URG"), SIGURG);
	EXPECT_EQ(signal_state::signal_number("SIGURG"), SIGURG);
	EXPECT_EQ(signal_state::signal_number("BUS"), SIGBUS);
	EXPECT_EQ(signal_state::signal_number("SYS"), SIGSYS);
	EXPECT_EQ(signal_state::signal_number("XCPU"), SIGXCPU);
	EXPECT_EQ(signal_state::signal_number("XFSZ"), SIGXFSZ);
	EXPECT_EQ(signal_state::signal_number("VTALRM"), SIGVTALRM);
	EXPECT_EQ(signal_state::signal_number("PROF"), SIGPROF);
	EXPECT_EQ(signal_state::signal_number("WINCH"), SIGWINCH);
	EXPECT_EQ(signal_state::signal_number("IO"), SIGIO);
}

TEST(Signals, TheStopSignalsAreNamedEvenThoughJobControlIsNot) {
	// ADR-0001 puts job control out of scope and tools/conformance.py excludes the
	// files that test it. NAMING these is still required: `kill -l` must list them
	// and `trap` must accept them, and kill3-p.tst sends STOP to the shell and
	// expects the kernel's default action, no job control involved.
	EXPECT_EQ(signal_state::signal_number("STOP"), SIGSTOP);
	EXPECT_EQ(signal_state::signal_number("TSTP"), SIGTSTP);
	EXPECT_EQ(signal_state::signal_number("TTIN"), SIGTTIN);
	EXPECT_EQ(signal_state::signal_number("TTOU"), SIGTTOU);
	EXPECT_EQ(signal_state::signal_name(SIGSTOP), "STOP");
}

TEST(Signals, RealTimeSignalsExistOnlyWhereThePlatformHasThem) {
	// signal.sh probes `trap : RTMAX RTMIN` and SKIPS its real-time cases when the
	// shell rejects them, so "unknown" has to stay a real answer. Answering yes on
	// macOS would convert those skips into wrong passes.
#if defined(SIGRTMIN) && defined(SIGRTMAX)
	EXPECT_EQ(signal_state::signal_number("RTMIN"), SIGRTMIN);
	EXPECT_EQ(signal_state::signal_number("RTMAX"), SIGRTMAX);
	EXPECT_LT(SIGRTMAX, kMaxSignal) << "the pending array must cover RTMAX";
#else
	EXPECT_EQ(signal_state::signal_number("RTMIN"), -1);
	EXPECT_EQ(signal_state::signal_number("RTMAX"), -1);
#endif
}

TEST(Signals, AliasesResolveButAreNotThePrintedName) {
	// SIGABRT and SIGIOT are one number on every platform that has both. `kill -l`
	// has to name it once, and POSIX spells it ABRT.
	EXPECT_EQ(signal_state::signal_name(SIGABRT), "ABRT");
#ifdef SIGIOT
	EXPECT_EQ(signal_state::signal_number("IOT"), SIGIOT);
#endif
#ifdef SIGCLD
	EXPECT_EQ(signal_state::signal_number("CLD"), SIGCHLD);
#endif
}

TEST(Signals, ZeroIsTheExitConditionAndNotASignal) {
	// `trap` must be able to print it, so signal_name(0) has to answer - but it is
	// a condition, not something `kill` can send, which is why `kill -l` starts at
	// 1 and prints a bare `0` for the null signal instead of this name.
	EXPECT_EQ(signal_state::signal_name(kExitTrap), "EXIT");
}

TEST(Signals, PendingCoversTheWholeSignalRange) {
	// kMaxSignal sizes g_pending, which the handler writes. If the ceiling were
	// below the platform's highest signal, a trap on that signal would install a
	// handler that then dropped every delivery on the floor - which is what the
	// literal 32 did to SIGRTMIN..SIGRTMAX on glibc.
	signal_state s;
	int signo = 0;
	s.note_pending(kMaxSignal - 1);
	ASSERT_TRUE(s.take_pending(signo));
	EXPECT_EQ(signo, kMaxSignal - 1);
	EXPECT_FALSE(s.any_pending());
}

TEST(Signals, DispositionsRoundTrip) {
	const saved_disposition guard{SIGUSR1};
	signal_state s;
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::default_action);

	s.set_trap(SIGUSR1, "echo hi");
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::handler);
	EXPECT_EQ(s.trap_command(SIGUSR1), "echo hi");

	s.set_ignore(SIGUSR1);
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::ignore);

	s.reset(SIGUSR1);
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::default_action);
}

TEST(Signals, SubshellResetsHandlersButKeepsIgnores) {
	// POSIX's asymmetry, and the thing several conformance cases test: a subshell
	// resets traps to default EXCEPT those set to ignore, so `trap '' INT`
	// protects a whole subtree while a handler belongs to the shell that set it.
	const saved_disposition usr1{SIGUSR1};
	const saved_disposition usr2{SIGUSR2};
	signal_state s;
	s.set_trap(SIGUSR1, "echo handler");
	s.set_ignore(SIGUSR2);

	s.reset_for_subshell();

	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::default_action)
		<< "a handler must not survive into a subshell";
	EXPECT_EQ(s.disposition_of(SIGUSR2), disposition::ignore)
		<< "an ignore must survive";
}

TEST(Signals, PendingIsEmptyUntilSomethingArrives) {
	signal_state s;
	int signo = 0;
	EXPECT_FALSE(s.any_pending());
	EXPECT_FALSE(s.take_pending(signo));
}

TEST(Signals, PendingIsConsumedOnce) {
	signal_state s;
	// What the handler does: the slot, then the summary flag (#327).
	s.note_pending(SIGUSR1);

	EXPECT_TRUE(s.any_pending());
	int signo = 0;
	ASSERT_TRUE(s.take_pending(signo));
	EXPECT_EQ(signo, SIGUSR1);

	EXPECT_FALSE(s.take_pending(signo)) << "taking must clear the flag";
	EXPECT_FALSE(s.any_pending());
}

TEST(Signals, ASignalArrivingDuringADrainIsNotLost) {
	// #327: the per-command check is one summary flag, cleared by take_pending.
	// A REAL delivery between two takes - the handler, not a simulation of it -
	// has to leave both its slot and the flag set, or the trap would wait for
	// some unrelated signal to be noticed.
	const saved_disposition usr1{SIGUSR1};
	const saved_disposition usr2{SIGUSR2};
	signal_state s;
	s.set_trap(SIGUSR1, "echo one");
	s.set_trap(SIGUSR2, "echo two");

	ASSERT_EQ(::raise(SIGUSR1), 0);
	ASSERT_TRUE(s.any_pending());
	int signo = 0;
	ASSERT_TRUE(s.take_pending(signo));
	EXPECT_EQ(signo, SIGUSR1);
	EXPECT_FALSE(s.any_pending()) << "the only pending signal was taken";

	// Mid-drain: the executor is about to ask take_pending again.
	ASSERT_EQ(::raise(SIGUSR2), 0);
	EXPECT_TRUE(s.any_pending()) << "a delivery during the drain set no flag";
	ASSERT_TRUE(s.take_pending(signo));
	EXPECT_EQ(signo, SIGUSR2);
	EXPECT_FALSE(s.take_pending(signo));
	EXPECT_FALSE(s.any_pending());
}

TEST(Signals, TwoPendingSignalsKeepTheFlagUntilBothAreTaken) {
	signal_state s;
	s.note_pending(SIGUSR1);
	s.note_pending(SIGUSR2);
	int signo = 0;
	ASSERT_TRUE(s.take_pending(signo));
	EXPECT_TRUE(s.any_pending()) << "one is still pending";
	ASSERT_TRUE(s.take_pending(signo));
	EXPECT_FALSE(s.any_pending());
	EXPECT_FALSE(s.take_pending(signo));
}

TEST(Signals, ASlotClearedBehindTheFlagsBackIsHarmless) {
	// run_extension clears g_pending[SIGPIPE] directly and leaves the summary:
	// the next take answers false and clears it.
	signal_state s;
	s.note_pending(SIGPIPE);
	g_pending[SIGPIPE] = 0;
	int signo = 0;
	EXPECT_FALSE(s.take_pending(signo));
	EXPECT_FALSE(s.any_pending());
}

// #527: the kernel may let a child be reaped before it sends its SIGCHLD. Here the
// signal always comes 10 ms after the reap.
TEST(Signals, ANewChldTrapDoesNotHearOfAHostsChildReapedBeforeItsSignal) {
	const saved_disposition guard{SIGCHLD};
	static int left;
	for (const bool function : {false, true}) {
		signal_state s;
		left = 2;
		reap_host_child = +[]() noexcept {
			if (left-- == 0)
				return false;
			// It outlives the test's look, so the one it sends is the only SIGCHLD.
			const pid_t child = ::fork();
			if (child == 0) {
				const pid_t shell = ::getppid();
				(void)::poll(nullptr, 0, 10);
				(void)::kill(shell, SIGCHLD);
				(void)::poll(nullptr, 0, 500);
				::_exit(0);
			}
			return child > 0;
		};
		if (function)
			s.set_function_trap(SIGCHLD);
		else
			s.set_trap(SIGCHLD, "echo heard");
		EXPECT_EQ(left, -1);
		EXPECT_EQ(reap_host_child, nullptr);
		(void)::poll(nullptr, 0, 30);
		EXPECT_FALSE(s.pending(SIGCHLD));
		// One that comes afterwards is heard.
		ASSERT_EQ(::raise(SIGCHLD), 0);
		EXPECT_TRUE(s.pending(SIGCHLD));
		s.discard_pending(SIGCHLD);
		while (::waitpid(-1, nullptr, 0) > 0) {}
		s.discard_pending(SIGCHLD);
	}
}

TEST(Signals, ASignalIgnoredOnEntryCannotBeTrappedOrReset) {
	// ISSUE #37, POSIX XCU 2.11. This single rule is the whole difference between
	// sigint1-p.tst at 177/180 and sigint2-p.tst at 74/180: the sig*2 files are the
	// sig*1 files with the signal already ignored when the shell was invoked, and
	// all 180 of their cases require the shell to survive it.
	const saved_disposition guard{SIGUSR1};
	guard.ignore();
	signal_state s;  // its constructor is what reads "how the process started"
	s.set_entry_ignores_stay(true);  // the sh and bash presets

	ASSERT_TRUE(s.cannot_be_trapped(SIGUSR1));

	s.set_trap(SIGUSR1, "echo handler");
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::default_action);
	EXPECT_EQ(s.trap_command(SIGUSR1), "echo handler") << "what dash lists";

	s.set_ignore(SIGUSR1);
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::default_action);
	EXPECT_TRUE(s.refused_ignore(SIGUSR1));

	s.reset(SIGUSR1);
	EXPECT_EQ(s.trap_command(SIGUSR1), "");
	EXPECT_FALSE(s.refused_ignore(SIGUSR1));
	// The assertion that actually matters. The kernel disposition is what a CHILD
	// shell inherits across fork and execve, and it is how that child discovers the
	// same fact about itself - so if reset() had reached sigaction here, every
	// `target=child` and `target=exec` case in the sig*2 files would still fail.
	EXPECT_EQ(guard.installed(), reinterpret_cast<void*>(SIG_IGN));
}

TEST(Signals, InZshATrapReplacesAnIgnoreGivenOnEntry) {
	// #495. The default is the lesh preset's rule, which is zsh's.
	const saved_disposition guard{SIGUSR1};
	guard.ignore();
	signal_state s;

	EXPECT_FALSE(s.cannot_be_trapped(SIGUSR1));
	EXPECT_TRUE(s.ignore_reaches_command(SIGUSR1));
	s.set_trap(SIGUSR1, "echo handler");
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::handler);
	EXPECT_NE(guard.installed(), reinterpret_cast<void*>(SIG_IGN));
	EXPECT_FALSE(s.ignore_reaches_command(SIGUSR1));

	// `emulate sh` after it: the ignore is gone, so the trap can still go.
	s.set_entry_ignores_stay(true);
	EXPECT_FALSE(s.cannot_be_trapped(SIGUSR1));
	s.reset(SIGUSR1);
	EXPECT_EQ(guard.installed(), reinterpret_cast<void*>(SIG_DFL));
}

TEST(Signals, InZshAnUntouchedIgnoreGoesOnInASubshell) {
	const saved_disposition guard{SIGUSR1};
	guard.ignore();
	signal_state s;
	s.reset_for_subshell();
	EXPECT_EQ(guard.installed(), reinterpret_cast<void*>(SIG_IGN));
	EXPECT_TRUE(s.ignore_reaches_command(SIGUSR1));
}

TEST(Signals, AnInteractiveShellMayStillTrapASignalIgnoredOnEntry) {
	// POSIX scopes the rule to a NON-interactive shell, and the suite holds it to
	// that: sigurg6-p.tst runs the testee as `sh -i` with SIGURG already ignored and
	// requires the trap to fire. dash and bash both apply the rule interactively
	// anyway; following them there would have traded the sig*2 files for the sig*6.
	const interactive_disposition_guard interactive;
	const saved_disposition guard{SIGUSR1};
	guard.ignore();
	signal_state s;
	s.set_entry_ignores_stay(true);
	s.set_interactive(true);

	EXPECT_FALSE(s.cannot_be_trapped(SIGUSR1));
	s.set_trap(SIGUSR1, "echo handler");
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::handler);
}

TEST(Signals, ASignalAtItsDEFAULTDispositionIsUntouchedByTheRule) {
	// The regression canary in unit form. sigint1-p.tst - the same 180 combinations
	// with an inherited DEFAULT disposition - was already at 177/180, so a rule that
	// leaked into this case would have cost more than it bought.
	const saved_disposition guard{SIGUSR1};
	signal_state s;

	ASSERT_FALSE(s.cannot_be_trapped(SIGUSR1));
	s.set_trap(SIGUSR1, "echo handler");
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::handler);
	s.reset(SIGUSR1);
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::default_action);
}

TEST(Signals, IgnoredOnEntrySurvivesASubshell) {
	// A subshell reverts handlers and keeps ignores; this fact is neither, and is
	// immutable for the life of the PROCESS rather than of the shell environment.
	const saved_disposition guard{SIGUSR1};
	guard.ignore();
	signal_state s;
	s.set_entry_ignores_stay(true);

	s.reset_for_subshell();

	EXPECT_TRUE(s.cannot_be_trapped(SIGUSR1));
	s.set_trap(SIGUSR1, "echo handler");
	EXPECT_EQ(s.disposition_of(SIGUSR1), disposition::default_action);
	EXPECT_EQ(guard.installed(), reinterpret_cast<void*>(SIG_IGN));
}

TEST(Signals, TheEXITConditionIsNeverLockedByTheRule) {
	// EXIT is condition 0, not a signal, so it has no inherited disposition to be
	// ignored - and `trap 'cleanup' EXIT` in a script whose parent ignored something
	// must keep working. An off-by-one that let 0 test as "ignored on entry" would
	// disable every EXIT trap in the shell.
	signal_state s;
	s.set_entry_ignores_stay(true);
	EXPECT_FALSE(s.cannot_be_trapped(kExitTrap));
	s.set_trap(kExitTrap, "echo bye");
	EXPECT_EQ(s.disposition_of(kExitTrap), disposition::handler);
}

// ISSUE #52. POSIX XCU 2.11's third rule: an interactive shell IGNORES SIGQUIT and
// SIGTERM and CATCHES SIGINT, so a keyboard interrupt abandons the command being
// run instead of ending the session.
//
// Every case below guards the real dispositions, because set_interactive now
// INSTALLS three of them for real - and SIGTERM left as SIG_IGN would make the
// test binary itself unkillable for the rest of the run.

TEST(Signals, AnInteractiveShellIgnoresSIGQUITAndSIGTERM) {
	const interactive_disposition_guard guard;
	signal_state s;
	s.set_interactive(true);

	EXPECT_EQ(guard.quit().installed(), reinterpret_cast<void*>(SIG_IGN));
	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_IGN));
	// The KERNEL disposition changed and the shell's own view did not: `trap` must
	// keep reporting the default action, because that is what the user asked for.
	// Recording it as disposition::ignore would have made `trap` list an ignore
	// nobody set, and an explicit `trap` would then have had to fight it out.
	EXPECT_EQ(s.disposition_of(SIGQUIT), disposition::default_action);
	EXPECT_EQ(s.trap_command(SIGTERM), "");
}

TEST(Signals, AnInteractiveShellCatchesSIGINTRatherThanIgnoringIt) {
	const interactive_disposition_guard guard;
	signal_state s;
	s.set_interactive(true);

	// SIG_IGN would have been the easy answer and it is the WRONG one: POSIX has the
	// shell abandon the current command and prompt again, so the interrupt has to be
	// delivered somewhere the executor can see it. A shell that merely survived would
	// spin in `while :; do :; done` forever, where bash abandons the loop.
	EXPECT_NE(guard.interrupt().installed(), reinterpret_cast<void*>(SIG_IGN));
	EXPECT_NE(guard.interrupt().installed(), reinterpret_cast<void*>(SIG_DFL));
	EXPECT_TRUE(s.interrupts_command(SIGINT));
	// And only SIGINT: the other two never arrive, so nothing may ask the executor
	// to abandon a command on their behalf.
	EXPECT_FALSE(s.interrupts_command(SIGQUIT));
	EXPECT_FALSE(s.interrupts_command(SIGTERM));
}

TEST(Signals, TheInteractiveDefaultReachesOnlyTheThreeSignalsPOSIXNames) {
	// The over-reach canary in unit form. sighup5/6-p.tst and sigurg5/6-p.tst were
	// already 180/180 before this rule existed, because SIGHUP does terminate an
	// interactive shell and SIGURG is discarded whatever the mode. A rule that
	// sprayed across all signals would have cost those four files.
	const interactive_disposition_guard touched;
	const saved_disposition hup{SIGHUP};
	const saved_disposition urg{SIGURG};
	const saved_disposition usr1{SIGUSR1};
	// What the process held BEFORE, rather than SIG_DFL written down: the assertion
	// is that set_interactive did not touch these, and comparing against a constant
	// would instead assert whatever the test binary happens to start with.
	void* const was_hup = hup.installed();
	void* const was_urg = urg.installed();
	void* const was_usr1 = usr1.installed();
	signal_state s;
	s.set_interactive(true);

	EXPECT_EQ(hup.installed(), was_hup);
	EXPECT_EQ(urg.installed(), was_urg);
	EXPECT_EQ(usr1.installed(), was_usr1);
	EXPECT_FALSE(s.interrupts_command(SIGHUP));
}

TEST(Signals, ANonInteractiveShellIsLeftAtTheDefaultAction) {
	const interactive_disposition_guard guard;
	signal_state s;
	s.set_interactive(false);

	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_DFL));
	EXPECT_FALSE(s.interrupts_command(SIGINT));
}

TEST(Signals, AnExplicitTrapWinsOverTheInteractiveDefault) {
	// The suite's `command -> command` cases passed before this rule existed and had
	// to keep passing: a trap the user set must run, and an interrupt must not
	// abandon the command out from under it.
	const interactive_disposition_guard guard;
	signal_state s;
	s.set_interactive(true);

	s.set_trap(SIGINT, "echo trapped");
	EXPECT_EQ(s.disposition_of(SIGINT), disposition::handler);
	EXPECT_FALSE(s.interrupts_command(SIGINT))
		<< "the trap body answers the signal, not the interactive default";

	// `trap '' INT` on an interactive shell is a real ignore, not the default one,
	// and `trap` must be able to say so.
	s.set_ignore(SIGINT);
	EXPECT_EQ(s.disposition_of(SIGINT), disposition::ignore);
	EXPECT_EQ(guard.interrupt().installed(), reinterpret_cast<void*>(SIG_IGN));

	// And `trap - INT` goes back to the interactive default rather than to SIG_DFL,
	// which is the whole of sigint5-p.tst's `clear -> clear` case.
	s.reset(SIGINT);
	EXPECT_EQ(s.disposition_of(SIGINT), disposition::default_action);
	EXPECT_TRUE(s.interrupts_command(SIGINT));
}

TEST(Signals, ASubshellTakesTheDefaultActionBackButKeepsTheRightToTrap) {
	// The split that makes this a SEPARATE axis from _interactive. A subshell of an
	// interactive shell is not the process with a prompt to return to, so SIGTERM
	// kills it again - while it is still an interactive SHELL, so #37's rule stays
	// lifted for it. sigint5-p.tst needs both halves in the one file: the same
	// `kill` spares the shell in `main` context and kills it in `subshell`.
	const interactive_disposition_guard guard;
	const saved_disposition usr1{SIGUSR1};
	usr1.ignore();
	signal_state s;
	s.set_entry_ignores_stay(true);
	s.set_interactive(true);
	ASSERT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_IGN));

	s.reset_for_subshell();

	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_DFL));
	EXPECT_FALSE(s.interrupts_command(SIGINT));
	EXPECT_FALSE(s.cannot_be_trapped(SIGUSR1))
		<< "#37's interactive exemption is a different axis and must survive";
}

TEST(Signals, AnInheritedIgnoreIsNotOverwrittenByTheInteractiveDefault) {
	// The case that would have cost more than the rule bought. A signal IGNORED on
	// entry is already spared, so the interactive default has nothing to add - and
	// must not overwrite it, because SIG_IGN is the one disposition a child inherits
	// across fork and execve. Writing SIG_DFL over it when the subshell drops the
	// defaults again would kill the subshell and the child shell in sigterm6-p.tst's
	// `keep -> keep`, which #37 made survive.
	const interactive_disposition_guard guard;
	guard.terminate().ignore();
	signal_state s;
	s.set_interactive(true);
	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_IGN));

	s.reset_for_subshell();
	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_IGN))
		<< "the inherited ignore has to reach the subshell";
}

TEST(Signals, AnExplicitResetGivesUpTheInheritedIgnoreForGood) {
	// The other half of the pair above, and why one bool cannot serve for both.
	// `trap - TERM` on an INTERACTIVE shell whose SIGTERM arrived ignored genuinely
	// reverts to the default action - #37 lifts its rule for an interactive shell -
	// so a subshell of THAT shell must die where a subshell of an untouched one
	// survives. disposition_of() is default_action in both cases and cannot tell
	// them apart.
	const interactive_disposition_guard guard;
	guard.terminate().ignore();
	signal_state s;
	s.set_interactive(true);

	s.reset(SIGTERM);
	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_IGN))
		<< "the interactive default still spares the shell itself";

	s.reset_for_subshell();
	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_DFL));
}

TEST(Signals, DroppingTheDefaultsTwiceIsHarmlessAndRestoringPutsThemBack) {
	// `exec` is the one caller that can drop them and then need them back: it
	// reports and carries on when there is nothing to become, and the shell it
	// carries on as must still be the one POSIX describes.
	const interactive_disposition_guard guard;
	signal_state s;
	s.set_interactive(true);

	s.drop_interactive_defaults();
	s.drop_interactive_defaults();
	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_DFL));

	s.restore_interactive_defaults();
	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_IGN));
}

// SIGPIPE'S DEFAULT ACTION IS A HANDLER THAT ACTS AS ONE (#233), so a leshnici
// builtin can answer its own dead reader while everything else still dies of
// the signal. The kernel must hold that handler exactly where the trap table
// says the default, and nothing else anywhere else.
TEST(Signals, SigpipesDefaultIsCaughtAndEveryOtherDispositionIsItsOwn) {
	const saved_disposition guard{SIGPIPE};
	guard.default_action();
	signal_state s;
	void* const caught = guard.installed();
	EXPECT_NE(caught, reinterpret_cast<void*>(SIG_DFL));
	EXPECT_NE(caught, reinterpret_cast<void*>(SIG_IGN));

	s.set_ignore(SIGPIPE);
	EXPECT_EQ(guard.installed(), reinterpret_cast<void*>(SIG_IGN));
	s.set_trap(SIGPIPE, "echo trapped");
	EXPECT_NE(guard.installed(), caught) << "a user trap is the flag-setting handler";
	s.reset(SIGPIPE);
	EXPECT_EQ(guard.installed(), caught);
}

TEST(Signals, AnIgnoreGivenOnEntryIsNotReplacedByTheCatch) {
	const saved_disposition guard{SIGPIPE};
	guard.ignore();
	signal_state s;
	EXPECT_EQ(guard.installed(), reinterpret_cast<void*>(SIG_IGN));
	s.reset_for_subshell();
	EXPECT_EQ(guard.installed(), reinterpret_cast<void*>(SIG_IGN));
}

// A child of the interactive host forks holding the host's own SIG_IGN, which
// the trap table never saw; the subshell puts the default - the catch - back,
// so `echo` into a dead pipe there dies as it does in bash and zsh.
TEST(Signals, ASubshellTakesSigpipesDefaultBackFromAForeignIgnore) {
	const saved_disposition guard{SIGPIPE};
	guard.default_action();
	signal_state s;
	void* const caught = guard.installed();
	guard.ignore();
	s.reset_for_subshell();
	EXPECT_EQ(guard.installed(), caught);
}

// --- #434: spawn_signal_window ------------------------------------------------
//
// The window stands in for the subshell a forked `$( )` gave its command: a
// signal the command (or something below it, or a sender that is gone) sends
// this process is the subshell's - close() returns it when its default action
// kills, and the process's own handler never sees it - while any other
// sender's is re-delivered to that handler once the window closes. Each case
// forks at most two short-lived processes.

namespace {

volatile sig_atomic_t g_counted[64];

extern "C" void count_signal(int signo) {
	if (signo > 0 && signo < 64)
		g_counted[signo] = g_counted[signo] + 1;
}

// Installs count_signal on `signo` for the scope, as a trap's handler would be.
class counted {
public:
	explicit counted(int signo) : _guard(signo), _signo(signo) {
		g_counted[signo] = 0;
		struct sigaction sa{};
		sa.sa_handler = count_signal;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = SA_RESTART;
		sigaction(signo, &sa, nullptr);
	}
	[[nodiscard]] int count() const { return g_counted[_signo]; }
	[[nodiscard]] bool restored() const {
		return _guard.installed() == reinterpret_cast<void*>(&count_signal);
	}

private:
	saved_disposition _guard;
	int _signo;
};

constexpr uint64_t bit(int signo) { return uint64_t{1} << signo; }

int reap(pid_t pid) {
	int status = 0;
	while (::waitpid(pid, &status, 0) == -1 && errno == EINTR) {
	}
	return status;
}

// A child that sends `signals` to this process and exits once they were taken.
// The byte is written after the last, so the read that returns it takes them on
// its way out (or `then` does, for a held one), and the child's exit, which on
// Darwin writes the sender over (#445), comes only when its gate closes.
template<typename Then>
pid_t sender_of(std::initializer_list<int> signals, Then then) {
	int sent[2], gate[2];
	if (::pipe(sent) != 0 || ::pipe(gate) != 0)
		return -1;
	const pid_t child = ::fork();
	if (child == 0) {
		::close(gate[1]);
		for (const int signo : signals)
			::kill(::getppid(), signo);
		char c = 's';
		(void)::write(sent[1], &c, 1);
		(void)::read(gate[0], &c, 1);
		::_exit(0);
	}
	char c = 0;
	(void)::read(sent[0], &c, 1);
	then();
	for (const int fd : {sent[0], sent[1], gate[0], gate[1]})
		::close(fd);
	return child;
}
pid_t sender_of(int signo) {
	return sender_of({signo}, [] {});
}

} // namespace

TEST(SignalWindow, ParentOfAsksTheKernel) {
	EXPECT_EQ(parent_of(::getpid()), ::getppid());
	EXPECT_EQ(parent_of(0), -1);
	EXPECT_EQ(parent_of(99999999), -1);
}

TEST(SignalWindow, NothingCaughtIsNoWindow) {
	const spawn_signal_window window{0};
	EXPECT_FALSE(window.open());
	const spawn_signal_window stop_only{signal_state::kNeedsASubshell};
	EXPECT_FALSE(stop_only.open());
}

TEST(SignalWindow, AnOutsidersSignalReachesTheHandlerAfterTheWindow) {
	const signal_state table;
	const counted usr1{SIGUSR1};
	spawn_signal_window window{bit(SIGUSR1)};
	ASSERT_TRUE(window.open());
	// This process is no command's: an outsider. Held until close().
	::kill(::getpid(), SIGUSR1);
	EXPECT_EQ(usr1.count(), 0);
	EXPECT_EQ(window.close(nullptr, 0, table), 0);
	EXPECT_EQ(usr1.count(), 1);
	EXPECT_TRUE(usr1.restored());
}

TEST(SignalWindow, TheCommandsSignalEndsTheBodyAndNeverReachesTheHandler) {
	const signal_state table;
	const counted usr1{SIGUSR1};
	spawn_signal_window window{bit(SIGUSR1)};
	const pid_t child = sender_of(SIGUSR1);
	reap(child);
	EXPECT_EQ(window.close(&child, 1, table), SIGUSR1);
	EXPECT_EQ(usr1.count(), 0);
	EXPECT_TRUE(usr1.restored());
}

TEST(SignalWindow, ASenderThatHasExitedByTheEndIsStillAnOutsider) {
	// #450: `/bin/kill` from another terminal, gone when a pipeline ends. Who
	// it was below was asked at the delivery: a child of this process that is
	// none of the window's.
	const signal_state table;
	const counted usr2{SIGUSR2};
	spawn_signal_window window{bit(SIGUSR2)};
	reap(sender_of(SIGUSR2));
	EXPECT_EQ(window.close(nullptr, 0, table), 0);
	EXPECT_EQ(usr2.count(), 1);
}

TEST(SignalWindow, ADefaultIgnoreSignalDoesNothing) {
	const signal_state table;
	const counted winch{SIGWINCH};
	spawn_signal_window window{bit(SIGWINCH)};
	const pid_t child = sender_of(SIGWINCH);
	reap(child);
	EXPECT_EQ(window.close(&child, 1, table), 0);
	EXPECT_EQ(winch.count(), 0);
}

TEST(SignalWindow, AChildsExitIsTheShellsSigchld) {
	// The kernel's SIGCHLD for the command's exit stands for the one the
	// subshell's own exit sent the shell: re-delivered.
	const signal_state table;
	const counted chld{SIGCHLD};
	spawn_signal_window window{bit(SIGCHLD)};
	const pid_t child = ::fork();
	if (child == 0)
		::_exit(0);
	reap(child);
	EXPECT_EQ(window.close(&child, 1, table), 0);
	EXPECT_GE(chld.count(), 1);
}

TEST(SignalWindow, ASignalTheLayerIgnoresSparesTheSubshell) {
	const saved_disposition keep{SIGHUP};
	signal_state table;
	table.set_ignore(SIGHUP);
	const counted hup{SIGHUP};  // the kernel as the outer shell held it
	spawn_signal_window window{bit(SIGHUP)};
	const pid_t child = sender_of(SIGHUP);
	reap(child);
	EXPECT_EQ(window.close(&child, 1, table), 0);
	EXPECT_EQ(hup.count(), 0);
}

TEST(SignalWindow, ADescendantIsTheCommandsThoughBothAreGoneAtTheEnd) {
	// A grandchild sends, and by close() it and the command have exited: its
	// parent chain named the command at the delivery (#450).
	const signal_state table;
	const counted usr1{SIGUSR1};
	int sent[2], gate[2];
	ASSERT_EQ(::pipe(sent), 0);
	ASSERT_EQ(::pipe(gate), 0);
	spawn_signal_window window{bit(SIGUSR1)};
	const pid_t shell = ::getpid();
	const pid_t child = ::fork();
	if (child == 0) {
		::close(gate[1]);
		const pid_t below = ::fork();
		char c = 'g';
		if (below == 0) {
			::kill(shell, SIGUSR1);
			(void)::write(sent[1], &c, 1);
			(void)::read(gate[0], &c, 1);
			::_exit(0);
		}
		reap(below);
		::_exit(0);
	}
	char c = 0;
	(void)::read(sent[0], &c, 1);  // taken on the way out of this read
	for (const int fd : {sent[0], sent[1], gate[0], gate[1]})
		::close(fd);
	reap(child);
	EXPECT_EQ(window.close(&child, 1, table), SIGUSR1);
	EXPECT_EQ(usr1.count(), 0);
}

// #442: what Darwin's one siginfo slot per process reads like when the
// kernel delivers late. The races put the shell behind the command; holding
// the signals with sigprocmask puts it there every time, and the kernel's
// reading is the one the race gave: the senders are what the slot says.
namespace {

// Holds `mask` for the scope - the shell that has not run yet.
class held {
public:
	explicit held(std::initializer_list<int> signals) {
		sigset_t mask;
		sigemptyset(&mask);
		for (const int signo : signals)
			sigaddset(&mask, signo);
		::sigprocmask(SIG_BLOCK, &mask, &_saved);
	}
	~held() { release(); }
	void release() {
		if (_held)
			::sigprocmask(SIG_SETMASK, &_saved, nullptr);
		_held = false;
	}
	held(const held&) = delete;
	held& operator=(const held&) = delete;

private:
	sigset_t _saved;
	bool _held = true;
};

} // namespace

TEST(SignalWindow, TwoSignalsTakenTogetherAreTheCommandsAndTheFirstSentEnds) {
	// `kill -s USR1 $PPID; kill -s HUP $PPID` with the shell behind: the
	// lower one is delivered first and takes the sender, the other reads
	// none. Both were the command's, and the subshell died of USR1.
	const signal_state table;
	const counted usr1{SIGUSR1};
	const counted hup{SIGHUP};
	spawn_signal_window window{bit(SIGUSR1) | bit(SIGHUP)};
	// Only USR1 is held, since a held send never writes the sender: the slot
	// is then HUP's, as it is with both pending at once.
	held hold{SIGUSR1};
	const pid_t child = sender_of({SIGUSR1, SIGHUP}, [&] { hold.release(); });
	reap(child);
	const int ends = window.close(&child, 1, table);
#if defined(__APPLE__)
	EXPECT_EQ(ends, SIGUSR1);
#else
	EXPECT_NE(ends, 0);  // the order is the ring's there
#endif
	EXPECT_EQ(usr1.count(), 0);
	EXPECT_EQ(hup.count(), 0);
}

TEST(SignalWindow, AGroupSignalThatKilledTheCommandEndsTheBodyAndIsTheShells) {
	// Ctrl-C, or a killpg, while the command runs: the command dies of it
	// before the shell takes its own copy, whose sender then reads as the
	// command's death. The subshell died of its copy too; the shell's copy
	// is the shell's: the trap runs.
	const signal_state table;
	const counted usr1{SIGUSR1};
	spawn_signal_window window{bit(SIGUSR1)};
	held hold{SIGUSR1};
	int gate[2];
	ASSERT_EQ(::pipe(gate), 0);
	const pid_t child = ::fork();
	ASSERT_NE(child, -1);
	if (child == 0) {
		::signal(SIGUSR1, SIG_DFL);
		sigset_t none;
		sigemptyset(&none);
		::sigprocmask(SIG_SETMASK, &none, nullptr);
		::close(gate[1]);
		char c = 0;
		(void)::read(gate[0], &c, 1);
		::_exit(0);
	}
	::close(gate[0]);
	::kill(::getpid(), SIGUSR1);  // this process's copy, held
	::kill(child, SIGUSR1);       // the command's, which kills it
	const uint64_t died_of = death_bit(reap(child));
	::close(gate[1]);
	hold.release();
	EXPECT_EQ(window.close(&child, 1, table, died_of), SIGUSR1);
	EXPECT_EQ(usr1.count(), 1);
}

TEST(SignalWindow, TheCommandsOwnGroupSignalIsTheBodysAndTheShells) {
	// #445 B: a group signal the command sent and died of, `kill -s USR1 0`,
	// where it reached the shell (on Darwin it often does not). Taken while
	// the command lives, the sender is the command; taken after, the command's
	// death. The answer is one: the body ends and the trap runs.
	const signal_state table;
	for (const bool late : {false, true}) {
		const counted usr1{SIGUSR1};
		spawn_signal_window window{bit(SIGUSR1)};
		held hold{SIGUSR1};
		if (!late)
			hold.release();
		const pid_t child = ::fork();
		if (child == 0) {
			::signal(SIGUSR1, SIG_DFL);
			sigset_t none;
			sigemptyset(&none);
			::sigprocmask(SIG_SETMASK, &none, nullptr);
			// The kernel's order: the others' copies, then the sender's own.
			::kill(::getppid(), SIGUSR1);
			::kill(::getpid(), SIGUSR1);
			::_exit(0);
		}
		const uint64_t died_of = death_bit(reap(child));
		hold.release();
		EXPECT_EQ(window.close(&child, 1, table, died_of), SIGUSR1) << late;
		EXPECT_EQ(usr1.count(), 1) << late;
	}
}

// Darwin has one slot for who sent a signal, and a child's exit, stop or
// continue writes over it (#445). Linux queues it with the signal.
#if defined(__APPLE__)
constexpr bool kExitWritesTheSenderOver = true;
#else
constexpr bool kExitWritesTheSenderOver = false;
#endif

TEST(SignalWindow, ASignalTheCommandsExitWroteOverIsBoths) {
	// #445 C, #463: sent, and before the shell takes it the command exits
	// normally, writing the sender over. The shell's is not lost, and the body
	// ends, as it must if the command sent it.
	if (!kExitWritesTheSenderOver)
		GTEST_SKIP() << "Linux keeps the sender: a signal of one's own is an outsider's";
	const signal_state table;
	const counted term{SIGTERM};
	spawn_signal_window window{bit(SIGTERM)};
	held hold{SIGTERM};
	::kill(::getpid(), SIGTERM);
	const pid_t child = ::fork();
	if (child == 0)
		::_exit(0);
	reap(child);
	hold.release();
	EXPECT_EQ(window.close(&child, 1, table), SIGTERM);
	EXPECT_EQ(term.count(), 1);
}

TEST(SignalWindow, AnInterruptWrittenOverIsTheShellsWhenTheCommandHeardOne) {
	// The terminal signals the command too; `kill -s INT $PPID` does not, and
	// the line goes on after it.
	const signal_state table;
	for (const bool heard : {false, true}) {
		SCOPED_TRACE(heard);
		const counted interrupt{SIGINT};
		spawn_signal_window window{bit(SIGINT)};
		held hold{SIGINT};
		const pid_t shell = ::getpid();
		const pid_t child = ::fork();
		if (child == 0) {
			::signal(SIGINT, [](int) {});
			sigset_t none;
			sigemptyset(&none);
			::sigprocmask(SIG_SETMASK, &none, nullptr);
			if (heard)
				::kill(::getpid(), SIGINT);
			::kill(shell, SIGINT);
			::_exit(0);
		}
		reap(child);
		hold.release();
		EXPECT_EQ(window.close(&child, 1, table), SIGINT);
#if defined(__APPLE__)
		EXPECT_EQ(interrupt.count(), heard ? 1 : 0);
#endif
	}
}

TEST(SignalWindow, ASignalAJobsExitWroteOverIsBoths) {
	// #445 D: the same with a background job's exit, which is no child of the
	// window's and, once reaped, no process at all.
	if (!kExitWritesTheSenderOver)
		GTEST_SKIP() << "Linux keeps the sender: a signal of one's own is an outsider's";
	const signal_state table;
	const counted term{SIGTERM};
	spawn_signal_window window{bit(SIGTERM)};
	held hold{SIGTERM};
	::kill(::getpid(), SIGTERM);
	const pid_t job = ::fork();
	if (job == 0)
		::_exit(0);
	reap(job);
	hold.release();
	EXPECT_EQ(window.close(nullptr, 0, table), SIGTERM);
	EXPECT_EQ(term.count(), 1);
}

TEST(SignalWindow, ASigchldIsTheShellsWhoeverSentIt) {
	// The command's exit owes the shell one in any case: one run of the trap.
	const signal_state table;
	const counted chld{SIGCHLD};
	spawn_signal_window window{bit(SIGCHLD)};
	const pid_t child = sender_of(SIGCHLD);
	EXPECT_EQ(chld.count(), 0);
	reap(child);
	EXPECT_EQ(window.close(&child, 1, table), 0);
	EXPECT_EQ(chld.count(), 1);
}

TEST(SignalWindow, ACommandStoppedAndContinuedIsNoSender) {
	// The group stopped and continued around an outsider's signal: what the
	// slot holds is the command's stop, which says nothing of who sent.
	if (!kExitWritesTheSenderOver)
		GTEST_SKIP() << "Linux keeps the sender: a signal of one's own is an outsider's";
	const signal_state table;
	const counted usr1{SIGUSR1};
	spawn_signal_window window{bit(SIGUSR1)};
	held hold{SIGUSR1};
	const pid_t child = ::fork();
	ASSERT_NE(child, -1);
	if (child == 0) {
		for (;;)
			::pause();
	}
	int status = 0;
	::kill(child, SIGSTOP);
	(void)::waitpid(child, &status, WUNTRACED);
	::kill(child, SIGCONT);
	(void)::waitpid(child, &status, WCONTINUED);
	::kill(::getpid(), SIGUSR1);  // held: no sender written
	hold.release();
	EXPECT_EQ(window.close(&child, 1, table), SIGUSR1);
	EXPECT_EQ(usr1.count(), 1);
	::kill(child, SIGKILL);
	reap(child);
}

TEST(SignalWindow, AnIgnoreIsSwappedForTheWindowAndPutBack) {
	// The interactive default's SIG_IGN on SIGTERM: recorded in the window, an
	// outsider's re-delivered into the ignore, which discards it.
	const signal_state table;
	const saved_disposition term{SIGTERM};
	term.ignore();
	spawn_signal_window window{bit(SIGTERM)};
	EXPECT_NE(term.installed(), reinterpret_cast<void*>(SIG_IGN));
	::kill(::getpid(), SIGTERM);
	EXPECT_EQ(window.close(nullptr, 0, table), 0);
	EXPECT_EQ(term.installed(), reinterpret_cast<void*>(SIG_IGN));
}

TEST(SignalWindow, OneWindowAtATime) {
	const signal_state table;
	const counted usr1{SIGUSR1};
	spawn_signal_window outer{bit(SIGUSR1)};
	{
		const spawn_signal_window inner{bit(SIGUSR1)};
		EXPECT_FALSE(inner.open());
	}
	EXPECT_TRUE(outer.open());
	EXPECT_EQ(outer.close(nullptr, 0, table), 0);
	EXPECT_TRUE(usr1.restored());
}

TEST(SignalWindow, WhatASubshellResets) {
	const interactive_disposition_guard guard;
	const saved_disposition usr1{SIGUSR1}, tstp{SIGTSTP}, hup{SIGHUP};
	signal_state s;
	EXPECT_EQ(s.reset_by_subshell(), 0u);
	s.set_trap(SIGUSR1, "echo u");
	s.set_ignore(SIGHUP);  // a subshell keeps an ignore
	EXPECT_EQ(s.reset_by_subshell(), bit(SIGUSR1) | signal_state::kNeedsASubshell);
	EXPECT_TRUE(s.needs_a_subshell());
	s.reset(SIGUSR1);
	s.set_interactive(true);
	EXPECT_EQ(s.reset_by_subshell(), bit(SIGINT) | bit(SIGQUIT) | bit(SIGTERM));
	EXPECT_FALSE(s.needs_a_subshell());
	s.set_interactive(false);
}

// --- keyboard_relay (#458) ----------------------------------------------------

namespace {

// A shell with a terminal, played by a forked child of the test on a pty, and
// the test at the pty's other side, which is what types. `body` runs in the
// child and says what it saw on `say`; it reads `go` for the test's steps.
struct relay_stage {
	int terminal = -1;  // the pty's master
	int say = -1;
	int go = -1;
	pid_t shell = -1;

	template <typename Body>
	explicit relay_stage(Body body) {
		int said[2];
		int step[2];
		if (::pipe(said) != 0 || ::pipe(step) != 0)
			return;
		shell = ::forkpty(&terminal, nullptr, nullptr, nullptr);
		if (shell == 0) {
			::signal(SIGINT, SIG_DFL);
			::signal(SIGTSTP, SIG_IGN);
			::signal(SIGTTOU, SIG_IGN);
			::close(said[0]);
			::close(step[1]);
			body(said[1], step[0]);
			::_exit(0);
		}
		::close(said[1]);
		::close(step[0]);
		say = said[0];
		go = step[1];
	}
	~relay_stage() {
		// Not when there was no process to be had: kill(-1) is everybody's.
		if (shell > 0)
			::kill(shell, SIGKILL);
		::close(terminal);
		::close(say);
		::close(go);
		int ignored = 0;
		(void)::waitpid(shell, &ignored, 0);
	}
	[[nodiscard]] char heard() const {
		char c = '?';
		while (::read(say, &c, 1) < 0 && errno == EINTR) {
		}
		return c;
	}
	void type(char key) const { EXPECT_EQ(::write(terminal, &key, 1), 1); }
	void step() const { EXPECT_EQ(::write(go, "x", 1), 1); }
};

void tell(int fd, char c) { (void)!::write(fd, &c, 1); }
void await_step(int fd) {
	char c = 0;
	while (::read(fd, &c, 1) < 0 && errno == EINTR) {
	}
}

int g_job_says = -1;
extern "C" void job_heard(int signo) { tell(g_job_says, signo == SIGINT ? 'i' : signo == SIGTSTP ? 'z' : 'e'); }

// A job in a group of its own that says every signal it hears.
// It ends with the shell, however that ends: nobody else has the pipe's other end.
// Without one the stage ends: a kill of pid -1 would be every process of the user.
pid_t start_job(int say) {
	int alive[2];
	if (::pipe(alive) != 0)
		::_exit(1);
	const pid_t pid = ::fork();
	if (pid == -1)
		::_exit(1);
	if (pid == 0) {
		::close(alive[1]);
		::setpgid(0, 0);
		g_job_says = say;
		for (const int signo : {SIGINT, SIGTSTP, SIGUSR1})
			::signal(signo, job_heard);
		tell(say, 'r');
		await_step(alive[0]);
		::_exit(0);
	}
	::close(alive[0]);
	::setpgid(pid, pid);
	return pid;
}

}  // namespace

TEST(KeyboardRelay, AKeyTypedBeforeTheJobExistsReachesItOnce) {
	for (const char key : {'\x03', '\x1a'}) {
		SCOPED_TRACE(static_cast<int>(key));
		const relay_stage stage{[](int say, int go) {
			signal_state signals;
			signals.set_trap(SIGINT, "x");
			keyboard_relay relay;
			relay.begin(signals, STDIN_FILENO);
			tell(say, 'b');
			await_step(go);  // the key was typed; its signal is held
			const pid_t job = start_job(say);
			await_step(go);
			relay.to(job);
			await_step(go);
			// USR1 behind it: had the key come twice, it would be before this.
			::kill(job, SIGUSR1);
			await_step(go);
			relay.end();
			tell(say, signals.pending(SIGINT) ? 'P' : 'n');
			::kill(job, SIGKILL);
		}};
		ASSERT_EQ(stage.heard(), 'b');
		stage.type(key);
		// The driver answers with ^C or ^Z once it has sent the signal.
		char echo[2];
		ASSERT_EQ(::read(stage.terminal, echo, 2), 2);
		stage.step();
		ASSERT_EQ(stage.heard(), 'r');
		stage.step();
		EXPECT_EQ(stage.heard(), key == '\x03' ? 'i' : 'z');
		stage.step();
		EXPECT_EQ(stage.heard(), 'e');
		stage.step();
		EXPECT_EQ(stage.heard(), 'n') << "the job's Ctrl-C was left for the shell as well";
	}
}

TEST(KeyboardRelay, AKeyTypedWhileTheShellStillHasTheTerminalIsPassedOn) {
	const relay_stage stage{[](int say, int go) {
		signal_state signals;
		signals.set_trap(SIGINT, "x");
		keyboard_relay relay;
		relay.begin(signals, STDIN_FILENO);
		const pid_t job = start_job(say);
		relay.to(job);
		await_step(go);
		::kill(job, SIGUSR1);
		await_step(go);
		relay.end();
		tell(say, signals.pending(SIGINT) ? 'P' : 'n');
		::kill(job, SIGKILL);
	}};
	ASSERT_EQ(stage.heard(), 'r');
	stage.type('\x03');
	EXPECT_EQ(stage.heard(), 'i');
	stage.step();
	EXPECT_EQ(stage.heard(), 'e');
	stage.step();
	EXPECT_EQ(stage.heard(), 'n');
}

TEST(KeyboardRelay, AKillFromAProcessOnTheTerminalStaysTheShells) {
	const relay_stage stage{[](int say, int go) {
		signal_state signals;
		signals.set_trap(SIGINT, "x");
		keyboard_relay relay;
		relay.begin(signals, STDIN_FILENO);
		const pid_t job = start_job(say);
		relay.to(job);
		await_step(go);
		const pid_t shell = ::getpid();
		const pid_t killer = ::fork();
		if (killer == 0) {
			::kill(shell, SIGINT);
			::_exit(0);
		}
		int status = 0;
		while (::waitpid(killer, &status, 0) < 0 && errno == EINTR) {
		}
		::kill(job, SIGUSR1);
		await_step(go);
		tell(say, signals.pending(SIGINT) ? 'P' : 'n');
		::kill(job, SIGKILL);
	}};
	ASSERT_EQ(stage.heard(), 'r');
	stage.step();
	EXPECT_EQ(stage.heard(), 'e') << "the job got the shell's signal";
	stage.step();
	EXPECT_EQ(stage.heard(), 'P');
}

TEST(KeyboardRelay, AKeyForAJobThatNeverStartedIsTheShells) {
	const relay_stage stage{[](int say, int go) {
		signal_state signals;
		signals.set_trap(SIGINT, "x");
		{
			keyboard_relay relay;
			relay.begin(signals, STDIN_FILENO);
			tell(say, 'b');
			await_step(go);
		}
		tell(say, signals.pending(SIGINT) ? 'P' : 'n');
		struct sigaction now {};
		::sigaction(SIGTSTP, nullptr, &now);
		tell(say, now.sa_handler == SIG_IGN ? 'g' : 'n');
	}};
	ASSERT_EQ(stage.heard(), 'b');
	stage.type('\x03');
	char echo[2];
	ASSERT_EQ(::read(stage.terminal, echo, 2), 2);
	stage.step();
	EXPECT_EQ(stage.heard(), 'P');
	EXPECT_EQ(stage.heard(), 'g') << "SIGTSTP is ignored again";
}

TEST(KeyboardRelay, ASubshellPassesAKeyOnAndDiesOfAnyOther) {
	// `( a; b )`: the key came while `a` was between its fork and its group, the
	// subshell died of it and `a` ran on.
	const relay_stage stage{[](int say, int go) {
		relay_ends_in_child();  // what a subshell's start does
		signal_state signals;
		{
			keyboard_relay relay;
			relay.begin(signals, STDIN_FILENO);
			const pid_t job = start_job(say);
			relay.to(job);
			await_step(go);
			// The shell above passes one on in its own name; here it is the test,
			// which is this process's parent.
			await_step(go);
			relay.end();
			::kill(job, SIGKILL);
		}
		struct sigaction now {};
		::sigaction(SIGINT, nullptr, &now);
		tell(say, now.sa_handler == SIG_DFL ? 'd' : 'n');
		keyboard_relay relay;
		relay.begin(signals, STDIN_FILENO);
		::raise(SIGINT);
		tell(say, 's');  // survived
	}};
	ASSERT_EQ(stage.heard(), 'r');
	stage.type('\x03');
	EXPECT_EQ(stage.heard(), 'i');
	stage.step();
	ASSERT_EQ(::kill(stage.shell, SIGINT), 0);
	EXPECT_EQ(stage.heard(), 'i');
	stage.step();
	EXPECT_EQ(stage.heard(), 'd');
	int status = 0;
	ASSERT_EQ(::waitpid(stage.shell, &status, 0), stage.shell);
	EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGINT) << status;
}

// --- `read -s` (#466) ----------------------------------------------------------

// A signal at its default action ends a script inside `read -s`: the terminal
// must echo again. The terminal outlives the script, as a login shell's does.
TEST(ReadSilent, ASignalThatEndsTheShellPutsTheEchoBack) {
	for (const char* const script : {"read -s x", "v=$(read -s x)"})
		for (const int signo : {SIGINT, SIGTERM, SIGHUP}) {
			SCOPED_TRACE(std::string{script} + " " + strsignal(signo));
			const relay_stage stage{[script](int say, int go) {
				const pid_t pid = ::fork();
				if (pid == 0) {
					// An earlier test's interactive shell may have left one ignored.
					for (const int one : {SIGINT, SIGTERM, SIGHUP})
						::signal(one, SIG_DFL);
					::execl(LESH_BINARY, "lesh", "-c", script, static_cast<char*>(nullptr));
					::_exit(121);
				}
				for (const int one : {SIGINT, SIGHUP})
					::signal(one, SIG_IGN);
				(void)!::write(say, &pid, sizeof pid);
				int status = 0;
				::waitpid(pid, &status, 0);
				tell(say, WIFSIGNALED(status) ? static_cast<char>(WTERMSIG(status)) : 'x');
				await_step(go);
			}};
			pid_t pid = 0;
			ASSERT_EQ(::read(stage.say, &pid, sizeof pid), static_cast<ssize_t>(sizeof pid));
			ASSERT_GT(pid, 0);
			const auto echoes = [&] {
				struct termios now {};
				return ::tcgetattr(stage.terminal, &now) == 0 && (now.c_lflag & ECHO) != 0;
			};
			int polls = 0;
			for (; echoes() && polls < 6000; ++polls)
				::usleep(10000);
			ASSERT_LT(polls, 6000) << "read -s never turned the echo off";
			if (signo == SIGINT)
				stage.type('\x03');
			else
				ASSERT_EQ(::kill(pid, signo), 0);
			EXPECT_EQ(stage.heard(), static_cast<char>(signo));
			EXPECT_TRUE(echoes());
			stage.step();
		}
}
