#pragma once

#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <span>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace lesh::runtime {

// Signal dispositions and pending-signal tracking. See issue #33.
//
// THE CENTRAL CONSTRAINT: a signal handler cannot run shell code. It arrives
// asynchronously - possibly inside malloc, inside printf, anywhere - and almost
// nothing is async-signal-safe. So the installed handler does exactly one thing:
// sets a flag. The EXECUTOR checks those flags between commands and runs the
// trap body there, where it is safe.
//
// That is also what POSIX requires: a trap fires after the current command
// completes, not during it. The safety constraint and the specification happen
// to agree, which is convenient but not a coincidence - the specification was
// written by people who knew this.

// POSIX's `EXIT` trap is signal number 0, which is not a real signal.
inline constexpr int kExitTrap = 0;

// One PAST the highest signal number the platform can deliver, taken from the C
// library rather than written down: 32 on macOS, 65 on glibc, where the real-time
// signals live above 32. It was the literal 32 that made SIGRTMIN..SIGRTMAX
// untrappable on Linux no matter what the name table said (issue #38).
//
// It must stay a compile-time CONSTANT, because it sizes g_pending, which the
// installed handler writes. A signal handler may not allocate, so that array can
// never become a container and can never be sized at run time. Every state added
// per signal from here on inherits the same rule.
#if defined(NSIG)
inline constexpr int kMaxSignal = NSIG;
#elif defined(_NSIG)
inline constexpr int kMaxSignal = _NSIG;
#else
// No supported platform lacks NSIG; 65 spans glibc's real-time range so that a
// missing macro can never be the reason a signal is unreachable.
inline constexpr int kMaxSignal = 65;
#endif

// zsh's ZERR, bash's ERR: a condition that is not a signal, taken after a
// command fails where errexit would look at it. Numbered past every real
// signal, as zsh numbers it (SIGZERR is SIGCOUNT+1, which is NSIG), so one
// table holds every condition; no handler is ever installed for it, and no
// delivery can name it, so g_pending stays sized by the real signals.
//
inline constexpr int kZerrTrap = kMaxSignal;
// zsh's and bash's DEBUG (#428), the next number, as zsh's SIGDEBUG follows
// SIGZERR: TRAPDEBUG's `$1` is zsh's number. Its check sits before every
// command, so what the command path reads is one byte, signal_state's
// debug_trap(), and nothing else.
inline constexpr int kDebugTrap = kMaxSignal + 1;
// bash's RETURN (#469): after a function's body and a dot script. In the bash
// preset alone; no other shell's name leads here.
inline constexpr int kReturnTrap = kMaxSignal + 2;
inline constexpr int kTrapConditions = kMaxSignal + 3;

enum class disposition {
	default_action,  // whatever the signal normally does
	ignore,          // trap '' SIG
	handler,         // trap 'command' SIG
};

// Whether `pid` has begun to exit and is not gone yet.
[[nodiscard]] bool process_is_exiting(pid_t pid) noexcept;

class signal_state {
public:
	signal_state();

	// Records `command` as the trap for `signo`. An empty command means ignore;
	// resetting to default is reset().
	void set_trap(int signo, std::string_view command);
	void set_ignore(int signo);
	void reset(int signo);
	// zsh's TRAPxxx function as the trap for `signo`: a handler whose action is
	// calling the function `TRAP` + its name. The function table is the state's;
	// this only records that the trap is one.
	void set_function_trap(int signo);
	[[nodiscard]] bool is_function_trap(int signo) const {
		return signo >= 0 && signo < kTrapConditions && _entries[signo].function;
	}
	// The function depth a native zsh EXIT trap was set at, 0 for the shell's
	// own: zsh runs an EXIT trap set inside a function when that function
	// returns, unless POSIX_TRAPS was on when it was set.
	[[nodiscard]] uint32_t exit_level() const noexcept { return _entries[kExitTrap].level; }
	void set_exit_level(uint32_t level) noexcept { _entries[kExitTrap].level = level; }
	// Whether the EXIT trap is in force and a TRAPEXIT; and, in a child, the
	// handler that reset_for_subshell took away.
	[[nodiscard]] bool exit_is_function() const noexcept {
		const entry& e = _entries[kExitTrap];
		return e.how == disposition::handler && e.function;
	}
	void keep_exit_function() noexcept { _entries[kExitTrap].how = disposition::handler; }
	// Whether ZERR was last set under bash's spelling, `ERR`, which is the name
	// `trap` lists it under then.
	void set_err_spelling(bool err) noexcept { _err_spelling = err; }
	// Whether a signal ignored when the shell started stays so whatever `trap`
	// says, as POSIX has it: the sh and bash presets. In zsh and its presets a
	// trap takes effect like any other (#495).
	void set_entry_ignores_stay(bool stay) noexcept { _entry_ignores_stay = stay; }
	// `trap '' SIG` was asked for where it cannot have an effect.
	[[nodiscard]] bool refused_ignore(int signo) const noexcept { return _entries[signo].refused_ignore; }

	// THE DEBUG TRAP'S BYTE (#428): 0 unless DEBUG has an action, and then
	// which shell's reading of it the executor takes. zsh runs it before each
	// command of a list - every list, a function's and a subshell's too;
	// bash before each simple command, `for` iteration, `case`, `[[ ]]` and
	// `(( ))`, and in no function body, `.` script or subshell. The command
	// path tests this byte and nothing more, so an unset DEBUG costs one
	// predictable branch.
	static constexpr uint8_t kDebugList = 1;  // zsh's
	static constexpr uint8_t kDebugNode = 2;  // bash's
	// Beside either: a subshell runs it too, zsh's always and bash's under
	// functrace, so a body that would skip the subshell may not.
	static constexpr uint8_t kDebugSubshell = 4;
	[[nodiscard]] uint8_t debug_trap() const noexcept { return _debug; }
	// THE TRAPS A FUNCTION CALL LOOKS AT (#469), bash's alone: the ones of
	// DEBUG, ERR and RETURN that have an action. 0 in every other preset and
	// in a script that sets none, so a call pays one test on its way in and
	// one, for a RETURN the body set, on its way out.
	// kCallArguments is no trap: `shopt -s extdebug` has a call write its
	// arguments down for $BASH_ARGV.
	static constexpr uint8_t kCallDebug = 1, kCallErr = 2, kCallReturn = 4, kCallArguments = 8;
	[[nodiscard]] uint8_t call_traps() const noexcept { return _call_traps; }
	static constexpr int call_trap_condition(uint8_t bit) noexcept {
		return bit == kCallDebug ? kDebugTrap : bit == kCallErr ? kZerrTrap : kReturnTrap;
	}
	// `set -E` and `set -T`: which of the three a function and a subshell keep.
	// kCallArguments among them says a call has that to do.
	void set_inherited_call_traps(uint8_t which) noexcept {
		_inherited = which;
		sync_debug();
	}
	[[nodiscard]] uint8_t inherited_call_traps() const noexcept { return _inherited; }
	// The preset's reading, set with the emulation: bash's, or zsh's.
	void set_debug_style(bool bash) noexcept {
		_debug_bash = bash;
		sync_debug();
	}
	// bash's function call and `.` (#428): one of those three traps is taken
	// aside for the body and put back after it, unless the body set one of its
	// own.
	struct hidden_trap {
		disposition how = disposition::default_action;
		lesh::tl::string command;
		bool function = false;
	};
	void hide_trap(int condition, hidden_trap& out) noexcept;
	void unhide_trap(int condition, hidden_trap& in) noexcept;
	// zsh's DEBUG after each command (unsetopt DEBUG_BEFORE_CMD) runs after
	// the very command that set it, which the list loop, testing the byte
	// before a command, cannot see. Setting DEBUG raises the pending summary
	// so the loop's per-command check of it looks once, and this says why.
	[[nodiscard]] bool take_debug_set() noexcept {
		const bool was = _debug_set;
		_debug_set = false;
		return was;
	}
	// Whether any real signal has a trap with an action: what lets `wait` return
	// early for one (POSIX XCU 2.11).
	[[nodiscard]] bool any_signal_handler() const;
	// THE SIGNALS A SUBSHELL WOULD ANSWER DIFFERENTLY (#434), as bit `signo`:
	// every real signal with a trap action, which a subshell resets to the
	// default, and the interactive defaults this process holds (SIGINT caught,
	// SIGQUIT and SIGTERM ignored), which a subshell drops - not where an ignore
	// given on entry still stands, since a subshell keeps that one. An ignore
	// is never here: a subshell keeps it too. Bit 0 (EXIT, never a signal) is
	// kNeedsASubshell. 0 when there is nothing, which is the common case.
	[[nodiscard]] uint64_t reset_by_subshell() const noexcept;
	// What spawn_signal_window cannot act out: any trap on a signal (#463).
	// Whether it runs or the subshell dies hangs on who sent the signal, and
	// the kernel does not always say. Where one is set, a command that a real
	// subshell would be the parent of gets one.
	[[nodiscard]] bool needs_a_subshell() const noexcept;
	static constexpr uint64_t kNeedsASubshell = 1;
	// SA_RESTART on every signal with a handler, or off: `wait` takes it off so a
	// trapped signal interrupts the waitpid it blocks in, and puts it back.
	void set_restart(bool on);

