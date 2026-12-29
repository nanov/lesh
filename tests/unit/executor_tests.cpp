#include "runtime/executor.h"

#include "runtime/builtins.h"
#include "runtime/signals.h"
#include "runtime/shell_state.h"
#include "substrate/process_room.h"
#include "substrate/stack_room.h"
#include "syntax/parser.h"

#include "interactive_signal_guard.h"
#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <deque>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <climits>
#include <functional>
#include <pthread.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

class ExecutorTest : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	// Each snippet on a FRESH executor over one shell state, so a function defined
	// by one snippet is still callable from the next.
	int run(std::string_view src) {
		// A copy that dies with this call: a function the snippet defines owns
		// its body (#234), so nothing may lean on the text outliving the run.
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source, grammar_from_state ? &state : nullptr);
		return ex.run(parsed);
	}
	// Parse with the grammar the state's preset asks for, as the shell does,
	// rather than POSIX's.
	bool grammar_from_state = false;

	// The standard output of `src`, taken through a FILE rather than a pipe: an
	// external command in the source writes to fd 1 directly, so intercepting
	// stdio would not see it.
	std::string capture(std::string_view src) {
		const std::string path = scratch.file("executor_capture.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } > ";
		wrapped += path;
		(void)run(wrapped);
		std::ifstream in{path};
		const std::string out{std::istreambuf_iterator<char>{in},
		                      std::istreambuf_iterator<char>{}};
		std::remove(path.c_str());
		return out;
	}
};

} // namespace

TEST_F(ExecutorTest, EmptyInputKeepsTheLastStatus) {
	state.set_last_status(7);
	EXPECT_EQ(run(""), 7);
}

TEST_F(ExecutorTest, SuccessfulCommandReportsZero) {
	EXPECT_EQ(run("/usr/bin/true"), 0);
}

TEST_F(ExecutorTest, FailingCommandReportsItsStatus) {
	EXPECT_EQ(run("/usr/bin/false"), 1);
}

TEST_F(ExecutorTest, CommandNotFoundIsOneTwentySeven) {
	EXPECT_EQ(run("/nonexistent/command/xyz"), 127);
}

TEST_F(ExecutorTest, FoundButNotExecutableIsOneTwentySix) {
	EXPECT_EQ(run("/etc/hosts"), 126);
}

TEST_F(ExecutorTest, AndOrShortCircuitsOnFailure) {
	// `false && x` must not run x.
	EXPECT_EQ(run("/usr/bin/false && /nonexistent/xyz"), 1)
		<< "status should be false's, not 127, proving the right side never ran";
}

TEST_F(ExecutorTest, AndOrRunsTheRightSideOnSuccess) {
	EXPECT_EQ(run("/usr/bin/true && /usr/bin/false"), 1);
}

TEST_F(ExecutorTest, OrShortCircuitsOnSuccess) {
	EXPECT_EQ(run("/usr/bin/true || /nonexistent/xyz"), 0);
}

TEST_F(ExecutorTest, OrRunsTheRightSideOnFailure) {
	EXPECT_EQ(run("/usr/bin/false || /usr/bin/true"), 0);
}

TEST_F(ExecutorTest, StatusIsRecordedForTheNextCommand) {
	run("/usr/bin/false");
	EXPECT_EQ(state.last_status(), 1);
}

TEST_F(ExecutorTest, SyntaxErrorReportsTwo) {
	EXPECT_EQ(run(";;"), 1) << "zsh: a parse error is status 1 (A01grammar)";
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run(";;"), 2) << "POSIX: a syntax error exits non-zero";
}

// --- shell state -------------------------------------------------------------

TEST(ShellState, InheritsTheProcessEnvironment) {
	shell_state state;
	std::string_view value;
	EXPECT_TRUE(state.lookup("PATH", value)) << "PATH should come from environ";
	EXPECT_FALSE(value.empty());
}

TEST(ShellState, SetAndLookupRoundTrip) {
	shell_state state;
	std::ignore = state.set("MY_VAR", "my value");
	std::string_view value;
	ASSERT_TRUE(state.lookup("MY_VAR", value));
	EXPECT_EQ(value, "my value");
}

TEST(ShellState, OwnsItsValuesRatherThanBorrowingThem) {
	// ADR-0007: every allocation has an owner. Legacy got this wrong - it
	// strdup()s alias text, points ASTs into it, and can never free it. Here the
	// value survives its source going away, because it was copied in.
	shell_state state;
	{
		const std::string temporary = "value that goes away";
		std::ignore = state.set("OWNED", temporary);
	}
	std::string_view value;
	ASSERT_TRUE(state.lookup("OWNED", value));
	EXPECT_EQ(value, "value that goes away");
}

TEST(ShellState, AliasesAreListedSortedByName) {
	// Sorted because the map is unordered and POSIX leaves the order unspecified: a
	// stable order is what makes the listing diffable, which is what alias-p.tst's
	// `alias >save_1; unalias -a; eval alias $(cat save_1); alias >save_2; diff`
	// round trip asks of it.
	shell_state state;
	state.set_alias("c", "3");
	state.set_alias("a", "1");
	state.set_alias("b", "2");
	const auto rows = state.aliases();
	ASSERT_EQ(rows.size(), 3u);
	EXPECT_EQ(rows[0].name, "a");
	EXPECT_EQ(rows[1].name, "b");
	EXPECT_EQ(rows[2].name, "c");
	EXPECT_EQ(rows[0].value, "1");
}

TEST(ShellState, UnsetAliasSaysWhetherThereWasOne) {
	// POSIX makes `unalias nosuch` an ERROR, and the builtin cannot report one it
	// is not told about: unalias used to return 0 whatever happened.
	shell_state state;
	state.set_alias("a", "1");
	EXPECT_TRUE(state.unset_alias("a"));
	EXPECT_FALSE(state.unset_alias("a")) << "the second removal has nothing to remove";
	EXPECT_FALSE(state.unset_alias("never-defined"));
}

TEST(ShellState, ClearAliasesRemovesEveryOne) {
	// `unalias -a`, which used to be looked up as an alias NAMED `-a` - removing
	// nothing, reporting nothing, and passing its conformance case anyway because
	// the listing it was compared against printed nothing either.
	shell_state state;
	state.set_alias("a", "1");
	state.set_alias("b", "2");
	state.clear_aliases();
	EXPECT_FALSE(state.has_aliases());
	EXPECT_TRUE(state.aliases().empty());
}

TEST(ShellState, UnsetRemoves) {
	shell_state state;
	std::ignore = state.set("GONE", "here");
	std::ignore = state.unset("GONE");
	std::string_view value;
	EXPECT_FALSE(state.lookup("GONE", value));
}

TEST(ShellState, OnlyExportedVariablesReachTheEnvironmentBlock) {
	shell_state state;
	std::ignore = state.set("LOCAL_ONLY", "no");
	std::ignore = state.set_exported("EXPORTED", "yes");

	bool saw_exported = false, saw_local = false;
	for (char** e = state.environment_block(); *e != nullptr; ++e) {
		const std::string_view entry{*e};
		if (entry == "EXPORTED=yes") saw_exported = true;
		if (entry.starts_with("LOCAL_ONLY=")) saw_local = true;
	}
	EXPECT_TRUE(saw_exported);
	EXPECT_FALSE(saw_local) << "an unexported variable must not reach a child";
}

TEST(ShellState, IfsDefaultsToSpaceTabNewlineWhenUnset) {
	shell_state state;
	std::ignore = state.unset("IFS");
	EXPECT_EQ(state.ifs(), std::string_view(" \t\n\0", 4)) << "zsh's default ends in a NUL";
	state.untie_specials();
	EXPECT_EQ(state.ifs(), " \t\n") << "started as sh";
}

TEST(ShellState, IfsSetToEmptyMeansNoSplitting) {
	// Distinct from unset. POSIX: IFS="" disables field splitting entirely, which
	// is why ifs() returns the value rather than falling back on emptiness.
	shell_state state;
	std::ignore = state.set("IFS", "");
	EXPECT_EQ(state.ifs(), "");
}

TEST(ShellState, SpecialBuiltinsAreDistinguishedFromRegularOnes) {
	// Not cosmetic: a failure in a special builtin exits a non-interactive shell,
	// and assignments preceding one persist afterwards.
	EXPECT_EQ(classify_builtin("export"), builtin_kind::special);
	EXPECT_EQ(classify_builtin("eval"), builtin_kind::special);
	EXPECT_EQ(classify_builtin(":"), builtin_kind::special);
	EXPECT_EQ(classify_builtin("cd"), builtin_kind::regular);
	EXPECT_EQ(classify_builtin("echo"), builtin_kind::regular);
	EXPECT_EQ(classify_builtin("ls"), builtin_kind::none);
}

// POSIX 2.9.1: a command with no command name completes with the exit status of
// the LAST command substitution it performed, and zero only when it performed
// none. `x=$(exit 3); echo $?` prints 3 - it does not print 0.
TEST_F(ExecutorTest, AssignmentOnlyCommandTakesTheLastSubstitutionStatus) {
	EXPECT_EQ(run("x=$(exit 3)"), 3);
	EXPECT_EQ(run("x=$(exit 3) y=$(exit 4)"), 4);
	EXPECT_EQ(run("x=$(true)"), 0);
}

TEST_F(ExecutorTest, AssignmentWithNoSubstitutionIsAlwaysZero) {
	state.set_last_status(9);
	EXPECT_EQ(run("x=1"), 0) << "a plain assignment must not inherit the old status";
}

// `! pipeline`. POSIX puts Bang in the pipeline production, so it binds to the
// whole pipeline and inverts only the sense of the status - one for zero, zero for
// anything else, never the value itself.
TEST_F(ExecutorTest, NegationInvertsTheSenseOfTheStatus) {
	EXPECT_EQ(run("! false"), 0);
	EXPECT_EQ(run("! true"), 1);
	// Any non-zero status becomes exactly zero, not the value negated. A subshell
	// is used to produce 7 because `exit 7` would unwind before `!` could apply.
	EXPECT_EQ(run("! (exit 7)"), 0);
	// Not of an exit: every shell leaves with 3.
	EXPECT_EQ(run("! exit 3"), 3);
}

// `set -e` must EXIT the shell. Ending the enclosing list instead left the loop
// free to iterate again, so `while true; do false; done` ran forever.
TEST_F(ExecutorTest, ErrexitExitsRatherThanEndingTheList) {
	EXPECT_EQ(run("set -e; while true; do false; done; echo unreachable"), 1);
}

// POSIX suppresses `set -e` where the status is TESTED. Each of these must reach
// its `exit 42`, which is the only way to tell "did not exit" from "exited zero".
TEST_F(ExecutorTest, ErrexitIsSuppressedWhereTheStatusIsTested) {
	const char* survives[] = {
		"set -e; if false; then :; fi; exit 42",
		"set -e; while false; do :; done; exit 42",
		"set -e; until true; do :; done; exit 42",
		"set -e; false && :; exit 42",
		"set -e; { false && :; }; exit 42",
		"set -e; while true; do false && :; break; done; exit 42",
		"set -e; ! true; exit 42",
	};
	for (const char* src : survives)
		EXPECT_EQ(run(src), 42) << src;
}

TEST_F(ExecutorTest, ErrexitStillFiresWhereTheStatusIsActedOn) {
	const char* exits[] = {
		"set -e; false; exit 42",
		"set -e; true && false; exit 42",
		"set -e; false || false; exit 42",
		"set -e; case x in x) false;; esac; exit 42",
	};
	for (const char* src : exits)
		EXPECT_EQ(run(src), 1) << src;
}

// POSIX: `wait` with no operands waits for every known child and its status is
// ZERO - not the last child's. Reporting the last one made `false & wait` fail,
// and under `set -e` that would have exited the shell.
TEST_F(ExecutorTest, WaitWithNoOperandsIsAlwaysZero) {
	EXPECT_EQ(run("false & wait"), 0);
}

TEST_F(ExecutorTest, WaitOnANonChildReportsTheStatusPosixDefines) {
	// 127, and no diagnostic: this is a specified result, not a failure.
	EXPECT_EQ(run("wait 99999"), 127);
}

TEST_F(ExecutorTest, AFileDescriptorTooLargeToBeOneIsRefusedLikeAnyOtherBadFd) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// ISSUE #62. The `>&n` parser accumulated into an unbounded `int`, so
	// `>&99999999999999999999` overflowed it - undefined behaviour, and an abort
	// under the debug preset's UBSan.
	//
	// A FILE DESCRIPTOR IS AN `int`, which is what settles the question the ticket
	// actually asked: a number too large to be one is not invalid in a new way, so
	// it takes the same diagnostic and the same status as the unopened fd on the
	// first line rather than a second answer invented for it. Saturating - #59's
	// answer for an over-large arithmetic literal - has no meaning here, because
	// there is no "largest file descriptor" for a clamp to land on.
	//
	// Every case redirects stderr FIRST: redirections apply left to right, so a
	// `2>/dev/null` written afterwards would not be in place when the failing one
	// reports.
	EXPECT_EQ(run("echo hi 2>/dev/null >&99"), 2) << "the in-range unopened fd";
	EXPECT_EQ(run("echo hi 2>/dev/null >&99999999999999999999"), 2);
	EXPECT_EQ(run("cat 2>/dev/null <&99999999999999999999"), 2);

	// THE WRAP WAS NOT MERELY UNDEFINED, it silently hit a descriptor that was
	// open: 2^32 + 1 wraps an int to 1, so `>&4294967297` duplicated STDOUT and
	// reported success - a redirection that went somewhere real and somewhere the
	// script never named.
	EXPECT_EQ(run("echo hi 2>/dev/null >&4294967297"), 2)
		<< "wrapping an int landed on the open stdout";

	// The guard sits at INT_MAX, so every descriptor that could really exist is
	// still admitted and still fails for the ordinary reason.
	EXPECT_EQ(run("echo hi 2>/dev/null >&2147483647"), 2);
	EXPECT_EQ(run("echo hi 2>/dev/null >&1"), 0) << "a real fd still duplicates";
}

// --- exec --------------------------------------------------------------------
//
// `exec` was in kSpecialBuiltins with no handler anywhere, so try_run_builtin
// found nothing and reported success: `exec echo hi; echo notreached` printed
// only `notreached`. Every case below is a behaviour that stub silently had
// wrong. The replacing cases run inside a subshell on purpose - an `exec` at the
// top level of these tests would replace the test binary itself.

TEST_F(ExecutorTest, ExecWithNoCommandKeepsTheShellRunning) {
	// Only the redirections happen, and the shell carries on. Reaching `exit 42`
	// is the proof; a shell that had been replaced could not.
	EXPECT_EQ(run("exec; exit 42"), 42);
}

TEST_F(ExecutorTest, ExecReplacesTheProcessRatherThanForking) {
	// The `exit 42` after it never runs, which is the only observable difference
	// between replacing this process and spawning a child.
	EXPECT_EQ(run("(exec /usr/bin/true; exit 42)"), 0);
	EXPECT_EQ(run("(exec /usr/bin/false; exit 42)"), 1);
}

TEST_F(ExecutorTest, ExecRedirectionOutlivesTheCommand) {
	// `exec >file` is how a script redirects itself for good, and it is the one
	// place where "apply without saving" is observable. Inside a subshell so the
	// test binary's own stdout survives.
	const std::string path = scratch.file("exec_redirect.txt");
	ASSERT_EQ(run("(exec >" + path + "; /bin/echo written)"), 0);
	std::ifstream written{path};
	std::string line;
	std::getline(written, line);
	EXPECT_EQ(line, "written") << "the redirection did not outlive the exec";
	std::remove(path.c_str());
}

TEST_F(ExecutorTest, ExecFailureExitsANonInteractiveShell) {
	// POSIX: 127 not found, 126 found but not executable, and a non-interactive
	// shell EXITS - so `exit 42` must be unreachable in both.
	EXPECT_EQ(run("exec /nonexistent/command/xyz; exit 42"), 127);
	EXPECT_EQ(run("exec /etc/hosts; exit 42"), 126);
}

TEST_F(ExecutorTest, ExecFailureLeavesAnInteractiveShellAlive) {
	// The other half of the same POSIX sentence, and the half dash gets wrong: it
	// exits interactively too. exec-p.tst asserts the shell survives and reports
	// 127, so lesh follows the standard rather than the reference shell.
	//
	// The guard puts the interactive SIGNAL defaults back afterwards (#52); this
	// case also exercises the pair of them, because `exec` drops those dispositions
	// before execve and has to restore them when there is nothing to become.
	const lesh::testing::interactive_disposition_guard dispositions;
	state.set_interactive(true);
	EXPECT_EQ(run("exec /nonexistent/command/xyz; exit 42"), 42);
}

TEST_F(ExecutorTest, AnInterruptNoticedInALoopConditionLeavesTheStatusAt130) {
	// #241. The unwind out of a `while` noticed in its CONDITION returns the
	// status the loop last had - the body's, 0 here - and the list above it set
	// `$?` from that after the interrupt had set 130. The prompt the shell returns
	// to says 130, whichever frame noticed.
	const lesh::testing::interactive_disposition_guard dispositions;
	state.set_interactive(true);
	tree_walking_executor ex{pool, state};
	const std::string source{"while kill -INT $$; do :; done; echo never"};
	EXPECT_EQ(ex.run_input(source), 130);
	EXPECT_EQ(state.last_status(), 130);
}

TEST_F(ExecutorTest, ExecRedirectionFailureIsFatalToANonInteractiveShell) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// A redirection error on a SPECIAL builtin kills a non-interactive shell.
	// dash exits 2 here, for both a missing file and a closed fd.
	EXPECT_EQ(run("exec </nonexistent/file/xyz; exit 42"), 2);
	EXPECT_EQ(run("exec >&9; exit 42"), 2);
}

TEST_F(ExecutorTest, CommandPrefixDemotesExecSoARedirectionFailureIsSurvivable) {
	// POSIX: `command` makes a special builtin behave like a regular one, which
	// removes the "exits the shell" half. exec-p.tst's 'redirection error on exec'
	// case tests exactly this and requires a status of 1..125.
	EXPECT_EQ(run("command exec </nonexistent/file/xyz; exit 42"), 42);
}

TEST_F(ExecutorTest, ExecAssignmentPersistsWhenThereIsNoCommand) {
	// exec is a special builtin, so a prefixing assignment outlives it. dash
	// leaves it visible to the shell and absent from `env`, so it is set, not
	// exported.
	run("PERSISTED=yes exec");
	std::string_view value;
	ASSERT_TRUE(state.lookup("PERSISTED", value));
	EXPECT_EQ(value, "yes");
}

TEST_F(ExecutorTest, ExecAcceptsTheDoubleDashSeparator) {
	// POSIX XBD 12.2 guideline 10. dash does NOT accept it - `exec -- echo hi`
	// reports `exec: --: not found` - and fails both `-- separator` cases in
	// exec-p.tst. A deliberate divergence from the reference shell.
	EXPECT_EQ(run("exec --; exit 42"), 42);
	EXPECT_EQ(run("(exec -- /usr/bin/false; exit 42)"), 1);
}

TEST_F(ExecutorTest, ExecInAPipelineStageReplacesOnlyThatStage) {
	// The stage's own process is replaced and the SHELL survives, so `exit 42`
	// still runs. Without the dispatch in run_pipeline this printed nothing at
	// all: try_run_builtin has no `exec` entry and reported success.
	// POSIX's answer: under lastpipe (#399) the last stage is the shell, and
	// `exec` there replaces it, as in zsh.
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(run("/usr/bin/true | exec /usr/bin/false"), 1);
	EXPECT_EQ(run("/usr/bin/true | exec /usr/bin/false; exit 42"), 42);
}

// --- the assignment prefix in a pipeline stage (#227) --------------------------
//
// run_pipeline_stage went STRAIGHT FROM THE REDIRECTIONS TO THE DISPATCH, so a
// prefix assignment reached an external stage (become_command exports it) and
// the four executor builtins (try_run_executor_builtin applies it itself), and
// nothing else: a core builtin, an extension builtin and a function in a stage
// each read every prefixed name as unset. `BLOCK_SIZE=1M ls -s . | cat` was the
// shape #220's harness caught it in; the extension-builtin half lives with the
// LeshniciUtilities cases, and these pin the seam itself.

TEST_F(ExecutorTest, APrefixAssignmentReachesABuiltinInAPipelineStage) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// `cd` is a core REGULAR builtin whose OUTPUT depends on a variable read at
	// run time: resolving through a non-empty CDPATH entry prints the directory
	// it landed in, which is what makes the prefix observable from inside the
	// stage's own process. Before the fix the prefix was invisible, the search
	// fell back to the bare operand, and the stage printed nothing at all -
	// where dash prints the resolved path.
	const std::string root = scratch.file("cdpath_root");
	ASSERT_EQ(::mkdir(root.c_str(), 0755), 0);
	ASSERT_EQ(::mkdir((root + "/sub").c_str(), 0755), 0);
	EXPECT_EQ(capture("CDPATH=" + root + " cd sub | cat"), root + "/sub\n");
}

TEST_F(ExecutorTest, APrefixAssignmentReachesAFunctionInAPipelineStage) {
	// POSIX makes the prefix visible for the duration of the call, and a stage
	// is no exception for having forked first. dash prints x=1.
	EXPECT_EQ(capture("f() { echo \"x=$x\"; }; x=1 f | cat"), "x=1\n");
}

TEST_F(ExecutorTest, AStagePrefixAssignmentNeverReachesTheParentShell) {
	// POSIX 2.9.1: the assignment affects only that command's execution
	// environment - and a stage's environment is its own forked process, so
	// even a SPECIAL builtin's otherwise-persisting prefix dies with it. dash
	// agrees: `x=1 : | cat; echo $x` prints an empty line.
	EXPECT_EQ(run("x=stage : | cat"), 0);
	std::string_view value;
	EXPECT_FALSE(state.lookup("x", value));
}

TEST_F(ExecutorTest, APrefixAssignmentAlwaysReachedABuiltinOutsideAStage) {
	// The CONTROL for #227: run_simple_command performed the assignments before
	// try_run_builtin all along - `IFS=' -' read` is read-p.tst's whole
	// field-splitting section - so the defect was the stage's alone. Pinned so
	// a fix to one path cannot trade the other away.
	const std::string path = scratch.file("prefix_input.txt");
	{
		std::ofstream out{path};
		out << "a-b\n";
	}
	EXPECT_EQ(capture("IFS=- read v w < " + path + "; echo \"$w\""), "b\n");
}

// --- redirection file descriptors (#34) ---------------------------------------
//
// apply_redirection remembered a displaced fd with dup(2). A fd that was CLOSED
// gave it nothing to remember, so nothing was pushed onto the saved_fd array and
// restore_fds never closed it again - the descriptor a redirection opened outlived
// the construct that opened it. saved_fd::closed is the sentinel that fixes it,
// and every case below failed before it existed.
//
// Each case closes fd 3 first (`exec 3>&-`) rather than assume it starts closed:
// the process that runs the tests is free to hand one down, and CMake 3.28's
// ctest on Linux does - its LastTest.log is fd 3 in the test (#246).

TEST_F(ExecutorTest, ARedirectionOnAGroupingClosesTheFdItOpened) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// The bug in one line: `3>&2` opens fd 3 for the group, the group ends, and
	// `>&3` afterwards must fail. It printed `foo` and reported success.
	EXPECT_EQ(run("exec 3>&-; { :; } 3>&2; /bin/echo foo >&3"), 2);
}

TEST_F(ExecutorTest, ARedirectionOnALoopClosesTheFdItOpened) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// Loops reach the same save/restore path through the synthesised brace group,
	// so they leaked identically.
	EXPECT_EQ(run("exec 3>&-; for i in 1; do :; done 3>&2; /bin/echo x >&3"), 2);
	EXPECT_EQ(run("exec 3>&-; while false; do :; done 3>&2; /bin/echo x >&3"), 2);
}

TEST_F(ExecutorTest, ARedirectionOnAFunctionCallClosesTheFdItOpened) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run("exec 3>&-; f() { :; }; f 3>&2; /bin/echo x >&3"), 2);
}

TEST_F(ExecutorTest, ARedirectionOnABuiltinClosesTheFdItOpened) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run("exec 3>&-; cd . 3>&2; /bin/echo x >&3"), 2);
}

TEST_F(ExecutorTest, ADisplacedFdThatWasOpenIsPutBackRatherThanClosed) {
	// The other half of the sentinel: an fd that WAS open must come back, so
	// distinguishing the two cases cannot be done by always closing either.
	const std::string path = scratch.file("restore_fd.txt");
	ASSERT_EQ(run("(exec 3>" + path + "; { /bin/echo inner >&3; } 3>&2; "
	              "/bin/echo outer >&3)"), 0);
	std::ifstream written{path};
	std::string first;
	std::getline(written, first);
	EXPECT_EQ(first, "outer") << "fd 3 was not restored to the file exec opened";
	std::remove(path.c_str());
}

TEST_F(ExecutorTest, TheSavedCopyIsOutOfReachOfALaterRedirection) {
	// The copy is taken at fd 10 or above. dup(2) returns the LOWEST free fd,
	// which `4>&3` in the same command then overwrote - so the restore put back
	// whatever fd 4 had been aimed at instead of the original fd 3.
	const std::string path = scratch.file("saved_copy.txt");
	ASSERT_EQ(run("(exec 3>" + path + "; { :; } 3>&2 4>&3; "
	              "/bin/echo outer >&3)"), 0);
	std::ifstream written{path};
	std::string first;
	std::getline(written, first);
	EXPECT_EQ(first, "outer") << "the saved copy of fd 3 was clobbered by 4>&3";
	std::remove(path.c_str());
}

