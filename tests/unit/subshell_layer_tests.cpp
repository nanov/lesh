// #331 phase 3: a `$( )` whose body is shell code and the builtins the layer
// can undo runs in a layer of the shell's own process, not in a fork.
//
// Three kinds of test. `SubshellLayerLane` runs in this process and pins WHICH
// bodies take the layer, by the executor's own count, and that the state is
// as it was after them. `SubshellLayerEquivalence` runs the real binary twice
// per script - once as it is, once under `LESH_SUBSHELL=fork` - and asserts
// the same output, the same diagnostics and the same status, plus the value
// both must have. `SubshellLayerInterrupt` sends a keyboard-style SIGINT to
// the whole process group of a script whose `$( )` never ends, in both lanes.

#include "runtime/executor.h"

#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "interactive_signal_guard.h"
#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

class SubshellLayerLane : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;
	lesh::testing::working_directory_guard cwd;

	// Runs `src` and answers how many `$( )` bodies ran in a layer.
	uint64_t layered(std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source, &state);
		last_status = ex.run(parsed);
		return ex.captured_in_layer();
	}

	std::string value_of(std::string_view name) const {
		std::string_view v;
		return state.lookup(name, v) ? std::string{v} : std::string{"<unset>"};
	}

	int last_status = 0;
};

} // namespace

TEST_F(SubshellLayerLane, ShellCodeRunsInTheLayer) {
	EXPECT_EQ(layered("a=1; x=$(if [ -n \"$a\" ]; then echo a; else echo b; fi)"), 1u);
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(layered("x=$(for i in 1 2 3; do printf %s $i; done)"), 1u);
	EXPECT_EQ(value_of("x"), "123");
	EXPECT_EQ(value_of("i"), "<unset>");
	EXPECT_EQ(layered("x=$(b=1; echo $((b+1)))"), 1u);
	EXPECT_EQ(value_of("x"), "2");
	EXPECT_EQ(value_of("b"), "<unset>");
	EXPECT_EQ(layered("x=$(read p q <<< 'one two'; echo \"$q$p\")"), 1u);
	EXPECT_EQ(value_of("x"), "twoone");
	EXPECT_EQ(layered("x=$(trap 'echo T' EXIT; echo body)"), 1u);
	EXPECT_EQ(value_of("x"), "body\nT");
	EXPECT_EQ(layered("x=$(set -- a b c; shift; echo \"$# $*\")"), 1u);
	EXPECT_EQ(value_of("x"), "2 b c");
}

TEST_F(SubshellLayerLane, TheWorkingDirectoryComesBack) {
	const std::string before = shell_state::physical_working_directory().c_str();
	EXPECT_EQ(layered("x=$(cd / && pwd)"), 1u);
	EXPECT_EQ(value_of("x"), "/");
	EXPECT_EQ(std::string{shell_state::physical_working_directory().c_str()}, before);
}

TEST_F(SubshellLayerLane, NestedSubshellsAndSubstitutionsAreLayersToo) {
	// The outer body, and the inner `$( )` it runs; the `( )` is a layer of
	// its own and counts nowhere.
	EXPECT_EQ(layered("x=$( (echo n; exit 2); echo st=$?; y=$(echo in; :); echo $y )"), 2u);
	EXPECT_EQ(value_of("x"), "n\nst=2\nin");
	EXPECT_EQ(value_of("y"), "<unset>");
}

TEST_F(SubshellLayerLane, RedirectingStandardOutputTakesTheSinkAside) {
	const std::string file = scratch.file("f");
	EXPECT_EQ(layered("x=$({ echo inner; } >" + file + "; echo out; echo gone >/dev/null)"), 1u);
	EXPECT_EQ(value_of("x"), "out");
	std::ifstream in{file};
	std::string line;
	std::getline(in, line);
	EXPECT_EQ(line, "inner");
}

TEST_F(SubshellLayerLane, StatusAndUnwindsStopAtTheBoundary) {
	EXPECT_EQ(layered("x=$(echo a; exit 3; echo b)"), 1u);
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(last_status, 3);
	EXPECT_EQ(layered("x=$(set -e; false; echo no)"), 1u);
	EXPECT_EQ(value_of("x"), "");
	EXPECT_EQ(last_status, 1);
	EXPECT_FALSE(state.opts().exit_on_error);
	EXPECT_EQ(layered("for i in 1 2; do x=$(echo a; break; echo b); done; echo $i >/dev/null"), 2u);
	EXPECT_EQ(value_of("i"), "2");
}