	[[nodiscard]] disposition disposition_of(int signo) const;
	// Ignored by this shell for itself: a command starts with the default.
	[[nodiscard]] bool ignored_for_itself(int signo) const noexcept;
	// Whether any trap, EXIT included, has a command to run: the one thing that
	// keeps a subshell alive past its last command (#306). An ignore does not,
	// since SIG_IGN crosses exec.
	[[nodiscard]] bool any_handler() const;
	// zsh's `( )`, `$( )` and `&` list none of the handlers they came with; a
	// stage of a pipeline does.
	[[nodiscard]] bool hidden_from_zsh(int signo) const noexcept { return _entries[signo].hidden; }
	// The recorded command. Non-empty even after a subshell reset the disposition to
	// default, because `trap` must still REPORT what it inherited - see
	// reset_for_subshell.
	[[nodiscard]] std::string_view trap_command(int signo) const;

	// Signals that arrived since the last check. Consumed by the executor between
	// commands; returns false when there is nothing pending, which is the common
	// case and must stay cheap.
	[[nodiscard]] bool take_pending(int& signo);
	[[nodiscard]] bool any_pending() const;
	// Whether a signal with a trap waits to be taken. SIGINT is not asked about:
	// at the prompt it is the line editor's first. SIGCHLD counts with `child`.
	[[nodiscard]] bool trap_owed(bool child) const;
	// Whether `signo` in particular has arrived and not yet been taken, WITHOUT
	// taking it (#179). A builtin that waits - `tail -f` - asks this on each wake
	// to answer 130 for a SIGINT, and leaves the flag for the command boundary,
	// which is where the trap or the interactive default still has to run.
	[[nodiscard]] bool pending(int signo) const;

	// Records a signal the shell must ACT ON but did not RECEIVE (#159).
	//
	// One caller, and it should stay one: a foreground child that died of SIGINT
	// after the terminal was handed to it (#158 decision 1). The keyboard
	// interrupt went to the child's process group, which no longer contains the
	// shell, so the handler never ran - and everything the shell owed that signal
	// went unpaid with it. Both halves: a user's INT trap, which dash and zsh fire
	// and #98 decision 3 already chose to fire; and, with no trap set, #52's
	// interactive default abandoning the rest of the line, which dash, zsh and
	// bash all do. What is owed is decided by the DISPOSITION, not here - see
	// tree_walking_executor::note_interrupt_after_handoff.
	//
	// THE SAME FLAG THE HANDLER WRITES, on purpose. #33's discipline is that the
	// body runs between commands and nowhere else, so a synthesized delivery that
	// took any other route would be a second timing to get wrong. This one is
	// indistinguishable from a real arrival by the time run_pending_traps sees it.
	void note_pending(int signo);
	// A builtin let in what is pending while it ran: `kill` to the shell itself, or
	// a `wait` that a signal cut short. zsh runs the trap inside the builtin, whose
	// own status then stands (#535).
	void note_in_builtin() noexcept { _in_builtin = _in_builtin || any_pending(); }
	[[nodiscard]] bool take_in_builtin() noexcept { return std::exchange(_in_builtin, false); }
	// A signal taken at a command boundary that cannot be dealt with there - in a
	// layer, or inside its own trap. Pending again, but no longer fresh: it was
	// there before the next command, whose waits it does not end.
	void defer_pending(int signo);
	// `pending`, for one that arrived since the last command boundary.
	[[nodiscard]] bool fresh(int signo) const;

	// Drops `signo`'s pending flag without acting on it (#259). One caller: a
	// Ctrl-C the line editor answered itself - by interrupting the program a
	// Lua key binding waits on - and that therefore owes the shell no cancel,
	// no 130 and no trap. Left set, it would abandon the next command.
	void discard_pending(int signo);
	// Behind the handler of a new trap on SIGCHLD.
	void silence_host_children();

	// A subshell resets traps to default EXCEPT those set to ignore, which stay
	// ignored. That asymmetry is easy to miss and is exactly what several
	// conformance cases test.
	void reset_for_subshell(bool pipeline_stage = false);

	// POSIX XCU 2.11: when job control is DISABLED, a command started
	// asynchronously has SIGINT and SIGQUIT set to ignore. Without job control
	// there is no other way to keep a keyboard interrupt aimed at the foreground
	// job from also killing everything running in the background.
	//
	// It applies at subshell entry, so a `trap` inside the async list still wins -
	// which is the order the conformance suite checks.
	void ignore_interrupts_for_async();