#ifdef __APPLE__
TEST_F(ExecutorTest, ADevFdNameIsItsDescriptorWhateverStatSays) {
	// macOS answers EBADF to a stat of an OPEN `/dev/fd/N` while somebody else
	// looks the same name up (#497). `2> >(cmd)` is such a name, so under
	// noclobber a command lost its redirection, and did not run, at random; and
	// a test of one said there was no such file.
	// The threads make the race; the stat here counts that it is there.
	int ends[2];
	ASSERT_EQ(::pipe(ends), 0);
	const std::string name = "/dev/fd/" + std::to_string(ends[1]);
	std::atomic<bool> stop{false};
	std::vector<std::thread> lookers;
	for (int i = 0; i < 3; ++i)
		lookers.emplace_back([&] {
			struct stat st;
			while (!stop.load(std::memory_order_relaxed))
				(void)::stat(name.c_str(), &st);
		});
	const std::string line = "set -C; { :; } 2> " + name;
	const std::string tests = "[[ -e " + name + " && -p " + name + " ]] && [ -p " + name +
	                          " ] && [ " + name + " -ef " + name + " ]";
	int raced = 0;
	int refused = 0;
	int missed = 0;
	for (int i = 0; i < 20000 && (raced < 200 || i < 500); ++i) {
		struct stat st;
		raced += ::stat(name.c_str(), &st) != 0;
		refused += run(line) != 0;
		missed += run(tests) != 0;
	}
	stop = true;
	for (std::thread& t : lookers)
		t.join();
	::close(ends[0]);
	::close(ends[1]);
	EXPECT_EQ(refused, 0) << "with " << raced << " stats refused beside them";
	EXPECT_EQ(missed, 0) << "with " << raced << " stats refused beside them";
	if (raced == 0)
		GTEST_SKIP() << "this kernel's stat of /dev/fd/N does not race";
}
#endif

TEST_F(ExecutorTest, NoclobberKeepsAFileAndSaysWhyItCannotOpenOtherThings) {
	const std::string path = scratch.file("noclobber.txt");
	ASSERT_EQ(run("echo kept > " + path + "; set -C"), 0);
	EXPECT_NE(run("echo lost > " + path), 0);
	std::string first;
	std::getline(std::ifstream{path} >> std::ws, first);
	EXPECT_EQ(first, "kept");
	EXPECT_EQ(run(": > /dev/null"), 0);
	EXPECT_NE(run(": > /"), 0);
	// An empty file is one that exists, unless clobberempty.
	EXPECT_EQ(run(": >| " + path), 0);
	EXPECT_NE(run("echo lost > " + path), 0);
	EXPECT_EQ(run("setopt clobberempty; echo taken > " + path), 0);
	std::getline(std::ifstream{path} >> std::ws, first);
	EXPECT_EQ(first, "taken");
	std::remove(path.c_str());
}

TEST_F(ExecutorTest, APutBackFdKeepsItsCloseOnExecFlag) {
	// dup2 clears FD_CLOEXEC on the fd it writes, so the restore made a
	// descriptor the process keeps for itself inheritable: every command run
	// after `{ :; } 5>&2` held it. In this binary those were the git prompt
	// cache's watched directories, found open in a `more` eight hours old.
	const int keep = ::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 5);
	const int plain = ::fcntl(STDERR_FILENO, F_DUPFD, keep + 1);
	ASSERT_GE(keep, 5);
	ASSERT_GT(plain, keep);
	const std::string script = "{ :; } " + std::to_string(keep) + ">&2 " +
	                           std::to_string(plain) + ">&2";
	EXPECT_EQ(run(script), 0);
	EXPECT_EQ(::fcntl(keep, F_GETFD) & FD_CLOEXEC, FD_CLOEXEC);
	EXPECT_EQ(::fcntl(plain, F_GETFD) & FD_CLOEXEC, 0);
	::close(keep);
	::close(plain);
}

TEST_F(ExecutorTest, ARedirectionFailureReportsTwo) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// dash answers 2 in every position; lesh answered 1, which is also what a
	// command that ran and failed reports.
	EXPECT_EQ(run("/bin/echo x < /_lesh_no_such_file_"), 2);
	EXPECT_EQ(run("cd . < /_lesh_no_such_file_"), 2);
	EXPECT_EQ(run("{ :; } < /_lesh_no_such_file_"), 2);
	EXPECT_EQ(run("f() { :; }; f < /_lesh_no_such_file_"), 2);
	EXPECT_EQ(run("/bin/echo x >&9"), 2);
}

TEST_F(ExecutorTest, ARedirectionToAnFdTheSystemCannotHaveFails) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// The file opens, but dup2 onto INT_MAX cannot succeed on any system: the
	// redirection did not happen, and output aimed at that fd must not quietly
	// go to wherever the command's fd already pointed. bash reports `Bad file
	// descriptor` at status 1; 2 is what every other redirection failure here is.
	const std::string path = scratch.file("unreachable_fd.txt");
	EXPECT_EQ(run("{ :; } 2147483647>" + path), 2);
	EXPECT_EQ(run("{ :; } 2147483647<<END\nbody\nEND\n"), 2);
}

TEST_F(ExecutorTest, AForkThatFailsIsReportedAndFailsTheConstruct) {
	// Run in a child whose process limit is already spent, so every fork the
	// snippet attempts fails with EAGAIN: each process the user owns counts
	// against RLIMIT_NPROC, and 0 is below any count. Root is exempt from the
	// limit and would fork anyway.
	if (::geteuid() == 0)
		GTEST_SKIP() << "root ignores RLIMIT_NPROC; no fork would fail";
	const std::string errors = scratch.file("fork_errors.txt");
	const auto run_without_fork = [&](const std::string& script) {
		std::remove(errors.c_str());
		const pid_t child = ::fork();
		if (child == 0) {
			const int err = ::open(errors.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
			const rlimit none{0, 0};
			if (err == -1 || ::dup2(err, STDERR_FILENO) == -1 ||
			    ::setrlimit(RLIMIT_NPROC, &none) != 0)
				::_exit(100);
			::_exit(run(script));
		}
		int status = 0;
		if (child == -1 || ::waitpid(child, &status, 0) != child || !WIFEXITED(status))
			return -1;
		return WEXITSTATUS(status);
	};
	const auto diagnostic = [&] {
		std::ifstream in{errors};
		return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	};

	// A body larger than the pipe buffer was fed by a forked writer, and
	// without one the redirection failed. The shell writes every body itself
	// now (#352) - into the pipe, or past 64 KiB into a file - so one arrives
	// whole with no process to spare, and so does a here-string.
	for (const size_t size : {size_t{4096}, size_t{100000}}) {
		const std::string body(size, 'a');
		const std::string length = std::to_string(size);
		EXPECT_EQ(run_without_fork("read -r x <<END\n" + body + "\nEND\n[ ${#x} = " + length +
		                           " ] && read -r y <<< \"$x\" && [ ${#y} = " + length + " ]"),
		          0)
			<< diagnostic();
	}

	// A subshell that cannot be created already failed at 1, but said nothing.
	// Since #331 phase 6 a script's `( )` is a layer and needs no process;
	// one that must fork where it stands (exec) is the case now.
	EXPECT_EQ(run_without_fork("( : )"), 0) << diagnostic();
	EXPECT_EQ(run_without_fork("( exec : )"), 1);
	EXPECT_NE(diagnostic().find("fork"), std::string::npos) << diagnostic();

	// A PIPELINE WHOSE STAGE CANNOT BE STARTED FAILS (#268), as in dash, bash and
	// zsh. It answered 0 - no stage ran, so no stage failed - and reported every
	// stage's fork in turn; now the first failure ends the launch.
	// Compound stages fork; the pipeline lane's shapes are below.
	EXPECT_EQ(run_without_fork("{ :; } | { :; } | :"), 1);
	const std::string said = diagnostic();
	EXPECT_NE(said.find("fork"), std::string::npos) << said;
	EXPECT_EQ(said.find("fork"), said.rfind("fork")) << "reported once: " << said;
	EXPECT_EQ(run_without_fork("set -o pipefail; { :; } | :"), 1);

	// THE PIPELINE LANE (never-fork phase 1) needs no process for a pure
	// builtin stage, so pure builtins alone run with none to spare. An external
	// stage's spawn that fails the same way is the same failed launch, reported
	// once as `fork:`.
	EXPECT_EQ(run_without_fork(": | : | :"), 0) << diagnostic();
	EXPECT_EQ(run_without_fork("echo a | /usr/bin/true | /usr/bin/true"), 1);
	const std::string spawn_said = diagnostic();
	EXPECT_NE(spawn_said.find("fork"), std::string::npos) << spawn_said;
	EXPECT_EQ(spawn_said.find("fork"), spawn_said.rfind("fork")) << "reported once: " << spawn_said;
}

// The shell in a child of the test at its process limit: the user has more than
// two processes, so every start fails with EAGAIN until `later` raises the
// limit again. Returns the status, or -1; `errors` gets what it said.
namespace {
template <typename Shell>
int run_at_the_process_limit(const std::string& errors, int room_after_ms, Shell&& shell,
                             int signo = 0) {
	const pid_t child = ::fork();
	if (child == 0) {
		const int err = ::open(errors.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
		rlimit was{};
		if (err == -1 || ::dup2(err, STDERR_FILENO) == -1 || ::getrlimit(RLIMIT_NPROC, &was) != 0)
			::_exit(100);
		const rlimit full{2, was.rlim_max};
		std::atomic<bool> is_full{false};
		// Started before the limit: Linux counts a thread as a process.
		std::thread later{[&] {
			is_full.wait(false);
			::usleep(static_cast<useconds_t>(room_after_ms) * 1000);
			if (signo != 0)
				(void)::kill(::getpid(), signo);
			else
				(void)::setrlimit(RLIMIT_NPROC, &was);
		}};
		// macOS lowers the hard limit as well, to what it allows a user.
		if (::setrlimit(RLIMIT_NPROC, &full) != 0 || ::getrlimit(RLIMIT_NPROC, &was) != 0)
			::_exit(100);
		was.rlim_cur = was.rlim_max;
		is_full = true;
		is_full.notify_one();
		const int status = shell();
		std::fflush(nullptr);
		later.detach();
		::_exit(status);
	}
	int status = 0;
	if (child == -1 || ::waitpid(child, &status, 0) != child || !WIFEXITED(status))
		return -1;
	return WEXITSTATUS(status);
}

std::string text_of(const std::string& path) {
	std::ifstream in{path};
	return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}
} // namespace

TEST_F(ExecutorTest, ACommandStartsOnceThereIsRoomForAProcess) {
	// #497: a full process table cost a command at once, and under load the room
	// is back in a moment. One of each way a process is started.
	if (::geteuid() == 0)
		GTEST_SKIP() << "root ignores RLIMIT_NPROC; no fork would fail";
	const std::string errors = scratch.file("fork_room.txt");
	for (const char* const script : {
	         "/usr/bin/true",                                     // posix_spawn
	         "(exit 7); [ $? = 7 ]",                              // a subshell
	         "[ \"$(/bin/echo out)\" = out ]",                    // a capture
	         "{ :; } | { exit 3; } | (exit 5); [ $? = 5 ]",       // a pipeline
	         "sleep 0 & wait $!",                                 // a job
	         "coproc { read -r x; print -r -- got $x; }; print -p a; read -r -p y; "
	         "[[ $y == 'got a' ]]",
	         "zmodload zsh/zpty; zpty w 'print hello'; zpty -r w x '*hello*'; zpty -d w",
	         "read -r x < <(/bin/echo in); [ \"$x\" = in ]",
	     }) {
		grammar_from_state = true;
		EXPECT_EQ(run_at_the_process_limit(errors, 60, [&] { return run(script); }), 0) << script;
		EXPECT_EQ(text_of(errors), "") << script;
	}
}

TEST_F(ExecutorTest, TheWaitForAProcessEnds) {
	if (::geteuid() == 0)
		GTEST_SKIP() << "root ignores RLIMIT_NPROC; no fork would fail";
	const std::string errors = scratch.file("fork_wait.txt");
	const auto seconds = [](auto&& body) {
		const auto from = std::chrono::steady_clock::now();
		body();
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
	};
	// No room at all: today's message, after a few seconds.
	const double whole = seconds([&] {
		EXPECT_EQ(run_at_the_process_limit(errors, 60000, [&] { return run("/usr/bin/true"); }), 1);
	});
	EXPECT_GT(whole, 3.0);
	const std::string said = text_of(errors);
	EXPECT_NE(said.find("fork"), std::string::npos) << said;
	EXPECT_EQ(said.find("fork"), said.rfind("fork")) << said;
	// A Ctrl-C at a prompt ends it, and needs no message.
	const double cut = seconds([&] {
		EXPECT_EQ(run_at_the_process_limit(errors, 60, [&] {
			state.set_interactive(true);
			return run("(exit 0); exit 9");
		}, SIGINT), 130);
	});
	EXPECT_LT(cut, whole - 1.0);
	EXPECT_EQ(text_of(errors).find("fork"), std::string::npos) << text_of(errors);
}

TEST_F(ExecutorTest, AChildHasOnlyThePatienceItsParentLeft) {
	// Were each child to wait anew, `f() { f | f; }` at the process limit would
	// go on: every branch that gives up makes room for another.
	const pid_t child = ::fork();
	if (child == 0) {
		const auto waits = [] {
			lesh::process_room room;
			int count = 0;
			while (room.wait())
				++count;
			return count;
		};
		const int own = waits();
		const pid_t next = fork_shell();
		if (next == 0)
			::_exit(waits());
		int status = 0;
		(void)::waitpid(next, &status, 0);
		::_exit(own > 15 && WIFEXITED(status) && WEXITSTATUS(status) < 5 ? 0 : 1);
	}
	int status = 0;
	ASSERT_EQ(::waitpid(child, &status, 0), child);
	EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << status;
}

TEST_F(ExecutorTest, ACoprocessThatCannotStartEndsTheScript) {
	// zsh: `fork failed` is an error, and the script ends with 1. Going on, the
	// next `print -p` wrote to a coprocess that was gone, and SIGPIPE killed the
	// shell.
	if (::geteuid() == 0)
		GTEST_SKIP() << "root ignores RLIMIT_NPROC; no fork would fail";
	grammar_from_state = true;
	const std::string errors = scratch.file("coproc.txt");
	const auto at_zero = [&](const char* script) {
		return run_at_the_process_limit(errors, 60000, [&] {
			const rlimit none{0, 0};
			(void)::setrlimit(RLIMIT_NPROC, &none);
			return run(script);
		});
	};
	EXPECT_EQ(at_zero("coproc cat; exit 9"), 1);
	EXPECT_EQ(at_zero("eval 'coproc cat; exit 9'; exit 7"), 1);
	EXPECT_EQ(at_zero("{ coproc cat } always { exit 8 }; exit 7"), 1);
}

namespace {
int g_probe_terminal = -1;
std::atomic<int> g_probed{-1};
// The trap's command in the test below: what a child it forks would do on a
// signal that ends it, a bit for each that is not at its default.
builtin_result probe_child_handlers(shell_state&, const builtin_context&, char**) {
	if (g_drop_own_handlers == nullptr || g_probed >= 0)
		return {.status = 0};
	int found = 0;
	for (pid_t (*const start)() noexcept : {fork_shell, fork_for_keys}) {
		const pid_t pid = start();
		if (pid == 0) {
			int bits = 0;
			for (const int signo : {SIGHUP, SIGTERM, SIGQUIT, SIGINT}) {
				struct sigaction now {};
				(void)::sigaction(signo, nullptr, &now);
				bits = bits * 2 + (now.sa_handler != SIG_DFL);
			}
			::_exit(bits);
		}
		int status = 0;
		(void)::waitpid(pid, &status, 0);
		found = found * 16 + (WIFEXITED(status) ? WEXITSTATUS(status) : 15);
	}
	g_probed = found;
	(void)::write(g_probe_terminal, "x", 1);  // the `read` may end
	return {.status = 0};
}
} // namespace

TEST_F(ExecutorTest, AChildForkedFromATrapInReadLeavesTheTerminalAlone) {
	// `read -d` changes the terminal and catches what would end the shell, to
	// give it back. A child a trap forks there had those handlers until its own
	// reset, and a signal in between set the terminal under the `read` (#497).
	// The first one after the fork is looked at, so there is no window to hit.
	const pid_t child = ::fork();
	if (child == 0) {
		int terminal = -1;
		if (::setsid() == -1 || ::openpty(&g_probe_terminal, &terminal, nullptr, nullptr, nullptr) != 0)
			::_exit(100);
		// Nobody reads what it would echo, and `read` waits for that to be gone.
		termios silent{};
		(void)::tcgetattr(terminal, &silent);
		silent.c_lflag &= ~static_cast<tcflag_t>(ECHO);
		(void)::tcsetattr(terminal, TCSANOW, &silent);
		(void)::dup2(terminal, STDIN_FILENO);
		for (const int signo : {SIGHUP, SIGTERM, SIGQUIT, SIGINT})
			(void)::signal(signo, SIG_DFL);
		const extension_builtin rows[] = {{.name = "probe", .fn = probe_child_handlers}};
		shell_state shell;
		if (!shell.set_extension_builtins(rows))
			::_exit(102);
		shell.mutable_opts().leshnici = true;
		std::thread sender{[] {
			// Until the trap has run inside the `read`, whenever that begins.
			for (int i = 0; i < 2000 && g_probed < 0; ++i) {
				struct sigaction now {};
				if (::sigaction(SIGUSR1, nullptr, &now) == 0 && now.sa_handler != SIG_DFL)
					(void)::kill(::getpid(), SIGUSR1);
				::usleep(5000);
			}
			if (g_probed < 0)
				::_exit(101);
		}};
		tree_walking_executor ex{pool, shell};
		const auto parsed = parse(pool, "trap probe USR1; read -r -d x v", &shell);
		(void)ex.run(parsed);
		sender.join();
		::_exit(g_probed);
	}
	int status = 0;
	ASSERT_EQ(::waitpid(child, &status, 0), child);
	ASSERT_TRUE(WIFEXITED(status)) << status;
	EXPECT_EQ(WEXITSTATUS(status), 0) << "HUP TERM QUIT INT of each fork, as bits";
}

TEST_F(ExecutorTest, ARedirectionFailureOnASpecialBuiltinExitsANonInteractiveShell) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// POSIX 2.8.1, and dash agrees: `: </missing` exits 2 without reaching the
	// next command, while the same redirection on a regular builtin does not.
	EXPECT_EQ(run(": < /_lesh_no_such_file_; exit 42"), 2);
	EXPECT_EQ(run("eval : < /_lesh_no_such_file_; exit 42"), 2);
	EXPECT_EQ(run("cd . < /_lesh_no_such_file_; exit 42"), 42);
}

TEST_F(ExecutorTest, CommandDemotesASpecialBuiltinSoARedirectionFailureIsSurvivable) {
	EXPECT_EQ(run("command : < /_lesh_no_such_file_; exit 42"), 42);
}

TEST_F(ExecutorTest, ClosingAnFdThatWasNeverOpenIsNotAnError) {
	// `5>&-` on a closed fd 5 is a no-op, not a failure - and the sentinel must
	// not turn it into one by trying to restore something that never existed.
	EXPECT_EQ(run("/bin/echo a 5>&- 6<&-"), 0);
}

TEST_F(ExecutorTest, ClosingStdoutMakesABuiltinThatWritesFail) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// dash reports `echo: I/O error` and 1. lesh reported success AND printed the
	// bytes later, because a failed flush leaves them in the stdio buffer and the
	// next flush ran after restore_fds had put the shell's own fd 1 back.
	EXPECT_EQ(run("cd . >&-"), 0) << "a builtin that writes nothing cannot fail";
	EXPECT_EQ(run("echo x >&-"), 1) << "a builtin that writes must notice it could not";
	EXPECT_EQ(run("echo after-the-failure"), 0)
		<< "the shell's own fd 1 was not put back";
}

// ISSUE #324. A builtin the registry calls silent, run with no redirection of its
// own, is no longer flushed around, and neither is a function call or a brace
// group without one. What that leans on: every builtin that writes is flushed
// after itself, so stdout's buffer is empty whenever a silent one runs, and its
// diagnostic - on unbuffered stderr - still lands after the output before it.
// Each case sends both streams to ONE file, which is where an order inversion
// would show.
TEST_F(ExecutorTest, ASilentBuiltinsDiagnosticKeepsItsPlaceAmongWrittenOutput) {
	const std::string path = scratch.file("silent_order.txt");
	const auto file = [&] {
		std::ifstream in{path};
		return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	};
	const auto order = [&](std::string_view text) {
		const size_t a = text.find("a\n"), b = text.find("b\n"), c = text.find("c\n");
		const size_t bracket = text.find("missing ]"), number = text.find("test:");
		return a < bracket && bracket < b && b < number && number < c &&
		       c != std::string_view::npos;
	};

	// The group carries the redirection; the commands inside carry none.
	run("{ echo a; [ 1; printf 'b\\n'; test 1 -eq x; echo c; } >" + path + " 2>&1");
	EXPECT_TRUE(order(file())) << file();

	// A function call with no redirection, inside one that has it.
	run("f() { echo a; [ 1; echo b; test 1 -eq x; echo c; }; { f; } >" + path + " 2>&1");
	EXPECT_TRUE(order(file())) << file();

	// The call itself redirected, and a nested group without one.
	run("g() { echo a; { [ 1; }; echo b; { test 1 -eq x; }; echo c; }; g >" + path + " 2>&1");
	EXPECT_TRUE(order(file())) << file();
	std::remove(path.c_str());
}

TEST_F(ExecutorTest, ASilentBuiltinWithARedirectionStillTakesTheFullPath) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// `: >file` must still create the file, and a silent builtin on a closed
	// stdout is not an error: it wrote nothing to fail.
	const std::string path = scratch.file("silent_redirect.txt");
	std::remove(path.c_str());
	EXPECT_EQ(run(": >" + path), 0);
	EXPECT_TRUE(std::ifstream{path}.good());
	std::remove(path.c_str());
	EXPECT_EQ(run(": >&-"), 0);
	EXPECT_EQ(run("true >&-; false >&-"), 1);
	// A write failure is still this builtin's own, never one a silent builtin in
	// between could have inherited or swallowed.
	EXPECT_EQ(run("echo x >&-; :; echo y >&-"), 1);
	EXPECT_EQ(run("echo x >&-; :"), 0);
}

TEST_F(ExecutorTest, ACommandThatIsOnlyRedirectionsStillPerformsThem) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// POSIX 2.9.1: no command name does not mean no redirections. lesh dropped
	// them entirely, so `>file` never created the file and `<missing` never failed.
	const std::string path = scratch.file("bare_redirect.txt");
	std::remove(path.c_str());
	EXPECT_EQ(run("> " + path), 0);
	std::ifstream created{path};
	EXPECT_TRUE(created.good()) << "a bare `>file` did not create the file";
	std::remove(path.c_str());
	EXPECT_EQ(run("< /_lesh_no_such_file_"), 2);
}

TEST_F(ExecutorTest, RedirectionsWithNoCommandNameRunInASubshell) {
	// POSIX 2.9.1 performs them in a subshell environment, so an assignment made
	// while expanding the operand is not visible afterwards. dash performs them in
	// the current environment and fails redir-p.tst for it.
	run("< ${leaked=no/such/file}");
	std::string_view value;
	EXPECT_FALSE(state.lookup("leaked", value))
		<< "the operand was expanded in the shell rather than in a subshell";
}

// ISSUE #70. POSIX 2.9.1: a command with no command name completes with the
// status of the LAST command substitution it performed - #39's rule, established
// for an assignment - applies just the same to a substitution inside a
// REDIRECTION'S OPERAND. The operand is expanded inside the fork that gives
// redirections-only their subshell environment (the test above), and that fork is
// exactly why the status went missing: `run_command_substitution`'s increment to
// `_substitutions` and its write to `_state.last_status()` happened in a process
// whose memory never rejoins this one, so `>file$(exit 17)` reported 0 rather
// than 17. A substitution in a WORD BEFORE the redirection is unaffected by this
// bug - that word is expanded in build_argv, in this process, before the fork -
// so the first case here is already correct and stays that way.
TEST_F(ExecutorTest, ASubstitutionInAWordAheadOfABareRedirectionAlreadyWorked) {
	const std::string path = scratch.file("bare_redirect_word_before.txt");
	std::remove(path.c_str());
	EXPECT_EQ(run("$(exit 5) > " + path), 5);
	std::remove(path.c_str());
}

TEST_F(ExecutorTest, ABareRedirectionWithNoSubstitutionIsZero) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	const std::string path = scratch.file("bare_redirect_no_sub.txt");
	std::remove(path.c_str());
	EXPECT_EQ(run("> " + path), 0);
	std::remove(path.c_str());
}

TEST_F(ExecutorTest, ABareRedirectionReportsItsOperandsSubstitutionStatus) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	const std::string path = scratch.file("bare_redirect_operand_sub.txt");
	std::remove(path.c_str());
	EXPECT_EQ(run("> " + path + "$(exit 17)"), 17);
	std::remove(path.c_str());
}