TEST_F(SubshellLayerLane, WhatTheLayerCannotTakeKeepsItsLane) {
	// An external, a function, `eval`, `.`, a pipeline, a job, a process
	// substitution: the fork (or the spawn lanes, which count elsewhere).
	EXPECT_EQ(layered("x=$(/bin/echo a; :)"), 0u);
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(layered("f() { echo fn; }; x=$(f; :)"), 0u);
	EXPECT_EQ(value_of("x"), "fn");
	EXPECT_EQ(layered("x=$(echo b; eval echo c)"), 0u);
	EXPECT_EQ(layered("x=$(. /dev/null; echo d)"), 0u);
	EXPECT_EQ(layered("x=$(echo a | read y; echo e)"), 0u);
	EXPECT_EQ(layered("x=$(: & echo f)"), 0u);
	EXPECT_EQ(layered("x=$(echo <(:) >/dev/null; echo g)"), 0u);
	// The caller's stdin, which a fork shared and a layer would read ahead of.
	EXPECT_EQ(layered("x=$(read y </dev/null; echo h)"), 0u);
	// A nested `$( )` that does not fit makes the outer one not fit.
	EXPECT_EQ(layered("x=$(y=$(/bin/echo i); echo $y)"), 0u);
	EXPECT_EQ(value_of("x"), "i");
	// Backquotes, whose body the parse does not record as a tree.
	EXPECT_EQ(layered("x=$(echo `echo j`)"), 0u);
}

TEST_F(SubshellLayerLane, BuiltinsWithEffectsOutsideTheLayerKeepTheirLane) {
	EXPECT_EQ(layered("x=$(trap 'echo t' USR1; echo a)"), 0u);   // a real signal
	EXPECT_EQ(layered("x=$(trap; echo b)"), 0u);                  // lists on stdout
	EXPECT_EQ(layered("x=$(set; echo c)"), 0u);                   // lists on stdout
	EXPECT_EQ(layered("x=$(set -x; echo d) 2>/dev/null"), 0u);    // traces through PS4
	EXPECT_EQ(layered("x=$(print -s hist; echo e)"), 0u);         // the history
	EXPECT_EQ(layered("x=$(ulimit -n; echo f)"), 0u);             // rlimits
	EXPECT_EQ(layered("x=$(exec 3>/dev/null; echo g)"), 0u);      // exec
	EXPECT_EQ(layered("x=$(alias q=echo; echo h)"), 0u);          // aliases
	EXPECT_EQ(layered("x=$(export -p; echo i)"), 0u);             // lists on stdout
	// Questions about fd 1, which in a fork was the capture pipe.
	EXPECT_EQ(layered("x=$([ -t 1 ] && echo tty || echo pipe)"), 0u);
	EXPECT_EQ(value_of("x"), "pipe");
	EXPECT_EQ(layered("x=$(echo k >/dev/stdout)"), 0u);
	EXPECT_EQ(value_of("x"), "k");
	EXPECT_EQ(layered("x=$(echo l 2>&1)"), 0u);
	// zsh's ways of running code out of a word.
	EXPECT_EQ(layered("v='$(echo m)'; x=$(echo ${(e)v})"), 0u);
	EXPECT_EQ(value_of("x"), "m");
}

TEST_F(SubshellLayerLane, TheSwitchTurnsTheLaneOff) {
	state.set_subshells_in_layer(false);
	EXPECT_EQ(layered("x=$(if true; then echo a; fi)"), 0u);
	EXPECT_EQ(value_of("x"), "a");
}

TEST_F(SubshellLayerLane, AZerrTrapKeepsTheFork) {
	// The trap runs in the subshell, and its action could run anything.
	EXPECT_EQ(layered("trap 'echo z' ZERR; x=$(false; echo a)"), 0u);
	EXPECT_EQ(value_of("x"), "z\na");
}

namespace {

struct outcome {
	std::string out;
	int status = -1;
	bool operator==(const outcome&) const = default;
};

class SubshellLayerEquivalence : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	lesh::testing::saved_disposition _int{SIGINT}, _quit{SIGQUIT}, _term{SIGTERM},
		_pipe{SIGPIPE};
	void SetUp() override {
		for (const int signo : {SIGINT, SIGQUIT, SIGTERM, SIGPIPE})
			(void)std::signal(signo, SIG_DFL);
	}