	// THE SIGNALS THAT END A SCRIPT IN ORDER (#536), while its EXIT trap has an
	// action. bash runs the trap and dies of the signal; zsh does so for SIGHUP
	// alone, and exits with 1; dash dies. The handler only leaves a note, as a
	// hang-up of a session's does: every wait ends (hung_up), the commands unwind,
	// and run_exit_trap finds it. SIGQUIT is ignored meanwhile, as both shells
	// always do; from the start on it would cost every shell a sigaction.
	//
	// Not caught, though bash does: SIGPROF, SIGABRT and what a fault raises (ILL,
	// TRAP, EMT, FPE, BUS, SEGV, SYS). A crash of the shell is to be one.
	//
	// Nothing where the interactive defaults are in force. A subshell with an EXIT
	// trap of its own has it as the shell has.
	enum class exit_signals : uint8_t { none, hangup, all };
	void set_exit_signals(exit_signals which) noexcept {
		_exit_signals = which;
		sync_exit_signals();
	}
	// After a change of the EXIT trap, or of whose table this is.
	void sync_exit_signals() noexcept {
		const bool armed = _entries[kExitTrap].how == disposition::handler &&
		                   _exit_signals != exit_signals::none && !_interactive_defaults;
		// Once one has come, the shell is on its way out.
		if (armed || (_armed != 0 && !hung_up_now())) [[unlikely]]
			arm_exit_signals(armed);
	}
	// The one that came and is ending the shell, or 0.
	[[nodiscard]] int ended_by() const noexcept;
	// SIGINT is the shell's end only where a program it waited for did not take
	// the key for itself, so it is recorded like a trapped one.
	[[nodiscard]] bool interrupt_ends_shell() const noexcept;
	void end_by_interrupt() noexcept;
	// Waits are waits again, for the EXIT trap: taken for good, with every
	// disposition back, so a second signal ends the trap too; or held for a
	// layer's or a function's, after which the shell goes on ending.
	void take_end() noexcept;
	[[nodiscard]] static int hold_end() noexcept;
	void resume_end(int signo) noexcept;

	// SIGHUP ends the shell in order (#460): the session asks for it, and the
	// signal is recorded instead of killing - see hung_up. A trap or an ignore
	// of the user's wins, as over the other interactive defaults.
	void set_catches_hangup();

	// POSIX XCU 2.11, the other half: a signal that was ALREADY IGNORED when a
	// NON-INTERACTIVE shell was invoked cannot be trapped or reset, for the whole
	// life of that shell. True for exactly those signals, and set_trap, set_ignore
	// and reset are all no-ops for them (issue #37).
	//
	// This is a THIRD axis, independent of the two an entry already carries. The
	// DISPOSITION is what this shell has asked for, and a subshell changes it. The
	// recorded COMMAND TEXT outlives a disposition that has reverted. This fact is
	// about how the PROCESS started: it is fixed in the constructor and nothing can
	// change it afterwards, which is why it is not a fourth disposition value.
	[[nodiscard]] bool cannot_be_trapped(int signo) const;

	// The rule above is scoped to a non-interactive shell, so this mirrors
	// shell_state's flag. A mirror rather than a parameter on set_trap, because the
	// constructor captures the entry dispositions BEFORE main() has decided whether
	// the shell is interactive; and not a back-pointer, because signal_state is a
	// member of the very state it would point at.
	//
	// It also turns the interactive DEFAULTS on, which is why it is no longer a
	// one-liner: the two are separate axes and the difference is load bearing, see
	// drop_interactive_defaults.
	void set_interactive(bool v);

	// POSIX XCU 2.11, the third part: an interactive shell IGNORES SIGQUIT and
	// SIGTERM and CATCHES SIGINT, so that a keyboard interrupt or a stray `kill`
	// abandons the command being run instead of ending the session. It applies only
	// where no trap has been set - an explicit `trap` wins - and only to those three
	// signals, which is why sighup5/6-p.tst and sigurg5/6-p.tst are the canaries
	// that say the rule did not spread (issue #52).
	//
	// A SEPARATE AXIS from _interactive, and not a term in cannot_be_trapped's
	// predicate, because a subshell keeps one and loses the other. A subshell of an
	// interactive shell is still allowed to trap a signal ignored on entry - #37's
	// rule stays lifted, and sigint6-p.tst's `ignore -> clear` subshell case needs
	// it - while the DEFAULT ACTION belongs to the process that reads commands and
	// has a prompt to return to. sigint5-p.tst requires exactly that split: the same
	// `kill` spares the shell in `main` context and kills it in `subshell`.
	void drop_interactive_defaults();
	// Puts them back. The one caller is `exec` FAILING on an interactive shell: it
	// reports and carries on, so the shell it carries on as must still be the one
	// POSIX describes.
	void restore_interactive_defaults();
	// Whether they are in force in this process.
	[[nodiscard]] bool interactive_defaults() const noexcept { return _interactive_defaults; }

	// True when `signo` has arrived and the interactive default - or, under bash's
	// EXIT trap, interrupt_ends_shell - is all there is to
	// answer it, so the executor must abandon the command it is running rather than
	// run a trap or die. Only SIGINT ever gets here: SIGQUIT and SIGTERM are
	// SIG_IGN under the same rule, so they never arrive at all.
	[[nodiscard]] bool interrupts_command(int signo) const;

	// True when this process CATCHES `signo` - a trap's handler, or the
	// interactive default - so that its arrival is noted and not fatal. False in
	// a subshell of the interactive shell with no trap, which dies of SIGINT.
	[[nodiscard]] bool catches(int signo) const;

	// True when a command this shell execs must INHERIT SIG_IGN for `signo`: a user
	// `trap '' SIG`, or an ignore this process was given on entry and has never
	// replaced (#37). False for everything else - the default action, a `trap 'cmd'`
	// (a handler, which execve resets anyway) and, the case this exists for, an
	// ignore some other layer of this process imposed on itself without telling the
	// shell. The interactive host ignores SIGPIPE for its own sake (ui/loop.cpp),
	// and SIG_IGN is the one disposition that survives execve, so without this every
	// command an interactive lesh ran inherited an ignored SIGPIPE and `yes | head -1`
	// said `yes: stdout: Broken pipe`. zsh and bash hand their commands the default.
	//
	// THE KERNEL CANNOT ANSWER THIS, which is why it is asked here: the host's ignore
	// and a user's look the same to `sigaction`. This class already holds both
	// facts that tell them apart - the entry disposition, captured in the
	// constructor before any host exists, and the trap table - so the runtime needs
	// nothing from the ui layer to make the decision.
	//
	// ONE RULE, TWO READERS: `become_command` resets SIGPIPE by it before execve, and
	// the extension seam answers every leshnici builtin's broken pipe by it (1 where
	// an exec'd utility would see EPIPE, 141 where it would be killed, #233), so the
	// two cannot drift.
	[[nodiscard]] bool ignore_reaches_command(int signo) const;

	// The signals a forked child sets to SIG_DFL on its way to execve, as a set
	// that `posix_spawnattr_setsigdefault` can take (#290). Two of
	// `become_command`'s resets live here: the interactive defaults that
	// `drop_interactive_defaults` takes off SIGINT, SIGQUIT and SIGTERM, and
	// SIGPIPE by `ignore_reaches_command`. The third, the stop signals, is
	// owed only with a terminal, and a spawn without a fork never has one.
	//
	// A caught signal may be in the set or not: exec resets a handler to the
	// default either way. What the set must never hold is an ignore that a
	// command inherits, and what it must always hold is an ignore that it
	// does not.
	void command_defaults(sigset_t& out) const;

	// Name to number, accepting `INT`, `SIGINT`, `2`, and `EXIT`. Returns -1 when
	// the name is not recognised - and "not recognised" is a real answer, not a
	// gap: the conformance suite probes `trap : RTMAX RTMIN` and SKIPS its
	// real-time cases when the shell rejects them, so claiming a signal the
	// platform does not have would turn skips into wrong passes.
	[[nodiscard]] static int signal_number(std::string_view name);
	// Number to name, without the SIG prefix. Empty for a number the platform has
	// no name for. The table behind both is built from what the PLATFORM defines
	// rather than from a list typed by hand - see signals.cpp, which is where the
	// bug was that made SIGURG unreachable.
	[[nodiscard]] static std::string_view signal_name(int signo);
	// `trap`'s conditions: every signal_number name, ZERR and ERR, and DEBUG.
	[[nodiscard]] static int trap_condition_number(std::string_view name);
	// The name `trap` lists `signo` under.
	[[nodiscard]] std::string_view trap_condition_name(int signo) const;

private:
	void install(int signo);

