// The last command of `lesh -c` replaces the shell (#420), as in dash, bash
// and zsh, instead of being spawned and waited for.
//
// Both fixtures run the real binary, since a unit test's executor runs in the
// test process. `LastInPlace` pins WHICH shapes exec, by comparing the shell's
// `$$` with the pid of the command it ran last. `LastInPlaceEquivalence` runs
// each text twice - once as it is, once under `LESH_LAST=wait`, the bisect
// switch that puts the last command back on a spawn and a wait - and asserts
// the same output, diagnostics and status, plus the value both must have.

#include "interactive_signal_guard.h"
#include "session_run.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <csignal>
#include <cstdio>
#include <string>
#include <sys/wait.h>

namespace {

struct outcome {
	std::string out;
	int status = -1;
};

// What a `-c` text ending in kProbe prints: the shell's pid, then the probe's.
constexpr const char* kProbe = "/bin/sh -c 'echo $$'";

class LastInPlaceBase : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	lesh::testing::saved_disposition _int{SIGINT}, _quit{SIGQUIT}, _term{SIGTERM},
		_pipe{SIGPIPE}, _usr1{SIGUSR1};
	void SetUp() override {
		for (const int signo : {SIGINT, SIGQUIT, SIGTERM, SIGPIPE, SIGUSR1})
			(void)std::signal(signo, SIG_DFL);
	}

	// `lesh OPTIONS -c TEXT` in the scratch directory, stdout and stderr
	// together, stdin /dev/null; `wait` sets LESH_LAST=wait.
	outcome run_in(const std::string& text, bool wait, const std::string& options) const {
		std::string quoted;
		for (const char c : text) {
			if (c == '\'')
				quoted += "'\\''";
			else
				quoted += c;
		}
		// `exec`: a dash that waits for it says `Terminated` in the output itself.
		const std::string command = "cd '" + scratch.dir() + "' && exec env " +
		                            (wait ? "LESH_LAST=wait " : "") + "'" LESH_BINARY "' " +
		                            options + " -c '" + quoted + "' 2>&1 </dev/null";
		outcome result;
		lesh::testing::session_output ran = lesh::testing::run_in_session(command);
		result.out = std::move(ran.out);
		result.status = ran.status;
		return result;
	}
};

class LastInPlace : public LastInPlaceBase {
protected:
	// "replaced" when the probe ran AS the shell, "kept" when the shell was its
	// parent, from `echo $$; TEXT` where TEXT ends in kProbe.
	std::string verdict(const std::string& text, const std::string& options = "",
	                    bool wait = false) const {
		const outcome r = run_in("echo $$; " + text, wait, options);
		const size_t first = r.out.find('\n');
		if (first == std::string::npos)
			return "no output: " + r.out;
		const size_t second = r.out.find('\n', first + 1);
		const std::string shell = r.out.substr(0, first);
		const std::string probe = r.out.substr(first + 1, second - first - 1);
		return shell == probe ? "replaced" : "kept";
	}

	// The same verdict in every preset, and "kept" under the switch.
	void expect(const std::string& text, const std::string& want) const {
		for (const char* preset : {"", "--emulate sh", "--emulate bash"})
			EXPECT_EQ(verdict(text, preset), want) << text << " [" << preset << "]";
		EXPECT_EQ(verdict(text, "", true), "kept") << text << " under LESH_LAST=wait";
	}
};

class LastInPlaceEquivalence : public LastInPlaceBase {
protected:
	// Both ways, asserted equal, and the in-place answer returned.
	outcome run(const std::string& text, const std::string& options = "") const {
		const outcome waited = run_in(text, true, options);
		const outcome replaced = run_in(text, false, options);
		EXPECT_EQ(waited.out, replaced.out) << text;
		EXPECT_EQ(waited.status, replaced.status) << text;
		return replaced;
	}
};

} // namespace

TEST_F(LastInPlace, TheLastCommandReplacesTheShell) {
	const std::string p = kProbe;
	expect(p, "replaced");
	expect(":; " + p, "replaced");
	expect(p + ";", "replaced");
	expect(p + " # a comment\n\n# and another\n", "replaced");
	expect("x=1 " + p, "replaced");
	expect("command " + p, "replaced");
	expect(p + " 2>/dev/null", "replaced");
	expect("set -e; " + p, "replaced");
	expect("exec 2>/dev/null; set -x; " + p, "replaced");
}