TEST_F(ExecutorTest, ABareRedirectionWithSeveralOperandSubstitutionsTakesTheLast) {
	// Two redirections, each with its own substitution in the operand: the LAST
	// one PERFORMED - left to right, the order every redirection is applied in -
	// decides the status, not the first and not whichever happened to succeed.
	// POSIX's question, so POSIX's preset: under multios the two are one file
	// written twice (#353).
	state.install_emulation({emulation::sh, true});
	const std::string path = scratch.file("bare_redirect_last_sub.txt");
	std::remove(path.c_str());
	EXPECT_EQ(run("> " + path + "$(exit 3) > " + path + "$(exit 9)"), 9);
	std::remove(path.c_str());
}

namespace {
std::string file_text(const std::string& path) {
	std::ifstream in{path};
	return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}
} // namespace

TEST_F(ExecutorTest, EveryOutputTargetGetsTheOutputUnderMultios) {
	// #353: the lesh preset has multios. Each file is read straight after the
	// command: the writer is reaped before the status is reported.
	const std::string a = scratch.file("multios_a");
	const std::string b = scratch.file("multios_b");
	const int before = ::open("/dev/null", O_RDONLY);
	::close(before);
	EXPECT_EQ(run("echo hi >" + a + " >" + b), 0);
	EXPECT_EQ(file_text(a), "hi\n");
	EXPECT_EQ(file_text(b), "hi\n");
	EXPECT_EQ(run("/bin/echo ext >" + a + " >>" + b), 0);
	EXPECT_EQ(file_text(a), "ext\n");
	EXPECT_EQ(file_text(b), "hi\next\n");
	EXPECT_EQ(run("{ echo g; /bin/sh -c 'exit 4'; } >" + a + " >" + b), 4);
	EXPECT_EQ(file_text(b), "g\n");
	// Every fd the walk took is put back or closed.
	const int after = ::open("/dev/null", O_RDONLY);
	::close(after);
	EXPECT_EQ(after, before);
}

TEST_F(ExecutorTest, EveryInputSourceIsReadInOrderUnderMultios) {
	const std::string a = scratch.file("multios_in_a");
	const std::string b = scratch.file("multios_in_b");
	const std::string c = scratch.file("multios_in_c");
	EXPECT_EQ(run("echo A >" + a + "; echo B >" + b), 0);
	EXPECT_EQ(run("/bin/cat <" + a + " <" + b + " >" + c), 0);
	EXPECT_EQ(file_text(c), "A\nB\n");
	EXPECT_EQ(run("read x <" + a + " <" + b + "; read y <" + b + "; echo $x$y >" + c), 0);
	EXPECT_EQ(file_text(c), "AB\n");
}

TEST_F(ExecutorTest, AnInputNobodyReadsAnyMoreIsNotWaitedFor) {
	// #524: a fifo this process holds open never ends and has nothing to say. A
	// shell that waits for it does so until the test's time is up.
	const std::string a = scratch.file("multios_short");
	const std::string silent = scratch.file("multios_silent");
	ASSERT_EQ(::mkfifo(silent.c_str(), 0600), 0);
	const int held = ::open(silent.c_str(), O_RDWR | O_NONBLOCK);
	ASSERT_GE(held, 0);
	EXPECT_EQ(run("echo A >" + a), 0);
	const std::string inputs = " <" + a + " <" + silent;
	for (const std::string& command :
	     {"/usr/bin/true" + inputs, "read x" + inputs, "{ /usr/bin/true; }" + inputs,
	      "( read x )" + inputs, "x=$(read y" + inputs + ")", "x=$(/usr/bin/true" + inputs + ")",
	      "/bin/echo P | /usr/bin/head -1 >/dev/null" + inputs}) {
		EXPECT_EQ(run(command), 0) << command;
		// Nor is what comes later taken for a command that is over.
		ASSERT_EQ(::write(held, "later", 5), 5);
		char got[8]{};
		EXPECT_EQ(::read(held, got, sizeof got), 5) << command;
	}
	::close(held);
}

TEST_F(ExecutorTest, AReaderLeftBehindGetsEveryInputAndTheShellGoesOn) {
	// #524: the reader starts only when the group is over, and the inputs are
	// more than a pipe holds: a shell that waits for them waits for itself.
	const std::string a = scratch.file("multios_left_a");
	const std::string big = scratch.file("multios_left_big");
	const std::string out = scratch.file("multios_left_out");
	const std::string go = scratch.file("multios_left_go");
	ASSERT_EQ(::mkfifo(go.c_str(), 0600), 0);
	EXPECT_EQ(run("echo A >" + a + "; i=0; while ((i < 20000)); do echo line$((i++)); done >" + big), 0);
	EXPECT_EQ(run("{ { read g <" + go + "; /bin/cat; } <&3 >" + out + " & } <" + a + " <" + big +
	              " <" + a + " 3<&0; echo x >" + go + "; wait"),
	          0);
	EXPECT_EQ(file_text(out), "A\n" + file_text(big) + "A\n");
}

TEST_F(ExecutorTest, TheLastOutputTargetWinsWithoutMultios) {
	state.install_emulation({emulation::sh, true});
	const std::string a = scratch.file("posix_a");
	const std::string b = scratch.file("posix_b");
	EXPECT_EQ(run("echo hi >" + a + " >" + b), 0);
	EXPECT_EQ(file_text(a), "");
	EXPECT_EQ(file_text(b), "hi\n");
}

TEST_F(ExecutorTest, ABareRedirectionsSubstitutionYieldsToALaterAssignments) {
	// Redirections are performed before assignments (POSIX 2.9.1's order, and
	// #50's own reading of it), so an assignment's substitution AFTER a
	// redirection's is the one that wins - and the assignment itself must still
	// land, exactly as #39 left it.
	const std::string path = scratch.file("bare_redirect_then_assign.txt");
	std::remove(path.c_str());
	EXPECT_EQ(run("> " + path + "$(exit 17) x=$(exit 3)"), 3);
	std::string_view value;
	EXPECT_TRUE(state.lookup("x", value));
	EXPECT_EQ(value, "");
	std::remove(path.c_str());
}

TEST_F(ExecutorTest, ABareRedirectionsSubstitutionSurvivesAPlainAssignment) {
	// The inverse of the case above: an assignment that performs NO substitution
	// of its own must not erase the redirection operand's status - before the
	// fix this reported 0, because the operand's substitution never reached this
	// process at all.
	const std::string path = scratch.file("bare_redirect_then_plain_assign.txt");
	std::remove(path.c_str());
	EXPECT_EQ(run("> " + path + "$(exit 17) x=1"), 17);
	std::string_view value;
	EXPECT_TRUE(state.lookup("x", value));
	EXPECT_EQ(value, "1");
	std::remove(path.c_str());
}

TEST_F(ExecutorTest, AnAssignmentIsSkippedWhenItsRedirectionFails) {
	// dash leaves the variable unset after `x=1 </missing` and sets it after
	// `x=1 </dev/null`, so the redirection gates the assignment.
	run("kept=yes < /dev/null");
	run("dropped=yes < /_lesh_no_such_file_");
	std::string_view value;
	EXPECT_TRUE(state.lookup("kept", value));
	EXPECT_FALSE(state.lookup("dropped", value));
}

TEST_F(ExecutorTest, AHereDocumentGoesToTheFdItWasWrittenFor) {
	// `3<<END` feeds fd 3, not stdin. The fd was hardcoded to STDIN_FILENO, so
	// `cat 3<<END <&3` read the terminal and several here-documents on one command
	// all landed on stdin, leaving only the last one readable.
	EXPECT_EQ(run("/bin/cat 3<<END <&3 >/dev/null\nfoo\nEND\n"), 0);
	EXPECT_EQ(run("{ /bin/cat <&4; /bin/cat <&3; } <<A 3<<B 4<<C >/dev/null\n"
	              "zero\nA\nthree\nB\nfour\nC\n"), 0);
}

namespace {

int lowest_free_fd() {
	const int fd = ::open("/dev/null", O_RDONLY);
	::close(fd);
	return fd;
}

} // namespace

// #352: the word is one field - not split, not globbed - with a newline added.
TEST_F(ExecutorTest, AHereStringFeedsItsWordAndANewline) {
	const int before = lowest_free_fd();
	EXPECT_EQ(run("read a b <<< \"x  y z\"; s='p  *'; read -r v <<< $s; read -r e <<< ''"), 0);
	std::string_view value;
	ASSERT_TRUE(state.lookup("a", value));
	EXPECT_EQ(value, "x");
	ASSERT_TRUE(state.lookup("b", value));
	EXPECT_EQ(value, "y z");
	ASSERT_TRUE(state.lookup("v", value));
	EXPECT_EQ(value, "p  *");
	ASSERT_TRUE(state.lookup("e", value));
	EXPECT_EQ(value, "");
	EXPECT_EQ(run("{ read -r w <&5; } 5<<< five"), 0);
	ASSERT_TRUE(state.lookup("w", value));
	EXPECT_EQ(value, "five");
	EXPECT_EQ(lowest_free_fd(), before) << "every fd the here-strings took is put back";
	EXPECT_EQ(capture("/bin/cat <<< hi; /bin/cat 3<<< three <&3"), "hi\nthree\n");
}

// Every preset has it, sh included: POSIX gives `<<<` no meaning (it is `<<`
// with no delimiter word), so no conforming script changes, and bash --posix,
// ksh and lesh's own `[[` and arrays under sh take the same view. Without
// multios the last input wins, as in bash.
TEST_F(ExecutorTest, AHereStringUnderTheShPreset) {
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(run("read -r v </dev/null <<< 'a  b'"), 0);
	std::string_view value;
	ASSERT_TRUE(state.lookup("v", value));
	EXPECT_EQ(value, "a  b");
}

// Past what one write into a pipe is sure to take, the text goes into an
// unlinked file in $TMPDIR instead - for a here-string and a here-document
// alike, and with no writer process for either. A TMPDIR that cannot hold it
// fails the redirection; a short text never needs it.
TEST_F(ExecutorTest, ATextLargerThanAPipeGoesThroughAFile) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	const int before = lowest_free_fd();
	const std::string tmp = scratch.file("tmp");
	ASSERT_EQ(::mkdir(tmp.c_str(), 0700), 0);
	EXPECT_EQ(run("TMPDIR=" + tmp + "; big=$(printf '%0200000d' 0)\n"
	              "read -r v <<< \"$big\"; n=${#v}\n"
	              "read -r h <<EOF\n$big\nEOF\nm=${#h}"),
	          0);
	std::string_view value;
	ASSERT_TRUE(state.lookup("n", value));
	EXPECT_EQ(value, "200000");
	ASSERT_TRUE(state.lookup("m", value));
	EXPECT_EQ(value, "200000");
	EXPECT_EQ(lowest_free_fd(), before);
	EXPECT_EQ(capture("ls -A " + tmp), "") << "the file was unlinked at once";
	EXPECT_EQ(run("TMPDIR=/_lesh_no_such_dir_352; read -r v 2>/dev/null <<< \"$big\""), 2);
	EXPECT_EQ(run("read -r v <<< short"), 0);
	EXPECT_EQ(lowest_free_fd(), before);
}

TEST_F(ExecutorTest, DuplicatingADescriptorChecksItsAccessMode) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// POSIX 2.7.6: `>&n` requires n open for output. dup2 cannot tell, so
	// `3</dev/null >&3` aimed a read-only fd at stdout and succeeded - in lesh
	// and in dash, which fails redir-p.tst for it. `<&n` is not checked: dash,
	// bash and zsh all leave it to the command that reads (#471).
	EXPECT_EQ(run("{ :; } 3</dev/null >&3"), 2);
	EXPECT_EQ(run("{ :; } 3>/dev/null <&3"), 0);
	EXPECT_EQ(run("{ :; } 3</dev/null <&3"), 0);
	EXPECT_EQ(run("{ :; } 3>/dev/null >&3"), 0);
}

namespace {

// The hang in issue #50, asserted without a terminal.
//
// A pipeline stage's words were expanded in the SHELL, before the stage's child
// had the pipe on fd 0, so a command substitution in them read the shell's own
// standard input. Every runner in this project passes /dev/null there - probe.py
// and spec_run.py both do, deliberately - and against /dev/null the bug is a
// wrong answer: an empty string instead of the piped data. On a TERMINAL the same
// read blocks and the shell hangs, which is how the bug was found and what it
// cost two sessions on the #17 map.
//
// The differential corpus cannot express that, so this asserts the CAUSE instead
// of the symptom: fd 0 carries bytes the stage must never see, and they must
// still be unread afterwards. An fd 0 that no stage reads is exactly the property
// that makes the terminal case terminate.
class PipelineStdinTest : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;
	int _original_stdin = -1;

	void SetUp() override { _original_stdin = ::dup(STDIN_FILENO); }

	void TearDown() override {
		if (_original_stdin >= 0) {
			::dup2(_original_stdin, STDIN_FILENO);
			::close(_original_stdin);
		}
	}

	// Puts bytes on fd 0 that no pipeline stage is allowed to read. The write end
	// is CLOSED: a stage that reads them anyway then sees EOF rather than blocking,
	// because a test that hangs when it fails is the same failure mode it is here
	// to prevent. What is left on fd 0 is the verdict.
	void feed_stdin(std::string_view text) {
		int fds[2] = {-1, -1};
		ASSERT_EQ(::pipe(fds), 0);
		ASSERT_EQ(::write(fds[1], text.data(), text.size()),
		          static_cast<ssize_t>(text.size()));
		::close(fds[1]);
		ASSERT_EQ(::dup2(fds[0], STDIN_FILENO), STDIN_FILENO);
		::close(fds[0]);
	}

	std::string unread_stdin() {
		char buffer[64] = {};
		const ssize_t got = ::read(STDIN_FILENO, buffer, sizeof(buffer));
		return got > 0 ? std::string{buffer, static_cast<size_t>(got)} : std::string{};
	}

	// Runs `code` with its output in a file, because the shell writes to fd 1 and
	// the test needs to read what it wrote.
	std::string output_of(const std::string& code) {
		const std::string path = scratch.file("pipeline_stage_stdin.txt");
		std::remove(path.c_str());
		// The source must OUTLIVE the tree: the nodes hold views into it, not copies.
		const std::string source = "{ " + code + "; } > " + path;
		const tree t = parse(pool, source);
		tree_walking_executor ex{pool, state};
		std::ignore = ex.run(t);
		std::ifstream in{path};
		std::string out{std::istreambuf_iterator<char>{in},
		                std::istreambuf_iterator<char>{}};
		std::remove(path.c_str());
		return out;
	}
};

} // namespace

TEST_F(PipelineStdinTest, ACommandSubstitutionInAStageReadsThePipeNotTheShellsStdin) {
	feed_stdin("TERMINAL\n");
	EXPECT_EQ(output_of("echo a | echo $(cat)"), "a\n");
	EXPECT_EQ(unread_stdin(), "TERMINAL\n")
		<< "the substitution read the shell's fd 0 - on a terminal that is the hang";
}

TEST_F(PipelineStdinTest, AnExternalStagesSubstitutionReadsThePipeNotTheShellsStdin) {
	// The external path forks and execs; the builtin path stays in the stage's own
	// process. Both expanded in the parent, so both have to be asserted.
	feed_stdin("TERMINAL\n");
	EXPECT_EQ(output_of("echo a | /bin/echo $(cat)"), "a\n");
	EXPECT_EQ(unread_stdin(), "TERMINAL\n");
}

TEST_F(PipelineStdinTest, ASubstitutionInsideArithmeticInAStageReadsThePipe) {
	// `$(( $(cat) + 1 ))` reached the same expander from a different entry point,
	// and answered 1 - arithmetic on the empty string - rather than hanging only
	// once the terminal case was tried.
	feed_stdin("TERMINAL\n");
	EXPECT_EQ(output_of("echo 3 | echo $(( $(cat) + 1 ))"), "4\n");
	EXPECT_EQ(unread_stdin(), "TERMINAL\n");
}

// A STAGE MUST NOT HOLD THE READ END OF ITS OWN OUTPUT. A stage that kept a copy
// of it is a reader that never goes away: once the real reader exits, writes
// still succeed until the pipe fills and then block forever, so `yes | head -1`
// never returned and `tail -f log | head -1` could not notice `head` had gone.
//
// The first stage writes once every OTHER reader of its pipe is provably gone,
// and the write must then fail. There are two others, and an event for each:
//
//   - The second stage's fd 0. It closes it and only THEN opens FIFO `closed`
//     to write, so the third stage's open of `closed` returns after the close.
//   - THE SHELL'S OWN COPY (#376). The parent closes its read end only after
//     the fork of the stage that reads it has returned. Under load it was
//     descheduled in that window while #363's two stages finished their
//     handshake, and the write found the shell still holding the pipe (4 in
//     300 at load 30). That close comes before the parent forks the NEXT
//     stage, so the third stage running at all is the event that proves it.
//
// The third stage then opens FIFO `go` to write, which releases the first
// stage's `read`. Each open blocks until its other end comes and every stage
// reaches its own, so nothing here waits on a clock. EACH HANDSHAKE SENDS A
// LINE rather than relying on EOF: with an empty `: >` writer, the reader on
// macOS sometimes stayed in `read` after the writer had closed (once in ~400
// runs under load, a hang). SIGPIPE is ignored in the first stage, so the
// write's failure is a status and the test never hangs on it.
TEST_F(ExecutorTest, AStageHoldsNoReadEndOfItsOwnOutputPipe) {
	const std::string closed = scratch.file("second_stage_closed_its_input");
	const std::string go = scratch.file("only_the_writer_is_left");
	const std::string verdict = scratch.file("write_status");
	ASSERT_EQ(::mkfifo(closed.c_str(), 0600), 0);
	ASSERT_EQ(::mkfifo(go.c_str(), 0600), 0);
	(void)run("{ trap '' PIPE; read line < " + go + "; echo b; echo $? > " + verdict + "; }"
	          + " | { exec <&-; echo > " + closed + "; }"
	          + " | { read line < " + closed + "; echo > " + go + "; }");
	std::ifstream in{verdict};
	std::string status;
	std::getline(in, status);
	EXPECT_NE(status, "0") << "the write found a reader: the stage held its own pipe's read end";
	EXPECT_FALSE(status.empty());
}

// Assignment prefixes (#31). Four paths apply a prefix - a function call, a
// builtin in the table, one of the executor's own, and `exec` - and two of them
// did not apply it at all, while a fifth expanded it in the wrong process.
TEST_F(ExecutorTest, ACommandSubstitutionInAPrefixReachesTheCommand) {
	// The child expanded the prefix itself, with an expander built with NO command
	// runner, so a substitution in a prefix value had nothing to run it and the
	// variable was exported empty. It is the shell that read the command which owes
	// the expansion, POSIX 2.9.1.
	EXPECT_EQ(capture("x=$(echo z) /bin/sh -c 'echo [$x]'"), "[z]\n");
	EXPECT_EQ(capture("echo body | x=$(cat) /bin/sh -c 'echo [$x]'"), "[body]\n");
}

TEST_F(ExecutorTest, APrefixOnEvalAndDotIsVisibleAndPersists) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// try_run_executor_builtin was handed the assignments and passed them on to
	// `exec` alone, so neither `eval` nor `.` could see its own prefix.
	EXPECT_EQ(capture("x=1 eval 'echo \"in=[$x]\"'"), "in=[1]\n");
	std::string_view value;
	// Both are SPECIAL builtins, so POSIX makes the prefix persist rather than be
	// restored. dash prints 1 for `x=1 . /dev/null; echo $x`.
	EXPECT_EQ(run("kept=yes eval ':'"), 0);
	ASSERT_TRUE(state.lookup("kept", value));
	EXPECT_EQ(value, "yes");
	EXPECT_EQ(run("dotted=yes . /dev/null"), 0);
	ASSERT_TRUE(state.lookup("dotted", value));
	EXPECT_EQ(value, "yes");
}

TEST_F(ExecutorTest, CommandDemotesASpecialBuiltinSoItsPrefixIsRestored) {
	// zsh's `command` runs only externals unless posixbuiltins is on (#471).
	EXPECT_EQ(run("command eval : 2>/dev/null"), 127);
	EXPECT_EQ(run("command eval : 2>/dev/null | cat; (exit ${pipestatus[1]})"), 127);
	state.install_emulation({emulation::sh, true});
	// `command` makes a special builtin behave like a regular one, and the
	// assignment follows the demotion: command-p.tst's 'assignment on special
	// built-in is temporary' is `a=a; a=b command :; echo $a` expecting `a`.
	std::ignore = state.set("a", "a");
	EXPECT_EQ(run("a=b command :"), 0);
	std::string_view value;
	ASSERT_TRUE(state.lookup("a", value));
	EXPECT_EQ(value, "a") << "the prefix outlived a builtin `command` had demoted";
	EXPECT_EQ(capture("x=1 command eval 'echo \"in=[$x]\"'"), "in=[1]\n")
		<< "demoted or not, the builtin still has to SEE its prefix";
	EXPECT_FALSE(state.lookup("x", value));
	// `exec` with no command is the same rule: it persists, unless demoted.
	EXPECT_EQ(run("gone=yes command exec"), 0);
	EXPECT_FALSE(state.lookup("gone", value));
}

TEST_F(ExecutorTest, APrefixOnARegularExecutorBuiltinIsRestored) {
	// `wait` is regular, so its prefix lasts only for the command - the same rule
	// as `cd`, reached through a different dispatch.
	EXPECT_EQ(run("temp=yes wait"), 0);
	std::string_view value;
	EXPECT_FALSE(state.lookup("temp", value));
}

// --- `--` ends the options of an operand-only special builtin -----------------
//
// POSIX XCU 1.4: a utility that takes operands and no options recognises `--` as
// a first argument to be discarded. `break`, `continue`, `.`, `eval`, `exit` and
// `return` are all of that shape and every one read argv[1] as its operand, so
// `return -- 56` returned 0 and `eval -- 'echo foo'` looked for a command named
// `--`. dash rejects all four and fails the case in each of return-p.tst,
// exit-p.tst and eval-p.tst; the divergence is deliberate.

TEST_F(ExecutorTest, TheSeparatorPrecedesTheOperandOfExitAndReturn) {
	EXPECT_EQ(run("exit -- 56"), 56);
	EXPECT_EQ(run("f() { return -- 56; }; f"), 56);
	// With nothing after it the separator leaves the DEFAULT operand, not an
	// operand of `--`: `exit --` is `exit`.
	state.set_last_status(9);
	EXPECT_EQ(run("(exit 41); exit --"), 41);
}

TEST_F(ExecutorTest, TheSeparatorPrecedesTheOperandOfEvalAndDot) {
	EXPECT_EQ(capture("eval -- 'echo foo'"), "foo\n");
	EXPECT_EQ(run("eval -- 'exit 23'"), 23);
	// `.` too: dot-p.tst's 'option-operand separator' is `. -- ./file1`. A real
	// script rather than /dev/null, so the assertion is that the file after the
	// separator was READ and not merely that nothing complained.
	const std::string script = scratch.file("dot_separator.sh");
	{
		std::ofstream out{script};
		out << "exit 23\n";
	}
	EXPECT_EQ(run(". -- " + script), 23);
	std::remove(script.c_str());
	// Only the FIRST `--` is discarded, so a second one is an operand - here a
	// filename that does not exist.
	EXPECT_NE(run(". -- -- 2>/dev/null"), 0);
}

// --- control flow unwinds before the operator that follows it ------------------

TEST_F(ExecutorTest, ABreakBeforeAndDoesNotRunTheRightHandSide) {
	// `break` reports 0, and 0 is exactly what `&&` continues on, so reading the
	// left operand's STATUS alone ran the echo. break-p.tst's 'breaking before &&'.
	EXPECT_EQ(capture("for i in 1; do break && echo reached1; echo reached2; done"), "");
	EXPECT_EQ(capture("for i in 1; do continue && echo reached1; echo reached2; done"),
	          "");
	EXPECT_EQ(capture("f() { return && echo reached1; echo reached2; }; f"), "");
	// The `||` forms passed already, 0 being what `||` stops on - kept so a fix
	// that swapped the two operators would be caught.
	EXPECT_EQ(capture("for i in 1; do break || echo reached1; echo reached2; done"), "");
	EXPECT_EQ(capture("f() { return || echo reached1; echo reached2; }; f"), "");
	// `exit` unwinds through the operator too, and there the status is visible.
	EXPECT_EQ(run("exit 5 && echo reached"), 5);
}

TEST_F(ExecutorTest, AnUnwindBeforeAndKeepsTheStatusTheBuiltinReported) {
	// The and-or list reports the LEFT operand, not zero from a right-hand side it
	// never ran. `break` and a bare `return` both report 0, so a non-zero `return`
	// is what distinguishes the two.
	EXPECT_EQ(run("f() { return 7 && echo reached; }; f"), 7);
	EXPECT_EQ(capture("f() { return 7 && echo reached; }; f; echo st=$?"), "st=7\n");
}

// --- `break 0` is an error, not a no-op ---------------------------------------

TEST_F(ExecutorTest, AZeroOperandToBreakIsAnError) {
	state.install_emulation({emulation::sh, true});
	// Zero levels is what consume_loop_flow reads as "already arrived", so the
	// break vanished and the loop ran on into `echo reached`. break-p.tst's
	// 'zero operand' wants a diagnostic and a non-zero status; dash exits 2.
	EXPECT_EQ(run("for i in 1; do break 0; done 2>/dev/null"), 2);
	EXPECT_EQ(run("for i in 1; do continue 0; done 2>/dev/null"), 2);
	EXPECT_EQ(capture("for i in 1; do break 0; echo reached; done 2>/dev/null"), "");
	// A special builtin's failure exits a non-interactive shell, so nothing after
	// the loop runs either.
	EXPECT_EQ(capture("for i in 1; do break 0; done 2>/dev/null; echo after"), "");
}