	struct entry {
		disposition how = disposition::default_action;
		bool hidden = false;  // see hidden_from_zsh
		lesh::tl::string command;
		// Ignored when this PROCESS started, read from the kernel in the constructor.
		// A plain bool and not volatile sig_atomic_t: nothing in signal context ever
		// looks at it - the readers are this class and the `trap` builtin, both of
		// which run between commands like every other part of the shell.
		bool ignored_on_entry = false;
		// The SIG_IGN this process was GIVEN is still what the kernel holds, because
		// nothing this shell installed has replaced it. Starts equal to
		// ignored_on_entry and only ever goes false, in install().
		//
		// It is not a second spelling of that flag: `trap - INT` in an INTERACTIVE
		// shell whose SIGINT arrived ignored genuinely reverts to the default action
		// (#37 lifts its rule for an interactive shell), so a subshell of that shell
		// must die - while a subshell of one that never touched SIGINT must keep the
		// SIG_IGN it inherited and survive. `how` is default_action in both cases and
		// cannot tell them apart; this is what does.
		bool inherited_ignore_stands = false;
		// A TRAPxxx function's trap: see set_function_trap.
		bool function = false;
		// `trap '' SIG` was refused (cannot_be_trapped). With `command`, what the
		// script asked for, which dash lists though it has no effect.
		bool refused_ignore = false;
		// EXIT only: see exit_level.
		uint32_t level = 0;
	};

public:
	// A SUBSHELL IN THIS PROCESS (#331 phase 2, shell_state's layer) changes the
	// trap TABLE and leaves the KERNEL alone: the process is still the parent,
	// whose handlers must stay installed so a signal it traps waits, pending, for
	// the command boundary after the layer. So the layer saves the table, resets
	// it as `reset_for_subshell` would - minus every sigaction and minus dropping
	// the pending flags, which are the process's - and puts it back.
	class saved_table {
	public:
		[[nodiscard]] bool taken() const noexcept { return !_entries.empty(); }

	private:
		friend class signal_state;
		lesh::tl::vector<entry> _entries;
	};
	void save(saved_table& out) const { out._entries = _entries; }
	// `reset_for_subshell`'s table half: a handler reverts to the default action,
	// its text kept; an ignore stays.
	void reset_handlers_in_table() noexcept;
	// The table as `saved` holds it, `saved` emptied. The kernel was never
	// told about the layer's table, so it already holds what this puts back.
	void restore(saved_table& saved) noexcept;
	// While a layer is open, `trap` records intent only (ksh93u+m's I19/I20):
	// `trap '' SIG` there must not make the kernel discard a signal sent to
	// `$$`, and a handler the layer sets must not catch one - the parent's
	// handler stays installed, and the signal waits, pending, for the parent.
	void set_table_only(bool on) noexcept { _table_only = on; }
	// A child forked inside a layer (#331 phase 4): the kernel's dispositions
	// made what this table says, and the parent's pending signals dropped.
	// `before` is the table the outermost layer saved, if one did.
	void adopt_table_in_child(const saved_table* before);

private:
	void arm_exit_signals(bool armed) noexcept;
	[[nodiscard]] static bool hung_up_now() noexcept;
	void forget_end() noexcept;
	// The caught ones and SIGQUIT, as bits of g_caught's kind, while armed.
	uint64_t _armed = 0;
	exit_signals _exit_signals = exit_signals::none;

	// True when the interactive defaults are installed: see
	// drop_interactive_defaults for why this is not _interactive.
	void set_interactive_defaults(bool on);
	// True when `signo` is one of the three POSIX names and the interactive default
	// is in force for this process. Says nothing about whether a trap has been set,
	// which is the caller's business.
	[[nodiscard]] bool interactive_default(int signo) const;

	lesh::tl::vector<entry> _entries;
	bool _interactive = false;
	bool _interactive_defaults = false;
	bool _catches_hangup = false;
	bool _err_spelling = false;
	bool _entry_ignores_stay = false;
	bool _restart_off = false;
	// Inside a layer: a trap changes the table and never the kernel (see
	// saved_table).
	bool _table_only = false;
	// reset_for_subshell's and reset_handlers_in_table's DEBUG: bash's reverts.
	void reset_debug_for_subshell() noexcept;
	// debug_trap()'s byte, kept from the DEBUG entry and the preset.
	uint8_t _debug = 0;
	uint8_t _call_traps = 0;
	uint8_t _inherited = 0;
	bool _debug_bash = false;
	bool _debug_set = false;
	bool _in_builtin = false;  // see note_in_builtin
	void note_debug_set() noexcept;
	void sync_debug() noexcept {
		_debug = _entries[kDebugTrap].how != disposition::handler ? 0
		         : !_debug_bash                                   ? kDebugList | kDebugSubshell
		         : (_inherited & kCallDebug) != 0                 ? kDebugNode | kDebugSubshell
		                                                          : kDebugNode;
		_call_traps = _debug_bash ? _inherited & kCallArguments : 0;
		if (_debug_bash)
			for (const uint8_t bit : {kCallDebug, kCallErr, kCallReturn})
				if (_entries[call_trap_condition(bit)].how == disposition::handler)
					_call_traps |= bit;
	}
};

// Set by the installed handler, checked by the executor. Free functions with
// internal linkage in the .cpp would be cleaner, but a signal handler cannot
// reach a member, so this is the one place a global is the right answer.
extern volatile sig_atomic_t g_pending[kMaxSignal];
// NON-ZERO WHEN SOME SLOT OF g_pending MAY BE SET (#327), so the check after
// every command is one load instead of a scan of kMaxSignal slots. Written by
// the handler after the slot, and cleared by take_pending before its scan, so a
// delivery during a drain is never lost. It may be set with every slot clear - a
// writer that clears one slot directly (run_extension's SIGPIPE) leaves it -
// and the next take_pending then answers false and clears it. It is never clear
// while a slot is set, except for the instant inside take_pending.
extern volatile sig_atomic_t g_any_pending;
// Where the handler writes a byte for the line editor of process
// `g_wakes_prompt_of`, which may be about to sleep in `poll` (#488); -1 for none.
extern volatile sig_atomic_t g_prompt_wake;
extern volatile sig_atomic_t g_wakes_prompt_of;

// SIGPIPE WHEN ITS RULE IS THE DEFAULT ACTION (#233). The shell does not hold
// SIG_DFL for it but a handler that BEHAVES as SIG_DFL - it ends the process the
// way the signal would, from inside the handler - except while a leshnici
// coreutils builtin is running in this process. There it only sets
// `g_pipe_caught`, the failing write returns EPIPE, and the builtin ends as the
// external it replaces would have ended, seen from the shell: status 141, and the
// shell lives. See `run_extension` in builtins.cpp, which is the one owner.
//
// ZERO COST PER CALL: no mask, no syscall. The window is two stores around the
// builtin, and nothing happens on a write until one fails. A caught handler is
// reset to SIG_DFL by execve, so an external command gets the default for free.
//
// `g_pipe_owned` is non-zero for exactly that window; `g_pipe_caught` is what the
// handler sets inside it, and only there. A user's `trap 'cmd' PIPE` is still the
// plain flag-setting handler and `trap '' PIPE` still SIG_IGN; this is installed
// only where the shell's own records say the default action.
extern volatile sig_atomic_t g_pipe_owned;
extern volatile sig_atomic_t g_pipe_caught;