	outcome run_in(const std::string& script, bool fork_lane, const std::string& options) const {
		const std::string path = scratch.file("script.sh");
		std::ofstream{path} << script;
		const std::string command = "cd '" + scratch.dir() + "' && " +
		                            (fork_lane ? "LESH_SUBSHELL=fork " : "") + "'" LESH_BINARY
		                            "' " + options + " script.sh 2>&1 </dev/null";
		outcome result;
		std::FILE* pipe = ::popen(command.c_str(), "r");
		if (pipe == nullptr)
			return result;
		char chunk[4096];
		std::size_t got = 0;
		while ((got = std::fread(chunk, 1, sizeof(chunk), pipe)) > 0)
			result.out.append(chunk, got);
		const int raw = ::pclose(pipe);
		result.status = WIFEXITED(raw) ? WEXITSTATUS(raw) : 128 + WTERMSIG(raw);
		return result;
	}

	// Both lanes, under every preset, asserted equal; the layer's answer under
	// the lesh preset returned.
	outcome run(const std::string& script) const {
		outcome mine;
		for (const char* options : {"", "--emulate sh", "--emulate bash"}) {
			const outcome forked = run_in(script, true, options);
			const outcome layered = run_in(script, false, options);
			EXPECT_EQ(forked.out, layered.out) << "[" << options << "] " << script;
			EXPECT_EQ(forked.status, layered.status) << "[" << options << "] " << script;
			if (*options == '\0')
				mine = layered;
		}
		return mine;
	}
};

} // namespace

TEST_F(SubshellLayerEquivalence, ConstructsAndBuiltins) {
	EXPECT_EQ(run("a=1; x=$(if [ -n \"$a\" ]; then echo a; else echo b; fi); echo \"$x\"\n"
	              "x=$(for i in 1 2 3; do printf %s $i; done); echo \"$x [$i]\"\n"
	              "x=$(b=1; echo $((b+1))); echo \"$x [$b]\"\n"
	              "x=$(case a in a) echo A;; *) echo B;; esac); echo $x\n"
	              "x=$(i=0; while [ $i -lt 3 ]; do i=$((i+1)); done; echo $i); echo $x\n"
	              "x=$(set -- a b c; shift; echo \"$# $*\"); echo \"$x $#\"\n"
	              "x=$(! true; echo $?); echo $x\n")
	              .out,
	          "a\n123 []\n2 []\nA\n3\n2 b c 0\n1\n");
}

TEST_F(SubshellLayerEquivalence, StateComesBack) {
	EXPECT_EQ(run("T=$PWD; a=1; set -- p q r\n"
	              "x=$(a=2; cd /; set -- s t; shift; readonly ro=1; export EX=x;"
	              " echo \"$a $PWD $1 $#\")\n"
	              "echo \"$x\"; echo \"$a $# $1 ${ro-unset} ${EX-unset}\"\n"
	              "[ \"$PWD\" = \"$T\" ] && echo home\n")
	              .out,
	          "2 / t 1\n1 3 p unset unset\nhome\n");
}

TEST_F(SubshellLayerEquivalence, StatusExitAndErrexit) {
	EXPECT_EQ(run("x=$(echo a; exit 3; echo b); echo \"[$x] $?\"\n"
	              "x=$(exit 300); echo $?\n"
	              "x=$(set -e; false; echo no); echo \"[$x] $?\"\n"
	              "for i in 1 2; do x=$(echo a; break; echo b); echo \"[$x]\"; done\n"
	              "x=$(trap 'echo T; exit 7' EXIT; echo body); echo \"$x\" $?\n"
	              "set -e; x=$(false); echo not-reached\n")
	              .status,
	          1);
}

TEST_F(SubshellLayerEquivalence, ExpansionErrorsAreTheBodysOwn) {
	(void)run("x=$(echo ${u?boom}; echo after); echo \"[$x] $?\"\n"
	          "x=$(set -u; echo $nope; echo after); echo \"[$x] $?\"\n"
	          "readonly r=1; x=$(r=2; echo after); echo \"[$x] $?\"\n"
	          ": $(list=(foo bar) 2>/dev/null); echo ok\n");
}

TEST_F(SubshellLayerEquivalence, OutputRedirectionsInsideTheBody) {
	EXPECT_EQ(run("x=$(echo err >&2; echo out); echo \"[$x]\"\n"
	              "x=$({ echo inner; y=$(echo nested); echo \"$y\"; } >f; echo out); echo \"[$x]\"; cat f\n"
	              "x=$(echo a; (echo b >&2); echo c); echo \"[$x]\"\n"
	              "x=$(echo hidden >/dev/null; echo shown); echo \"[$x]\"\n")
	              .out,
	          "err\n[out]\n[out]\ninner\nnested\nb\n[a\nc]\n[shown]\n");
}