TEST_F(ExecutorTest, ANonNumericOrNegativeOperandToBreakIsAnError) {
	state.install_emulation({emulation::sh, true});
	// atoi answered 0 for `x` and -1 for `-1`, and a negative level would make
	// `--_flow_level <= 0` true at the first loop - indistinguishable from 1.
	EXPECT_EQ(run("for i in 1; do break x; done 2>/dev/null"), 2);
	EXPECT_EQ(run("for i in 1; do break -1; done 2>/dev/null"), 2);
	EXPECT_EQ(run("for i in 1; do continue 1x; done 2>/dev/null"), 2);
}

TEST_F(ExecutorTest, ALevelPastTheNestingDepthStillBreaksOutOfTheLoop) {
	// The clamp must not turn a huge operand back into the zero this refuses.
	// break-p.tst's 'breaking much more than actual nest level one'.
	EXPECT_EQ(capture("for i in 1; do break 100; echo reached; done"), "");
	EXPECT_EQ(capture("for i in 1; do break 99999999999999; echo reached; done"), "");
}

// --- nothing to run is status zero --------------------------------------------

TEST_F(ExecutorTest, EvalWithNothingToRunReportsZero) {
	// run_source started from the CALLER's `$?`, so `eval` on blank text reported
	// the status of whatever ran before it. eval-p.tst's 'evaluating null
	// operands' is `false; eval '' '' ''` expecting 0.
	EXPECT_EQ(run("(exit 1); eval '' '' ''"), 0);
	EXPECT_EQ(run("(exit 1); eval ''"), 0);
	EXPECT_EQ(run("(exit 1); eval"), 0);
	EXPECT_EQ(run("(exit 1); eval '# only a comment'"), 0);
	// A command that DID run still decides, so this is not a blanket zero.
	EXPECT_EQ(run("eval 'exit 3'"), 3);
}

// --- how eval reads its operand (#398) ----------------------------------------

TEST_F(ExecutorTest, ZshEvalParsesItsWholeStringBeforeRunningAny) {
	// zsh parses an eval string whole: a syntax error anywhere means nothing of
	// it runs, and an alias it defines is not in effect for the rest of it. The
	// error is contained, status 1, and the caller carries on.
	grammar_from_state = true;
	for (const emulation e : {emulation::lesh, emulation::zsh}) {
		state.install_emulation({e, true});
		EXPECT_EQ(capture("eval 'echo a\necho b\nfi' 2>/dev/null; echo \"st=$?\""), "st=1\n");
		EXPECT_EQ(capture("eval 'echo a; if' 2>/dev/null; echo \"st=$?\""), "st=1\n");
		EXPECT_EQ(capture("eval 'echo a\necho \"b' 2>/dev/null; echo \"st=$?\""), "st=1\n");
		EXPECT_EQ(capture("unalias -a; eval 'alias x=echo\nx hi' 2>/dev/null; echo \"st=$?\""),
		          "st=127\n");
		EXPECT_EQ(capture("unalias -a; eval 'alias x=echo\nf() { x in-f; }\nf' 2>/dev/null; "
		                  "echo \"st=$?\""),
		          "st=127\n");
		// A nested eval is parsed when it runs, after the outer one defined the alias.
		EXPECT_EQ(capture("unalias -a; eval 'alias x=echo\neval \"x nested\"\nx outer' 2>/dev/null; "
		                  "echo \"st=$?\""),
		          "nested\nst=127\n");
		// What the whole parse must keep: line numbers, here-documents, exit, errexit.
		EXPECT_EQ(capture("eval 'echo $LINENO\necho $LINENO'"), "1\n2\n");
		EXPECT_EQ(capture("eval 'cat <<E\nhd\nE\necho x'"), "hd\nx\n");
		EXPECT_EQ(run("eval 'exit 3; echo no\necho no'"), 3);
		EXPECT_EQ(capture("(set -e; eval 'false\necho no'; echo no)"), "");
		EXPECT_EQ(run("(exit 1); eval '\n# nothing\n'"), 0);
	}
}

TEST_F(ExecutorTest, ZshEvalAtAPromptRunsNothingOfADefectiveString) {
	const lesh::testing::interactive_disposition_guard signals;
	// `eval 'echo b; if'` printed b, status 0.
	grammar_from_state = true;
	state.set_interactive(true);
	EXPECT_EQ(capture("eval 'echo b; if' 2>/dev/null; echo \"st=$?\""), "st=1\n");
	EXPECT_EQ(capture("eval 'echo a\nfi' 2>/dev/null; echo \"st=$?\""), "st=1\n");
}

TEST_F(ExecutorTest, AnInteractiveShellRunsNothingOfADefectiveLine) {
	// #459. What the parser recovered was run: `echo x >` printed x.
	const lesh::testing::interactive_disposition_guard dispositions;
	grammar_from_state = true;
	for (const emulation e : {emulation::lesh, emulation::zsh, emulation::sh, emulation::bash}) {
		state.install_emulation({e, true});
		state.set_interactive(true);
		const int refused = e == emulation::sh || e == emulation::bash ? 2 : 1;  // as a script's
		for (const char* line : {"ran=1; echo x >", "ran=1; cat <<", "ran=1; foo )", "ran=1 && || ran=1",
		                         "ran=1 ;; ran=1", "ran=1; done", "ran=1; echo x > >", "ran=1; fi",
		                         "ran=1; echo a >&", "fi\nran=1"}) {
			SCOPED_TRACE(line);
			run("ran=0; true");
			tree_walking_executor ex{pool, state};
			::testing::internal::CaptureStderr();
			const int status = ex.run_input(std::string_view{line});
			const std::string said = ::testing::internal::GetCapturedStderr();
			EXPECT_EQ(status, refused);
			EXPECT_EQ(state.last_status(), refused);
			EXPECT_NE(said.find("error"), std::string::npos) << said;
			EXPECT_FALSE(ex.exit_requested());
			EXPECT_EQ(capture("echo $ran"), "0\n");
		}
	}
}

TEST_F(ExecutorTest, ZshDotScriptsStillReadOneCommandAtATime) {
	// zsh reads a dot script as input, not as one string: an alias on one line is
	// in effect on the next, and the lines before a syntax error run.
	grammar_from_state = true;
	const std::string script = scratch.file("dot_alias.sh");
	std::ofstream{script} << "alias y=echo\ny hi\n";
	EXPECT_EQ(capture(". " + script), "hi\n");
	std::ofstream{script} << "echo a\nfi\n";
	EXPECT_EQ(capture(". " + script + " 2>/dev/null"), "a\n");
}

TEST_F(ExecutorTest, ShAndBashEvalReadOneCommandAtATime) {
	// dash and bash read an eval operand as shell input: each complete command
	// runs before the next is parsed, so the lines before a syntax error run and
	// an alias defined on one line is in effect on the next.
	for (const emulation e : {emulation::sh, emulation::bash}) {
		state.install_emulation({e, true});
		if (e == emulation::bash) {  // whose scripts expand no alias until asked (#469)
			EXPECT_EQ(run("shopt -s expand_aliases"), 0);
		}
		EXPECT_EQ(capture("eval 'echo a\necho b\nfi' 2>/dev/null"), "a\nb\n");
		EXPECT_EQ(capture("eval 'echo a; if' 2>/dev/null"), "");
		EXPECT_EQ(capture("unalias -a; eval 'alias x=echo\nx hi'"), "hi\n");
		EXPECT_EQ(capture("unalias -a; eval 'alias x=echo\nf() { x in-f; }\nf'"), "in-f\n");
		EXPECT_EQ(capture("unalias -a; eval 'alias x=echo; x hi' 2>/dev/null; echo \"st=$?\""),
		          "st=127\n");
		EXPECT_EQ(capture("eval 'echo $LINENO\necho $LINENO'"), "1\n2\n");
		EXPECT_EQ(capture("eval 'cat <<E\nhd\nE\necho x'"), "hd\nx\n");
		EXPECT_EQ(run("eval 'exit 3; echo no\necho no'"), 3);
	}
}

TEST_F(ExecutorTest, DottingAFileWithNoCommandsReportsZero) {
	// dot-p.tst's 'empty dot script': `(exit 1); . /dev/null` expects 0.
	EXPECT_EQ(run("(exit 1); . /dev/null"), 0);
	// And `$?` inside the script is still the caller's, which is what dot-p.tst's
	// 'non-empty dot script' asserts - the initial status is the value RETURNED
	// when nothing runs, not a write to `$?`.
	const std::string script = scratch.file("dot_status.sh");
	{
		std::ofstream out{script};
		out << "echo $?\n";
	}
	EXPECT_EQ(capture("(exit 5); . " + script), "5\n");
	std::remove(script.c_str());
}

// --- `.` searches $PATH, and its failure is fatal (dot-p.tst) ------------------

TEST_F(ExecutorTest, DotSearchesPathForAnOperandWithNoSlash) {
	// run_file fopen()ed the operand, which searches the WORKING DIRECTORY.
	// dot-p.tst's 'dot script in $PATH' passed anyway because the case sets
	// `PATH=$PWD` and the two answers coincide there.
	const std::string dir = scratch.file("dot_path");
	ASSERT_EQ(run("mkdir -p " + dir), 0);
	const std::string script = dir + "/on_the_path";
	{
		std::ofstream out{script};
		out << "exit 11\n";
	}
	std::ignore = state.set("PATH", dir);
	EXPECT_EQ(run(". on_the_path"), 11);
	// A dot script need only be READABLE, never executable: sharing the command
	// search's X_OK test would break `. lib.sh` on every library ever written.
	EXPECT_EQ(run("chmod 444 " + script + "; . on_the_path"), 11);
	// And the search does NOT fall back to the working directory, which is what
	// dash does. `.` with a PATH that does not name it must not find the file.
	std::ignore = state.set("PATH", "/nonexistent");
	EXPECT_NE(run(". on_the_path 2>/dev/null"), 0);
	std::remove(script.c_str());
}

TEST_F(ExecutorTest, DotFailingToFindItsScriptExitsANonInteractiveShell) {
	// `.` is a SPECIAL builtin, so the rule #34 established for a redirection
	// failure applies: `. _no_such_file_; echo not reached` printed `not reached`.
	// dot-p.tst's 'dot script not found' cases, in $PATH and relative. zsh's
	// `.` is no special builtin: 127, and the shell goes on (A01grammar).
	EXPECT_EQ(capture(". ./_no_such_file_ 2>/dev/null; echo $?"), "127\n");
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(capture(". _no_such_file_ 2>/dev/null; echo not reached"), "");
	EXPECT_EQ(capture(". ./_no_such_file_ 2>/dev/null; echo not reached"), "");
	EXPECT_EQ(capture(". 2>/dev/null; echo not reached"), "");
	// 2, which is what dash answers; the operand of `.` is not a command name, so
	// the 127 lesh reported was the status of a search that never happened.
	EXPECT_EQ(run(". ./_no_such_file_ 2>/dev/null"), 2);
	// A SUBSHELL exits and the shell that forked it carries on.
	EXPECT_EQ(capture("(. ./_no_such_file_ 2>/dev/null); echo reached"), "reached\n");
	// A status the SCRIPT reported is not a search failure and must not be fatal.
	const std::string script = scratch.file("dot_fatal.sh");
	{
		std::ofstream out{script};
		out << "(exit 3)\n";
	}
	EXPECT_EQ(capture(". " + script + "; echo reached=$?"), "reached=3\n");
	std::remove(script.c_str());
}

TEST_F(ExecutorTest, DotFailingIsSurvivableInAnInteractiveShellAndUnderCommand) {
	// An interactive shell reports and carries on - dot-p.tst asserts both halves
	// separately - and `command .` demotes the special builtin, which is the same
	// distinction the redirection-failure path makes.
	EXPECT_EQ(capture("command . ./_no_such_file_ 2>/dev/null; echo reached"),
	          "reached\n");
	const lesh::testing::interactive_disposition_guard dispositions;
	state.set_interactive(true);
	EXPECT_EQ(capture(". ./_no_such_file_ 2>/dev/null; echo reached"), "reached\n");
}

// --- a dot script is a return boundary ---------------------------------------

TEST_F(ExecutorTest, ReturnFromADotScriptStopsAtThatScript) {
	// POSIX XCU `return`: the unwind ends at the innermost function OR dot script.
	// It ended at neither here - `return` in a sourced script unwound past every
	// enclosing one, which is return-p.tst's 'returning from dot script, nested in
	// another dot script' and 'nested in function'.
	const std::string inner = scratch.file("return_inner.sh");
	const std::string outer = scratch.file("return_outer.sh");
	{
		std::ofstream out{inner};
		out << "echo in inner\nreturn\necho not reached\n";
	}
	{
		std::ofstream out{outer};
		out << "echo in outer\n. " << inner << "\necho out outer\n";
	}
	EXPECT_EQ(capture(". " + outer + "; echo after"),
	          "in outer\nin inner\nout outer\nafter\n");
	EXPECT_EQ(capture("f() { echo in f; . " + inner + "; echo out f; }; f; echo after"),
	          "in f\nin inner\nout f\nafter\n");
	std::remove(inner.c_str());
	std::remove(outer.c_str());
}

TEST_F(ExecutorTest, ReturnFromADotScriptStillReportsItsOwnStatus) {
	// The boundary consumes the UNWIND and not the status: return-p.tst's
	// 'specifying exit status in returning from dot script' expects 17.
	const std::string script = scratch.file("return_status.sh");
	{
		std::ofstream out{script};
		out << "(exit 1)\nreturn 17\n";
	}
	EXPECT_EQ(run(". " + script), 17);
	std::remove(script.c_str());
}

TEST_F(ExecutorTest, EvalIsNotAReturnBoundary) {
	// `eval` shares run_source with `.` and must NOT stop the unwind:
	// return-p.tst's 'returning out of eval' has the function return, not the eval.
	EXPECT_EQ(capture("f() { eval return; echo not reached; }; f; echo after"),
	          "after\n");
}

// --- `eval` and `.` read through the SAME loop the top level does (#74) -------
//
// run_source carried a second copy of run_parsed's command loop. A copy drifts:
// `run_pending_traps` was missing from it for its whole life and cost fifteen
// signal files three assertions each the moment #67 routed a command
// substitution through it. These assert the guards that were still missing when
// the two were merged, one per guard, so a future divergence names itself.

TEST_F(ExecutorTest, ErrexitInsideANestedSourceStopsIt) {
	// `set -e` is run_parsed's guard and run_source never had it, so a failing
	// command inside an `eval` ran the rest of the operand AND the rest of the
	// script. dash and bash both stop at the `false`.
	EXPECT_EQ(capture("set -e; eval 'false\necho in'; echo after"), "");
	EXPECT_EQ(run("set -e; eval 'false\necho in'; echo after"), 1);
	// The same path, entered by `.` rather than by `eval`.
	const std::string script = scratch.file("errexit_dot.sh");
	{
		std::ofstream out{script};
		out << "false\necho in\n";
	}
	EXPECT_EQ(capture("set -e; . " + script + "; echo after"), "");
	std::remove(script.c_str());
	// And a command whose failure is EXEMPT stays exempt through the eval, which is
	// the half a bare `if (status != 0)` would have got wrong.
	EXPECT_EQ(capture("set -e; eval 'false || true\necho in'; echo after"),
	          "in\nafter\n");
}

// `set -n` reads and parses without executing. Set from INSIDE an `eval` it
// stopped nothing, because the loop that tests it was the other one.
//
// One assertion per test, and not for tidiness: `set -n` is shell state, so a
// second assertion in the same fixture starts with the option already on and
// passes without ever reaching the code under test.
//
// The eval's own operand carries BOTH commands, so what is asserted is
// run_source's loop rather than the top level's. `capture` wraps its argument in
// a brace group, whose list has no `-n` test of its own - dash stops there too,
// which is a third copy of this guard and a defect of its own.
TEST_F(ExecutorTest, NoexecSetInsideAnEvalStopsTheRestOfThatEval) {
	EXPECT_EQ(capture("eval 'set -n\necho in'"), "");
}

TEST_F(ExecutorTest, NoexecStillParses) {
	// A syntax error under `-n` is still an error, which is what makes `sh -n` a
	// checker rather than a no-op.
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run("eval 'set -n\nif' 2>/dev/null"), 2);
}

TEST_F(ExecutorTest, ASyntaxErrorInANestedSourceStillReportsTwo) {
	// The status is run_parsed's return value and not `$?`: a syntax error is
	// diagnosed BEFORE any command in the unit set a status, so re-reading the
	// state would report whatever ran before the `eval`. zsh's eval fails with
	// 1 and the shell goes on (A01grammar).
	EXPECT_EQ(capture("(exit 5); eval 'if' 2>/dev/null; echo $?"), "1\n");
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run("true; eval 'if' 2>/dev/null"), 2);
	EXPECT_EQ(run("(exit 5); eval 'if' 2>/dev/null"), 2);
}

TEST_F(ExecutorTest, BreakInsideAnEvalBreaksTheLoopAroundIt) {
	// `break` has to travel out of the nested source the way `return` does - the
	// loop it belongs to is the caller's. The shared loop consumes it only for the
	// shell's own input, where there is no loop left to own it.
	EXPECT_EQ(capture("for i in 1 2 3; do eval break; echo body; done; echo after"),
	          "after\n");
	EXPECT_EQ(capture("for i in 1 2; do eval continue; echo body; done; echo after"),
	          "after\n");
}

// --- every compound body reads through that SAME loop too (#77) ---------------
//
// run_compound_list was the THIRD copy of it, and #74's note that it had no
// `set -n` test named only half of what reading the two side by side found. It
// also failed to RE-READ the status when a trap body asked to exit, so a trap
// that exited 5 from inside any compound body lost the 5.
//
// Every compound command in the language funnels through this one function - a
// brace group, a function body, a loop body, an `if` branch, a `case` item and a
// subshell - which is why the guard cases below are worth as much as the fixes:
// consuming an escaping `break` here would break every loop in the language.

// ONE ASSERTION PER TEST for the noexec cases, and not for tidiness: `set -n` is
// shell state that outlives a `run`, so a second assertion in the same fixture
// starts with the option already on and passes without reaching the code under
// test. Each of these must enter with noexec clear to be worth anything.
TEST_F(ExecutorTest, NoexecSetInsideABraceGroupStopsTheRestOfThatGroup) {
	EXPECT_EQ(capture("{ eval 'set -n'; echo in; }"), "");
}

TEST_F(ExecutorTest, NoexecSetInsideAFunctionBodyStopsTheRestOfThatBody) {
	EXPECT_EQ(capture("f() { eval 'set -n'; echo in; }; f"), "");
}

TEST_F(ExecutorTest, NoexecSetInsideALoopBodyStopsTheBodyAndTheLoop) {
	// Checked per command rather than once per body, so the option stops the
	// SECOND iteration as well as the rest of the first.
	EXPECT_EQ(capture("for i in 1 2 3; do eval 'set -n'; echo in; done"), "");
}

TEST_F(ExecutorTest, NoexecSetInsideAnIfBranchStopsTheRestOfThatBranch) {
	EXPECT_EQ(capture("if :; then eval 'set -n'; echo in; fi"), "");
}

TEST_F(ExecutorTest, NoexecSetInsideACaseItemStopsTheRestOfThatItem) {
	EXPECT_EQ(capture("case a in a) eval 'set -n'; echo in;; esac"), "");
}

TEST_F(ExecutorTest, NoexecSetInsideASubshellStopsThatSubshellOnly) {
	// THE OVER-EAGER HALF. `set -n` is an option of the subshell that set it, so
	// it stops that body and nothing after the child ends. The parent's own state
	// is untouched here - the subshell forked - which is why this one may assert
	// the `after` at all.
	EXPECT_EQ(capture("( eval 'set -n'; echo in ); echo after"), "after\n");
}

TEST_F(ExecutorTest, ATrapThatExitsFromACompoundBodyCarriesItsStatusOut) {
	// THE SECOND DIVERGENCE, found by reading rather than by the ticket. The
	// status the shell leaves with is the TRAP BODY's, not that of the command the
	// signal interrupted - run_parsed re-reads it for exactly this reason and this
	// loop kept the interrupted command's status instead. The top level then wrote
	// that stale value over the real one, so the 5 was lost twice over. dash and
	// bash both report 5.
	const lesh::testing::saved_disposition guard{SIGUSR1};
	EXPECT_EQ(run("trap 'exit 5' USR1; { kill -s USR1 $$; echo in; }"), 5);
	EXPECT_EQ(run("trap 'exit 5' USR1; f() { kill -s USR1 $$; echo in; }; f"), 5);
	EXPECT_EQ(run("trap 'exit 5' USR1; for i in 1 2; do kill -s USR1 $$; echo in; done"), 5);
	EXPECT_EQ(run("trap 'exit 5' USR1; if :; then kill -s USR1 $$; echo in; fi"), 5);
}

TEST_F(ExecutorTest, AnEmptyCompoundBodyAnswersZeroAndNotThePreviousStatus) {
	// THE ROW A SHARED LOOP CANNOT TAKE FROM run_parsed, and the mirror of #74's
	// empty-unit trap. The top level answers a unit holding no command with `$?`;
	// a body answers ZERO. A `case` item is the shape that proves it, because
	// POSIX makes its list the one compound list that may legitimately be empty -
	// everywhere else require_list makes an empty body a syntax error. Taking
	// run_parsed's starting status here would report 9.
	EXPECT_EQ(run("(exit 9); case a in a) ;; esac"), 0);
}

TEST_F(ExecutorTest, CasePatternsMatchCharactersNotBytes) {
	// #238: x=é中x is three characters - bash 5.3 and zsh 5.9 both match `???`.
	EXPECT_EQ(capture("x='\xC3\xA9\xE4\xB8\xAD" "x'; case $x in ?\?\?) echo three;; *) echo no;; esac"),
	          "three\n");
	EXPECT_EQ(capture("case '\xE4\xB8\xAD' in [!a]) echo one;; *) echo no;; esac"), "one\n");
	EXPECT_EQ(capture("case '\xC3\xA9' in [\xC3\xA0-\xC3\xBF]) echo in;; *) echo out;; esac"),
	          "in\n");
}

TEST_F(ExecutorTest, AnEscapingUnwindStillTravelsOutOfACompoundBody) {
	// A compound list is a BODY: an escaping `break`, `continue` or `return`
	// belongs to the construct AROUND it, so it must travel outward rather than be
	// consumed the way the shell's own input consumes one. #58, #49 and #24 all
	// rest on this, and it is the single row that keeps this loop from being
	// run_parsed's `shell_input` case.
	EXPECT_EQ(capture("for i in 1 2 3; do { break; }; echo in; done; echo after"),
	          "after\n");
	EXPECT_EQ(capture("for i in 1 2 3; do { { continue; }; }; echo in; done; echo after"),
	          "after\n");
	EXPECT_EQ(capture("for i in 1 2 3; do if [ \"$i\" = 2 ]; then break; fi; echo \"$i\"; done"),
	          "1\n");
	// Through a nested loop, where the LEVEL has to survive the inner body as well.
	EXPECT_EQ(capture("for i in 1 2; do for j in a b; do break 2; done; echo in; done; echo after"),
	          "after\n");
	EXPECT_EQ(capture("for i in 1 2; do for j in a b; do break; done; echo \"$i\"; done"),
	          "1\n2\n");
	// And `return`, whose status has to survive the unwind too.
	EXPECT_EQ(run("f() { { return 7; }; echo in; }; f"), 7);
	EXPECT_EQ(run("f() { for i in 1 2 3; do return 7; done; echo in; }; f"), 7);
}

TEST_F(ExecutorTest, ErrexitInsideACompoundBodyStillExitsTheShell) {
	// Unchanged by #77 and asserted so it STAYS unchanged. Breaking out of the
	// list alone left the enclosing loop free to iterate again, which is what made
	// `set -e; while true; do false; done` run forever (#58) - so the guard has to
	// request the exit and not merely end the body.
	EXPECT_EQ(capture("set -e; { false; echo in; }; echo after"), "");
	EXPECT_EQ(run("set -e; { false; echo in; }; echo after"), 1);
	EXPECT_EQ(capture("set -e; f() { false; echo in; }; f; echo after"), "");
	EXPECT_EQ(run("set -e; while true; do false; done; echo after"), 1);
	// And the statuses a compound command TESTS still exempt: an `if` condition
	// and the left side of an or-list are not failures.
	EXPECT_EQ(capture("set -e; if false; then echo in; else echo taken; fi; echo after"),
	          "taken\nafter\n");
	EXPECT_EQ(capture("set -e; { false; } || echo handled; echo after"),
	          "handled\nafter\n");
}

// --- a return outside a function ends the input -------------------------------

TEST_F(ExecutorTest, ReturnOutsideAFunctionEndsTheInput) {
	// POSIX leaves `return` with no function and no dot script around it
	// unspecified. dash and zsh both END THE INPUT with the status it asked for -
	// `return; echo x` prints nothing in either - and lesh ran the next command,
	// so the `return` reported a status and did nothing else.
	EXPECT_EQ(capture("return; echo x"), "");
	EXPECT_EQ(capture("return 7; echo x"), "");
	EXPECT_EQ(run("return 7; echo x"), 7);
	// Through a brace group and through a loop, both of which already let the
	// unwind out - what was missing was anything to stop at the top.
	EXPECT_EQ(capture("{ return 7; echo x; }; echo y"), "");
	EXPECT_EQ(capture("while :; do return 4; done; echo x"), "");
	EXPECT_EQ(run("while :; do return 4; done; echo x"), 4);
	// `eval` is not a boundary, so a return inside one ends the input too.
	EXPECT_EQ(capture("eval return 4; echo x"), "");
}