// A SIGNAL THAT WOULD HAVE ENDED THE COMMAND A LESHNICI BUILTIN STANDS IN FOR
// (#470): SIGINT, SIGQUIT, SIGTERM or SIGHUP, caught by the shell while the
// builtin runs - by a trap or, at a prompt, by the shell's own handling. The
// external in its place has the default action and dies; the builtin stops
// waiting, says nothing more and answers 128 + the signal, and the trap runs at
// the command boundary, where the signal is still pending.
//
// 0 while there was none. Only what arrives inside the window counts: a signal
// still pending when a trap action runs `cat` is not that `cat`'s.
extern volatile sig_atomic_t g_utility_ended;
// In the last stage of a pipeline at a prompt (#523) the key goes to the stages
// before it, and the shell hears of it from their SIGCHLD: then it is kAskStage,
// and whether they had one is asked of the executor.
inline constexpr int kAskStage = -1;
[[nodiscard]] bool stage_ends_utility() noexcept;
[[nodiscard]] inline bool utility_ended() noexcept {
	return g_utility_ended != 0 && (g_utility_ended != kAskStage || stage_ends_utility());
}
// CTRL-Z IN THE MIDDLE OF A READER (#484). `cat big` at a prompt runs in the
// shell, which cannot stop. So where it would read its next block the shell
// forks: the child returns from the same call with everything the builtin had,
// stops itself, and is the job. The parent sees the end of its input and
// writes no more, as when a signal ended it, and the executor enters the job.
//
// THE EXECUTOR OFFERS IT, for one call of a builtin that changes nothing in the
// shell; the utility_window of that call takes the offer, so nothing the
// builtin runs in turn has it, and no builtin that follows. A script makes no
// offer, and pays for the look at `g_key_stop` before each block.
struct stoppable_reader {
	void* self = nullptr;
	// Forks. In the child it calls `goes_on_as_a_job`, in the parent
	// `went_to_a_job`; neither when it may not or cannot, and the key waits for
	// the line's next job.
	void (*stop)(void* self) = nullptr;
	// The child's end, with the builtin's status.
	void (*leave)(void* self, int status) = nullptr;
};
extern volatile sig_atomic_t g_key_stop;  // a Ctrl-Z that no job has yet
void offer_stop(const stoppable_reader* reader) noexcept;
inline void withdraw_stop() noexcept { offer_stop(nullptr); }
// Before a block is read, when `g_key_stop` is set.
void stop_reader() noexcept;
void goes_on_as_a_job() noexcept;
void went_to_a_job() noexcept;
// In that child when the whole stage of a pipeline goes on in it (#523): the
// reader ends as it always does.
void goes_on_in_a_stage() noexcept;
// Whether a reader runs that took the offer.
[[nodiscard]] bool reader_can_stop() noexcept;
// Whether `signo` is one of the four.
[[nodiscard]] bool ends_a_utility(int signo) noexcept;

// THE SHELL RUNS THE LAST STAGE OF A PIPELINE AT A PROMPT (#523), and the stages
// before it own the terminal: what a key does to them is what the shell hears of
// it. While `g_stage_watch` is set, every SIGCHLD - and a Ctrl-Z or Ctrl-\\ that
// came to the shell itself - leaves `g_stage_news`, sets g_any_pending and cuts the
// wait the shell is in, as a trapped signal does. The executor looks at the
// stages from its next boundary or from that wait (look_at_stages).
extern volatile sig_atomic_t g_stage_watch;
extern volatile sig_atomic_t g_stage_news;
// A child of the stage is, or is about to be, in their group, which then keeps the
// terminal without them.
extern volatile sig_atomic_t g_stage_beside;
// Async-signal-safe.
void note_stage_news() noexcept;
// From every SIGCHLD handler: one load when no such stage runs.
inline void stage_child_changed() noexcept {
	if (g_stage_watch != 0) [[unlikely]]
		note_stage_news();
}
// For the length of the stage. Nested: a trap's or a hook's pipeline.
class stage_watch {
public:
	// `ends_utility` answers the signal that ends a leshnici builtin, or 0.
	// `pids` are the stages before it, which have the terminal `tty`.
	stage_watch(const signal_state& signals, std::span<const pid_t> pids, int tty,
	            int (*ends_utility)(void* self), void* self) noexcept;
	~stage_watch() { stop(); }
	stage_watch(const stage_watch&) = delete;
	stage_watch& operator=(const stage_watch&) = delete;
	void stop() noexcept;
	// In the handler. With no stage left the terminal is the shell's at once: a key
	// would come to nobody. And while Lua runs, which nothing else can stop, one that
	// died of a Ctrl-C is the shell's own Ctrl-C.
	static void look() noexcept;

private:
	std::span<const pid_t> _pids;
	int _tty;
	stage_watch* _outer_watch;
	bool _on = true;
	bool _bit = false;  // of g_caught, SIGCHLD's: waits are to be armed
	bool _stops = false;  // SIGTSTP is caught for it: a hook's, with no line open
	struct sigaction _stop_was{};
	sig_atomic_t _outer;
};
// Whether `pid` is on its way out: its descriptors may be closed, and so its
// pipe at its end, before it can be waited for.
[[nodiscard]] bool process_is_leaving(pid_t pid) noexcept;
// A Ctrl-Z or Ctrl-\\ that came to the shell and that no job took: taken.
[[nodiscard]] bool take_key_stop() noexcept;
[[nodiscard]] bool take_key_quit() noexcept;

// A WAIT THAT A CAUGHT SIGNAL ENDS WHEREVER IT LANDS (#472). A signal between
// the last look at the flags and the entry into a blocking call has already run
// its handler, and there is nothing left to interrupt the call. So the handler
// takes away what the call is about to wait for:
//
//   - a DESCRIPTOR, to read or to poll: /dev/null is put in its place, which
//     is at its end at once. The destructor puts the descriptor back;
//   - a PATH, to open: it becomes the empty string, and the open fails at once.
//     Nothing on the disk or at the other end of a fifo notices.
//
// So: make one, look at the flags, make the call. A signal before the look is
// seen by it, and one after it ends the call. `cut()` says that it happened: what
// the call answered then means nothing, unless it is a byte or a descriptor.
//
// It covers a signal the shell records (signal_state::install), and no other.
// Nested, the inner frame's goes first: they are frames of one stack.
//
// A few stores, and one load when nothing is caught. The one thing it needs is
// a free descriptor when the signal comes; in a shell with none left the wait
// ends as it did before, only if the signal found it waiting.
extern uint64_t g_caught;  // bit `signo` - 1 where the kernel has a recording handler