TEST_F(SubshellLayerEquivalence, LargeOutputDoesNotBlock) {
	EXPECT_EQ(run("x=$(i=0; while [ $i -lt 20000 ]; do echo line$i; i=$((i+1)); done); echo ${#x}\n")
	              .out,
	          "188889\n");
}

TEST_F(SubshellLayerEquivalence, HereDocumentsFeedRead) {
	EXPECT_EQ(run("v=world\nx=$(while read l; do echo \"<$l>\"; done <<EOF\none\n$v\nEOF\n); echo \"$x\"\n")
	              .out,
	          "<one>\n<world>\n");
}

TEST_F(SubshellLayerEquivalence, TrapsInsideAndOutside) {
	EXPECT_EQ(run("trap 'echo parent-exit' EXIT\n"
	              "x=$(trap 'echo T' EXIT; echo body); echo \"$x\"\n"
	              "x=$(echo plain); echo \"$x\"\n")
	              .out,
	          "body\nT\nplain\nparent-exit\n");
}

namespace {

class SubshellLayerInterrupt : public SubshellLayerEquivalence {
protected:
	// `script` in a process group of its own; once it prints `ready`, SIGINT to
	// the whole group, as the terminal sends it for Ctrl-C.
	outcome interrupted(const std::string& script, bool fork_lane) const {
		const std::string path = scratch.file("script.sh");
		std::ofstream{path} << script;
		int pipe_fds[2];
		if (::pipe(pipe_fds) != 0)
			return {};
		const pid_t pid = ::fork();
		if (pid == 0) {
			::setpgid(0, 0);
			::dup2(pipe_fds[1], STDOUT_FILENO);
			::dup2(pipe_fds[1], STDERR_FILENO);
			::close(pipe_fds[0]);
			::close(pipe_fds[1]);
			const int null_fd = ::open("/dev/null", O_RDONLY);
			::dup2(null_fd, STDIN_FILENO);
			if (::chdir(scratch.dir().c_str()) != 0)
				::_exit(126);
			if (fork_lane)
				::setenv("LESH_SUBSHELL", "fork", 1);
			else
				::unsetenv("LESH_SUBSHELL");
			::execl(LESH_BINARY, LESH_BINARY, "script.sh", static_cast<char*>(nullptr));
			::_exit(127);
		}
		::setpgid(pid, pid);
		::close(pipe_fds[1]);
		outcome result;
		char chunk[256];
		bool sent = false;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
		for (;;) {
			const ssize_t got = ::read(pipe_fds[0], chunk, sizeof(chunk));
			if (got <= 0)
				break;
			result.out.append(chunk, static_cast<size_t>(got));
			if (!sent && result.out.find("ready\n") != std::string::npos) {
				std::this_thread::sleep_for(std::chrono::milliseconds{200});
				::kill(-pid, SIGINT);
				sent = true;
			}
			if (std::chrono::steady_clock::now() > deadline) {
				::kill(-pid, SIGKILL);
				break;
			}
		}
		::close(pipe_fds[0]);
		int raw = 0;
		while (::waitpid(pid, &raw, 0) == -1 && errno == EINTR) {
		}
		result.status = WIFEXITED(raw) ? WEXITSTATUS(raw) : 128 + WTERMSIG(raw);
		return result;
	}

	outcome both(const std::string& script) const {
		const outcome forked = interrupted(script, true);
		const outcome layered = interrupted(script, false);
		EXPECT_EQ(forked, layered) << script;
		return layered;
	}
};

} // namespace

TEST_F(SubshellLayerInterrupt, WithAnIntTrapTheTrapRunsAndTheScriptGoesOn) {
	const outcome got = both("trap 'echo caught' INT\necho ready\n"
	                         "x=$(while :; do :; done); echo \"after $?\"\n");
	EXPECT_EQ(got.out, "ready\ncaught\nafter 130\n");
	EXPECT_EQ(got.status, 0);
}

TEST_F(SubshellLayerInterrupt, NestedBodiesAllEnd) {
	const outcome got = both("trap 'echo caught' INT\necho ready\n"
	                         "x=$(y=$(while :; do :; done); echo inner-after); echo \"after $? [$x]\"\n");
	EXPECT_EQ(got.out, "ready\ncaught\nafter 130 []\n");
}

TEST_F(SubshellLayerInterrupt, WithoutATrapTheScriptDies) {
	const outcome got = both("echo ready\nx=$(while :; do :; done); echo after\n");
	EXPECT_EQ(got.out, "ready\n");
	EXPECT_EQ(got.status, 128 + SIGINT);
}