TEST_F(ExecutorTest, ReturnInsideAFunctionStillReturnsFromTheFunction) {
	// The guard on the rule above: the boundary that already existed must still
	// win, or every `return` would end the script.
	EXPECT_EQ(capture("f() { return 5; }; f; echo after=$?"), "after=5\n");
	EXPECT_EQ(capture("f() { return; echo not reached; }; f; echo after"), "after\n");
}

// --- the function registry is shell state (#106) -------------------------------
//
// These reach through `state`, not through the executor. That is the whole of the
// change: the table used to be a private member of tree_walking_executor, so the
// only way to ask whether a definition took was to run something that called it,
// and nothing outside one back end could ask at all.

TEST_F(ExecutorTest, ADefinitionIsVisibleInShellState) {
	EXPECT_FALSE(state.has_function("f"));
	EXPECT_EQ(run("f() { echo hi; }"), 0);
	EXPECT_TRUE(state.has_function("f"));
	// And the body is reachable from the state, not just its name: a definition
	// that recorded a null tree would still answer this question with `true`.
	const shell_state::function_definition* found = state.lookup_function("f");
	ASSERT_NE(found, nullptr);
	EXPECT_NE(found->tree, nullptr);
	EXPECT_NE(found->body, lesh::syntax::no_node);
	EXPECT_EQ(state.lookup_function("nosuchfunction"), nullptr);
}

TEST_F(ExecutorTest, AFunctionOUTLIVESTheExecutorThatDefinedIt) {
	// The point of the move. Each `run` builds its own tree_walking_executor over
	// one shell state, so this is a function defined by one back end and called by
	// the NEXT - which found nothing at all while the table was the executor's.
	EXPECT_EQ(run("f() { echo hi; }"), 0);
	EXPECT_EQ(capture("f"), "hi\n");
}

// #269: zsh's FUNCNEST. A function that recurses without end took the shell down
// with SIGSEGV at the guard page; zsh 5.9 says `f: maximum nested function level
// reached; increase FUNCNEST?` and a non-interactive zsh exits 1.
TEST_F(ExecutorTest, FunctionNestingStopsAtFuncnestWithZshsDiagnostic) {
	const std::string err = scratch.file("funcnest_err.txt");
	EXPECT_EQ(run("FUNCNEST=5; n=0; f() { n=$((n+1)); f; echo never; }; f 2>" + err +
	              "; echo after"),
	          1)
		<< "a non-interactive shell exits, as zsh's does";
	std::string_view n;
	ASSERT_TRUE(state.lookup("n", n));
	EXPECT_EQ(n, "5") << "FUNCNEST levels run, and the next call is refused";
	std::ifstream in{err};
	const std::string said{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	EXPECT_NE(said.find("f: maximum nested function level reached; increase FUNCNEST?"),
	          std::string::npos)
		<< said;
}

TEST_F(ExecutorTest, FunctionNestingDefaultsToZshs500) {
	EXPECT_EQ(state.function_nest_limit(), 500);
	EXPECT_EQ(run("n=0; f() { n=$((n+1)); f; }; f 2>/dev/null"), 1);
	std::string_view n;
	ASSERT_TRUE(state.lookup("n", n));
	EXPECT_EQ(n, "500");
}

TEST_F(ExecutorTest, FuncnestIsReadWhenItIsAssignedOrUnset) {
	EXPECT_EQ(run("FUNCNEST=7"), 0);
	EXPECT_EQ(state.function_nest_limit(), 7);
	EXPECT_EQ(run("FUNCNEST=-1"), 0);
	EXPECT_EQ(state.function_nest_limit(), INT_MAX) << "negative is no limit, as in zsh";
	EXPECT_EQ(run("FUNCNEST=lots"), 0);
	EXPECT_EQ(state.function_nest_limit(), 500) << "not a number is the default";
	EXPECT_EQ(run("FUNCNEST=9; unset FUNCNEST"), 0);
	EXPECT_EQ(state.function_nest_limit(), 500);
	EXPECT_EQ(run("FUNCNEST=2 true"), 0);
	EXPECT_EQ(state.function_nest_limit(), 500) << "a prefix assignment ends with its command";
}

TEST_F(ExecutorTest, FunctionNestingCountsAcrossSubshells) {
	// The depth is the process's and a subshell inherits it, so recursion through
	// `$( )` stops at the limit rather than forking until fork fails. zsh prints
	// `[[[]]]` for this at FUNCNEST=3. Kept two forks deep: an ASan fork is costly
	// for the kernel, see CLAUDE.md.
	EXPECT_EQ(capture("FUNCNEST=3; f() { x=$(f 2>/dev/null); echo \"[$x]\"; }; f"), "[[[]]]\n");
	EXPECT_EQ(capture("FUNCNEST=3; f() { (f 2>/dev/null); echo \"lvl $?\"; }; f"),
	          "lvl 1\nlvl 0\nlvl 0\n");
}

// Runs `body` on a thread with a 64 MB stack. The source-depth limit is sized for
// the release build; under ASan a dot script costs 18 KB a level, and 500 of them
// do not fit the 8 MB main stack these tests otherwise run on.
static void on_a_big_stack(const std::function<void()>& body) {
	pthread_attr_t attr;
	ASSERT_EQ(pthread_attr_init(&attr), 0);
	ASSERT_EQ(pthread_attr_setstacksize(&attr, size_t{64} * 1024 * 1024), 0);
	pthread_t thread;
	auto run = [](void* p) -> void* {
		// The floor is the main stack's, and Linux puts a thread's below that.
		constexpr size_t kRoom = size_t{60} * 1024 * 1024;
		lesh::stack_room::enter(static_cast<char*>(__builtin_frame_address(0)) - kRoom);
		(*static_cast<const std::function<void()>*>(p))();
		lesh::stack_room::leave();
		return nullptr;
	};
	ASSERT_EQ(pthread_create(&thread, &attr, run, const_cast<std::function<void()>*>(&body)), 0);
	pthread_join(thread, nullptr);
	pthread_attr_destroy(&attr);
}

// #271 follow-up: `e='eval "$e"'; eval "$e"` recursed until SIGSEGV. zsh stops
// near 1,000 levels with `job table full or recursion limit exceeded`, fails that
// one eval with 1 and carries on.
TEST_F(ExecutorTest, EvalRecursionStopsWithZshsDiagnosticAndCarriesOn) {
	const std::string err = scratch.file("eval_rec_err.txt");
	std::string out;
	on_a_big_stack([&] {
		out = capture("n=0; e='n=$((n+1)); eval \"$e\"'; eval \"$e\" 2>" + err +
		              "; echo \"after $? $n\"");
	});
	EXPECT_EQ(out, "after 1 500\n");
	std::ifstream in{err};
	const std::string said{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	EXPECT_NE(said.find("job table full or recursion limit exceeded"), std::string::npos) << said;
}

TEST_F(ExecutorTest, ADotScriptThatSourcesItselfStopsAndCarriesOn) {
	const std::string self = scratch.file("self.sh");
	{
		std::ofstream script{self};
		script << "n=$((n+1)); . " << self << "\n";
	}
	std::string out;
	on_a_big_stack([&] {
		out = capture("n=0; . " + self + " 2>/dev/null; echo \"after $? $n\"");
	});
	EXPECT_EQ(out, "after 1 500\n");
}

// A trap does not interrupt itself: a signal that arrives while its own trap body
// runs is taken after the body ends, so a trap that re-raises its signal runs in
// sequence, as in bash and zsh, rather than nesting a body per delivery until
// SIGSEGV.
TEST_F(ExecutorTest, ATrapThatRaisesItsOwnSignalRunsInSequenceNotNested) {
	EXPECT_EQ(capture("n=0; trap 'n=$((n+1)); [ $n -lt 2000 ] && kill -s USR1 $$' USR1; "
	                  "kill -s USR1 $$; echo $n; trap - USR1"),
	          "2000\n");
}

TEST_F(ExecutorTest, ARedefinitionReplacesTheBody) {
	// POSIX requires it, and it is what makes reloading an rc file work. Split
	// across two runs as well as within one, because the second spelling is the one
	// that reaches an entry the state was already holding.
	EXPECT_EQ(capture("f() { echo one; }; f() { echo two; }; f"), "two\n");
	EXPECT_EQ(run("f() { echo three; }"), 0);
	EXPECT_EQ(capture("f"), "three\n");
}

TEST_F(ExecutorTest, UnsetMinusFRemovesTheFunctionFromShellState) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run("f() { echo hi; }"), 0);
	ASSERT_TRUE(state.has_function("f"));
	EXPECT_EQ(run("unset -f f"), 0);
	EXPECT_FALSE(state.has_function("f"));
	// POSIX: unsetting a name that is not a function is not an error, and `unset -v`
	// leaves functions alone - the two forms select different tables.
	EXPECT_EQ(run("unset -f nosuchfunction"), 0);
	EXPECT_EQ(run("g() { echo g; }; unset -v g"), 0);
	EXPECT_TRUE(state.has_function("g"));
}

// --- a function owns its body (#234) ------------------------------------------
//
// A body used to be a node in the tree its definition was parsed in, so a
// function defined by `eval` or `.` - whose trees die with the call - read freed
// memory when it was called later. Every snippet here is run on a copy of its
// text that dies with the run, and every one leaves commands in between that
// reuse memory, which is how the issue's repros turned the read into garbage.

TEST_F(ExecutorTest, AFunctionDefinedByEvalOutlivesTheEval) {
	EXPECT_EQ(run("eval 'f() { echo from-eval; }'; x=$(printf %s padding)"), 0);
	EXPECT_EQ(run("y=$(printf %s more-padding); z=another"), 0);
	EXPECT_EQ(capture("f"), "from-eval\n");
	// And in the one input the issue gives.
	EXPECT_EQ(capture("eval \"g() { echo from-eval; }\"; x=$(printf %s padding); g"),
	          "from-eval\n");
}

TEST_F(ExecutorTest, AFunctionDefinedByADotScriptOutlivesTheScript) {
	const std::string script = scratch.file("def.sh");
	{
		std::ofstream out{script};
		out << "# a comment first, so the body is not at byte zero\n"
		       "g() { echo from-dot \"$@\"; }\n";
	}
	EXPECT_EQ(run(". " + script + "; y=$(printf %s padding)"), 0);
	EXPECT_EQ(run("z=$(printf %s more)"), 0);
	EXPECT_EQ(capture("g a b"), "from-dot a b\n");
}

TEST_F(ExecutorTest, AFunctionDefinedByATrapActionOutlivesTheAction) {
	const lesh::testing::saved_disposition guard{SIGUSR1};
	EXPECT_EQ(run("trap 'h() { echo from-trap; }' USR1; kill -s USR1 $$; :"), 0);
	EXPECT_EQ(run("trap - USR1; x=$(printf %s padding)"), 0);
	EXPECT_EQ(capture("h"), "from-trap\n");
}

TEST_F(ExecutorTest, AFunctionDefinedInsideAFunctionBodyOutlivesBoth) {
	// The inner definition is copied out of the OUTER body's own copy - a tree
	// that is itself owned by a function rather than by any input.
	EXPECT_EQ(run("eval 'outer() { inner() { echo nested \"$1\"; }; }'"), 0);
	EXPECT_EQ(run("outer; unset -f outer; x=$(printf %s padding)"), 0);
	EXPECT_EQ(capture("inner deep"), "nested deep\n");
}

TEST_F(ExecutorTest, AHereDocumentInABodyIsCopiedWithIt) {
	EXPECT_EQ(run("eval 'f() { cat <<EOF\nhello $1\nEOF\n}'"), 0);
	// The body of THIS one is past the closing brace, outside the function's
	// own text entirely - only the here-document record says where it is.
	EXPECT_EQ(run("eval 'g() { cat <<\"EOF\"; }\nliteral $1\nEOF\n'"), 0);
	EXPECT_EQ(run("x=$(printf %s padding)"), 0);
	EXPECT_EQ(capture("f world"), "hello world\n");
	EXPECT_EQ(capture("g world"), "literal $1\n");
}

TEST_F(ExecutorTest, AnAliasInABodyIsTheOneInForceWhenItWasDefined) {
	// POSIX substitutes aliases when the definition is READ. The body's tokens
	// were lexed out of the alias text, which `unalias` then frees - so the copy
	// has to own that text too.
	// Through `run_input`, the reader that substitutes aliases; `run` parses
	// without them.
	{
		const std::string input{"alias say='echo aliased'\nf() { say it; }\n"};
		tree_walking_executor ex{pool, state};
		EXPECT_EQ(ex.run_input(input, false), 0);
	}
	EXPECT_EQ(run("unalias say; alias say='echo redefined'; x=$(printf %s padding)"), 0);
	EXPECT_EQ(capture("f"), "aliased it\n");
}

TEST_F(ExecutorTest, LinenoInsideAFunctionCountsTheLinesItWasWrittenOn) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run("\n\nf() {\n  echo $LINENO\n}\n"), 0);
	EXPECT_EQ(run("x=$(printf %s padding)"), 0);
	EXPECT_EQ(capture("f"), "4\n");
	// An eval's lines are the eval string's, as they are while it runs.
	EXPECT_EQ(run("eval '\n\ng() {\n\n  echo $LINENO\n}'"), 0);
	EXPECT_EQ(capture("g"), "5\n");
	// And a dot script's are the file's.
	const std::string script = scratch.file("lines.sh");
	{
		std::ofstream out{script};
		out << "one=1\ntwo=2\nh() { echo $LINENO; }\n";
	}
	EXPECT_EQ(run(". " + script), 0);
	EXPECT_EQ(capture("h"), "3\n");
}

TEST_F(ExecutorTest, ARedefinitionAndUnsetFreeTheOldBody) {
	const size_t before = lesh::syntax::owned_subtree::live();
	EXPECT_EQ(run("i=0; while [ $i -lt 50 ]; do f() { echo $i; }; i=$((i+1)); done"), 0);
	EXPECT_EQ(lesh::syntax::owned_subtree::live(), before + 1);
	EXPECT_EQ(capture("f"), "50\n");
	EXPECT_EQ(run("unset -f f"), 0);
	EXPECT_EQ(lesh::syntax::owned_subtree::live(), before);
	EXPECT_EQ(state.function_storage_bytes(), 0u);
}

TEST_F(ExecutorTest, AFunctionThatReplacesItselfFinishesTheOldBody) {
	// The old body is still RUNNING when the table lets go of it; the call's own
	// reference is what keeps the rest of it valid.
	const size_t before = lesh::syntax::owned_subtree::live();
	EXPECT_EQ(capture("f() { f() { echo second; }; x=$(printf %s padding); echo first; }; f; f"),
	          "first\nsecond\n");
	EXPECT_EQ(capture("g() { unset -f g; x=$(printf %s padding); echo gone $LINENO; }; g; echo $LINENO"),
	          "gone 0\n1\n");  // zsh counts from the definition
	EXPECT_EQ(run("unset -f f"), 0);
	EXPECT_EQ(lesh::syntax::owned_subtree::live(), before);
}

TEST_F(ExecutorTest, CommandsThatDefineNothingRetainNothing) {
	// THE GROWTH the issue names: the read loop used to keep every command's tree
	// and an interactive session every command's text. Now the only storage that
	// outlives a command is a function body, so it is flat in the commands run and
	// proportional to the functions defined.
	EXPECT_EQ(run("f() { echo one; }"), 0);
	const size_t one_function = state.function_storage_bytes();
	EXPECT_GT(one_function, 0u);
	const size_t live = lesh::syntax::owned_subtree::live();
	std::string many;
	for (int i = 0; i < 2000; ++i) {
		const std::string n = std::to_string(i);
		many += "v" + n + "=$((" + n + " + 1)); : \"$v" + n + "\"\n";
	}
	tree_walking_executor ex{pool, state};
	EXPECT_EQ(ex.run_input(many, false), 0);
	EXPECT_EQ(state.function_storage_bytes(), one_function);
	EXPECT_EQ(lesh::syntax::owned_subtree::live(), live);
}

TEST_F(ExecutorTest, UnsetRejectsAnUnknownOptionInsteadOfSelectingTheFunctionTable) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// #150, and the reason #148 exists. `unset` used to read its command line TWICE
	// by two different rules: `unset_selects_functions` asked whether the word
	// CONTAINED an `f` - a substring search that had never heard of `-q` - and the
	// builtin's own loop, which WOULD have rejected `-q`, was never reached because
	// the first reading had already routed the call to the function table. So
	// `unset -qf f` removed the function and reported success, where dash, bash and
	// zsh all refuse the option and leave the function alone.
	//
	// There is one reading now - kUnset - so the two rules have nowhere to disagree.
	EXPECT_EQ(run("f() { echo hi; }"), 0);
	ASSERT_TRUE(state.has_function("f"));
	EXPECT_EQ(run("unset -qf f 2>/dev/null"), 2) << "an option `unset` does not have is refused";
	EXPECT_TRUE(state.has_function("f")) << "and nothing was unset on the way to refusing it";

	// The same word without the unknown letter still selects the function table, so
	// the fix is a refusal and not a disabling.
	EXPECT_EQ(run("unset -f f"), 0);
	EXPECT_FALSE(state.has_function("f"));
}

TEST_F(ExecutorTest, UnsetsTwoLettersAreOneFieldSoTheLastOneWins) {
	// `-f` and `-v` name one thing - WHICH TABLE - so they are one field with two
	// letters writing it, and the tie-break is the second store rather than any
	// bookkeeping. Inside a cluster as well as across words, which is the case a
	// hand-rolled loop gets wrong (cd-p.tst:354 makes the same assertion of `cd`).
	EXPECT_EQ(run("h() { echo h; }; hv=set"), 0);
	EXPECT_EQ(run("unset -fv h"), 0) << "-v is last, so a VARIABLE was named";
	EXPECT_TRUE(state.has_function("h")) << "and the function is untouched";
	EXPECT_EQ(run("unset -vf h"), 0) << "-f is last, so the FUNCTION was named";
	EXPECT_FALSE(state.has_function("h"));
}

// --- break and continue outside a loop ---------------------------------------

TEST_F(ExecutorTest, ABreakWithNoEnclosingLoopDoesNothing) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// POSIX leaves it unspecified and dash makes it a silent no-op. lesh unwound,
	// which was invisible at the top level - `break; echo x` printed x either way -
	// and visible one construct in: `{ break; echo x; }` printed NOTHING, because
	// the brace group ended for an unwind no loop was waiting behind.
	EXPECT_EQ(capture("break; echo x"), "x\n");
	EXPECT_EQ(capture("{ break; echo x; }"), "x\n");
	EXPECT_EQ(capture("continue; echo x"), "x\n");
	EXPECT_EQ(capture("{ continue; echo x; }"), "x\n");
	EXPECT_EQ(capture("if :; then break; echo x; fi"), "x\n");
	// The operand is still checked: `break 0` is an error whether or not there is
	// a loop to break, which is the rule the previous fix in this area established.
	// zsh's error abort is 1 (A07control); dash's error is 2.
	state.install_emulation({emulation::lesh, true});
	EXPECT_EQ(run("break 0 2>/dev/null"), 1);
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(run("break 0 2>/dev/null"), 2);
}

TEST_F(ExecutorTest, AFunctionCallIsABoundaryForBreakAndContinue) {
	// dash: the loops the CALLER is inside are not loops the body is inside, so a
	// break in a function called from a loop does not break that loop. lesh broke
	// it, which is zsh's dynamic answer rather than the POSIX floor's (ADR-0001).
	// The sh preset's; the lesh preset's is zsh's, below.
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("f() { break; }; for i in 1 2; do f; echo in; done; echo out"),
	          "in\nin\nout\n");
	EXPECT_EQ(capture("f() { continue; }; for i in 1 2; do f; echo in; done; echo out"),
	          "in\nin\nout\n");
	// Nor does a LEVEL travel out with it: `break 3` inside one loop in the body
	// stops at that loop and leaves the caller's alone.
	EXPECT_EQ(capture("f() { for i in 1 2; do break 3; done; echo in f; }; "
	                  "for j in 1 2; do f; echo body; done; echo out"),
	          "in f\nbody\nin f\nbody\nout\n");
	// A loop INSIDE the function is a loop the body is inside, so break works there.
	EXPECT_EQ(capture("f() { for i in 1 2; do break; echo no; done; echo in f; }; f"),
	          "in f\n");
}

TEST_F(ExecutorTest, ZshBreaksTheCallersLoopUnlessLocalloops) {
	// zsh's nolocalloops, the lesh preset's: the callers' loops are the body's.
	EXPECT_EQ(capture("f() { break; }; for i in 1 2; do f; echo in; done; echo out"), "out\n");
	EXPECT_EQ(capture("f() { continue; }; for i in 1 2; do f; echo in; done; echo out"), "out\n");
	// localloops hides them, and a break that reached one stops at the end of
	// the call, with zsh's warning.
	EXPECT_EQ(capture("setopt localloops; f() { break; echo no; }; "
	                  "for i in 1 2; do f 2>/dev/null; echo in; done; echo out"),
	          "in\nin\nout\n");
}

TEST_F(ExecutorTest, BreakStopsAtTheOutermostLoopRatherThanEscapingIt) {
	// break-p.tst's 'breaking one more than actual nest level two': the echo
	// between the two loops must not run, and the shell carries on afterwards.
	EXPECT_EQ(capture("for i in 1; do for j in a; do break 3; echo n1; done; "
	                  "echo n2; done; echo after"),
	          "after\n");
	EXPECT_EQ(capture("for i in 1; do break 2; done; echo x"), "x\n");
	EXPECT_EQ(capture("for i in 1; do break 100; echo no; done; echo x"), "x\n");
}

TEST_F(ExecutorTest, DotAndEvalAreTransparentToBreak) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// dash keeps the count across both: a break in a dot script breaks the
	// CALLER's loop, and so does one inside an eval (break-p.tst's 'breaking out
	// of eval'). Only a function call is a boundary.
	EXPECT_EQ(capture("for i in 1 2; do eval break; echo body; done; echo after"),
	          "after\n");
	const std::string script = scratch.file("break_dot.sh");
	{
		std::ofstream out{script};
		out << "echo lib\nbreak\necho not reached\n";
	}
	EXPECT_EQ(capture("for i in 1 2; do . " + script + "; echo body; done; echo after"),
	          "lib\nafter\n");
	// And with no loop anywhere it is a no-op inside the script too, so the script
	// runs to its last line.
	EXPECT_EQ(capture(". " + script + "; echo caller"), "lib\nnot reached\ncaller\n");
	std::remove(script.c_str());
}

// --- exit inside a trap action ------------------------------------------------

TEST_F(ExecutorTest, TheExitTrapRunsItsWholeBodyAfterAnExit) {
	// `_exit_requested` already stood when the trap ran, and run_source stops at
	// the first command whenever it does - so `trap 'echo A; echo B' EXIT; exit 1`
	// printed A and not B. Half a cleanup handler is worse than none: the half
	// that did not run is the half that removes the temporary files.
	// In a SUBSHELL, because `capture` redirects a brace group and the shell's own
	// EXIT trap runs after that redirection is undone - the subshell's runs inside
	// it, and exercises the same code path.
	EXPECT_EQ(capture("( trap 'echo A; echo B' EXIT; exit 1 )"), "A\nB\n");
	EXPECT_EQ(capture("( trap 'echo A; echo B' EXIT; echo body )"), "body\nA\nB\n");
}

TEST_F(ExecutorTest, AnExitInTheExitTrapReplacesTheShellsStatus) {
	// exit-p.tst:50 and :55: the trap's `exit` wins over the one that reached it.
	EXPECT_EQ(run("trap 'exit 7' EXIT; exit 1"), 7);
	EXPECT_EQ(run("trap 'exit 0' EXIT; exit 1"), 0);
	// A body that merely RAN commands does not: exit-p.tst's 'exit status with
	// EXIT trap' leaves the 1 the shell was already exiting with.
	EXPECT_EQ(run("trap '(exit 2)' EXIT; (exit 1); exit"), 1);
}

TEST_F(ExecutorTest, ExitWithNoOperandInATrapReportsTheEntryStatus) {
	// POSIX XCU `exit`: inside a trap action "the last command" is the one that ran
	// immediately BEFORE the action, so the `(exit 1)` inside the body does not
	// decide - exit-p.tst's 'default exit status with previous command in trap in
	// exiting with default' expects 2.
	// zsh takes the body's own, checked against 5.9.
	EXPECT_EQ(run("trap '(exit 1); exit' EXIT; (exit 2); exit"), 1);
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run("trap '(exit 1); exit' EXIT; (exit 2); exit"), 2);
	EXPECT_EQ(run("trap exit EXIT; (exit 2); exit"), 2);
	EXPECT_EQ(run("trap exit EXIT; exit 1"), 1);
	// And the body's own commands still update `$?` while it runs, which is why the
	// entry status is held separately rather than read out of `$?`.
	EXPECT_EQ(capture("( trap '(exit 2); echo $?' EXIT; exit 1 )"), "2\n");
}

TEST_F(ExecutorTest, ASubshellInATrapDoesNotInheritTheEntryStatus) {
	// A subshell is a new execution environment, so `exit` inside one reports ITS
	// last command and not the command the enclosing trap interrupted. exit-p.tst's
	// 'default exit status in subshell in signal trap' expects 2, and it regressed
	// the moment the entry status was added without shell_state::enter_subshell.
	EXPECT_EQ(capture("( trap '((exit 2); exit); echo $?' EXIT; exit 1 )"), "2\n");
}