class interruptible_wait {
public:
	interruptible_wait() noexcept = default;
	explicit interruptible_wait(int fd) noexcept {
		if (g_caught != 0 && fd >= 0)
			arm(fd, nullptr);
	}
	explicit interruptible_wait(char* path) noexcept {
		if (g_caught != 0)
			arm(-1, path);
	}
	~interruptible_wait() { finish(); }
	interruptible_wait(const interruptible_wait&) = delete;
	interruptible_wait& operator=(const interruptible_wait&) = delete;

	[[nodiscard]] bool cut() const noexcept { return _cut != 0; }
	// Puts back what the handler took. The destructor's work, once.
	void finish() noexcept {
		if (_armed)
			disarm();
	}

private:
	friend class utility_window;
	friend void cut_waits(bool ends_utility) noexcept;

	void arm(int fd, char* path) noexcept;
	void disarm() noexcept;
	void take_away() noexcept;

	interruptible_wait* _outer;
	char* _path;
	int _fd;
	volatile int _saved = -1;
	volatile int _flags = 0;
	volatile int _cut = 0;
	char _first;
	bool _armed = false;
	// utility_window's: standard output, for the length of the builtin.
	bool _window = false;
};

// LUA RUNS, AND CTRL-C STOPS IT (#423): called by SIGINT's handler once it has
// recorded one, null whenever no Lua is running. See lua/runaway_guard.h.
extern void (*volatile g_on_interrupt)() noexcept;

// ONE CALL OF `tick`, in SIGPROF's handler, after `microseconds` more of this
// process's CPU time (`setitimer(ITIMER_PROF)`), so an idle shell has none and
// nothing that waits is interrupted. A child made by fork or posix_spawn does
// not get the timer; an exec in place would, and drop_interactive_defaults
// stops it. May be called in `tick`. False when SIGPROF is not the shell's to
// take: a trap, or an ignore.
[[nodiscard]] bool arm_cpu_tick(void (*tick)() noexcept, long microseconds) noexcept;
[[nodiscard]] bool cpu_tick_armed() noexcept;
// Whoever asked for ticks goes: none comes, and SIGPROF is at its default again.
void release_cpu_tick() noexcept;

#ifndef NDEBUG
// Tests only: called between the look and the call, where a signal used to be
// lost.
extern void (*g_before_blocking)();
#endif

inline void before_blocking() noexcept {
#ifndef NDEBUG
	if (g_before_blocking != nullptr)
		g_before_blocking();
#endif
}

// `read(2)`, ended by EINTR when `stop()` says so or a recorded signal comes,
// even before the read has begun.
template <class Stop>
[[nodiscard]] ssize_t read_unless(int fd, void* into, std::size_t size, Stop stop) noexcept {
	interruptible_wait wait{fd};
	if (stop()) {
		errno = EINTR;
		return -1;
	}
	before_blocking();
	const ssize_t got = ::read(fd, into, size);
	if (got > 0 || !wait.cut())
		return got;
	wait.finish();
	errno = EINTR;
	return -1;
}

// `open(2)`, the same. `path` is written to by the handler, and is whole again
// afterwards.
template <class Stop>
[[nodiscard]] int open_unless(char* path, int flags, mode_t mode, Stop stop) noexcept {
	interruptible_wait wait{path};
	if (stop()) {
		errno = EINTR;
		return -1;
	}
	before_blocking();
	const int fd = ::open(path, flags, mode);
	if (fd < 0 && wait.cut())
		errno = EINTR;
	return fd;
}

// The window `run_extension` holds around such a builtin. Nothing but one load
// when none of the four is caught. Otherwise, for its length:
//
//   - their handlers lose SA_RESTART, so a blocked call returns;
//   - standard output, unless it is a file, is an interruptible_wait of its
//     own. stdio goes on after a partial write, and would block again for the
//     rest; now that write fails.
class utility_window {
public:
	utility_window() noexcept;
	~utility_window() { (void)close(); }
	utility_window(const utility_window&) = delete;
	utility_window& operator=(const utility_window&) = delete;
	// Puts everything back. The signal that ended the builtin, SIGTSTP when it
	// went to a job, or 0. kInJob in that job: the caller ends it with `leave`.
	static constexpr int kInJob = -1;
	int close() noexcept;
	[[noreturn]] void leave(int status) const noexcept;

private:
	friend void goes_on_as_a_job() noexcept;
	friend void goes_on_in_a_stage() noexcept;
	friend void stop_reader() noexcept;
	// Both only where one of the four is caught: `_stdout._window`.
	const stoppable_reader* _reader;
	utility_window* _outer_stoppable;
	static constexpr int kSignals = 4;
	struct sigaction _was[kSignals];  // only where `_changed` has the bit
	unsigned _changed = 0;
	bool _open = true;
	bool _in_job = false;
	sig_atomic_t _outer_open;
	sig_atomic_t _outer_ended;
	interruptible_wait _stdout;
};