TEST_F(LastInPlace, TheTailOfAListAndOfACompoundCommand) {
	// #306's walk: the right operand of `&&`/`||`, a brace group (its
	// redirections applied in the shell first), the branch an `if` or a `case`
	// takes, and a `( )`, whose body then runs in the shell. zsh execs in every
	// one of these; dash in all but a redirected brace group, bash in none.
	const std::string p = kProbe;
	expect("true && " + p, "replaced");
	expect("false || " + p, "replaced");
	expect("{ :; " + p + "; }", "replaced");
	expect("{ " + p + "; } 2>/dev/null", "replaced");
	expect("if true; then " + p + "; fi", "replaced");
	expect("if false; then :; else " + p + "; fi", "replaced");
	expect("case x in y) :;; x) " + p + ";; esac", "replaced");
	expect("( :; " + p + " )", "replaced");
	expect(":\n" + p + "\n", "replaced");
}

TEST_F(LastInPlace, IgnoresAndBackgroundJobsDoNotKeepTheShell) {
	// SIG_IGN crosses exec, and a background job is not waited for at exit.
	const std::string p = kProbe;
	expect("trap '' INT; " + p, "replaced");
	expect("trap 'echo x' USR1; trap - USR1; " + p, "replaced");
	expect("/bin/sleep 0 & " + p, "replaced");
}

TEST_F(LastInPlace, WhatStillHasToRunKeepsTheShell) {
	const std::string p = kProbe;
	// A trap is the shell's to run: EXIT after the command, any other one when
	// its signal arrives.
	expect("trap 'echo bye' EXIT; " + p, "kept");
	expect("trap 'echo x' USR1; " + p, "kept");
	expect("trap 'echo x' ZERR; " + p, "kept");
	// zsh's zshexit hook (zsh execs past it, and it never runs).
	expect("zshexit() { :; }; " + p, "kept");
	// Work after the command, or a construct that is not the input's.
	expect(p + " && true", "kept");
	expect(p + " || true", "kept");
	expect("! " + p, "kept");
	expect(p + "; :", "kept");
	expect(p + " | /bin/cat", "kept");
	expect("f() { " + p + "; }; f", "kept");
	expect("for i in 1; do " + p + "; done", "kept");
	expect("eval \"/bin/sh -c 'echo \\$\\$'\"", "kept");
}

TEST_F(LastInPlace, AnInteractiveShellStays) {
	EXPECT_EQ(verdict(kProbe, "-i"), "kept");
}

TEST_F(LastInPlaceEquivalence, StatusAndDiagnostics) {
	EXPECT_EQ(run("/usr/bin/false").status, 1);
	EXPECT_EQ(run("/bin/sh -c 'exit 7'").status, 7);
	EXPECT_EQ(run("/bin/sh -c 'kill -TERM $$'").status, 143);
	EXPECT_EQ(run("/bin/sh -c 'kill -KILL $$'").status, 137);
	const outcome missing = run("no_such_command_420");
	EXPECT_EQ(missing.status, 127);
	EXPECT_NE(missing.out.find("command not found: no_such_command_420"), std::string::npos);
	EXPECT_EQ(run("./").status, 126);
	EXPECT_EQ(run("/bin/echo hi >/no/such/dir/f").status, 1);
	EXPECT_EQ(run("set -u; /bin/echo $nope_420").status, 1);
	EXPECT_EQ(run("no_such_command_420", "--emulate sh").status, 127);
	EXPECT_EQ(run("no_such_command_420", "--emulate bash").status, 127);
}

TEST_F(LastInPlaceEquivalence, WhatTheCommandInherits) {
	EXPECT_EQ(run("x=1; export y=2; z=3 /bin/sh -c 'echo \"[$x] $y $z\"'").out, "[] 2 3\n");
	EXPECT_EQ(run("cd /; umask 027; /bin/sh -c 'pwd; umask'").out, "/\n0027\n");
	EXPECT_EQ(run("trap '' TERM; /bin/sh -c 'kill -TERM $$; echo survived'").out, "survived\n");
	EXPECT_EQ(run("exec 3>f; /bin/sh -c 'echo three >&3'; :; /bin/cat f").out, "three\n");
	EXPECT_EQ(run("exec 3>g; /bin/sh -c 'echo three >&3'").status, 0);
	EXPECT_EQ(run("{ /bin/sh -c 'echo out; echo err >&2'; } 2>/dev/null").out, "out\n");
	EXPECT_EQ(run("/bin/echo a >h; /bin/cat <h").out, "a\n");
	EXPECT_EQ(run("printf 'b\\n' | read v; /bin/echo \"$v\"").out, "b\n");
	EXPECT_EQ(run("if true; then /bin/echo $(/bin/echo sub); fi").out, "sub\n");
}