TEST_F(ExecutorTest, ReturnWithNoOperandInATrapReportsTheEntryStatus) {
	// The same rule `exit` follows inside a trap action, and return-p.tst's
	// 'default exit status in function in trap' is what asserts it: `fn` runs
	// `true` and then `return`, and the status reported is the one the trap
	// INTERRUPTED - 19 - rather than `true`'s zero.
	//
	// A divergence from dash, recorded in ADR-0001: dash applies the rule to `exit`
	// and not to `return`, bash and zsh to neither.
	EXPECT_EQ(capture("( fn() { true; return; }; trap 'fn; echo trapped $?' EXIT; "
	                  "(exit 19); exit )"),
	          "trapped 0\n");
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("( fn() { true; return; }; trap 'fn; echo trapped $?' EXIT; "
	                  "(exit 19); exit )"),
	          "trapped 19\n");
	// An operand still wins, and outside a trap nothing changes.
	EXPECT_EQ(capture("( fn() { true; return 3; }; trap 'fn; echo trapped $?' EXIT; "
	                  "(exit 19); exit )"),
	          "trapped 3\n");
	EXPECT_EQ(capture("fn() { true; return; }; (exit 19); fn; echo plain $?"),
	          "plain 0\n");
}

// --- set -v echoes a dot script as it reads it -------------------------------

TEST_F(ExecutorTest, VerboseEchoesADotScriptAsItIsRead) {
	// POSIX `-v`: the shell writes its input to standard error as it READS it, and
	// a dot script is input. lesh echoed the `. ./script` line and then went silent
	// for the script itself (dot-p.tst's 'with verbose option'), which is the one
	// place the option had least to say and most to show.
	const std::string script = scratch.file("verbose_dot.sh");
	{
		std::ofstream out{script};
		out << ":\n";
	}
	EXPECT_EQ(capture("set -v; . " + script + " 2>&1"), ":\n");
	// Per COMMAND, in the script's own bytes, the way run_input echoes a script.
	{
		std::ofstream out{script};
		out << "# a comment\n:\n";
	}
	EXPECT_EQ(capture("set -v; . " + script + " 2>&1"), "# a comment\n:\n");
	// And nothing is echoed without the option. `set +v` because the fixture keeps
	// one shell state for the whole test, so the option above is still on.
	EXPECT_EQ(capture("set +v; . " + script + " 2>&1"), "");
	std::remove(script.c_str());
}

TEST_F(ExecutorTest, VerboseDoesNotEchoAnEvalOperandTwice) {
	// dash echoes neither an `eval` operand nor a trap body: both have already been
	// echoed once as part of the line that carried them, and only `.` brings in
	// text the shell has not already read.
	EXPECT_EQ(capture("set -v; eval ':' 2>&1"), "");
	EXPECT_EQ(capture("set -v; trap ':' EXIT 2>&1"), "");
}

// --- a pipeline stage is a subshell environment (issue #53) -------------------
//
// Every case that must see THE STAGE take a signal has a grandchild send it
// through $PPID. `$$` in a stage is the SHELL's pid, so `kill -s USR1 $$` from a
// stage signals the shell, which then runs the trap perfectly correctly - which is
// how a stage keeping its parent's handlers survived twenty conformance files and
// two suites.

TEST_F(ExecutorTest, APipelineStageDoesNotRunTheHandlerItInherited) {
	// The disposition is restored because `trap` installs a real handler in this
	// process, and the next shell state's constructor reads what it finds (#37).
	const lesh::testing::saved_disposition guard{SIGUSR1};
	// `done` is the point: the STAGE dies of SIGUSR1 - its default action, since a
	// subshell resets the handler - and the SHELL carries on. Asserting emptiness
	// alone would also pass if the whole pipeline had failed to run.
	EXPECT_EQ(capture("trap 'echo TRAP' USR1; "
	                  "{ /bin/sh -c 'kill -s USR1 $PPID'; echo body; } | cat; echo done"),
	          "done\n")
		<< "the stage kept the parent's handler, so it ran TRAP and carried on";
}

TEST_F(ExecutorTest, APipelineStageKeepsAnIgnore) {
	// The asymmetry POSIX asks for and the reason the reset is not a clear-all: an
	// IGNORE protects a whole subtree, a handler belongs to the shell that set it.
	const lesh::testing::saved_disposition guard{SIGUSR1};
	EXPECT_EQ(capture("trap '' USR1; "
	                  "{ /bin/sh -c 'kill -s USR1 $PPID'; echo body; } | cat"),
	          "body\n");
}

TEST_F(ExecutorTest, ATrapSetInsideAPipelineStageFiresThere) {
	const lesh::testing::saved_disposition guard{SIGUSR1};
	EXPECT_EQ(capture("{ trap 'echo INSIDE' USR1; /bin/sh -c 'kill -s USR1 $PPID'; "
	                  "echo body; } | cat"),
	          "INSIDE\nbody\n");
}

TEST_F(ExecutorTest, APipelineStageRunsItsOwnExitTrap) {
	// The same answer run_subshell gave in 7a52868, because a stage is the same
	// kind of environment. It printed only `body` before.
	EXPECT_EQ(capture("{ trap 'echo S' EXIT; echo body; } | cat"), "body\nS\n");
	// And on the way out of an `exit`, which is where a stage's cleanup matters.
	EXPECT_EQ(capture("{ trap 'echo S' EXIT; exit 3; } | cat"), "S\n");
	// The LAST stage too, which is the one that is not a writer to a pipe - a
	// stage under sh; under lastpipe (#399) it is the shell, and so is its trap.
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("echo a | { trap 'echo S' EXIT; cat; }"), "a\nS\n");
}

TEST_F(ExecutorTest, APipelineStageDoesNotRunTheExitTrapItInherited) {
	// Both halves of the one reset, and they are separable: a stage that ran the
	// inherited trap would print T twice, and a shell that reset its own would
	// print it never. In a subshell because `capture` redirects a brace group and
	// the SHELL's own EXIT trap runs after that redirection is undone.
	EXPECT_EQ(capture("( trap 'echo T' EXIT; { echo body; } | cat; echo after )"),
	          "body\nafter\nT\n");
	EXPECT_EQ(capture("( trap 'echo T' EXIT; { trap 'echo S' EXIT; echo body; } | cat )"),
	          "body\nS\nT\n");
}

TEST_F(ExecutorTest, APipelineStageInheritsTheShellsSpecialParameters) {
	// The neighbouring "what does a stage inherit" question, and the answer is that
	// these two are NOT reset: POSIX gives `$$` the pid of the invoking shell, and
	// a subshell does not become a new invocation. Both shells agree, and nothing
	// in either suite covers it.
	EXPECT_EQ(capture("p=$$; { [ \"$$\" = \"$p\" ] && echo same; } | cat"), "same\n");
	EXPECT_EQ(capture("sleep 0 & b=$!; { [ \"$!\" = \"$b\" ] && echo inherited; } | cat; wait"),
	          "inherited\n");
}

// --- the last stage in the shell (#399) ------------------------------------------
//
// zsh runs a pipeline's last stage in the shell, and so does the lesh preset,
// through lesh's own `lastpipe` option. sh and bash keep the subshell. These
// run with no terminal, which is where the option takes effect.

TEST_F(ExecutorTest, TheLastStageRunsInTheShellUnderTheLeshPreset) {
	EXPECT_EQ(capture("echo x | read v; echo $v"), "x\n");
	EXPECT_EQ(capture("n=0; printf 'a\\nb\\nc\\n' | while read l; do n=$((n+1)); done; echo $n"),
	          "3\n");
	EXPECT_EQ(capture("f() { g=1; }; echo a | f; echo ${g-unset}"), "1\n");
	EXPECT_EQ(capture("echo a | { h=2; }; echo ${h-unset}"), "2\n");
	EXPECT_EQ(capture("echo a | ( k=3 ); echo ${k-unset}"), "unset\n");
	EXPECT_EQ(capture("x=1; echo a | x=2 true; echo $x"), "1\n");
}

// By the command behind zsh's precommand modifiers and `time` (#510).
TEST_F(ExecutorTest, TheLastStageRunsInTheShellBehindAModifier) {
	grammar_from_state = true;
	for (const char* words : {"noglob", "-", "nocorrect", "builtin", "noglob -", "- noglob",
	                          "builtin noglob", "time", "time noglob", "time -"})
		EXPECT_EQ(capture("unset v; echo x | " + std::string{words} + " read v; echo $v"),
		          "x\n")
			<< words;
	EXPECT_EQ(capture("f() { read g; }; echo a | - f; echo $g; echo b | time f; echo $g"), "a\nb\n");
	EXPECT_EQ(capture("echo c | time { read h; }; echo $h"), "c\n");
	// Not in the middle, and `command` is a program's.
	EXPECT_EQ(capture("unset v; echo x | noglob read v | cat; echo ${v-unset}"), "unset\n");
	EXPECT_EQ(capture("unset v; echo x | command read v 2>/dev/null; echo ${v-unset}"), "unset\n");
	// The other shells' presets read no modifier and no `time` there.
	for (const emulation e : {emulation::sh, emulation::bash, emulation::ksh}) {
		state.install_emulation({e, true});
		for (const char* words : {"noglob", "-", "time"})
			EXPECT_EQ(capture("v=old; echo x | " + std::string{words} +
			                  " read v 2>/dev/null; echo $v"),
			          "old\n")
				<< words;
	}
}

// `[]` holds nothing and `[!]` any one character where zsh expands (#510), and
// both are text in the other shells.
TEST_F(ExecutorTest, AnEmptyBracketIsASetWhereZshExpands) {
	grammar_from_state = true;
	const char* const probe = "for v in a ab '[]'; do case $v in []) echo set;; [!]) echo one;; "
	                          "*) echo none;; esac; done; v=abc; echo ${v#[!]}";
	EXPECT_EQ(capture(probe), "one\nnone\nnone\nbc\n");
	EXPECT_EQ(capture("(echo a[]) 2>&1"), "lesh:1: no matches found: a[]\n");
	for (const emulation e : {emulation::sh, emulation::bash, emulation::ksh}) {
		state.install_emulation({e, true});
		EXPECT_EQ(capture(probe), "none\nnone\nset\nabc\n");
		EXPECT_EQ(capture("echo a[]"), "a[]\n");
		// Nor is a set nothing closes a bad pattern there, as it is in zsh (#511).
		EXPECT_EQ(capture("case '[a' in [a) echo y;; esac; v='[ab'; echo ${v#[a}"), "y\nb\n");
	}
}

// What `print` leaves behind stays in its stage or its `$( )`, though the shell
// runs it there without a fork.
TEST_F(ExecutorTest, PrintAssignsNothingOutsideTheLastStage) {
	EXPECT_EQ(capture("x=$(print -v v hi); echo \"[$x][$v]\""), "[][]\n");
	EXPECT_EQ(capture("print -v v hi | cat; echo \"[$v]\""), "[]\n");
	EXPECT_EQ(capture("echo a | print -v v hi; echo \"[$v]\""), "[hi]\n");
	EXPECT_EQ(capture("x=$(print -r - -v hi); echo \"$x\""), "-v hi\n");
}

TEST_F(ExecutorTest, TheLastStageIsASubshellUnderShAndBash) {
	for (const emulation e : {emulation::sh, emulation::bash}) {
		state.install_emulation({e, true});
		EXPECT_EQ(capture("v=old; echo x | read v; echo $v"), "old\n");
		EXPECT_EQ(capture("echo a | { h=2; }; echo ${h-unset}"), "unset\n");
	}
	state.install_emulation({emulation::lesh, true});
	EXPECT_EQ(capture("unsetopt lastpipe; v=old; echo x | read v; echo $v"), "old\n");
}

TEST_F(ExecutorTest, AnExternalLastStageExpandsItsEffectsInTheShell) {
	// zsh's prefork: what a word leaves behind is the shell's; a glob that
	// matches nothing and a redirection's operand are the child's.
	EXPECT_EQ(capture("echo a | cat ${x:=1} 2>/dev/null; echo ${x-unset}"), "1\n");
	EXPECT_EQ(capture("echo a | cat >${z:=/dev/null}; echo ${z-unset}"), "unset\n");
	EXPECT_EQ(capture("echo a | cat; echo $?"), "a\n0\n");
}

TEST_F(ExecutorTest, TheLastStagesStatusAndPipefail) {
	EXPECT_EQ(run("true | false"), 1);
	EXPECT_EQ(run("false | true"), 0);
	EXPECT_EQ(run("echo a | read v"), 0);
	EXPECT_EQ(run(": | read v"), 1);
	// The shell lets go of the pipe when the stage is done, so `yes` dies of
	// SIGPIPE rather than filling the pipe forever.
	EXPECT_EQ(run("yes | read v"), 0);
	EXPECT_EQ(run("set -o pipefail; yes | read v"), 128 + SIGPIPE);
	EXPECT_EQ(run("set -o pipefail; (exit 3) | true"), 3);
	EXPECT_EQ(run("set -o pipefail; true | false"), 1);
	EXPECT_EQ(run("set +o pipefail; ! echo a | read v"), 1);
}

TEST_F(ExecutorTest, ExitInTheLastStageReapsTheOtherStages) {
	// `exit` there ends the shell, but not before the other stages are reaped:
	// this executor outlives the `exit`, as an embedder's does, and a stage
	// left behind is a zombie a later SIGCHLD-ignoring wait blocks on. zsh
	// leaves at once instead.
	EXPECT_EQ(run("true | exit 3"), 3);
	EXPECT_LE(waitpid(-1, nullptr, WNOHANG), 0) << "a stage was left unreaped";
	EXPECT_EQ(capture("(echo a | exit 3; echo not-reached); echo $?"), "3\n");
	EXPECT_EQ(capture("f() { echo a | return 4; echo inside; }; f; echo $?"), "4\n");
	EXPECT_EQ(capture("for i in 1 2; do echo a | break; echo no; done; echo out"), "out\n");
}

TEST_F(ExecutorTest, TheLastStageGivesTheShellItsStdinBack) {
	struct stat before{};
	ASSERT_EQ(fstat(STDIN_FILENO, &before), 0);
	const int probe_before = fcntl(STDIN_FILENO, F_DUPFD, 0);
	ASSERT_GE(probe_before, 0);
	close(probe_before);
	EXPECT_EQ(capture("echo a | read v; echo a | while read l; do :; done; "
	                  "echo a | { read w; }; echo $v$w"),
	          "aa\n");
	struct stat after{};
	ASSERT_EQ(fstat(STDIN_FILENO, &after), 0);
	EXPECT_EQ(before.st_dev, after.st_dev);
	EXPECT_EQ(before.st_ino, after.st_ino);
	// And holds no descriptor of its own afterwards: the lowest free one is
	// where it was.
	const int probe_after = fcntl(STDIN_FILENO, F_DUPFD, 0);
	EXPECT_EQ(probe_after, probe_before);
	close(probe_after);
	// The stage's own data comes off the pipe, and the shell's input after it.
	const std::string input = scratch.file("lastpipe_stdin.txt");
	{
		std::ofstream out{input};
		out << "L1\n";
	}
	EXPECT_EQ(capture("{ echo a | read v; read w; echo \"[$v][$w]\"; } < " + input), "[a][L1]\n");
}

// --- #62's redirection fd, now reached through the one parser (#63) ---

TEST_F(ExecutorTest, ARedirectionTargetFdTooLargeToBeOneIsRefused) {
	// #62's answer, now reached through the shared parser: an fd is an `int`, so a
	// number too large to be one is invalid the way `>&99` already is and takes the
	// same diagnostic. Saturating would be meaningless - there is no "largest file
	// descriptor" for a clamp to land on. In the sh preset: zsh's `>&x` is a file.
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run("echo hi >&99999999999999999999 2>/dev/null"), 2);
	EXPECT_EQ(run("echo hi >&x 2>/dev/null"), 2);
}

// --- one numeric-operand parser: the four `std::atoi` sites (issue #63) ------
//
// Each of these was a WRONG ANSWER rather than a missing feature, which is why
// the conformance suite caught none of them: `exit notanumber` reported success,
// `shift notanumber` shifted nothing and reported success, `return <huge>`
// reported -1, and `wait notanumber` reached waitpid(2) as pid 0 - "any child in
// my process group", the wrong-syscall half of #45 in the path that ticket did
// not fix. dash refuses all four with `Illegal number` at status 2.
//
// Run inside a subshell where the builtin is SPECIAL, because a special builtin's
// usage error ends a non-interactive shell - in dash exactly as here - and the
// subshell is what lets the status be observed instead of taken.

TEST_F(ExecutorTest, ExitRefusesAnOperandThatIsNotANumber) {
	// The worst of the four: a script's exit status is what its caller branches on,
	// and std::atoi answered 0 for `notanumber`, so the shell reported SUCCESS.
	// POSIX's answer: zsh reads the operand as arithmetic (see below).
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(run("( exit notanumber ) 2>/dev/null"), 2);
	EXPECT_EQ(run("( exit 3x ) 2>/dev/null"), 2) << "atoi truncated `3x` to 3";
	EXPECT_EQ(run("( exit 99999999999999999999 ) 2>/dev/null"), 2);
	EXPECT_EQ(run("( exit 3 ) 2>/dev/null"), 3);
}

TEST_F(ExecutorTest, AnExitStatusIsTakenModulo256RatherThanRefused) {
	// THE TRAP THIS TICKET NAMES. `exit 256` is 0 and `exit 300` is 44 because only
	// the LOW BYTE of a status survives waitpid, not because either is out of
	// range - both are perfectly representable ints. Conflating the modulo with the
	// range check is how `return 99999999999999999999` came to report -1, so the
	// two are asserted apart: everything here is in range and none of it is
	// refused.
	EXPECT_EQ(run("( exit 256 ) 2>/dev/null"), 0);
	EXPECT_EQ(run("( exit 300 ) 2>/dev/null"), 44);
	EXPECT_EQ(run("( exit 255 ) 2>/dev/null"), 255);
}

TEST_F(ExecutorTest, ShiftRefusesAnOperandThatIsNotANumber) {
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(run("( set -- a b c; shift notanumber ) 2>/dev/null"), 2);
	EXPECT_EQ(run("( set -- a b c; shift 99999999999999999999 ) 2>/dev/null"), 2);
	// A shift count takes no sign, so `-1` is malformed rather than negative.
	EXPECT_EQ(run("( set -- a b c; shift -1 ) 2>/dev/null"), 2);
}

TEST_F(ExecutorTest, ShiftRefusesBothWaysWithTheSAMEStatus) {
	// lesh was the only shell of the four surveyed in #66 that answered "shift
	// refused" two different ways - 2 for an operand that will not parse, 1 for a
	// count past the end - and #63 had already routed both through the one numeric
	// parser, so nothing was left to separate them. dash answers 2 for both.
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(run("( set -- a; shift 5 ) 2>/dev/null"), 2);
	EXPECT_EQ(run("( shift abc ) 2>/dev/null"), 2);
	// Still fatal to a non-interactive shell, which is the half that was already
	// right: the number moved, the POSIX XCU 2.8.1 row did not.
	EXPECT_EQ(capture("set -- a; shift 5 2>/dev/null; echo notreached"), "");
	// And a shift that FITS is untouched by any of this.
	EXPECT_EQ(capture("set -- a b c; shift 2; echo \"[$#][$1]\""), "[1][c]\n");
}

// B08shift: zsh's shift takes `-p` from the end, shifts the Arrays it names, reads
// its count as arithmetic, and a refusal is status 1 the shell goes on from.
TEST_F(ExecutorTest, ZshShiftTakesFromTheEndAndShiftsArrays) {
	grammar_from_state = true;
	EXPECT_EQ(capture("set -- 1 2 3 4 5 6; shift -p 2; echo $*; shift 1+1; echo $*"),
	          "1 2 3 4\n3 4\n");
	EXPECT_EQ(capture("a=(1 2 3 4) b=(x y z); shift 2 a b; echo \"$a|$b\"; shift -p a; echo $a; "
	                  "s=str; shift s; echo $? $s; e=(); shift e 2>/dev/null; echo $?"),
	          "3 4|z\n3\n0 str\n1\n");
	EXPECT_EQ(capture("set -- a; eval 'shift 3' 2>&1; echo $? $*; eval 'shift -1' 2>&1; "
	                  "eval 'shift -x' 2>&1; echo after"),
	          "(eval):shift:1: shift count must be <= $#\n1 a\n"
	          "(eval):shift:1: argument to shift must be non-negative\n"
	          "(eval):shift:1: bad option: -x\nafter\n");
}

// zsh's words where ztst asserts them (A02alias, C02cond, A07control, B11kill).
TEST_F(ExecutorTest, ZshDiagnosticsWordTheCommonFailuresAsZshDoes) {
	grammar_from_state = true;
	EXPECT_EQ(capture("eval no_such_command_ztst 2>&1; echo $?; eval ./no/such 2>&1; echo $?"),
	          "(eval):1: command not found: no_such_command_ztst\n127\n"
	          "(eval):1: no such file or directory: ./no/such\n127\n");
	EXPECT_EQ(capture("eval '[ -n a b ]' 2>&1; echo $?; eval 'test -n a -a -n b c' 2>&1; echo $?; "
	                  "eval '[[ -fail x ]]' 2>&1; echo $?"),
	          "(eval):[:1: too many arguments\n2\n(eval):test:1: too many arguments\n2\n"
	          "(eval):1: unknown condition: -fail\n2\n");
}

// zsh's words, then #61's alias chain when aliases brought the name in (owner,
// 2026-12-23). zsh itself has no chain; without an alias the line is zsh's.
TEST_F(ExecutorTest, ZshCommandNotFoundAppendsTheAliasChain) {
	grammar_from_state = true;
	EXPECT_EQ(capture("alias a=b b=no_such_command_ztst c=no_such_command_ztst\n"
	                  "eval a 2>&1; echo $?; eval c 2>&1; eval no_such_command_ztst 2>&1"),
	          "(eval):1: command not found: no_such_command_ztst (via alias a → b)\n127\n"
	          "(eval):1: command not found: no_such_command_ztst (via alias c)\n"
	          "(eval):1: command not found: no_such_command_ztst\n");
}

TEST_F(ExecutorTest, ShKeepsDashsWordsForTest) {
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("eval '[ -n a b ]' 2>&1; echo $?"), "lesh:1:1: [: b: unexpected operator\n2\n");
}

TEST_F(ExecutorTest, ZshKillCountsTheFailedPids) {
	EXPECT_EQ(capture("eval '(kill a b)' 2>&1; echo $?; eval '(kill -INT)' 2>&1; echo $?"),
	          "(eval):kill:1: illegal pid: a\n(eval):kill:1: illegal pid: b\n2\n"
	          "(eval):kill:1: not enough arguments\n1\n");
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("(kill a b) 2>/dev/null; echo $?"), "2\n");
}

TEST_F(ExecutorTest, ZshBreakWithALevelThatIsNotPositiveAbortsTheEval) {
	grammar_from_state = true;
	EXPECT_EQ(capture("eval 'for i in 1 2; do continue 0; echo no; done; echo no' 2>&1; echo $?; "
	                  "eval 'for i in 1; do break -2; done' 2>&1; echo after"),
	          "(eval):continue:1: argument is not positive: 0\n1\n"
	          "(eval):break:1: argument is not positive: -2\nafter\n");
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("(for i in 1; do break 0; done; echo not reached) 2>/dev/null; echo $?"),
	          "2\n");
}

// `(i)` counts from 1 and issetvar from 0, so the last element is not set.
TEST_F(ExecutorTest, ZshVOfASubscriptIsIssetvar) {
	grammar_from_state = true;
	EXPECT_EQ(capture("s=abc; [[ -v s[2] ]]; echo $?; a=(1 2 3); [[ -v a[2] ]]; echo $?; "
	                  "[[ -v a[(i)9] ]]; echo $?; [[ -v a[(i)2] ]]; echo $?; [[ -v a[(i)3] ]]; echo $?; [[ -v a[1]x ]]; echo $?; "
	                  "[[ -v a[1][1] ]]; echo $?; [[ -v a[4] ]]; echo $?"),
	          "1\n0\n1\n0\n1\n1\n1\n1\n");
}

// zsh's rcquotes (A03quoting, E01options): `''` inside single quotes is one quote.
TEST_F(ExecutorTest, RcquotesMakesTwoQuotesInsideSingleQuotesOne) {
	EXPECT_EQ(capture("setopt rcquotes; eval \"echo 'it''s' '''' a'b''c'd\"; unsetopt rcquotes; "
	                  "eval \"echo 'it''s' ''''\""),
	          "it's ' ab'cd\nits \n");
}