// A COMMAND SPAWNED FROM A LAYER HAS THIS SHELL AS ITS PARENT (#434), where a
// forked `$( )` gave it a subshell whose traps were reset and whose
// interactive defaults were dropped. So `sh -c 'kill -s TERM $PPID'` signalled
// the subshell, which died of it, and the shell never saw it. While such a
// command runs, this window stands in for that subshell - for the interactive
// defaults only, the SIGINT, SIGQUIT and SIGTERM of a shell with no trap. A
// shell with a trap on any signal forks the subshell (#463,
// signal_state::needs_a_subshell):
//
//   - every signal of `caught` is swapped to an SA_SIGINFO recorder
//     that writes the signal, its sender (si_pid, si_code) and which child of
//     this shell the sender is below into a fixed ring - async-signal-safe,
//     nothing else. The interactive host's handler is taken aside, and so is
//     the SIG_IGN of SIGQUIT and SIGTERM. The recorder blocks nothing (SA_NODEFER,
//     empty sa_mask): on Darwin a signal sent while it is held never gets its
//     sender written (below).
//   - WHO SENT IT is asked at the delivery, in the handler (#450): the parent
//     chain, of the kernel. No wait has to wake for it, so it is the same for
//     a command, a pipeline and one that closed its output, and it is the
//     earliest the shell can ask - `/bin/kill` from another terminal has
//     exited long before a pipeline ends.
//   - close(), which first puts every disposition back, decides outside signal
//     context, per recorded signal: a sender that is one of `children`, or was
//     below one of them, is the command's - the subshell got it.
//     A signal whose default action kills ends the body: close() returns it
//     and the caller ends the layer with 128+signo, as phase 3's SIGINT
//     containment does; a default-ignore one (CHLD, URG, WINCH, CONT, ...)
//     does nothing. Neither runs the shell's trap. Every other sender - the
//     terminal (si_pid 0 on Linux, its emulator on Darwin), another process -
//     is re-delivered to this process
//     with raise(), now that its own disposition is back: the trap runs at its
//     usual point, the host hears its Ctrl-C, an interactive ignore ignores.
//   - a signal that also KILLED the command (close()'s `died_of`, from the
//     wait) went to the process group (#445): the terminal's Ctrl-C, an
//     outsider's killpg, the command's own `kill -s TERM 0`. The subshell got
//     a copy and so did the shell: the body ends AND the signal is
//     re-delivered, whoever sent it. A command that sends the same signal to
//     $PPID and then to itself reads the same, and the trap runs once more
//     than it should. A command that ignores or catches the signal it sends
//     the group reads as one that sent it to $PPID, and the trap does not run
//     where the forked lane's does: the kernel records the two alike.
//
// The edges: a signal that lands before the swap, or after the restore, meets
// the shell's own disposition, as any signal outside the window does. A
// sender that has exited before the handler asks is UNKNOWN (below) - unless
// it is one of `children` itself, whose pid is enough. A killpg is not one
// step: the kernel signals the members one after another, and one that dies of
// its copy can be reaped, and the body finished, before the shell's copy is
// sent. That copy then meets the shell's own disposition, as in every other shell. Darwin goes newest first, so a command
// whose `kill -s TERM 0` kills it is usually dead before the subshell or the
// shell is signalled: in a plain C program the parent got its copy in 8 tries
// of 100, and the forked lane varies the same way. A SIGQUIT the command sends
// is 131 with no core.
//
// DARWIN'S siginfo IS ONE SLOT PER PROCESS (#442). XNU writes the sender into
// the target's proc at send time - only when the signal is not held there -
// and hands that slot to whichever caught signal is delivered next, clearing
// it; a child's exit overwrites it with the child's pid and CLD_* code. So:
//   - two signals pending together (the command sent both before the shell
//     ran) are delivered lowest number first: the first gets the slot, the
//     next si_pid 0 with si_code 0;
//   - a signal the shell has not taken when a child exits - the command, or a
//     background job - reads as that child's exit (a CLD_* code), whoever sent
//     it (#445). `kill $PPID` and exit, and an outsider's kill just before the
//     command exits, leave the same slot, the same kqueue events and the same
//     wait status: there is nothing to tell them apart by.
//     In both the sender is UNKNOWN, as is one that has exited (#450). It
//     takes a shell that gets no CPU between the command's kill and its exit:
//     none in 1500 on a quiet machine, 10% on a busy one. The rule: the
//     command's when anything else this window recorded was, else BOTH get it
//     (#463). The body ends, and the shell ignores its copy of a QUIT or a
//     TERM. A SIGINT that a child's exit wrote over is re-delivered only when
//     the command heard a signal too (getrusage), as the terminal's would be.
//   - the order is not the ring's: the subshell died of the FIRST signal sent,
//     so with two or more signals caught the window registers them on a
//     kqueue (EVFILT_SIGNAL fires at send time, in send order) and close()
//     ends the body with the first one sent that was the command's.
// Linux queues one siginfo per pending signal, so only a sender that has
// exited is unknown there;
// the order stays the ring's, lowest number first for a batch.
//
// One window at a time: one opened while another is open is inert, and the
// outer one decides. Costs two sigaction calls per signal in `caught` - on
// Darwin with two or more, also a kqueue, a kevent64 and a close, and one more
// kevent64 when the command sent two killing signals - and nothing at all when
// it is 0.
class spawn_signal_window {
public:
	explicit spawn_signal_window(uint64_t caught) noexcept;
	~spawn_signal_window();
	spawn_signal_window(const spawn_signal_window&) = delete;
	spawn_signal_window& operator=(const spawn_signal_window&) = delete;
	[[nodiscard]] bool open() const noexcept { return _caught != 0; }
	// Restores, decides, re-delivers the outsiders' signals. The signal that
	// ends the body, or 0. `table` is the layer's: a signal it ignores spares
	// the subshell. `died_of` is the signals that killed the
	// children, as death_bit() gives them from each wait.
	[[nodiscard]] int close(const pid_t* children, size_t count, const signal_state& table,
	                        uint64_t died_of = 0) noexcept;

private:
	void end_body(int signo, const signal_state& table) noexcept;

	uint64_t _caught = 0;
	// The command's killing signals, and the first of them in the ring's order
	// (when the kqueue has no order).
	uint64_t _command_kills = 0;
	int _ends = 0;
	long _heard = 0;  // signals_children_heard() before the command
	// Darwin, two or more signals caught: EVFILT_SIGNAL for each, which says
	// the order they were sent in. -1 otherwise.
	int _order = -1;
	struct sigaction _saved[64];
};

// The bit of the signal a waited-for child died of, 0 when it exited.
[[nodiscard]] inline uint64_t death_bit(int wait_status) noexcept {
	return WIFSIGNALED(wait_status) && WTERMSIG(wait_status) < 64
	           ? uint64_t{1} << WTERMSIG(wait_status)
	           : 0;
}

// WAITS FOR THE SIGCHLD OF A CHILD ALREADY REAPED (#445). Darwin makes a
// process a zombie, and so reapable, before it sends the parent its SIGCHLD. A
// `$( )` waits right after the end of its pipe, which is the middle of the
// child's exit, and on a loaded machine the reap can come first: the signal
// arrived up to 11 ms later, and a CHLD trap ran commands after the one it was
// owed after. Call it under a CHLD trap only, for a child started by the
// command being run, so nothing has taken its flag yet: it returns at once
// when the signal is there, as it almost always is. The bound is for the
// kernel's other rule - a reap discards a SIGCHLD that is still pending - and
// there the flag is set here.
void await_sigchld() noexcept;

// Called when a trap on SIGCHLD is set: the host has a child of its own that it has not
// waited for, and the trap is not to hear of that one (#515). Ends one such child and
// reaps it, false when there is none. See signal_state::silence_host_children.
inline bool (*reap_host_child)() noexcept = nullptr;

// The parent of `pid` as the kernel says now, -1 when there is no such
// process. Async-signal-safe once a window has been opened. Exposed for the
// tests of spawn_signal_window.
[[nodiscard]] pid_t parent_of(pid_t pid) noexcept;

// --- a key the job did not get (#458) ------------------------------------------
//
// A foreground job owns the terminal from the moment its first process has
// made its group and taken it. A Ctrl-C or Ctrl-Z typed after the Enter and
// before that goes to the shell's group, which the job has left or not joined:
// the shell heard the Ctrl-C and the command ran to its end, and a Ctrl-Z was
// gone. So the shell passes it on, from the handler, once.
//
// ONLY THE KEYBOARD'S: a `kill -INT <shell>` stays the shell's. Linux says
// which it is (SI_KERNEL). Darwin does not: a key's signal is sent in the name
// of whoever wrote it to the terminal's other side - the emulator, tmux, sshd -
// with the si_code a kill has. (Nobody's name is a key's too: the slot was
// emptied by another signal, see spawn_signal_window.) So there the sender is asked about, in the
// handler: a process that is gone, or that has this terminal, is no emulator;
// one above this shell, or with no terminal of its own, is. That leaves a
// daemon's `kill -INT` and one from the program that started the shell, and
// for those the time decides: later than kHandoffBound into the job, the key
// can only have come while the terminal was still the shell's.
//
// NEVER TWICE: the terminal signals its foreground group, so while the shell
// is in it the job is not. A child between its fork and its own group is in
// both, and is still this program: the handler finds itself in another process
// than the one that installed it, takes the default action, and no command
// starts to hear it again.
//
// A SUBSHELL RELAYS TOO. In `( a; b )` the key can come while `a` is on its way
// to its own group. The subshell died of it then, at its default SIGINT, and
// `a` ran on with nobody above it. So it catches the signal while `a` runs; the
// key may also come from the shell above, passing on its own.
//
// WHAT IS PASSED ON IS THE JOB'S AND NOT THE SHELL'S. It is not left pending:
// how the job ended says what the line does, as after any Ctrl-C
// (note_interrupt_after_handoff), and a command that catches it and exits
// lets the line go on.
class keyboard_relay {
public:
	keyboard_relay() noexcept = default;
	~keyboard_relay() { end(); }
	keyboard_relay(const keyboard_relay&) = delete;
	keyboard_relay& operator=(const keyboard_relay&) = delete;
	// Before the job's first fork: what arrives from here on is held. `tty` is
	// the shell's terminal. SIGTSTP, which the shell ignores, is caught for as
	// long as the relay lives, or the line it is in (open_line_for_keys), and no
	// child inherits that: fork_for_keys,
	// reset_job_control_signals and relay_ends_in_child put it back in a forked
	// one, stop_ignored_for_spawn around a posix_spawn.
	void begin(const signal_state& signals, int tty) noexcept;
	// Every process of the job is in `group`: what was held goes there now, and
	// what arrives later as it arrives.
	void to(pid_t group) noexcept;
	// The job was waited for. One held for a job that never started is the
	// shell's own.
	void end() noexcept;