TEST_F(LastInPlaceEquivalence, TheShellsOwnDescriptorsDoNotReachTheCommand) {
	// A redirected brace group saves the fds it moves; those copies are the
	// shell's and must not cross the exec.
	EXPECT_EQ(run("{ /bin/ls /dev/fd; } 2>/dev/null 3>/dev/null").out,
	          run("/bin/ls /dev/fd 2>/dev/null 3>/dev/null").out);
}

// A CLAIMED `( )` RUNS ITS BODY IN THE SHELL, and its EXIT trap is still the
// subshell's: it runs at the end of the body, inside the redirections around
// the `( )`, and not when the process ends after they were restored
// (trap-p.tst:172). A brace group's trap is the shell's, run outside them.
TEST_F(LastInPlaceEquivalence, ASubshellsExitTrapRunsInsideItsRedirections) {
	for (const char* preset : {"", "--emulate sh", "--emulate bash"}) {
		const auto expect = [&](const char* text, const char* out, int status) {
			const outcome r = run(text, preset);
			EXPECT_EQ(r.out, out) << text << " [" << preset << "]";
			EXPECT_EQ(r.status, status) << text << " [" << preset << "]";
		};
		expect("(trap \"echo foo\" EXIT) >/dev/null", "", 0);
		expect("(trap \"echo foo; exit 5\" EXIT) >/dev/null", "", 5);
		expect("(trap \"echo foo\" EXIT; exit 3) >/dev/null", "", 3);
		expect("(trap \"echo foo\" EXIT; /bin/sh -c 'exit 4') >/dev/null", "", 4);
		expect("(trap 'echo $?' EXIT; false) 2>/dev/null", "1\n", 1);
		expect("( ( trap \"echo foo\" EXIT ) ) 2>&1 >/dev/null", "", 0);
		expect("( ( trap \"echo foo\" EXIT ) >/dev/null )", "", 0);
		expect("if true; then (trap \"echo foo\" EXIT); fi >/dev/null", "", 0);
		expect("case x in x) (trap \"echo foo\" EXIT);; esac >/dev/null", "", 0);
		expect("true && (trap \"echo foo\" EXIT) >/dev/null", "", 0);
		expect("{ (trap \"echo foo\" EXIT) >/dev/null; } & wait", "", 0);
		expect("{ trap \"echo foo\" EXIT; } >/dev/null", "foo\n", 0);
		expect("if true; then trap \"echo foo\" EXIT; fi >/dev/null", "foo\n", 0);
	}
}

// #347: the shell's process that becomes a command is a level less, in a `( )`
// or not; a fork is not. As zsh -f 5.9 and bash 5.3 count.
TEST_F(LastInPlace, TheShellLevelGoesDownWithTheShell) {
	const auto level = [&](const std::string& text, const char* preset) {
		// Exported, for the test may have been started without one.
		return run_in("export SHLVL=5; " + text, false, preset).out;
	};
	const std::string env = "/usr/bin/printenv SHLVL";
	for (const char* preset : {"", "--emulate bash"}) {
		EXPECT_EQ(level(env, preset), "4\n") << preset;
		EXPECT_EQ(level("exec " + env, preset), "4\n") << preset;
		EXPECT_EQ(level(env + "; :", preset), "5\n") << preset;
		EXPECT_EQ(level("(" + env + "); :", preset), "5\n") << preset;
		EXPECT_EQ(level(env + " | cat", preset), "5\n") << preset;
	}
	EXPECT_EQ(level("(" + env + ")", ""), "4\n");
	EXPECT_EQ(level("( (" + env + ") )", ""), "4\n");
	EXPECT_EQ(level(env, "--emulate sh"), "5\n");
	const std::string lesh = LESH_BINARY;
	EXPECT_EQ(level(lesh + " --emulate bash -c 'echo $SHLVL'; :", ""), "6\n");
	EXPECT_EQ(level(lesh + " --emulate sh -c 'echo $SHLVL'; :", ""), "5\n");
}