// #273: every `shift` moved every remaining parameter, so draining N of them one
// at a time was O(N^2) - 80,000 took 2.07 s in release, bash 0.14 s. A shift
// moves an offset now, and the vector is compacted only when more than half of
// it is dead.
TEST_F(ExecutorTest, ShiftingParametersOneAtATimeIsLinear) {
	const std::vector<std::string_view> many(60'000, "p");
	state.set_positional(many);
	EXPECT_EQ(capture("n=0; while [ $# -gt 0 ]; do shift; n=$((n+1)); done; echo $n"),
	          "60000\n");
	EXPECT_EQ(capture("set -- a b c d e; shift; shift 2; echo \"$# $1 $*\"; "
	                  "f() { shift; echo \"$# $1\"; }; f x y z; echo \"$# $1 $@\"; "
	                  "set -- q; echo \"$# $1\""),
	          "2 d d e\n2 y\n2 d d e\n1 q\n");
}

// #350 stage 3: the positional parameters are a frame stack. Each case is a
// place where something reads them while they change underneath.
TEST_F(ExecutorTest, PositionalFramesHoldAcrossCallsAndReplacement) {
	// `for x do` fixes its list when it starts; `set --` in the body reuses the
	// bytes the old list was in, so the loop must have copied it.
	EXPECT_EQ(capture("set -- one-long-enough-argument-to-leave-sso b; "
	                  "for x do set -- z; echo \"$x\"; done; echo \"$*\""),
	          "one-long-enough-argument-to-leave-sso\nb\nz\n");
	// `set --` reading the frame it replaces, at the top level and in a call.
	EXPECT_EQ(capture("set -- a b; set -- \"$@\" \"$@\" c; echo \"$# $*\"; "
	                  "f() { set -- \"$@\" x; set -- \"$@\" \"$@\"; echo \"$# $*\"; }; "
	                  "f p; echo \"$# $*\""),
	          "5 a b a b c\n4 p x p x\n5 a b a b c\n");
	// A frame per call, each restored on return, shifted or replaced or not.
	EXPECT_EQ(capture("g() { shift; echo \"g:$# $*\"; set -- r; }; "
	                  "f() { g \"$@\" extra; echo \"f:$# $*\"; shift 2; echo \"f:$*\"; }; "
	                  "set -- 1 2 3; f \"$@\"; echo \"top:$# $*\""),
	          "g:3 2 3 extra\nf:3 1 2 3\nf:3\ntop:3 1 2 3\n");
	// Slices and $0 read the same frame.
	EXPECT_EQ(capture("f() { echo \"${@:2:2}|${*: -1}|$#\"; }; f a b c d"), "b c|d|4\n");
}

// nomatch (#338): in the lesh preset a pattern that matches nothing is zsh's
// error abort, which `eval` contains at status 1; in sh's it is the word.
TEST_F(ExecutorTest, NomatchFollowsTheOption) {
	const std::string none = scratch.dir() + "/*.none";
	EXPECT_EQ(capture("eval 'echo a " + none + "; echo no'; echo st=$?"), "st=1\n");
	EXPECT_EQ(capture("setopt nullglob; echo a " + none + " b; unsetopt nullglob"), "a b\n");
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("echo " + none), none + "\n");
}

// equals (#342): `=cmd` is the pathname in the lesh preset, an unknown name
// is zsh's error abort, and the sh preset leaves the word alone.
TEST_F(ExecutorTest, EqualsFollowsTheOption) {
	EXPECT_EQ(capture("PATH=/bin; echo =sh; x=a:=sh; echo $x"), "/bin/sh\na:/bin/sh\n");
	EXPECT_EQ(capture("eval 'echo =no_such_342; echo no'; echo st=$?"), "st=1\n");
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("echo =sh; x==sh; echo $x"), "=sh\n=sh\n");
}

// zsh's loop forms and shortloops (#344), which the grammar reads through
// the state: the lesh and bash presets take the forms, the sh preset only under
// shortloops.
TEST_F(ExecutorTest, ShortLoopsFollowTheOption) {
	const std::string path = scratch.file("shortloops.txt");
	const auto output = [&](std::string_view src) {
		std::remove(path.c_str());
		const std::string source = "{ " + std::string{src} + "\n} >" + path + " 2>&1";
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source, &state);
		(void)ex.run(parsed);
		std::ifstream in{path};
		return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	};
	EXPECT_EQ(output("for x (a b) echo $x; repeat 2 { echo r }; i=0; while ((i++<1)) echo w"),
	          "a\nb\nr\nr\nw\n");
	EXPECT_EQ(output("foreach x (c)\necho $x\nend"), "c\n");
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(output("for x in a; { echo $x; }"), "") << "a syntax error runs nothing";
	EXPECT_EQ(output("setopt shortloops"), "");
	EXPECT_EQ(output("for x in a; echo $x; repeat 1 { echo r; }"), "a\nr\n")
		<< "shortloops brings the forms to the sh preset";
	state.install_emulation({emulation::bash, true});
	EXPECT_EQ(output("for x in b; { echo $x; }"), "b\n");
}

// functionargzero (#343): `$0` in a call is the function's name in the lesh
// preset, the shell's own name in sh's, and the caller's comes back.
TEST_F(ExecutorTest, FunctionArgzeroFollowsTheOption) {
	state.set_script_name("script");
	EXPECT_EQ(capture("f() { echo $0; }; f; echo $0"), "f\nscript\n");
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("f; echo $0"), "script\nscript\n");
}

// getopts indexes the frame rather than collecting it on every call (#350).
TEST_F(ExecutorTest, GetoptsWalksAThousandPositionalOptions) {
	std::string script = "set --";
	for (int i = 0; i < 1000; ++i)
		script += i % 2 == 0 ? " -a" : " -b arg";
	script += " -- tail; n=0; while getopts ab: o; do n=$((n+1)); done; "
	          "shift $((OPTIND-1)); echo \"$n $*\"";
	EXPECT_EQ(capture(script), "1000 tail\n");
}

TEST_F(ExecutorTest, ShiftSilentlyShiftedNothingForABadOperand) {
	state.install_emulation({emulation::sh, true});
	// The failure mode, asserted directly: atoi's 0 asked to shift ZERO parameters,
	// which succeeds, so the script carried on with its arguments untouched and no
	// way to know. This is the stub-that-succeeds shape #24's resolution warned
	// about and the seventh time this project has met it.
	EXPECT_EQ(capture("set -- a b c; shift notanumber 2>/dev/null; echo \"[$#]\""), "");
}

TEST_F(ExecutorTest, ShiftTakesItsOperandAfterASeparator) {
	// POSIX XCU 1.4: `--` ends the options for a utility that takes operands and no
	// options, and `shift` was the sixth of that shape reading argv[1] directly. It
	// sent `--` itself to atoi, got 0, and shifted NOTHING while reporting success.
	// bash, zsh and ksh all shift by the operand after the separator; dash refuses
	// the separator, which is the divergence ADR-0001 records.
	EXPECT_EQ(capture("set -- a b c d e; shift -- 2; echo \"[$#][$1]\""), "[3][c]\n");
	EXPECT_EQ(capture("set -- a b c; shift --; echo \"[$#][$1]\""), "[2][b]\n");
}

TEST_F(ExecutorTest, ReturnRefusesAnOperandThatIsNotANumber) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	EXPECT_EQ(run("( f() { return notanumber; }; f ) 2>/dev/null"), 2);
	EXPECT_EQ(run("( f() { return 99999999999999999999; }; f ) 2>/dev/null"), 2);
}

TEST_F(ExecutorTest, ZshReadsExitAndReturnOperandsAsArithmetic) {
	// C03traps' `exit $?+8`: in the zsh and lesh presets the operand is a math
	// expression once it is not a plain number. A bad one is reported and the
	// status is 0, as zsh's.
	EXPECT_EQ(run("( exit 7+8 )"), 15);
	EXPECT_EQ(run("x=5; ( exit x+1 )"), 6);
	EXPECT_EQ(capture("f() { return 2+4; }; f; echo $?"), "6\n");
	EXPECT_EQ(run("( exit notanumber )"), 0) << "an unset name is 0";
	EXPECT_EQ(run("( exit 3x ) 2>/dev/null"), 0);
}

TEST_F(ExecutorTest, AReturnStatusThatFitsIsPassedThroughUnchanged) {
	// The other half of the modulo separation. dash and zsh mask neither end -
	// `return 300` is 300 and `return -1` is -1 - while bash and ksh mask both.
	// Masking only one end would agree with nobody, so a status that FITS is passed
	// through whole and only a number too large to be an int is refused.
	EXPECT_EQ(capture("f() { return 300; }; f; echo \"$?\""), "300\n");
	EXPECT_EQ(capture("f() { return 3; }; f; echo \"$?\""), "3\n");
}

TEST_F(ExecutorTest, WaitRefusesAPidOperandThatIsNotANumber) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer
	// waitpid(0, ...) is ANY CHILD IN THE PROCESS GROUP, so this was never a
	// missing diagnostic - it was the wrong system call, made with an argument the
	// script did not write. #45 found the identical shape in `kill` and fixed only
	// that one.
	EXPECT_EQ(run("( wait notanumber ) 2>/dev/null"), 2);
	EXPECT_EQ(run("( wait 99999999999999999999 ) 2>/dev/null"), 2);
	EXPECT_EQ(run("( wait %1 ) 2>/dev/null"), 2);
	// `--` ends the options here too: pid 1 is no child of this shell, which POSIX
	// answers with 127 rather than a usage error.
	EXPECT_EQ(run("( wait -- 1 ) 2>/dev/null"), 127);
}

TEST_F(ExecutorTest, UnaliasTakesItsOperandAfterASeparator) {
	// The same `--` question at a seventh builtin, and the one where all four
	// reference shells agree lesh was wrong: it looked for an alias named `--`.
	EXPECT_EQ(run("alias foo=bar; unalias -- foo"), 0);
	EXPECT_EQ(run("alias foo=bar; unalias -- foo; alias foo 2>/dev/null"), 1);
}

TEST_F(ExecutorTest, ADigitRunTooLargeToBeAFileDescriptorIsAnOrdinaryWord) {
	// It used to lex as an IO_NUMBER and accumulate into a uint32_t, so
	// `4294967298>file` WRAPPED ONTO FD 2 and redirected the shell's stderr - a
	// live descriptor reached from a number the script wrote as something else.
	// dash, zsh and ksh all read an over-long run as a word instead, which leaves
	// the operator on its default fd and passes the digits to the command.
	EXPECT_EQ(capture("echo one 4294967298>/dev/null"), "");
	EXPECT_EQ(capture("echo two 99999999999999999999>/dev/null"), "");
	// A run that CAN be a descriptor still is one: `9>` opens fd 9 and leaves
	// stdout alone.
	EXPECT_EQ(capture("echo three 9>/dev/null"), "three\n");
}

namespace {

// A script presented the way `sh < script` and the yash harness present one: on
// FILE DESCRIPTOR ZERO, as a seekable regular file. See issue #67.
//
// The descriptor is the whole subject here, so these cannot go through
// ExecutorTest::run - that parses a string with no input file behind it, and
// every assertion below is about how much of the file the shell consumed. A pipe
// would assert the opposite behaviour and is covered separately.
class ScriptOnFdZeroTest : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	struct outcome {
		std::string output;
		off_t left_at = -1;  // where the shell left fd 0
		int status = 0;
	};

	// Runs `text` as the shell's own input, from a regular file on fd 0.
	//
	// fd 1 is redirected at the PROCESS level rather than by wrapping the source
	// in `{ ...; } > file` the way ExecutorTest::capture does: every assertion
	// here counts bytes of the script, and a wrapper would move all of them.
	outcome run_script(std::string_view text) {
		const std::string in_path = scratch.file("script.sh");
		const std::string out_path = scratch.file("script.out");
		{
			std::ofstream f{in_path};
			f << text;
		}

		const int saved_in = ::dup(STDIN_FILENO);
		const int saved_out = ::dup(STDOUT_FILENO);
		const int in_fd = ::open(in_path.c_str(), O_RDONLY);
		const int out_fd = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
		EXPECT_GE(in_fd, 0);
		EXPECT_GE(out_fd, 0);
		::dup2(in_fd, STDIN_FILENO);
		::dup2(out_fd, STDOUT_FILENO);
		::close(in_fd);
		::close(out_fd);

		outcome result;
		{
			// Bound before a byte is read, exactly as main() binds it.
			script_input input{STDIN_FILENO};
			std::string source;
			for (;;) {
				char chunk[512];
				const ssize_t got = ::read(STDIN_FILENO, chunk, sizeof(chunk));
				if (got <= 0)
					break;
				source.append(chunk, static_cast<size_t>(got));
			}
			tree_walking_executor ex{pool, state};
			result.status = ex.run_input(source, false, &input);
			result.left_at = ::lseek(STDIN_FILENO, 0, SEEK_CUR);
		}

		std::fflush(nullptr);
		::dup2(saved_in, STDIN_FILENO);
		::dup2(saved_out, STDOUT_FILENO);
		::close(saved_in);
		::close(saved_out);

		std::ifstream out{out_path};
		result.output.assign(std::istreambuf_iterator<char>{out},
		                     std::istreambuf_iterator<char>{});
		return result;
	}
};

} // namespace

TEST_F(ScriptOnFdZeroTest, ReadTakesTheLineAfterTheCommandThatAskedForIt) {
	// The shell holds the whole file in memory, but the OFFSET says it has
	// consumed only `read x` - so `read` gets the line under it, and the shell
	// resumes after what `read` took rather than running it.
	const outcome got = run_script("read x\nhello\necho \"[${x-unset}]\"\n");
	EXPECT_EQ(got.output, "[hello]\n");
}

TEST_F(ScriptOnFdZeroTest, AnExternalCommandIsFedTheLinesUnderItRatherThanRunningThem) {
	// pipeline-p.tst's 'stdin for first command & stdout for last are not
	// modified', reduced: `foo` and `bar` used to be EXECUTED, because the shell
	// had already swallowed the pipeline's own data.
	const outcome got = run_script("/bin/cat\nfoo\nbar\n");
	EXPECT_EQ(got.output, "foo\nbar\n");
	EXPECT_EQ(got.status, 0);
}

TEST_F(ScriptOnFdZeroTest, TheDescriptorIsLeftAtTheEndOfTheLastCommandRead) {
	// `exit` stops the read loop, and what is left on the descriptor is everything
	// the shell did not read - which is the assertion POSIX 1.4 makes directly.
	const outcome got = run_script("echo one\nexit\necho three\n");
	EXPECT_EQ(got.output, "one\n");
	EXPECT_EQ(got.left_at, static_cast<off_t>(std::string_view{"echo one\nexit\n"}.size()));
}

TEST_F(ScriptOnFdZeroTest, AHereDocumentBodyBelongsToTheCommandThatOwnsIt) {
	// THE CONSTRAINT MOST LIKELY TO BREAK (#21). The parser collects a body as a
	// RANGE of the source, which works only because the whole source is in front of
	// it; a reader that handed the parser one line at a time would have nothing to
	// collect. Here the body is consumed by the PARSER and the line after the
	// terminator by `read`, and the two must not overlap in either direction.
	const outcome got = run_script("/bin/cat <<EOF\nin the body\nEOF\n"
	                               "read x\ndata line\necho \"[${x-unset}]\"\n");
	EXPECT_EQ(got.output, "in the body\n[data line]\n");
}

TEST_F(ScriptOnFdZeroTest, ACompoundCommandSpanningLinesLeavesTheLineAfterItUnread) {
	const outcome got = run_script("for i in 1 2\ndo\n\techo \"loop $i\"\ndone\n"
	                               "read x\ndata line\necho \"[${x-unset}]\"\n");
	EXPECT_EQ(got.output, "loop 1\nloop 2\n[data line]\n");
}

TEST_F(ScriptOnFdZeroTest, AnAliasDefinedOnOneLineIsInEffectOnTheNext) {
	// #40's assertion, re-made through the descriptor: reading a command at a time
	// is what makes it true, and #67 must not have quietly widened the unit.
	const outcome got = run_script("alias e='echo aliased'\ne\n");
	EXPECT_EQ(got.output, "aliased\n");
}

TEST(ScriptInputTest, ANonSeekableDescriptorLeavesTheShellReadingAhead) {
	// A pipe cannot be un-read, so POSIX permits the over-read and lesh keeps it.
	// Asserted rather than assumed: this is the path that must NOT change, and
	// nothing else in either corpus can tell an inert script_input apart from a
	// working one that happened to agree.
	int fds[2] = {-1, -1};
	ASSERT_EQ(::pipe(fds), 0);
	script_input input{fds[0]};
	input.hand_back(0);
	EXPECT_EQ(input.resume_at(11, 100), 11u) << "a pipe must fall back to the parsed position";
	::close(fds[0]);
	::close(fds[1]);
}

TEST(ScriptInputTest, ADescriptorThatIsNoLongerTheScriptStopsBeingTracked) {
	// `exec < other` inside a script displaces fd 0. An offset read back from a
	// DIFFERENT file and measured against this origin would send the shell to an
	// arbitrary point in its own source, so the identity is checked rather than
	// assumed - that failure would look like a parser bug.
	lesh::testing::temp_path scratch;
	const std::string first = scratch.file("a.sh");
	const std::string second = scratch.file("b.sh");
	{ std::ofstream f{first}; f << "echo a\necho a\n"; }
	{ std::ofstream f{second}; f << "wholly different content here\n"; }

	const int fd = ::open(first.c_str(), O_RDONLY);
	ASSERT_GE(fd, 0);
	script_input input{fd};
	EXPECT_EQ(input.resume_at(99, 100), 0u) << "an untouched script sits at its origin";

	const int other = ::open(second.c_str(), O_RDONLY);
	ASSERT_GE(other, 0);
	::dup2(other, fd);
	::close(other);
	EXPECT_EQ(input.resume_at(7, 100), 7u) << "a displaced descriptor falls back";
	::close(fd);
}

TEST(ScriptInputTest, AnOffsetPastTheEndOfWhatWasReadIsEndOfInput) {
	// The file may have grown since the shell read it. The shell runs the script it
	// was GIVEN, so anything past the end of what it holds is end of input rather
	// than an index nothing backs.
	lesh::testing::temp_path scratch;
	const std::string path = scratch.file("grown.sh");
	{ std::ofstream f{path}; f << "0123456789"; }
	const int fd = ::open(path.c_str(), O_RDONLY);
	ASSERT_GE(fd, 0);
	script_input input{fd};
	input.hand_back(10);
	EXPECT_EQ(input.resume_at(0, 4), 4u);
	::close(fd);
}

// #239, end to end: `${@:2:2}` slices the arguments a script was given, and a
// substring that cannot be taken stops the script as zsh and bash stop it.
TEST_F(ExecutorTest, SubstringSlicesTheScriptsArguments) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336, #337)
	EXPECT_EQ(capture("set -- a b c d e; printf '<%s>' \"${@:2:2}\"; echo"), "<b><c>\n");
	EXPECT_EQ(capture("set -- a b c d e; printf '<%s>' \"${*:2:2}\"; echo"), "<b c>\n");
	EXPECT_EQ(capture("set -- 'a b' c; printf '<%s>' ${@:1:2}; echo"), "<a><b><c>\n");
	EXPECT_EQ(capture("set -- a b c; x=${@:2}; echo \"[$x]\""), "[b c]\n");
	EXPECT_EQ(capture("x=abcdef; i=2; y=${x: i+1:2}; echo \"$y ${x: -2} ${x:-2}\""),
	          "de ef abcdef\n");
}

TEST_F(ExecutorTest, ASubstringThatCannotBeTakenIsFatal) {
	EXPECT_EQ(run("x=abc; echo ${x:1:-9}; exit 42"), 1) << "zsh's error, zsh's status (#372)";
	EXPECT_EQ(run("x=abc; echo ${x^^}; exit 42"), 1) << "an unsupported form: zsh's error abort";
	EXPECT_EQ(run("x=abc; echo ${x:}; exit 42"), 1);
	EXPECT_EQ(run("set -u; echo ${unset:1}; exit 42"), 1);
	EXPECT_EQ(run("set -u; x=abc; echo ${x:1+unset}; exit 42"), 1)
		<< "a name arithmetic reads is zsh's error and status";
	EXPECT_EQ(run("x=abc; echo ${x:1:1} > /dev/null; exit 42"), 42) << "the control";
	state.install_emulation({emulation::sh, true});  // POSIX's status
	EXPECT_EQ(run("x=abc; echo ${x^^}; exit 42"), 2);
	EXPECT_EQ(run("set -u; echo ${unset:1}; exit 42"), 2);
	state.install_emulation({emulation::bash, true});  // bash's case modification (#429)
	EXPECT_EQ(run("x=abc; echo ${x^^} >/dev/null; exit 42"), 42);
}

// #429 end to end, under the bash preset: an Array's elements each on their
// own before "${a[*]}" joins them, a hash's values, an element, `set -u`, and
// a value that goes on to split and glob.
TEST_F(ExecutorTest, CaseModificationRunsEndToEndUnderBash) {
	state.install_emulation({emulation::bash, true});
	EXPECT_EQ(capture("a=(xy zW); echo \"${a[*]^}\" / \"${a[@]^}\" / \"${a[1],,}\" / \"${a[@]:1}\""),
	              "Xy ZW / Xy ZW / zw / zW\n");
	EXPECT_EQ(capture("declare -A h=([k]=vv); echo \"${h[@]^^}\" \"${h[k]^}\"; b=(); echo \"[${b[@]^^}]\""),
	          "VV Vv\n[]\n");
	EXPECT_EQ(capture("set -- 'p q' r; printf '<%s>' ${@^} \"${@^}\" \"${*^}\"; echo"),
	          "<P><q><R><P q><R><P q R>\n");
	EXPECT_EQ(capture("w='a b'; printf '<%s>' ${w^^} \"${w^^}\"; x=AbC; y=${x^^};"
	                  " case ABC in ${x^^}) echo \" $y\";; esac"),
	          "<A><B><A B> ABC\n");
	EXPECT_EQ(run("set -u; echo ${nope^^}; exit 42"), 1) << "an unset name under set -u";
}

// ${x/pat/rep} (#240), end to end: the positional parameters per element, the
// unquoted result split and globbed, and `set -u`.
TEST_F(ExecutorTest, PatternSubstitutionRunsEndToEnd) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336, #337)
	EXPECT_EQ(capture("set -- ab cb 'd b'; printf '<%s>' \"${@/b/X}\"; echo"),
	          "<aX><cX><d X>\n");
	EXPECT_EQ(capture("set -- ab cb 'd b'; printf '<%s>' ${@/b/X}; echo"),
	          "<aX><cX><d><X>\n");
	EXPECT_EQ(capture("set -- ab cb 'd b'; printf '<%s>' \"${*/b/X}\"; echo"),
	          "<aX cb d b>\n");
	EXPECT_EQ(capture("set -- ab cb 'd b'; y=${*/b/X}; z=\"${*/b/X}\"; echo \"$y|$z\""),
	          "aX cX d X|aX cb d b\n");
	EXPECT_EQ(capture("x=hello; y=${x//l/L}; echo \"$y ${x/#h/H} ${x/%o/O} ${x//?/.}\""),
	          "heLLo Hello hellO .....\n");
	EXPECT_EQ(capture("x=abc; case aXc in ${x/b/X}) echo hit;; *) echo miss;; esac"), "hit\n");
	EXPECT_EQ(capture("x=/a/b/c; IFS=/; set -- ${x#/}; IFS=' '; echo \"$# ${x//\\//:}\""),
	          "3 :a:b:c\n");
	EXPECT_EQ(capture("x=abc; echo ${x/$(echo b)/$(echo /)}"), "a/c\n");
	// The unquoted result is a pattern like any value's; the quoted one is not.
	EXPECT_EQ(capture("x='/d?v'; echo ${x/d/d} \"${x/d/d}\""), "/dev /d?v\n");
}

TEST_F(ExecutorTest, PatternSubstitutionOfAnUnsetParameterUnderSetU) {
	EXPECT_EQ(run("set -u; echo \"${unset/a/b}\"; exit 42"), 1) << "zsh's status";
	EXPECT_EQ(run("set -u; echo \"${unset/#/b}\"; exit 42"), 1);
	EXPECT_EQ(run("set -u; x=; echo \"${x/#/b}\" > /dev/null; exit 42"), 42) << "set but empty";
}

// Trims on $@ and $* (#244), end to end: per parameter, except "${*#..}", which
// trims the joined value as zsh does; and `set -u` with no parameters is no error.
TEST_F(ExecutorTest, AnAssignmentInsideTheOperatorWordLeavesTheValueAsItWas) {
	// #271 B-5. The expander looked the value up as a VIEW into the variable's
	// storage and then expanded the pattern, and an assignment in the pattern
	// rewrote that storage under the view: `${x#$((x=1111111111111111111))}` on
	// `abc` printed `111`. bash and dash take the value first: `abc`.
	EXPECT_EQ(capture("x=abc; echo \"${x#$((x=1111111111111111111))}\" $x"),
	          "abc 1111111111111111111\n");
	EXPECT_EQ(capture("x=abcdefghijklmnopqrstuvwxyzabcdefghijklmnop; "
	                  "echo \"${x%$((x=1111111111111111111))}\""),
	          "abcdefghijklmnopqrstuvwxyzabcdefghijklmnop\n");
	// And ${x/pat/rep} the same, through either of its two words.
	EXPECT_EQ(capture("y=abcdefghijklmnopqrstuvwxyzabcdefghijklmnop; "
	                  "echo \"${y/abc/$((y=1111111111111111111))}\""),
	          "1111111111111111111defghijklmnopqrstuvwxyzabcdefghijklmnop\n");
	EXPECT_EQ(capture("y=abc; echo \"${y/$((y=1111111111111111111))/z}\""), "abc\n");
}