	static constexpr int kHandoffBound = 1;  // seconds

private:
	bool _on = false;
	bool _stops = false;
	bool _dies = false;  // a subshell's SIGINT, caught for the relay's life
	struct sigaction _stop_was{};
};

// fork() for a child that a Ctrl-C or a Ctrl-Z must be able to end or stop from
// its first instruction. Both signals wait in the child until their default is
// in place there. Without that Darwin loses one now and then: a signal it has
// picked for the shell's handler, in a child that is just setting the default,
// is delivered to neither (one Ctrl-C in 100 in a C program of two calls). They
// wait in the parent as well, and there a signal held loses its sender: the
// child sends none before the parent listens again. A Ctrl-\\ is held over the
// fork alone; its default comes with the child's other resets.
[[nodiscard]] pid_t fork_for_keys() noexcept;

// fork() for every other child of the shell. Either way the child starts without
// the handlers that are this process's alone: `read`'s, which give the terminal
// back when the shell dies in it (#497).
[[nodiscard]] pid_t fork_shell() noexcept;
// Ends them in a child, with the signals held; null while there are none.
extern void (*g_drop_own_handlers)() noexcept;

// A Ctrl-C the keyboard relay holds for a job that has not started.
[[nodiscard]] bool interrupt_key_held() noexcept;

// SIGTSTP ignored again around a posix_spawn while a relay catches it: exec
// turns a caught signal into the default, and a command that is no part of the
// foreground job - one a callback starts while the shell waits - would then be
// stopped by a Ctrl-Z that every shell has it ignore. One test when none does.
class stop_ignored_for_spawn {
public:
	stop_ignored_for_spawn() noexcept;
	~stop_ignored_for_spawn();
	stop_ignored_for_spawn(const stop_ignored_for_spawn&) = delete;
	stop_ignored_for_spawn& operator=(const stop_ignored_for_spawn&) = delete;

private:
	bool _on = false;
	struct sigaction _was;
};

// In a forked child that goes on as a shell: the parent's relay is not its own,
// and SIGTSTP is ignored again. False where the child has defaulted it for the
// command it becomes.
void relay_ends_in_child(bool goes_on = true) noexcept;

// The same for a command in the SHELL'S OWN GROUP, a `$( )`'s: it shares the
// terminal's signals from its first instant, so only one that arrived before it
// existed was missed. Called once, when it has just been started (0 is a
// stage that is no process). The shell keeps its own copy, as it would have both.
void pass_missed_interrupt(const pid_t* children, size_t count) noexcept;

// From a SIGINT handler, before anything else is done with the signal: true
// when it was the job's, and is with it.
[[nodiscard]] bool relay_interrupt(const siginfo_t* info) noexcept;
// Ctrl-C read as a key (the kitty protocol), about to be raised by the shell.
void note_interrupt_key() noexcept;

// A CTRL-Z OR CTRL-\\ TYPED AHEAD (#483, #545), behind the Enter that starts a command:
// the editor takes VSUSP and VQUIT from the driver, so the shell has to deliver it. Asked for
// by the host before the line runs, done by the first keyboard_relay after it -
// the line's first job with the terminal - and forgotten when the line is over,
// so it never reaches a later line's job. The job stops before it reads a key.
//
// `note_` is for one the host has read. `look_for_` is for one that may still
// be on the terminal's queue: Darwin takes what was typed in raw mode again,
// signals and all, when a cooked terminal is asked how much there is. Linux
// never does, and the byte stays input there.
void note_stop_key() noexcept;
void note_quit_key() noexcept;
void look_for_stop_key() noexcept;
// True when a Ctrl-Z was noted and no job took it.
bool forget_stop_key() noexcept;

// A KEY BETWEEN THE ENTER AND THE JOB (#483). A line typed at the prompt has a
// cooked terminal before its first job is begun, and between two jobs, and a
// Ctrl-Z or Ctrl-\\ there goes to the shell alone: it is held, and the next
// keyboard_relay sends it to its job. (A Ctrl-C needs none of this: the shell
// always catches it.) `open_` comes before the terminal is cooked; `close_`
// when the line's last command is done, so that no hook's job gets the key;
// `end_` once the terminal is raw again. SIGTSTP is caught once for the line and
// not once for each of its jobs: two calls a line. SIGQUIT is caught for good
// by the session's first line.
void open_line_for_keys() noexcept;
void close_line_for_keys() noexcept;
void end_line_for_keys() noexcept;
// A line typed at the prompt is running: not a startup file, not a hook.
[[nodiscard]] bool line_open_for_keys() noexcept;
// The plain recorder behind a disposition this file installed with a siginfo,
// for the host's chain; null for any other.
[[nodiscard]] void (*recorder_behind(const struct sigaction& current) noexcept)(int);

// --- the terminal closed (#460) -------------------------------------------------
//
// A SIGHUP to an interactive session that neither traps nor ignores it. The
// shell leaves from its next command boundary, or from its prompt, and no wait
// holds it back: a foreground command is sent the signal and not waited for
// (tree_walking_executor::reap), as in zsh. The jobs that are left get theirs
// on the way out (session::leave_jobs).
[[nodiscard]] bool hung_up() noexcept;
// The signal: SIGHUP, or the one that ends a script (signal_state::exit_signals).
[[nodiscard]] int hung_up_by() noexcept;
// Whether a spawn_signal_window is open: a SIGHUP the command sent this shell
// ends a blocking wait with EINTR, and is not the shell's.
[[nodiscard]] bool signal_window_open() noexcept;
// The shell is leaving for it: waits are waits again, for the EXIT trap, and
// a second SIGHUP - closing a terminal can send two - changes nothing.
void hangup_taken() noexcept;
// Whether this is the disposition set_catches_hangup installs.
[[nodiscard]] bool records_hangup(const struct sigaction& current) noexcept;

// Every flag above back to the value a fresh image starts with: no trap
// pending, no SIGPIPE window open. For a forked child that becomes a new lesh
// without exec'ing one (#330), after its handlers are defaulted.
void forget_pending_signals() noexcept;

// The death the default action would have dealt: SIGPIPE back to SIG_DFL,
// unblocked, raised. No flush and no EXIT trap - a signal death runs neither.
// Async-signal-safe, because the handler calls it too.
[[noreturn]] void die_of_sigpipe() noexcept;
[[noreturn]] void die_of(int signo) noexcept;

} // namespace lesh::runtime