TEST_F(ExecutorTest, TrimsOnThePositionalParametersActPerParameter) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336, #337)
	EXPECT_EQ(capture("set -- ab cb; printf '<%s>' \"${@#?}\"; echo"), "<b><b>\n");
	EXPECT_EQ(capture("set -- 'a b' 'c d'; printf '<%s>' ${@#?}; echo"), "<b><d>\n");
	EXPECT_EQ(capture("set -- ab cb; printf '<%s>' \"${*#?}\"; echo"), "<b cb>\n");
	EXPECT_EQ(capture("set -- a.b.c d.e; printf '<%s>' ${*%%.*}; echo"), "<a><d>\n");
	EXPECT_EQ(capture("set -- ab ac; y=${@#a}; echo \"$y\""), "b c\n");
	EXPECT_EQ(capture("set --; f() { echo $#; }; f \"${@#a}\"; f ${@#a}; f \"${*#a}\""),
	          "0\n0\n1\n");
	EXPECT_EQ(capture("set -u; set --; f() { echo $#; }; f \"${@#a}\" ${*%a} \"${*##a}\"; "
	                  "y=${@#a}; echo \"[$y]\""),
	          "1\n[]\n");
	EXPECT_EQ(run("set -u; set --; echo \"${1#a}\"; exit 42"), 2) << "the control";
	EXPECT_EQ(capture("set -- '\xC3\xA9" "1' '\xC3\xA9\xC3\xA9" "2'; printf '<%s>' \"${@#?}\"; echo"),
	          "<1><\xC3\xA9" "2>\n");
	// The unquoted result is a pattern like any trimmed value's.
	EXPECT_EQ(capture("set -- '/d?v' x; echo ${@#x}"), "/dev\n");
}

// Unquoted $@ and $*, and their substitution, slice and trim forms, pathname-expand
// their fields as an unquoted scalar does (#245): bash and dash both do, so `$@`
// leaving `c*.py` alone while `$1` expanded it was an inconsistency. Quoted they
// never glob, `set -f` turns it off, and a pattern that matches nothing stays.
TEST_F(ExecutorTest, UnquotedPositionalParametersArePathnameExpanded) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336, #337)
	const lesh::testing::temp_path tmp;
	for (const char* name : {"cc.py", "cd.py", "ab.py", "a b.py"})
		std::ofstream{tmp.file(name)} << "";
	const std::string d = tmp.dir();
	const std::string set = "set -- '" + d + "/c*.py'; ";
	const std::string both = d + "/cc.py " + d + "/cd.py";

	for (const char* form : {"$@", "$*", "${@/qqq/z}", "${*/qqq/z}", "${@:1}", "${*:1}",
	                         "${@#qqq}", "$1"}) {
		const std::string f = form;
		EXPECT_EQ(capture(set + "echo " + f), both + "\n") << form;
		EXPECT_EQ(capture(set + "(set -f; echo " + f + ")"), d + "/c*.py\n") << form;
		EXPECT_EQ(capture(set + "echo \"" + f + "\""), d + "/c*.py\n") << form;
	}
	// No match: the field stays as it was.
	EXPECT_EQ(capture("set -- '" + d + "/q*.py'; echo $@ $* ${@/qqq/z} ${@:1}"),
	          d + "/q*.py " + d + "/q*.py " + d + "/q*.py " + d + "/q*.py\n");
	// Split first, then each field globbed: `a <dir>/c*.py` is `a` and two files.
	EXPECT_EQ(capture("set -- 'a " + d + "/c*.py'; printf '[%s]' $@; echo"),
	          "[a][" + d + "/cc.py][" + d + "/cd.py]\n");
	// Each parameter is its own field; only the one with a pattern expands.
	EXPECT_EQ(capture(set + "set -- \"$1\" x; for a in $@; do printf '[%s]' \"$a\"; done; echo"),
	          "[" + d + "/cc.py][" + d + "/cd.py][x]\n");
}

// --- #272: what the lexer's word boundaries mean once expanded ---------------

TEST_F(ExecutorTest, ABackslashNewlineInsideACommandSubstitutionIsTheInteriorsToRead) {
	// B-11. The expander stripped every backslash-newline from a `$(...)` body
	// before parsing it, tracking only a bare `'` - so an ESCAPED backslash before
	// a newline lost the newline (`aecho b` where dash and bash print `a\ b`), an
	// apostrophe inside double quotes turned the stripping off, and a quoted
	// here-document's body lost its `\<newline>`. The interior is shell input, and
	// its own parse removes exactly the continuations POSIX means.
	EXPECT_EQ(capture("echo $(echo a\\\\\necho b)"), "a\\ b\n");
	EXPECT_EQ(capture("echo \"$(echo a\\\\\necho b)\""), "a\\\nb\n");
	EXPECT_EQ(capture("echo $(echo \"it's\" a\\\\\necho b)"), "it's a\\ b\n");
	EXPECT_EQ(capture("echo $(cat <<'E'\nx\\\ny\nE\n)"), "x\\ y\n");
	// And a continuation that IS one still joins - in the interior, and between
	// the `$` and its paren.
	EXPECT_EQ(capture("echo $(echo a\\\nb)"), "ab\n");
	EXPECT_EQ(capture("echo $\\\n(echo c)"), "c\n");
	EXPECT_EQ(capture("echo $(cat <<E\nx\\\ny\nE\n)"), "xy\n");
	EXPECT_EQ(capture("echo `echo a\\\\\necho b`"), "aecho b\n") << "backquotes unescape first";
}

TEST_F(ExecutorTest, ABackslashNewlineInAParameterExpansionIsJoinedOnlyWhereItIsOne) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336, #337)
	// The same scan serves `${...}`, where the name and operator are read off the
	// raw bytes: `${f\<newline>#x}` must still be `${f#x}`. An escaped backslash
	// is not a continuation there either.
	EXPECT_EQ(capture("f=xab; echo ${f\\\n#x}"), "ab\n");
	EXPECT_EQ(capture("unset u; echo \"${u-it's\\\nok}\""), "it'sok\n");
	EXPECT_EQ(capture("unset u; echo ${u-a\\\\\nb}"), "a\\ b\n");
}

TEST_F(ExecutorTest, ADollarDoubleParenThatIsNotArithmeticRunsAsACommand) {
	// B-12, bash's and zsh's reading.
	EXPECT_EQ(capture("echo $((echo a); echo b)"), "a b\n");
	EXPECT_EQ(capture("echo \"$((echo a); echo b)\""), "a\nb\n");
	EXPECT_EQ(capture("echo $(( $(echo 1 \")\" >/dev/null; echo 2) + 1 ))"), "3\n");
	EXPECT_EQ(capture("echo $((1+2)) $(( (1+2) * 3 ))"), "3 9\n");
}

TEST_F(ExecutorTest, ABraceInsideAParameterExpansionIsAnOrdinaryByte) {
	// B-15, as dash and bash read it; zsh nests it (nested_braces.spec).
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("x=\"{a\"; echo ${x#{}"), "a\n");
	EXPECT_EQ(capture("x=; echo ${x:-{a}b}"), "{ab}\n");
	EXPECT_EQ(capture("x=; echo \"${x:-{a}b}\""), "{ab}\n");
}

namespace {
std::string repeated(std::string_view piece, uint32_t times) {
	std::string out;
	out.reserve(piece.size() * times);
	for (uint32_t i = 0; i < times; ++i)
		out += piece;
	return out;
}
} // namespace

TEST_F(ExecutorTest, ALongAndOrChainRunsInConstantStack) {
	// An and-or list is a LEFT-DEEP tree, one node per operator, and the parser
	// builds it in a loop - so its length is not nesting and no depth limit bounds
	// it. Walking it by recursion overflowed the main stack at ~4,650 operators
	// under ASan and ~14,900 in release; bash and dash run 100,000.
	EXPECT_EQ(capture(repeated("true && ", 100000) + "echo and"), "and\n");
	EXPECT_EQ(capture(repeated("false || ", 100000) + "echo or"), "or\n");
	EXPECT_EQ(capture(repeated("true && false || ", 50000) + "echo both"), "both\n");
	// Short-circuiting still skips exactly what it should, all the way up.
	EXPECT_EQ(capture(repeated("false && ", 100000) + "echo no; echo $?"), "1\n");
	EXPECT_EQ(capture("true && false && echo no || echo yes"), "yes\n");
	EXPECT_EQ(capture("false || true && echo yes || echo no"), "yes\n");
}

TEST_F(ExecutorTest, AnAndOrChainKeepsSetEOnItsLastCommandOnly) {
	// The left operands are tested; only the last command can exit the shell.
	EXPECT_EQ(capture("set -e; false && true && true; echo survived"), "survived\n");
	EXPECT_EQ(capture("set -e; true && false || false && true; echo survived"), "survived\n");
	EXPECT_EQ(capture("set -e; true && true && false; echo unreachable"), "");
	EXPECT_EQ(capture("f() { return 3; }; f || f && echo no; echo $?"), "3\n");
	// An unwind in any operand leaves the whole list, not just its own node.
	EXPECT_EQ(capture("for i in 1 2; do true && break && echo no || echo no; done; echo out"),
	          "out\n");
}

TEST_F(ExecutorTest, CompoundCommandsNestedToTheParseLimitRun) {
	// The execution limit is sized so the dearest production parses with a quarter
	// of the 8 MB main stack free under ASan; a tree that parsed must also RUN.
	// capture() wraps the snippet in one more group, hence the two.
	const uint32_t at_limit = kMaxParseDepth - 2;
	EXPECT_EQ(capture(repeated("{ ", at_limit) + "echo brace; " + repeated("} ", at_limit)),
	          "brace\n");
	EXPECT_EQ(capture(repeated("if true; then ", at_limit) + "echo if; " +
	                  repeated("fi; ", at_limit - 1) + "fi"),
	          "if\n");
	EXPECT_EQ(capture(repeated("case x in x) ", at_limit) + "echo case;; " +
	                  repeated("esac;; ", at_limit - 1) + "esac"),
	          "case\n");
	EXPECT_EQ(run(repeated("{ ", kMaxParseDepth + 1) + "echo no; " +
	              repeated("} ", kMaxParseDepth + 1)),
	          1)
		<< "past the limit is refused rather than crashing";
}

TEST_F(ExecutorTest, AHereDocumentContinuationLineKeepsItsTabsUnderDashLessThan) {
	// `<<-` strips the tabs that begin a LINE. A backslash-newline in an
	// expanding body joins two physical lines, so the tabs after it are mid-line
	// - dash, bash and zsh all print `a<TAB>E` here. An escaped backslash joins
	// nothing, and a quoted body has no continuations at all.
	EXPECT_EQ(capture("{ cat <<-E\n\ta\\\n\tE\n\tE\n}"), "a\tE\n");
	EXPECT_EQ(capture("{ cat <<-E\n\tb\\\\\n\tc\n\tE\n}"), "b\\\nc\n");
	EXPECT_EQ(capture("{ cat <<-'E'\n\tq\\\n\tr\n\tE\n}"), "q\\\nr\n");
}

// #273 B-10: a metacharacter from a QUOTED expansion is data even when a live one
// beside it makes the word a pattern. `"$1"*` always was; "$@", "$*", their trim,
// slice and substitution forms, `"${u=...}"` and a tilde's home were appended
// unescaped, so `set -- "*x"; echo "$@"*` matched every file ending in x-anything.
// bash and dash both select only the file literally named `*x1`.
TEST_F(ExecutorTest, QuotedPositionalMetacharactersStayLiteralBesideALiveGlob) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336, #337)
	const lesh::testing::temp_path tmp;
	for (const char* name : {"*x1", "ax1", "bx1"})
		std::ofstream{tmp.file(name)} << "";
	const std::string d = tmp.dir();
	const std::string only = d + "/*x1\n";
	for (const char* form : {"\"$@\"", "\"$*\"", "\"${@#qqq}\"", "\"${*%qqq}\"", "\"${@:1}\"",
	                         "\"${*:1}\"", "\"${@/qqq/z}\"", "\"${*/qqq/z}\"", "\"$1\""}) {
		EXPECT_EQ(capture("set -- '" + d + "/*x'; echo " + form + "*"), only) << form;
	}
	EXPECT_EQ(capture("unset u; echo \"${u=" + d + "/*x}\"*"), only) << "${u=...}";
	EXPECT_EQ(capture("HOME='" + d + "/*1'; echo ~"), d + "/*1\n") << "a tilde's home";
	EXPECT_EQ(capture("HOME='h*d'; case hxd in ~) echo match;; *) echo literal;; esac"),
	          "literal\n");
	// The lower item: unquoted, `${u=...}`'s value is a value like any other and
	// globs - bash and dash both expand it.
	EXPECT_EQ(capture("unset u; echo ${u=" + d + "/*1}"),
	          d + "/*x1 " + d + "/ax1 " + d + "/bx1\n");
}

// --- #323: the pool rewinds after every command --------------------------------
//
// run_command_list and run_input take a mark and put the pool back to it once
// each command is done, so the bytes one command used are the next one's. A view
// that outlived its command would then read whatever the next command wrote
// there - not freed memory, so ASan cannot see it, but wrong bytes, which these
// compare. Each case runs a FILL between making the value and reading it, so
// reclaimed space is overwritten before the read.

namespace {

// One command that takes a few hundred bytes of the pool in words, fields and
// argv, all different from anything a test expects to read back.
std::string pool_fill() {
	std::string fill{": "};
	for (int i = 0; i < 40; ++i)
		fill += "zzzzzzzzzzzzzzzzzzzzzzzz" + std::to_string(i) + " ";
	return fill;
}

} // namespace

TEST_F(ExecutorTest, ACapturedValueOutlivesTheCommandThatCapturedIt) {
	const std::string fill = pool_fill();
	EXPECT_EQ(capture("for i in 1 2 3; do x=$(echo \"v$i\"); " + fill + "; y=\"$x$x\"; " + fill +
	                  "; done; " + fill + "; echo \"$x $y\""),
	          "v3 v3v3\n");
	// A capture that feeds an OUTER word, one forked with a list inside and one
	// in-process, and the word read after more commands.
	EXPECT_EQ(capture("for i in a b; do w=\"[$(echo one; " + fill + "; echo \"two$i\")|$(echo three)]\"; " +
	                  fill + "; done; echo \"$w\""),
	          "[one\ntwob|three]\n");
}

TEST_F(ExecutorTest, NestedSubstitutionsSurviveTheRewindsInsideThem) {
	const std::string fill = pool_fill();
	EXPECT_EQ(capture("i=0; while [ $i -lt 3 ]; do r=\"<$(echo \"($(echo in$i; " + fill +
	                  ")$(echo mid))\"; " + fill + ")>\"; " + fill + "; i=$((i+1)); done; echo \"$r\""),
	          "<(in2mid)>\n");
}

TEST_F(ExecutorTest, ADeclarationOperandIsAssignedAfterTheRewindsBeforeIt) {
	const std::string fill = pool_fill();
	EXPECT_EQ(capture("f() { " + fill + "; local a=(x$1 y$1 z$1) b=$1; " + fill +
	                  "; echo \"${a[2]} $b\"; }; for i in 1 2 3; do " + fill + "; f $i; done"),
	          "y1 1\ny2 2\ny3 3\n");
	EXPECT_EQ(capture("for i in 1 2; do typeset -a t=($(echo p$i; " + fill + ") q$i); " + fill +
	                  "; done; echo \"${t[1]} ${t[2]}\""),
	          "p2 q2\n");
}

TEST_F(ExecutorTest, ALoopBodyThatDefinesAFunctionThenCallsIt) {
	const std::string fill = pool_fill();
	EXPECT_EQ(capture("for i in 1 2 3; do g() { " + fill + "; echo \"g$i:$1\"; }; " + fill +
	                  "; g arg$i; done; " + fill + "; g last"),
	          "g1:arg1\ng2:arg2\ng3:arg3\ng3:last\n");
}

TEST_F(ExecutorTest, ACompoundCommandsOwnStateSurvivesItsBodysRewinds) {
	const std::string fill = pool_fill();
	// A `for`'s words, read after each body has rewound the pool.
	EXPECT_EQ(capture("for w in alpha beta gamma; do " + fill + "; echo $w; " + fill + "; done"),
	          "alpha\nbeta\ngamma\n");
	// A brace group's saved fds, restored after its body rewound the pool: fd 3
	// is closed again afterwards, so the write to it fails.
	EXPECT_EQ(capture("{ " + fill + "; echo in >&3; " + fill + "; } 3>&1; { echo out >&3; } "
	                  "2>/dev/null || echo closed"),
	          "in\nclosed\n");
	// An `eval`'s text, read a command at a time while its commands rewind.
	EXPECT_EQ(capture("for i in 1 2; do eval \"" + fill + "; echo e$i; " + fill + "; echo f$i\"; done"),
	          "e1\nf1\ne2\nf2\n");
}

TEST_F(ExecutorTest, TheShellsOwnInputRewindsBetweenCommandsAndKeepsWhatTheyLeft) {
	const std::string fill = pool_fill();
	const std::string path = scratch.file("rewind_input.txt");
	std::string script = "exec 9>&1 >" + path + "\nf() { echo \"f:$1\"; }\nx=$(echo kept)\n";
	for (int i = 0; i < 200; ++i)
		script += fill + "\n";
	script += "f \"$x\"\nexec 1>&9 9>&-\n";
	tree_walking_executor ex{pool, state};
	EXPECT_EQ(ex.run_input(script, false), 0);
	std::ifstream in{path};
	const std::string out{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	EXPECT_EQ(out, "f:kept\n");
}

// --- #350 stage 4: what the name tables promise a running command ----------
//
// Functions, aliases and the command hash moved onto tl::name_table. These are
// the lifetime contracts each table keeps, one test apiece, so a later change
// of container cannot drop one silently.

TEST_F(ExecutorTest, ALoopKeepsTheAliasBodiesItWasParsedWith) {
	// Aliases are substituted when the loop is PARSED, so every pass runs the
	// body `a` had then. The tree's tokens used to view the alias table's own
	// bytes, and the loop rewrote them under itself: the redefinition moved a
	// short body out of its string, the second pass read the pointer that
	// replaced it (`<garbage>: not found`), and the unalias freed it.
	state.set_alias("a", "echo short");
	const std::string path = scratch.file("alias_capture.txt");
	const std::string source = "{ for i in 1 2 3; do a; "
	                           "alias a='echo a body long enough that it cannot stay inline'; "
	                           "[ $i = 2 ] && unalias a; done; } > " + path;
	tree_walking_executor ex{pool, state};
	const auto parsed = parse(pool, source, &state);
	(void)ex.run(parsed);
	std::ifstream in{path};
	const std::string out{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	EXPECT_EQ(out, "short\nshort\nshort\n");
}

// --- #359: alias bodies are retired, not rewritten, and swept between commands

TEST_F(ExecutorTest, AFunctionRunsTheAliasBodiesItWasDefinedWith) {
	// The function's body is stored past the command that defined it, so it
	// copies the bodies it substituted; the table's are retired and swept.
	const std::string path = scratch.file("alias_function.txt");
	const std::string script = "exec 9>&1 >" + path + "\n"
	                           "alias a='echo one'\n"
	                           "f() { a; }\n"
	                           "alias a='echo a second body long enough not to fit the first'\n"
	                           "f\n"
	                           "unalias a\n"
	                           "f\n"
	                           "alias a='echo three'\n"
	                           "f\n"
	                           "exec 1>&9 9>&-\n";
	tree_walking_executor ex{pool, state};
	(void)ex.run_input(script, false);
	std::ifstream in{path};
	const std::string out{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	EXPECT_EQ(out, "one\none\none\n");
	EXPECT_EQ(state.retired_alias_bodies(), 0u);
}

TEST_F(ExecutorTest, ALoopRedefiningAnAliasRetiresOnlyTheBodyItWasParsedWith) {
	// 100k redefinitions in ONE command. Only the body the loop's tree was
	// handed is retired; every later one was handed to no parse, so it is
	// rewritten in place. The hold stands in for a caller whose tree is still
	// alive, so nothing is swept until it goes.
	state.set_alias("a", "echo first");
	const auto parsed = parse(pool, "i=0; while [ $i -lt 100000 ]; do a >/dev/null; "
	                                "alias a=\"echo $i\"; i=$((i+1)); done",
	                          &state);
	tree_walking_executor ex{pool, state};
	{
		const shell_state::alias_hold hold{state};
		EXPECT_EQ(ex.run(parsed), 0);
		EXPECT_EQ(state.retired_alias_bodies(), 1u);
	}
	EXPECT_EQ(state.retired_alias_bodies(), 0u);
	std::string_view value;
	ASSERT_TRUE(state.lookup_alias("a", value));
	EXPECT_EQ(value, "echo 99999");
}

TEST_F(ExecutorTest, TheRetiredListIsEmptyAfterTheCommandThatFilledIt) {
	// Each `eval` parse is handed the body, so each redefinition retires one:
	// the list is one command's redefinitions long, and the sweep between
	// commands empties it.
	const std::string script = "alias a=:\n"
	                           "i=0; while [ $i -lt 1000 ]; do eval a; alias a=\": $i\"; "
	                           "i=$((i+1)); done\n";
	tree_walking_executor ex{pool, state};
	EXPECT_EQ(ex.run_input(script, false), 0);
	EXPECT_EQ(state.retired_alias_bodies(), 0u);
}

TEST_F(ExecutorTest, AnAliasNoParseWasHandedIsRewrittenNotRetired) {
	state.set_alias("a", "echo one");
	state.set_alias("a", "echo two");
	EXPECT_TRUE(state.unset_alias("a"));
	EXPECT_EQ(state.retired_alias_bodies(), 0u);
	state.set_alias("b", "echo b");
	std::string_view value;
	ASSERT_TRUE(state.lookup_alias("b", value));
	state.clear_aliases();
	EXPECT_EQ(state.retired_alias_bodies(), 1u);
	EXPECT_EQ(value, "echo b");  // retired, so still readable until a sweep
}

TEST_F(ExecutorTest, AFunctionThatUnsetsItselfFinishesItsBody) {
	// The call holds a reference to the body, not to the table's entry: `unset
	// -f` erases the entry and the body runs on to its end.
	EXPECT_EQ(capture("f() { echo one; unset -f f; echo two; }; f; f 2>/dev/null; echo $?"),
	          "one\ntwo\n127\n");
}

TEST_F(ExecutorTest, AFunctionThatRedefinesItselfFinishesTheOldBody) {
	EXPECT_EQ(capture("f() { f() { echo new; }; echo old; }; f; f"), "old\nnew\n");
}

TEST_F(ExecutorTest, AFunctionBodySurvivesTheTableGrowingUnderIt) {
	// Two hundred definitions while f runs: the index rehashes and new chunks of
	// slots are taken, and neither moves f's entry or the body the call holds.
	EXPECT_EQ(capture("f() { i=0; while [ $i -lt 200 ]; do eval \"g$i() { echo g$i; }\"; "
	                  "i=$((i+1)); done; echo still-f; }; f; g0; g199; f >/dev/null; echo done"),
	          "still-f\ng0\ng199\ndone\n");
}

// --- zsh's grammar and precommand modifiers (A01grammar) ---------------------

TEST_F(ExecutorTest, AlwaysRunsAfterTheTryListAndKeepsItsStatus) {
	grammar_from_state = true;
	EXPECT_EQ(capture("{ echo try; false } always { echo always }; echo $?"),
	          "try\nalways\n1\n");
	EXPECT_EQ(capture("for i in 1 2; do { break } always { echo $i }; done; echo after"),
	          "1\nafter\n");
	EXPECT_EQ(capture("{ : } always { echo $TRY_BLOCK_ERROR }; echo $TRY_BLOCK_ERROR"),
	          "0\n-1\n");
}

TEST_F(ExecutorTest, AlwaysCanForgetTheTryListsError) {
	grammar_from_state = true;
	// An error abort in the try list: TRY_BLOCK_ERROR is 1 in the always list,
	// and setting it to 0 there lets the shell go on.
	EXPECT_EQ(capture("readonly r=1; { r=2 } always { TRY_BLOCK_ERROR=0 } 2>/dev/null; "
	                  "echo went on"),
	          "went on\n");
}

TEST_F(ExecutorTest, ForWithSeveralNamesAndCaseTestingOn) {
	grammar_from_state = true;
	EXPECT_EQ(capture("for k v in a 1 b; do echo \"$k=$v\"; done"), "a=1\nb=\n");
	EXPECT_EQ(capture("case abc in a*) echo a ;| *c) echo c ;; *) echo no ;; esac"),
	          "a\nc\n");
}

TEST_F(ExecutorTest, ZshPrecommandModifiers) {
	grammar_from_state = true;
	EXPECT_EQ(capture("noglob echo /bin/s*"), "/bin/s*\n");
	const lesh::testing::working_directory_guard back;
	EXPECT_EQ(capture("cd() { echo F; }; builtin cd / && pwd; unfunction cd"), "/\n");
	EXPECT_EQ(capture("builtin nosuch 2>/dev/null; echo $?"), "1\n");
	EXPECT_EQ(capture("unfunction nosuch 2>/dev/null; echo $?"), "1\n");
	EXPECT_EQ(capture("(exec -a NAME /bin/sh -c 'echo $0')"), "NAME\n");
	EXPECT_EQ(capture("true; - /bin/sh -c 'echo $0'"), "-/bin/sh\n");
	// The sh preset has none of them: `noglob` is a command name.
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("noglob echo x 2>/dev/null; echo $?"), "127\n");
}

// #537: a notice for a terminal that is gone (EIO) is dropped. It goes nowhere else, and
// the shell neither waits nor tries again.
TEST(WriteToTerminal, ATerminalThatIsGoneIsNotTriedAgain) {
	int keyboard = -1;
	int terminal = -1;
	ASSERT_EQ(::openpty(&keyboard, &terminal, nullptr, nullptr, nullptr), 0);
	::close(keyboard);
	shell_state state;
	state.set_tty_fd(terminal);
	::testing::internal::CaptureStderr();
	write_to_terminal(state, "lesh: suspended  sleep 9\n");
	const int failed = errno;
	EXPECT_EQ(::testing::internal::GetCapturedStderr(), "");
	EXPECT_EQ(failed, EIO);
	state.set_tty_fd(-1);
	::close(terminal);
}
