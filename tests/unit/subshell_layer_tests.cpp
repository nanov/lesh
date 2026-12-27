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

#include "leshnici/leshnici.h"
#include "runtime/abi.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "interactive_signal_guard.h"
#include "pipeline_status_script.h"
#include "session_run.h"
#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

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
		forked = ex.forked_out_of_layer();
		spawned = ex.spawned_in_layer();
		parentheses = ex.subshells_layered();
		return ex.captured_in_layer();
	}

	// Runs `src` and answers how many `( )` ran in a layer (#331 phase 6).
	uint64_t layered_parentheses(std::string_view src) {
		(void)layered(src);
		return parentheses;
	}

	std::string value_of(std::string_view name) const {
		std::string_view v;
		return state.lookup(name, v) ? std::string{v} : std::string{"<unset>"};
	}

	int last_status = 0;
	// How many of the last run's layered bodies forked partway (#331 phase 4).
	uint64_t forked = 0;
	// And how many commands and pipelines they spawned (phase 5).
	uint64_t spawned = 0;
	// How many `( )` the last run ran in a layer (phase 6).
	uint64_t parentheses = 0;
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

TEST_F(SubshellLayerLane, FunctionsEvalAndDotRunInTheLayer) {
	// #331 phase 4: what phase 3 sent to the fork, with nothing to fork for.
	EXPECT_EQ(layered("f() { echo fn; }; x=$(f; :)"), 1u);
	EXPECT_EQ(value_of("x"), "fn");
	EXPECT_EQ(layered("g() { local v=$1; r=$v; echo $r; }; x=$(g a)"), 1u);
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(value_of("r"), "<unset>");
	EXPECT_EQ(layered("a=1; x=$(echo b; eval 'echo $a; a=2')"), 1u);
	EXPECT_EQ(value_of("x"), "b\n1");
	EXPECT_EQ(value_of("a"), "1");
	const std::string dot = scratch.file("small.sh");
	std::ofstream{dot} << "echo small; v=1\n";
	EXPECT_EQ(layered("x=$(. " + dot + "; echo $v)"), 1u);
	EXPECT_EQ(value_of("x"), "small\n1");
	EXPECT_EQ(value_of("v"), "<unset>");
	EXPECT_EQ(layered("x=$(read y </dev/null; echo h)"), 1u);
	EXPECT_EQ(layered("x=$(alias q=echo; echo h)"), 1u);
	EXPECT_EQ(layered("x=$(exec 3>/dev/null; echo g)"), 1u);
	EXPECT_EQ(layered("x=$(h() { echo def; }; h)"), 1u);
	EXPECT_EQ(value_of("x"), "def");
	EXPECT_FALSE(state.has_function("h"));
	EXPECT_EQ(forked, 0u);
}

TEST_F(SubshellLayerLane, AProcessForksTheBodyWhereItIs) {
	// The body starts in the layer and forks at the first thing it cannot
	// run there; what it printed before comes first. With the spawn lane off,
	// as LESH_SPAWN=fork leaves it, an external is such a thing (#331 phase 5).
	state.set_spawns_without_fork(false);
	const auto forks = [&](std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source, &state);
		last_status = ex.run(parsed);
		EXPECT_EQ(ex.captured_in_layer(), 1u) << src;
		return ex.forked_out_of_layer();
	};
	EXPECT_EQ(forks("f() { :; }; x=$(a=1; echo pre; f; /bin/echo ext; echo post)"), 1u);
	EXPECT_EQ(value_of("x"), "pre\next\npost");
	EXPECT_EQ(value_of("a"), "<unset>");
	EXPECT_EQ(forks("x=$(echo a; echo b | cat; echo c)"), 1u);
	EXPECT_EQ(value_of("x"), "a\nb\nc");
	EXPECT_EQ(forks("x=$(echo <(:) >/dev/null; echo g)"), 1u);
	EXPECT_EQ(value_of("x"), "g");
	EXPECT_EQ(forks("x=$(echo a; exit 3; /bin/echo b)"), 0u);
	EXPECT_EQ(last_status, 3);
	EXPECT_EQ(forks("g() { echo in; /usr/bin/false; }; x=$(g; echo st=$?; exit 5)"), 1u);
	EXPECT_EQ(value_of("x"), "in\nst=1");
	EXPECT_EQ(last_status, 5);
	// A `( )` inside forks out of its own layer; the `$( )` around it goes on.
	EXPECT_EQ(forks("x=$(echo 1; (echo 2; /bin/echo 3; echo 4); echo 5)"), 1u);
	EXPECT_EQ(value_of("x"), "1\n2\n3\n4\n5");
	// A nested `$( )` that starts with a process takes the forked lane from
	// inside the layer, which goes on.
	EXPECT_EQ(forks("x=$(y=$(/bin/echo i; :); echo $y)"), 0u);
	EXPECT_EQ(value_of("x"), "i");
	// What the body redirected stays redirected in the child.
	const std::string file = scratch.file("out");
	EXPECT_EQ(forks("x=$({ echo in; /bin/echo ext; echo in2; } >" + file + "; echo out)"), 1u);
	EXPECT_EQ(value_of("x"), "out");
	std::ifstream in{file};
	std::string all{std::istreambuf_iterator<char>{in}, {}};
	EXPECT_EQ(all, "in\next\nin2\n");
	// The EXIT trap the body set is the child's when it forked, inside it or not.
	EXPECT_EQ(forks("x=$(trap 'echo T; /bin/echo X' EXIT; echo body)"), 1u);
	EXPECT_EQ(value_of("x"), "body\nT\nX");
}

TEST_F(SubshellLayerLane, ExternalsAndPipelinesSpawnFromTheLayer) {
	// #331 phase 5: the command gets a process of its own, spawned with the
	// capture on its fd 1, and the body goes on in the layer.
	const auto spawns = [&](std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source, &state);
		last_status = ex.run(parsed);
		EXPECT_GE(ex.captured_in_layer(), 1u) << src;
		EXPECT_EQ(ex.forked_out_of_layer(), 0u) << src;
		return ex.spawned_in_layer();
	};
	EXPECT_EQ(spawns("f() { :; }; x=$(a=1; echo pre; f; /bin/echo ext; echo post $a)"), 1u);
	EXPECT_EQ(value_of("x"), "pre\next\npost 1");
	EXPECT_EQ(value_of("a"), "<unset>");
	// The layer's directory, and its environment.
	const std::string before = shell_state::physical_working_directory().c_str();
	EXPECT_EQ(spawns("x=$(cd / && /bin/pwd)"), 1u);
	EXPECT_EQ(value_of("x"), "/");
	EXPECT_EQ(std::string{shell_state::physical_working_directory().c_str()}, before);
	EXPECT_EQ(spawns("x=$(b=1; export b; /usr/bin/env | /usr/bin/grep '^b=')"), 1u);
	EXPECT_EQ(value_of("x"), "b=1");
	EXPECT_EQ(value_of("b"), "<unset>");
	// The block built inside the layer is not the shell's afterwards.
	EXPECT_EQ(spawns("x=$(:; /usr/bin/env | /usr/bin/grep -c '^b=')"), 1u);
	EXPECT_EQ(value_of("x"), "0");
	// A body that starts with the external starts in the layer too.
	EXPECT_EQ(spawns("x=$(/bin/echo first; echo second)"), 1u);
	EXPECT_EQ(value_of("x"), "first\nsecond");
	EXPECT_EQ(spawns("x=$(for f in a/x b/y; do basename $f; done)"), 2u);
	EXPECT_EQ(value_of("x"), "x\ny");
	EXPECT_EQ(spawns("x=$(echo a; echo b | tr b B; echo c)"), 1u);
	EXPECT_EQ(value_of("x"), "a\nB\nc");
	// Status, errexit, a command not found, and fd 1 as the capture.
	EXPECT_EQ(spawns("x=$(/usr/bin/false; echo st=$?)"), 1u);
	EXPECT_EQ(value_of("x"), "st=1");
	EXPECT_EQ(spawns("x=$(set -e; /usr/bin/false; echo no)"), 1u);
	EXPECT_EQ(value_of("x"), "");
	EXPECT_EQ(last_status, 1);
	EXPECT_EQ(spawns("x=$(nosuch_command_331 2>/dev/null; echo st=$?)"), 1u);
	EXPECT_EQ(value_of("x"), "st=127");
	EXPECT_EQ(spawns("x=$(:; /bin/sh -c 'echo e >&2' 2>&1; echo z)"), 1u);
	EXPECT_EQ(value_of("x"), "e\nz");
	// A redirection around it took the sink aside: fd 1 is the file.
	const std::string file = scratch.file("spawned");
	EXPECT_EQ(spawns("x=$(:; { /bin/echo in; } >" + file + "; /bin/echo out)"), 2u);
	EXPECT_EQ(value_of("x"), "out");
	std::ifstream in{file};
	std::string line;
	std::getline(in, line);
	EXPECT_EQ(line, "in");
}

TEST_F(SubshellLayerLane, WhatTheSpawnLaneCannotCarryForks) {
	const auto run_counting = [&](std::string_view src, uint64_t& spawned) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source, &state);
		last_status = ex.run(parsed);
		spawned = ex.spawned_in_layer();
		return ex.forked_out_of_layer();
	};
	uint64_t spawned = 0;
	// A redirection operand with an effect, and a process substitution.
	const std::string file = scratch.file("assigned");
	EXPECT_EQ(run_counting("x=$(:; /bin/echo a >${y=" + file + "}; echo b)", spawned), 1u);
	EXPECT_EQ(spawned, 0u);
	EXPECT_EQ(value_of("x"), "b");
	EXPECT_EQ(value_of("y"), "<unset>");
	EXPECT_EQ(run_counting("x=$(:; cat <(echo p))", spawned), 1u);
	EXPECT_EQ(value_of("x"), "p");
	// A job.
	EXPECT_EQ(run_counting("x=$(:; /bin/echo j & wait)", spawned), 1u);
	EXPECT_EQ(value_of("x"), "j");
	// A trap on a signal: who sent it decides whether it runs, and only a real
	// subshell always knows (#463).
	EXPECT_EQ(run_counting("trap ': ' USR2; x=$(:; /bin/echo t; echo u | tr u U)", spawned), 1u);
	EXPECT_EQ(spawned, 0u);
	EXPECT_EQ(value_of("x"), "t\nU");
	EXPECT_EQ(layered("x=$(/bin/echo s; echo v)"), 0u);   // starts with it: the forked lane
	EXPECT_EQ(value_of("x"), "s\nv");
	// Not for the last command, whose parent was the shell in every lane.
	EXPECT_EQ(run_counting("x=$(:; /bin/echo t)", spawned), 0u);
	EXPECT_EQ(spawned, 1u);
	EXPECT_EQ(run_counting("trap - USR2; trap ': ' TSTP; x=$(:; /bin/echo t; echo u | tr u U)", spawned), 1u);
	EXPECT_EQ(spawned, 0u);
	EXPECT_EQ(value_of("x"), "t\nU");
	EXPECT_EQ(layered("x=$(/bin/echo s; echo v)"), 0u);   // starts with it: the forked lane
	EXPECT_EQ(value_of("x"), "s\nv");
	EXPECT_EQ(run_counting("trap - TSTP USR2; trap ': ' EXIT; x=$(:; /bin/echo e)", spawned), 0u);
	EXPECT_EQ(spawned, 1u);
	EXPECT_EQ(run_counting("trap - EXIT", spawned), 0u);
	// LESH_SPAWN=fork: phase 4's lazy fork, and a body that starts with an
	// external keeps the forked lane.
	state.set_spawns_without_fork(false);
	EXPECT_EQ(run_counting("x=$(:; /bin/echo e; echo f)", spawned), 1u);
	EXPECT_EQ(spawned, 0u);
	EXPECT_EQ(value_of("x"), "e\nf");
	EXPECT_EQ(layered("x=$(/bin/echo e; echo f)"), 0u);
	EXPECT_EQ(value_of("x"), "e\nf");
}

TEST_F(SubshellLayerLane, TheInteractiveDefaultsSpawnUnderTheWindow) {
	// #434: the interactive defaults no longer keep the lazy fork; the window
	// swaps QUIT and TERM off their SIG_IGN for the command and puts it back.
	// A state of its own, made after the guard: the fixture's read whatever
	// dispositions an earlier suite left as "inherited" (#37).
	const lesh::testing::interactive_disposition_guard guard;
	shell_state own;
	own.set_interactive(true);
	for (const int signo : {SIGQUIT, SIGTERM}) {
		struct sigaction now{};
		sigaction(signo, nullptr, &now);
		ASSERT_EQ(now.sa_handler, SIG_IGN) << "before " << signo;
	}
	tree_walking_executor ex{pool, own};
	const std::string source = "x=$(:; /bin/echo t; echo u | tr u U); y=$(/bin/echo s; echo v)";
	const auto parsed = parse(pool, source, &own);
	(void)ex.run(parsed);
	EXPECT_EQ(ex.forked_out_of_layer(), 0u);
	EXPECT_EQ(ex.spawned_in_layer(), 3u);
	std::string_view v;
	EXPECT_TRUE(own.lookup("x", v) && v == "t\nU");
	EXPECT_TRUE(own.lookup("y", v) && v == "s\nv");
	for (const int signo : {SIGQUIT, SIGTERM}) {
		struct sigaction now{};
		sigaction(signo, nullptr, &now);
		EXPECT_EQ(now.sa_handler, SIG_IGN) << signo;
	}
	own.set_interactive(false);
}

TEST_F(SubshellLayerLane, AutocdAndTheNotFoundHandlerRunInTheLayer) {
	// #437: neither keeps the lazy fork any more. A name the search finds is
	// spawned, a directory to an interactive autocd is the layer's `cd` (put
	// back at the boundary), and zsh's handler runs in a layer of its own.
	const lesh::testing::interactive_disposition_guard guard;
	shell_state own;
	own.set_interactive(true);
	const std::string bin = scratch.file("bin");
	ASSERT_EQ(::mkdir(bin.c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(scratch.file("somedir").c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(scratch.file("tool437").c_str(), 0755), 0);
	{
		std::ofstream{bin + "/tool437"} << "#!/bin/sh\necho tool\n";
	}
	ASSERT_EQ(::chmod((bin + "/tool437").c_str(), 0755), 0);
	const auto run_counting = [&](const std::string& src, uint64_t& spawned) {
		tree_walking_executor ex{pool, own};
		const auto parsed = parse(pool, src, &own);
		last_status = ex.run(parsed);
		spawned = ex.spawned_in_layer();
		EXPECT_GE(ex.captured_in_layer(), 1u) << src;
		return ex.forked_out_of_layer();
	};
	const auto value = [&](std::string_view name) {
		std::string_view v;
		return own.lookup(name, v) ? std::string{v} : std::string{"<unset>"};
	};
	uint64_t spawned = 0;
	EXPECT_EQ(run_counting("cd '" + scratch.dir() + "'; setopt autocd; PATH='" + bin + "':$PATH;"
	                       " here=$PWD; x=$(somedir; pwd); y=$(:; somedir; pwd)",
	                       spawned),
	          0u);
	EXPECT_EQ(value("x"), scratch.dir() + "/somedir");
	EXPECT_EQ(value("y"), scratch.dir() + "/somedir");
	EXPECT_EQ(value("PWD"), value("here"));
	// A command on PATH wins over the directory of the same name.
	EXPECT_EQ(run_counting("x=$(:; tool437; pwd)", spawned), 0u);
	EXPECT_EQ(spawned, 1u);
	EXPECT_EQ(value("x"), "tool\n" + scratch.dir());
	// The handler, its words and status; what it sets ends with it.
	EXPECT_EQ(run_counting("command_not_found_handler() { echo \"cnf $*\"; v=set; return 5; };"
	                       " x=$(:; nosuch_437 a; echo \"st=$? v=${v-unset}\"); y=$(nosuch_437 b)",
	                       spawned),
	          0u);
	EXPECT_EQ(value("x"), "cnf nosuch_437 a\nst=5 v=unset");
	EXPECT_EQ(value("y"), "cnf nosuch_437 b");
	EXPECT_EQ(value("v"), "<unset>");
	// Found, the command runs with the handler defined, spawned.
	EXPECT_EQ(run_counting("x=$(:; tool437; /bin/echo z)", spawned), 0u);
	EXPECT_EQ(spawned, 2u);
	EXPECT_EQ(value("x"), "tool\nz");
	own.set_interactive(false);
}

TEST_F(SubshellLayerLane, BuiltinsWithEffectsOutsideTheLayerForkTheBody) {
	const auto forks = [&](std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source, &state);
		last_status = ex.run(parsed);
		return ex.forked_out_of_layer();
	};
	EXPECT_EQ(forks("x=$(trap 'echo t' USR1; echo a)"), 1u);   // a real signal
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(forks("x=$(trap; echo b)"), 1u);                  // lists on stdout
	EXPECT_EQ(forks("x=$(set; echo c)"), 1u);                   // lists on stdout
	EXPECT_EQ(forks("x=$(set -x; echo d) 2>/dev/null"), 1u);    // traces through PS4
	EXPECT_EQ(forks("x=$(ulimit -n; echo f)"), 1u);             // rlimits
	EXPECT_EQ(forks("x=$(export -p; echo i)"), 1u);             // lists on stdout
	// Questions about fd 1, which in a fork was the capture pipe.
	EXPECT_EQ(forks("x=$([ -t 1 ] && echo tty || echo pipe)"), 1u);
	EXPECT_EQ(value_of("x"), "pipe");
	EXPECT_EQ(forks("x=$([[ -t 1 ]] && echo tty || echo pipe)"), 1u);
	EXPECT_EQ(value_of("x"), "pipe");
	EXPECT_EQ(forks("x=$(echo k >/dev/stdout)"), 1u);
	EXPECT_EQ(value_of("x"), "k");
	// #432: a file test of fd 1 however the operand reaches it - expanded,
	// relative to a cwd in /dev, or spelled with extra slashes or dots.
	for (const char* body :
	     {"f=/dev/stdout; [ -p \"$f\" ]", "cd /dev; [ -p stdout ]", "cd /dev; test -e fd/1",
	      "cd /; [ -p dev/stdout ]", "[ -p //dev/stdout ]", "[ -p /dev/./fd/1 ]",
	      "cd /dev; [ stdout -ef /dev/null ]", "cd /dev; [ /dev/null -ot stdout ]"}) {
		const std::string src = std::string{"x=$("} + body + "; echo $?)";
		EXPECT_EQ(forks(src), 1u) << src;
	}
	// A file test of anything else, and a word no file operator reads, stay.
	for (const char* body : {"cd /dev; [ -c null ]", "cd /dev; [ stdout = x ]",
	                         "cd /dev; [ -n stdout ]", "[ -d / ]"}) {
		const std::string src = std::string{"x=$("} + body + "; echo $?)";
		EXPECT_EQ(forks(src), 0u) << src;
	}
	// #440: a redirection that opens fd 1 by another name, decided on the
	// expanded target - every operator, any fd, `exec`, a compound command.
	for (const char* body :
	     {"f=/dev/stdout; echo hi >\"$f\"", "cd /; echo hi >dev/stdout", "echo hi >//dev/stdout",
	      "echo hi >/dev/./fd/1", "cd /dev; echo hi >stdout", "cd /dev/fd; echo hi >1",
	      "f=/dev/fd/1; echo hi >>\"$f\"", "f=/dev/stdout; echo hi >|\"$f\"",
	      "f=/dev/stdout; exec >\"$f\"; echo hi", "f=/dev/stdout; echo hi 3>\"$f\" >&3",
	      "f=/dev/stdout; echo hi 2>\"$f\" >&2", "f=/dev/stdout; { echo hi; } >\"$f\"",
	      "f=/dev/stdout; echo hi &>\"$f\""}) {
		const std::string src = std::string{"x=$(y=1; "} + body + ")";
		EXPECT_EQ(forks(src), 1u) << src;
		EXPECT_EQ(value_of("x"), "hi") << src;
	}
	// Ordinary targets decide on their spelling and stay in the layer.
	const std::string file = scratch.file("out");
	const std::string ordinary[] = {"echo a >/dev/null", "echo a 2>/dev/null >/dev/stderr",
	                                 "echo a >'" + file + "'",
	                                 "f='" + file + "'; echo a >>\"$f\"",
	                                 "cd '" + scratch.dir() + "'; echo a >out", "read v </dev/null"};
	for (const std::string& body : ordinary) {
		const std::string src = "x=$(" + body + "; echo b)";
		EXPECT_EQ(forks(src), 0u) << src;
		EXPECT_EQ(value_of("x"), "b") << src;
	}
	EXPECT_EQ(forks("x=$(echo l 2>&1)"), 1u);
	EXPECT_EQ(value_of("x"), "l");
	// Inside a function the same questions are asked as it runs.
	EXPECT_EQ(forks("q() { echo m 2>&1; }; x=$(q)"), 1u);
	EXPECT_EQ(value_of("x"), "m");
	// zsh's way of running code out of a word runs it in the layer.
	EXPECT_EQ(forks("v='$(echo m)'; x=$(echo ${(e)v})"), 0u);
	EXPECT_EQ(value_of("x"), "m");
}

// #433: EXTENSION BUILTINS RUN IN THE LAYER. leshnici's ask the builtin
// context what stdout is - the capture: one name per line, no colour - and
// write into it; nothing forks for them.
namespace {

std::string forked_answer(shell_state& state, lesh::tl::buffer_pool& pool, std::string_view src,
                          const char* name) {
	state.set_subshells_in_layer(false);
	const std::string source{src};
	tree_walking_executor ex{pool, state};
	const auto parsed = parse(pool, source, &state);
	(void)ex.run(parsed);
	state.set_subshells_in_layer(true);
	std::string_view v;
	return state.lookup(name, v) ? std::string{v} : std::string{"<unset>"};
}

// A C plugin's builtin (#433 item 3): one line through the context's writer,
// one by write(2), one by stdio, and what isatty says of fd 1.
int32_t abi_writer(const lesh_builtin_context* ctx, char** argv, void*) {
	if (ctx->size < sizeof(lesh_builtin_context) || ctx->version != LESH_BUILTIN_CONTEXT_VERSION)
		return 9;
	if (argv[1] != nullptr && std::string_view{argv[1]} == "big") {
		const std::string y(200000, 'y');
		return ::write(STDOUT_FILENO, y.data(), y.size()) == static_cast<ssize_t>(y.size()) ? 0 : 7;
	}
	(void)ctx->write(ctx, 1, "ctx\n", 4);
	if (::write(STDOUT_FILENO, "raw\n", 4) != 4)
		return 8;
	std::printf("stdio %s %d\n", argv[1] != nullptr ? argv[1] : "-", ::isatty(STDOUT_FILENO));
	return ctx->stdout_kind == LESH_STREAM_CAPTURE ? 5 : 6;
}

} // namespace

TEST_F(SubshellLayerLane, LeshniciBuiltinsRunInTheLayer) {
	lesh::leshnici::install_builtins(state);
	const std::string d = scratch.dir();
	{
		std::ofstream{scratch.file("b")} << "one\ntwo\nthree\n";
		std::ofstream{scratch.file("a")} << "x\n";
	}
	const std::string pre = "set -o leshnici; cd '" + d + "'; ";
	const auto both = [&](std::string_view body, std::string_view want, uint64_t layers) {
		const std::string src = pre + std::string{body};
		EXPECT_EQ(layered(src), layers) << body;
		EXPECT_EQ(forked, 0u) << body;
		EXPECT_EQ(value_of("x"), want) << body;
		EXPECT_EQ(forked_answer(state, pool, src, "x"), want) << body << " (forked)";
	};
	both("x=$(ls)", "a\nb", 1);
	both("x=$(ls -C; ls -x)", "a  b\na  b", 1);
	both("x=$(CLICOLOR=1 ls)", "a\nb", 1);
	both("x=$(head -1 b)", "one", 1);
	both("x=$(tail -n 2 b; cat a)", "two\nthree\nx", 1);
	both("x=$(head -2 - <b)", "one\ntwo", 1);
	both("x=$(cat <<EOF\nh1\nh2\nEOF\n)", "h1\nh2", 1);
	both("x=$(head -1 <<< 'here string')", "here string", 1);
	both("x=$(cd /; ls -d .; pwd)", ".\n/", 1);
	both("x=$(cat b >/dev/null; echo done)", "done", 1);
	both("x=$(ls nosuch 2>/dev/null; echo st=$?)", "st=2", 1);
	EXPECT_EQ(value_of("PWD"), d);
}

TEST_F(SubshellLayerLane, AReaderStreamsAsAPipelinesFirstStage) {
	lesh::leshnici::install_builtins(state);
	{
		std::ofstream big{scratch.file("big")};
		for (int i = 0; i < 30000; ++i)
			big << "line " << i << "\n";
	}
	const std::string pre = "set -o leshnici; cd '" + scratch.dir() + "'; ";
	const auto lanes = [&](std::string_view body) {
		const std::string src = pre + std::string{body};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, src, &state);
		(void)ex.run(parsed);
		EXPECT_EQ(ex.forked_out_of_layer(), 0u) << body;
		return ex.pipelines_without_fork();
	};
	// The pipe is fed while wc reads it; the capture behind it is a file.
	EXPECT_EQ(lanes("x=$(cat big | wc -l)"), 1u);
	EXPECT_EQ(value_of("x").find("30000") != std::string::npos, true) << value_of("x");
	EXPECT_EQ(lanes("x=$(cat big | /bin/cat | /usr/bin/tail -n 1)"), 1u);
	EXPECT_EQ(value_of("x"), "line 29999");
	// Far past a pipe's buffer, both ways.
	EXPECT_EQ(lanes("x=$(cat big | /bin/cat)"), 1u);
	EXPECT_EQ(value_of("x").size(), 318889u);
	EXPECT_EQ(forked_answer(state, pool, pre + "x=$(cat big | /bin/cat)", "x").size(), 318889u);
	// The reader leaving first: 141 under pipefail, as a forked cat's SIGPIPE.
	EXPECT_EQ(lanes("set -o pipefail; x=$(cat big | /usr/bin/head -n 1); y=$?; set +o pipefail"), 1u);
	EXPECT_EQ(value_of("x"), "line 0");
	EXPECT_EQ(value_of("y"), "141");
}

TEST_F(SubshellLayerLane, AnAbiBuiltinRunsInTheLayerWithFdOneCaught) {
	(void)layered("set -o leshnici");
	ASSERT_EQ(lesh_builtin_register(abi_handle(state), "cw", 2, &abi_writer, nullptr), LESH_OK);
	EXPECT_EQ(layered("x=$(cw a; echo st=$?)"), 1u);
	EXPECT_EQ(forked, 0u);
	// What went through the writer is in the capture at once; what went to fd
	// 1 - the temporary file, not a terminal - follows when the call returns.
	EXPECT_EQ(value_of("x"), "ctx\nraw\nstdio a 0\nst=5");
	// Big output does not stop on a pipe nobody reads.
	EXPECT_EQ(layered("x=$(cw big)"), 1u);
	EXPECT_EQ(forked, 0u);
	EXPECT_EQ(value_of("x").size(), 200000u);
	EXPECT_EQ(last_status, 0);
	// Outside a capture fd 1 is untouched.
	const std::string out = scratch.file("plain");
	(void)layered("cw b >'" + out + "'");
	std::ifstream in{out};
	const std::string text{std::istreambuf_iterator<char>{in}, {}};
	EXPECT_EQ(text, "ctx\nraw\nstdio b 0\n");  // in the order written
	EXPECT_EQ(last_status, 6);
	EXPECT_EQ(lesh_builtin_unregister(abi_handle(state), "cw", 2), LESH_OK);
}

TEST_F(SubshellLayerLane, TheContextIsPreparedNotBuiltPerCall) {
	lesh::leshnici::install_builtins(state);
	(void)layered("set -o leshnici; cd '" + scratch.dir() + "'");
	const builtin_context& first = state.builtin_context_for_call();
	const uint64_t refreshes = state.builtin_context_refreshes();
	(void)state.builtin_context_for_call();
	EXPECT_EQ(state.builtin_context_refreshes(), refreshes);
	EXPECT_EQ(first.size, sizeof(lesh_builtin_context));
	EXPECT_EQ(first.version, LESH_BUILTIN_CONTEXT_VERSION);
	EXPECT_EQ(first.cwd_view(), scratch.dir());
	EXPECT_EQ(first.in_layer, 0);
	// A write it reads moves it; one it does not, does not.
	(void)layered("unrelated=1");
	(void)state.builtin_context_for_call();
	EXPECT_EQ(state.builtin_context_refreshes(), refreshes);
	(void)layered("NO_COLOR=1; SHLVL=7");
	EXPECT_EQ(state.builtin_context_for_call().shlvl, 7);
	EXPECT_EQ(state.builtin_context_for_call().color_allowed, 0);
	EXPECT_EQ(state.builtin_context_refreshes(), refreshes + 1);
	// A capture is a stdout of its own kind.
	lesh::tl::string sink;
	state.set_captured_output(&sink);
	EXPECT_EQ(state.builtin_context_for_call().stdout_kind, LESH_STREAM_CAPTURE);
	EXPECT_EQ(state.builtin_context_for_call().capture, &sink);
	state.set_captured_output(nullptr);
	EXPECT_NE(state.builtin_context_for_call().stdout_kind, LESH_STREAM_CAPTURE);
}

TEST_F(SubshellLayerLane, TheProbesHostAndDepthReachTheContext) {
	// #410: what the interactive session's probe heard wins over the
	// environment, once, and a host that draws 24-bit colour lifts a depth TERM
	// alone put at 256.
	(void)layered("TERM=xterm-256color; COLORTERM=");
	EXPECT_EQ(state.builtin_context_for_call().color_depth, LESH_COLOR_DEPTH_256);
	const uint64_t refreshes = state.builtin_context_refreshes();
	state.set_terminal_probe(LESH_HOST_WEZTERM, true);
	EXPECT_EQ(state.builtin_context_for_call().host, LESH_HOST_WEZTERM);
	EXPECT_EQ(state.builtin_context_for_call().color_depth, LESH_COLOR_DEPTH_TRUECOLOR);
	state.set_terminal_probe(LESH_HOST_WEZTERM, true);
	(void)state.builtin_context_for_call();
	EXPECT_EQ(state.builtin_context_refreshes(), refreshes + 1) << "the same answer moves nothing";
	state.set_terminal_probe(LESH_HOST_OTHER, false);
	EXPECT_EQ(state.builtin_context_for_call().color_depth, LESH_COLOR_DEPTH_256);
	// TERM=dumb stays no colour whatever the host.
	state.set_terminal_probe(LESH_HOST_KITTY, true);
	(void)layered("TERM=dumb");
	EXPECT_EQ(state.builtin_context_for_call().color_depth, LESH_COLOR_DEPTH_NONE);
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

// So a failed comparison shows the text and the status, not the bytes.
[[maybe_unused]] void PrintTo(const outcome& o, std::ostream* os) {
	*os << ::testing::PrintToString(o.out) << " status " << o.status;
}

class SubshellLayerEquivalence : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	lesh::testing::saved_disposition _int{SIGINT}, _quit{SIGQUIT}, _term{SIGTERM},
		_pipe{SIGPIPE};
	void SetUp() override {
		for (const int signo : {SIGINT, SIGQUIT, SIGTERM, SIGPIPE})
			(void)std::signal(signo, SIG_DFL);
		// For `eval "$TAKEN"` in a command that signalled its parent: waits
		// until the parent ($p, for one further down) took it - asleep again,
		// or dead. On Darwin a
		// command that exits first writes its exit over the sender, and the
		// signal then counts as the shell's own (#445).
		::setenv("TAKEN",
		         "while case $(ps -o state= -p ${p-$PPID}) in R*|U*) ;; *) false;; esac; do :; done", 1);
	}

	// `lane`: the environment that picks it - LESH_SUBSHELL=fork (no layer),
	// LESH_SPAWN=fork (the layer with phase 4's lazy fork), or nothing.
	outcome run_in(const std::string& script, const char* lane, const std::string& options) const {
		const std::string path = scratch.file("script.sh");
		std::ofstream{path} << script;
		// `exec`: a dash that waits for it says `Terminated` in the output itself.
		const std::string command = "cd '" + scratch.dir() + "' && exec env " + lane + "'" LESH_BINARY
		                            "' " + options + " script.sh 2>&1 </dev/null";
		outcome result;
		lesh::testing::session_output ran = lesh::testing::run_in_session(command);
		result.out = std::move(ran.out);
		result.status = ran.status;
		return result;
	}

	// Both lanes, under every preset, asserted equal; the layer's answer under
	// the lesh preset returned.
	outcome run(const std::string& script) const {
		outcome mine;
		for (const char* options : {"", "--emulate sh", "--emulate bash"}) {
			const outcome forked = run_in(script, "LESH_SUBSHELL=fork ", options);
			const outcome lazy = run_in(script, "LESH_SPAWN=fork ", options);
			const outcome layered = run_in(script, "", options);
			EXPECT_EQ(forked.out, layered.out) << "[" << options << "] " << script;
			EXPECT_EQ(forked.status, layered.status) << "[" << options << "] " << script;
			EXPECT_EQ(forked.out, lazy.out) << "[" << options << " spawn=fork] " << script;
			EXPECT_EQ(forked.status, lazy.status) << "[" << options << " spawn=fork] " << script;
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

// $ZSH_SUBSHELL and bash's $BASH_SUBSHELL are one count, whichever of the
// subshells had a process. bash expands a stage's words before it counts it.
TEST_F(SubshellLayerEquivalence, SubshellsAreCountedAlike) {
	const std::string script =
		"n() { echo ${BASH_SUBSHELL:-$ZSH_SUBSHELL}; }\n"
		"echo \"$( (n) )\" $( (n; (n)) ) $(n | cat) $( (n) | cat) \"$(echo $(n))\"\n"
		"(n) | cat; ( (n) ) | cat; (n) 2>/dev/null | cat; (n) & wait; { (n); } & wait\n"
		"(n; echo $(n)); (cd /; (n))\n"
		"echo ${BASH_SUBSHELL:-$ZSH_SUBSHELL} | cat; echo $(n) | cat; n | cat\n";
	const std::string both = "2 2 3 2 2 2\n1\n2\n1\n1\n2\n1\n2\n2\n";
	EXPECT_EQ(run(script).out, both + "1\n2\n1\n");
	EXPECT_EQ(run_in(script, "", "--emulate bash").out, both + "0\n1\n1\n");
}

// `local -` (#469), and zsh's words switched off and suffix aliases (#347),
// inside every kind of subshell.
TEST_F(SubshellLayerEquivalence, LocalOptionsAndRareGrammar) {
	const std::string local =
		"f() { local -; set -fu; echo \"${-//[!uf]}\"; x=$(local -; set +f; echo \"${-//[!uf]}\"); echo $x; }\n"
		"f; (f); f | cat; echo $(f; echo \"${-//[!uf]}.\"); trap 'f' USR1; kill -USR1 $$; echo \"${-//[!uf]}.\"\n"
		"w() { (exit 6) & wait -n; echo $?; }; w; (w); echo $(w); w | cat\n";
	const std::string words =
		"alias -s txt=print; disable -r time; eval 'time() { print T $1 }'\n"
		"print $[1+2] $(a.txt $[ 3 * 4 ]) \"${@:-$(time d)}\" $(print $(time a) | cat) ${${:-$(b.txt q)}##*.}\n"
		"print foo.txt | read v; a.txt one | { read v; time $v }; x=$(time 1; b.txt 2); print $x\n";
	const char* const lanes[] = {"", "LESH_SUBSHELL=fork ", "LESH_SPAWN=fork "};
	for (const char* lane : lanes) {
		EXPECT_EQ(run_in(local, lane, "--emulate bash").out,
		          "fu\nu\nfu\nu\nfu\nu\nfu u .\nfu\nu\n.\n6\n6\n6\n6\n") << lane;
		EXPECT_EQ(run_in(words, lane, "").out,
		          "3 a.txt 12 T d T a txt q\nT a.txt one\nT 1\nb.txt 2\n") << lane;
	}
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

// #478: an Array grown past its block inside a body, from its own elements,
// comes back as it was and goes on growing. Never element 0, so every preset
// has the same subscripts.
TEST_F(SubshellLayerEquivalence, AnArrayGrownInTheBodyComesBack) {
	EXPECT_EQ(run("a[1]=first; i=2; while [ $i -le 20 ]; do a[$i]=${a[1]}$i; i=$((i+1)); done\n"
	              "x=$(while [ $i -le 200 ]; do a[$i]=${a[$((i-1))]}; i=$((i+1)); done;"
	              " y=$(a[201]=${a[1]}; a[202]=${a[201]}; echo \"${a[202]}\");"
	              " echo \"$y ${a[200]} [${a[201]}]\")\n"
	              "echo \"$x\"; echo \"$i ${a[20]} [${a[21]}]\"\n"
	              "a[21]=${a[1]}; a[22]=${a[21]}; echo \"${a[22]} ${a[20]}\"\n")
	              .out,
	          "first first20 []\n21 first20 []\nfirst first20\n");
}

// #479: repeats a -U array holds are still found after a body that removed them.
TEST_F(SubshellLayerEquivalence, AUniqueArrayComesBackWithItsRepeats) {
	EXPECT_EQ(run("typeset -aU a; a=(1 2 3 4); unset 'a[2]'; unset 'a[3]'\n"
	              "x=$(a+=(5); echo ${#a}); echo \"$x ${#a}\"; a+=(6); echo \"${#a}\"\n"
	              "x=$(typeset +U a; a+=(6 6); echo ${#a}); a+=(6 7); echo \"$x $a\"\n")
	              .out,
	          "4 3\n4\n6 1  4 6 7\n");
}

// #444: named directories, also where the outer shell had none, where a nested
// body changes them again, and where the body forks half way.
TEST_F(SubshellLayerEquivalence, NamedDirectoriesComeBack) {
	EXPECT_EQ(run("x=$(hash -d a=/x; echo ~a); echo \"$x [$(hash -d)]\"\n"
	              "hash -d a=/1\n"
	              "x=$(hash -d a=/2 b=/3; y=$(unhash -d a; hash -d); echo \"$y\" ~a ~b); echo \"$x\"\n"
	              "x=$(hash -rd; hash -d c=/c; /bin/echo ~c; hash -d); echo \"$x\"\n"
	              "x=$(hash -d a=/4; exit 3); echo $? ~a\n"
	              "hash -d; (unhash -d a; hash -d); hash -d\n")
	              .out,
	          "/x []\nb=/3 /2 /3\n/c\nc=/c\n3 /1\na=/1\na=/1\n");
}

// #347: zsh's modules, and the parameters and autoloads that go with them.
TEST_F(SubshellLayerEquivalence, ModulesComeBack) {
	EXPECT_EQ(run("x=$(zmodload zsh/rlimits; zmodload -ab zsh/zpty zpty; zmodload; zmodload -ab | grep zpty)\n"
	              "echo \"$x\"; zmodload; zmodload -ab | grep zpty; echo ${modules[zsh/rlimits]}\n"
	              "zmodload zsh/rlimits; x=$(zmodload -u zsh/rlimits; echo $(zmodload zsh/rlimits; zmodload) $(zmodload))\n"
	              "echo \"$x\"; zmodload\n"
	              "f() { zmodload -u zsh/rlimits }; (f; zmodload); f; zmodload\n")
	              .out,
	          "zsh/main\nzsh/parameter\nzsh/rlimits\nzpty (zsh/zpty)\n"
	          "zsh/main\nzsh/parameter\nautoloaded\n"
	          "zsh/main zsh/parameter zsh/rlimits zsh/main zsh/parameter\n"
	          "zsh/main\nzsh/parameter\nzsh/rlimits\n"
	          "zsh/main\nzsh/parameter\nzsh/main\nzsh/parameter\n");
}

// #418: the functions lesh brings, loaded in a body, before one, in a process
// substitution, a pipeline and a trap; a file in $fpath comes first.
TEST_F(SubshellLayerEquivalence, ItsOwnFunctionsLoadInABodyAndOutside) {
	EXPECT_EQ(run("fpath=(); autoload -Uz is-at-least zargs regexp-replace\n"
	              "x=$(is-at-least 6 5; echo $?; whence -v is-at-least); echo \"$x\"; whence -v is-at-least\n"
	              "is-at-least 5 6; whence -v is-at-least; echo $(is-at-least 7 6 || echo old)\n"
	              "f() { zargs -n2 -- a b -- echo $1; }; f in; f sub | cat; cat <(f ps); x=$(/bin/echo x; f lazy); echo ${(f)x}\n"
	              "trap 'v=aXb; regexp-replace v X -; echo trap $v' USR1; kill -USR1 $$; (v=q; regexp-replace v q r; echo $v)\n"
	              "g() { echo late; }; h() { autoload +X colors; echo ${+functions[colors]}; whence -v colors; }; h\n"
	              "autoload -R nosuch 2>/dev/null; echo $?; (exec 2>&1; autoload nosuch; nosuch); echo $?\n"
	              "autoload -Uz add-zsh-hook; trap - USR1; add-zsh-hook zshexit g\n")
	              .out,
	          "1\nis-at-least is a shell function from lesh\nis-at-least is an autoload shell function\n"
	          "is-at-least is a shell function from lesh\nold\n"
	          "in a\nin b\nsub a\nsub b\nps a\nps b\nx lazy a lazy b\n"
	          "trap a-b\nr\n1\ncolors is a shell function from lesh\n1\n"
	          "nosuch:1: nosuch: function definition file not found\n1\nlate\n");
}

// #347: zsh/terminfo, zsh/langinfo and zsh/zselect in the lanes, and an
// assignment under a redirection.
TEST_F(SubshellLayerEquivalence, TheTerminalsModulesAndRedirectedAssignments) {
	EXPECT_EQ(run("TERM=xterm; f() { echo ${+terminfo[khome]} $terminfo[colors]; }; x=$(f; TERM=nosuch; f; /bin/echo x); echo ${(f)x}; f\n"
	              "echo $(echoti colors) $(echoti am | cat); trap 'echoti colors' USR1; kill -USR1 $$; cat <(echoti colors)\n"
	              "x=$(zmodload zsh/langinfo; echo ${+langinfo} $(echo ${#langinfo})); echo $x ${+langinfo}\n"
	              "zmodload zsh/zselect; x=$(zselect -t 1; echo $?; zselect -r 0 -t 5; echo $? $reply); echo ${(f)x} ${+reply}\n"
	              "readonly r=1; x=$(y=2 2>/dev/null; echo $y; r=2 2>/dev/null; echo no); echo $x $?; y=$(echo out; echo err >&2) 2>/dev/null; echo $y\n")
	              .out,
	          "1 8 0 x\n1 8\n8 yes\n8\n8\n1 55 0\n1 0 -r 0 0\n2 1\nout\n");
}

// #418: zsh's hash table, one entry of it given by hand, and lesh's own zrecompile.
TEST_F(SubshellLayerEquivalence, TheHashTableComesBack) {
	EXPECT_EQ(run("hash foo=/bin/ls; x=$(hash foo=/bin/echo; foo in; hash -r; whence foo; echo $?; hash bar=/x; hash)\n"
	              "echo \"$x\"; whence -v foo; whence bar; echo $?; hash\n"
	              "fpath=(); x=$(autoload -Uz zrecompile; zrecompile -pq /etc/profile; echo $?; rehash; echo $?); echo ${(f)x} ${+functions[zrecompile]}\n")
	              .out,
	          "in\n1\nbar=/x\nfoo is hashed to /bin/ls\n1\nfoo=/bin/ls\n1 0 0\n");
}

// #372: styles, one set, changed and deleted in a body, and an `-e` style's code.
TEST_F(SubshellLayerEquivalence, StylesComeBack) {
	EXPECT_EQ(run("x=$(zstyle ':a:*' s in; zstyle -s :a:b s v; echo $v); echo \"$x [$(zstyle)]\"\n"
	              "zstyle ':a:*' s 1; zstyle ':b:*' t 2\n"
	              "x=$(zstyle ':a:*' s 3; y=$(zstyle -d; zstyle -L; echo none); echo $y; zstyle -L; /bin/echo x; zstyle -d ':b:*'; zstyle -L)\n"
	              "echo \"$x\"; zstyle -L\n"
	              "zstyle -e ':e:*' s 'n=$((n+1)); zstyle c d e; reply=($n)'; n=0\n"
	              "x=$(zstyle -s :e:x s v; echo $v $n; zstyle -L c); echo \"$x\" $n; zstyle -L c; zstyle -s :e:x s v; echo $v $n; zstyle -L c\n"
	              "f() { local v; zstyle -a :a:x s v; echo in $v; }; f; echo $(f) $(zstyle ':a:*' s 9; f); f | cat; cat <(f)\n"
	              "trap 'zstyle -s :a:x s v; echo trap $v' USR1; kill -USR1 $$; echo $(zstyle -s :a:x s v; echo $v)\n")
	              .out,
	          "in []\nnone\nzstyle ':a:*' s 3\nzstyle ':b:*' t 2\nx\nzstyle ':a:*' s 3\n"
	          "zstyle ':a:*' s 1\nzstyle ':b:*' t 2\n"
	          "1 1\nzstyle c d e 0\n1 1\nzstyle c d e\n"
	          "in 1\nin 1 in 9\nin 1\nin 1\ntrap 1\n1\n");
}

// #347: the modules' builtins and parameters where the lanes meet - a layer,
// the forks out of one, a pipeline, `<( )`, a trap.
TEST_F(SubshellLayerEquivalence, ModuleFeaturesInABody) {
	EXPECT_EQ(run("zmodload zsh/system; printf 'one two' >f; exec 5<f\n"
	              "x=$(sysread -i 5 -s 3 v; echo \"$v\"; sysread -i 5 v; echo \"$v\"); echo \"$x [$v]\"\n"
	              "sysseek -u 5 0; f() { local v; sysread -i 5 -s 1 v; echo \"$v\"; }; echo $(f; f; f) $(sysseek -u 5 1; f)\n"
	              "x=$(syswrite a; echo b; syswrite c); echo $x; syswrite p | cat; echo; cat <(syswrite q; echo); echo r | { sysread v; echo $v; }\n"
	              "echo $(syserror -e e ENOENT; echo $e) \"[$e]\"; trap 'syswrite trap; echo' USR1; kill -USR1 $$; echo $(syswrite t)\n"
	              "g() { [[ $sysparams[pid] == $$ ]] && echo same || echo other; }; g; echo $(g) $(echo $(g)); (g); g | cat; cat <(g)\n"
	              "x=$(zsystem flock -f fd f; echo $((fd > 9))); echo $x; zsystem flock -t 0 f; echo $?\n"
	              "x=$(zmodload -u zsh/system; echo ${+errnos}; type sysread); echo $x ${+errnos}\n")
	              .out,
	          "one\n two []\no n e n\nab\nc\np\nq\nr\n\nNo such file or directory []\ntrap\nt\n"
	          "same\nother other\nother\nother\nother\n1\n0\n0\nsysread not found 1\n");
}

TEST_F(SubshellLayerEquivalence, NumbersAndFilesFromModules) {
	EXPECT_EQ(run("x=$(zmodload zsh/mathfunc; echo $((sqrt(9)))); echo $x; zmodload zsh/mathfunc zsh/datetime; zmodload -F zsh/stat b:zstat\n"
	              "export TZ=UTC; f() { local d; strftime -s d %Y-%m 0; echo $d $((int(sqrt(16)))); }; f; echo $(f) $(strftime %H 7200)\n"
	              "f | cat; cat <(f); trap f USR1; kill -USR1 $$; printf abc >s; x=$(zstat -A a +size s; echo $a); echo $x \"[$a]\" $(zstat +size s)\n"
	              "x=$(u() { local EPOCHSECONDS=1; zmodload -u zsh/datetime; echo ${+EPOCHREALTIME}; }; u); echo $x ${+EPOCHREALTIME}; h() { echo $((EPOCHSECONDS > 9)); }; echo $(h) $(h | cat)\n")
	              .out,
	          "3.\n1970-01 4\n1970-01 4 02\n1970-01 4\n1970-01 4\n1970-01 4\n3 [] 3\n0 1\n1 1\n");
}

// #347: the grammar plugins are written in - `function ()`, a numeric range in
// a case, separators around `in` - in a layer, a fork, `<( )` and a trap.
TEST_F(SubshellLayerEquivalence, PluginGrammarInABody) {
	EXPECT_EQ(run("f() { function () { case $1; in <1-3>) echo low;; <->) echo num;; *) echo no;; esac } $1; }\n"
	              "f 2; echo $(f 77) $(f x; (f 3)); f 9 | cat; cat <(f 1); trap 'f 4' USR1; kill -USR1 $$\n"
	              "x=$(function () { echo ${1//<->/N}; } a12b; foreach i (1 2); do f $i$i; done); echo $x\n")
	              .out,
	          "low\nnum no low\nnum\nlow\nnum\naNb\nnum\nnum\n");
}

// `private`: each call changes places with its caller's bindings, and a body
// that runs while one is there has a process of its own.
TEST_F(SubshellLayerEquivalence, PrivatesInABody) {
	EXPECT_EQ(run("x=G; g() { echo \"g $x\"; }; w() { x=$1; }\n"
	              "f() { private x=1; g; echo $(g; x=2; g; echo $x) $x; w W; (x=3; g; echo $x); g | cat; cat <(g; echo $x); eval 'x=4; g'; echo $x; }\n"
	              "f; echo $x; x=G; echo $(f) $x; y=$(private x=5; echo $x; f; echo $x); echo $y $x\n"
	              "h() { local -P -a x=(a b); x+=(c); k; echo ${#x}; }; k() { local x=k; g; private x 2>/dev/null; echo $?; }; h; echo $x; x=$(h); echo $x\n"
	              "t() { private x=t; trap 'echo trap $x' USR1; kill -USR1 $$; trap - USR1; z=$(trap 'echo exit $x' EXIT; echo $x); echo $z; }; t; echo $x\n"
	              "r() { private n=$1; (( n )) && echo $(r $((n - 1))); echo $n; }; r 2; e() { private -x v=1; /bin/sh -c 'echo $v'; ee; }; ee() { /bin/sh -c 'echo $v'; echo ${v-unset}; }; e; echo ${v-gone}\n")
	              .out,
	          "g G\ng G g G 2 1\ng W\n3\ng W\ng W\n1\ng W\n4\nW\n"
	          "g G g G g G 2 1 g W 3 g W g W 1 g W 4 G\n5\ng 5\ng 5 g 5 2 1\ng W\n3\ng W\ng W\n1\ng W\n4\nW G\n"
	          "g k\n1\n3\nG\ng k\n1\n3\ntrap t\nt\nexit t\ng k\n1\n3\n0 1\n2\n1\n1\nunset\ngone\n");
}

// #347: `zparseopts -D` in a body changes the body's arguments only.
TEST_F(SubshellLayerEquivalence, ZparseoptsInABody) {
	EXPECT_EQ(run("p() { local -a o; local -A A; zparseopts -D -a o -A A -- q v+: -long:; echo \"o:$o A:$A[-v]$A[--long] $#:$*\"; }\n"
	              "p -q -v1 -v 2 --long 3 rest; echo \"$(p -v1 a b)\"; x=$(set -- -q z; zparseopts -D q=q; echo \"$q $*\"; p \"$@\" -q); echo \"$x [$q] $#\"\n"
	              "set -- -q top; echo $(zparseopts -D q=q; echo $q $*) $*; zparseopts -D q=q; echo $q $*; p -q x | cat; cat <(p -q y)\n"
	              "trap 'p -v t u' USR1; kill -USR1 $$; w() { zparseopts -D -E - q=q; echo $(echo $*; zformat -f r '%5x|' x:$1; echo \"$r\") $r; }; w a -q b\n")
	              .out,
	          "o:-q -v 1 -v 2 --long 3 A:123 1:rest\no:-v 1 A:1 2:a b\n-q z\no: A: 2:z -q [] 0\n"
	          "-q top -q top\n-q top\no:-q A: 1:x\no:-q A: 1:y\no:-v t A:t 1:u\na b a |\n");
}

// #444: math functions, and a call of one is an effect every lane contains:
// the no-fork lanes for a pure builtin, a here-string and an external included.
TEST_F(SubshellLayerEquivalence, MathFunctionsAndTheirEffectsStayInside) {
	EXPECT_EQ(run("functions -M f; f() { ((y++)); }; y=1\n"
	              "x=$(echo $((f()))); echo $x $y\n"
	              "x=$(printf %d 'f()'); echo $x $y\n"
	              "x=$(printf %d 'y=9'); echo $x $y\n"
	              "x=$(/bin/echo $((f()))); echo $x $y\n"
	              "x=$(cat <<<$((f()))); echo $x $y\n"
	              "x=$(echo $((f())); /bin/echo $((f()))); echo $x $y\n"
	              "a=(p q r); x=$(echo ${a[f()]} ${a:$((f()))}); echo $x $y\n"
	              "x=$(functions -M g; functions +M f; functions -M; echo $((f())) ) 2>&1; echo $x\n"
	              "functions -M; x=$(functions +M f); echo $((f())) $y\n"
	              "functions +M f; x=$(functions -M f; echo $((f()))); echo $x $y; functions -M\n")
	              .out,
	          "1 1\n1 1\n9 1\n1 1\n1 1\n1\n2 1\np r 1\nscript.sh:9: unknown function: f\n"
	          "functions -M g\nfunctions -M f\n1 2\n2 2\n");
}

TEST_F(SubshellLayerEquivalence, AnExitInsideAMathFunctionIsTheBodys) {
	EXPECT_EQ(run("functions -M f; f() { exit 4; }\n"
	              "x=$(echo a; echo $((f())); echo b); echo \"$x $?\"\n"
	              "x=$(eval 'echo $((f()))'; echo b); echo \"$x $?\"\n"
	              "x=$(exit 5); echo $?; (exit 6); echo $?\n"
	              "(echo $((f())); echo no); echo $?\n")
	              .out,
	          "a 4\n 4\n5\n6\n4\n");
}

#if !defined(__has_feature) || !__has_feature(address_sanitizer)
// Not under ASan, whose frames make 256 nested calls more than a stack holds.
TEST_F(SubshellLayerEquivalence, AMathFunctionThatCallsItselfStops) {
	EXPECT_EQ(run("functions -M f; f() { (( f() )); }; echo $((f())); echo $?\n").out,
	          "f: math recursion limit exceeded:  f() \n0\n0\n");
}
#endif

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

// #432: with the shell's fd 1 a regular file, a file test of fd 1 tells the
// capture pipe from it, however the operand names fd 1.
TEST_F(SubshellLayerEquivalence, AFileTestOfStandardOutputAsksAboutTheCapture) {
	EXPECT_EQ(run("T=$PWD; f=/dev/stdout; {\n"
	              "x=$([ -p \"$f\" ] && echo pipe; :); echo \"1 [$x]\"\n"
	              "x=$(cd /dev; [ -p stdout ] && echo pipe; :); echo \"2 [$x]\"\n"
	              "x=$(cd /; [ -f dev/fd/1 ] && echo file; :); echo \"3 [$x]\"\n"
	              "x=$([ -p //dev/stdout ] && echo pipe; :); echo \"4 [$x]\"\n"
	              "x=$(cd /dev; test -p stdout); echo \"5 $?\"\n"
	              "} >\"$T/o\"; cat \"$T/o\"\n")
	              .out,
	          "1 [pipe]\n2 [pipe]\n3 []\n4 [pipe]\n5 0\n");
}

// #440: a redirection naming fd 1 by another path writes the capture in
// every lane, however the expanded target spells it; in `( )` fd 1 is real, and
// `>>` because Linux opens its file anew: `>` would empty it, in every shell.
TEST_F(SubshellLayerEquivalence, ARedirectionToStandardOutputByAnotherNameIsCaptured) {
	EXPECT_EQ(run("T=$PWD; f=/dev/stdout; g() { echo 7 >\"$f\"; }; {\n"
	              "x=$(cd /; y=1; echo 1 >dev/stdout); echo \"[$x]\"\n"
	              "x=$(y=1; echo 2 >\"$f\"); echo \"[$x]\"\n"
	              "x=$(y=1; echo 3 >//dev/stdout; echo 3b >/dev/./fd/1); echo \"[$x]\"\n"
	              "x=$(y=1; echo 4 >>\"$f\"; echo 4b >|\"$f\"); echo \"[$x]\"\n"
	              "x=$(y=1; exec >\"$f\"; echo 5); echo \"[$x]\"\n"
	              "x=$(y=1; echo 6 3>\"$f\" >&3); echo \"[$x]\"\n"
	              "x=$(g); echo \"[$x]\"\n"
	              "x=$(echo a >/dev/null; echo 8); echo \"[$x]\"\n"
	              "(y=1; echo 9 >>\"$f\")\n"
	              "} >\"$T/o\"; cat \"$T/o\"\n")
	              .out,
	          "[1]\n[2]\n[3\n3b]\n[4\n4b]\n[5]\n[6]\n[7]\n[8]\n9\n");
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

// #433: leshnici's builtins in a `$( )`, in every lane: the layer's, phase 4's
// lazy fork (LESH_SPAWN=fork) and the plain fork (LESH_SUBSHELL=fork), byte
// for byte.
TEST_F(SubshellLayerEquivalence, LeshniciBuiltinsInASubstitution) {
	EXPECT_EQ(run("set -o leshnici\n"
	              "mkdir -p d; : >d/a; : >d/b; : >d/c\n"
	              "printf 'one\\ntwo\\nthree\\n' >f\n"
	              "x=$(ls d); echo \"[$x]\"\n"
	              "x=$(ls -C d; ls -m d); echo \"[$x]\"\n"
	              "x=$(CLICOLOR=1 ls -F d); echo \"[$x]\"\n"
	              "x=$(head -1 f); echo \"[$x]\"\n"
	              "x=$(tail -n 1 f; head -c 3 f); echo \"[$x]\"\n"
	              "x=$(cat <<EOF\nh1\nh2\nEOF\n); echo \"[$x]\"\n"
	              "x=$(head -n 1 - <f); echo \"[$x]\"\n"
	              "x=$(cat f | wc -l | tr -d ' '); echo \"[$x]\"\n"
	              "x=$(cat f | head -n 2 | tail -n 1); echo \"[$x]\"\n"
	              "x=$(echo in | cat); echo \"[$x]\"\n"
	              "x=$(cd d && ls -d . && pwd | sed 's|.*/||'); echo \"[$x]\"; pwd | sed 's|.*/||'\n"
	              "x=$(ls nosuch 2>/dev/null; echo $?); echo \"[$x]\"\n"
	              "x=$(cat nosuch 2>/dev/null; echo $?); echo \"[$x]\"\n"
	              "i=0; while [ $i -lt 2000 ]; do echo line$i; i=$((i+1)); done >big\n"
	              "x=$(cat big); echo ${#x}\n"
	              "x=$(cat big | cat); echo ${#x}\n")
	              .out,
	          "[a\nb\nc]\n[a  b  c\na, b, c]\n[a\nb\nc]\n[one]\n[three\none]\n[h1\nh2]\n[one]\n[3]\n[two]\n[in]\n"
	          "[.\nd]\n" + scratch.dir().substr(scratch.dir().rfind('/') + 1) + "\n"
	          "[2]\n[1]\n16889\n16889\n");
}

TEST_F(SubshellLayerEquivalence, TrapsInsideAndOutside) {
	EXPECT_EQ(run("trap 'echo parent-exit' EXIT\n"
	              "x=$(trap 'echo T' EXIT; echo body); echo \"$x\"\n"
	              "x=$(echo plain); echo \"$x\"\n")
	              .out,
	          "body\nT\nplain\nparent-exit\n");
}

namespace {

// What a body prints, on stderr (the harness merges it with stdout), once it
// is running. The loop never ends; the wait is an external command that
// prints `ready` itself and then becomes the sleep, so the shell is in its
// wait for a child when the SIGINT can arrive, as the old fixed delay hoped.
constexpr const char* kReadyLoop = "echo ready >&2; while :; do :; done";
constexpr const char* kReadyWait = "/bin/sh -c 'echo ready >&2; exec sleep 10'";

class SubshellLayerInterrupt : public SubshellLayerEquivalence {
protected:
	// `script` in a session, and so a process group, of its own; once it prints `ready`, SIGINT to
	// the whole group, as the terminal sends it for Ctrl-C. The script prints
	// `ready` from inside the body it wants interrupted (see kReady*), never
	// before it: the signal is not timed, the body is known to be running.
	outcome interrupted(const std::string& script, bool fork_lane, bool blocked,
	                    int signo = SIGINT) const {
		const std::string path = scratch.file("script.sh");
		std::ofstream{path} << script;
		int pipe_fds[2];
		if (::pipe(pipe_fds) != 0)
			return {};
		const pid_t pid = ::fork();
		if (pid == 0) {
			::setsid();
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
		const lesh::testing::session_leash leash{pid};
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
				if (blocked)
					wait_until_asleep(pid);
				interrupt_group(pid, signo);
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

	// `signo` to the whole group, the oldest process first. kill(-pgrp) signals
	// the members one after another, newest first on Darwin, and a sender
	// preempted between two of them (a loaded machine) let the shell - or the
	// forked lane's subshell - see its command killed, finish the body and
	// even exit before its own copy came (#442). A real Ctrl-C can do that as
	// well; the test is about the shell, so each process here gets its copy
	// before anything below it can die of one.
	static void interrupt_group(pid_t pid, int signo) {
#if defined(__APPLE__)
		int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PGRP, pid};
		size_t size = 0;
		if (::sysctl(mib, 4, nullptr, &size, nullptr, 0) == 0) {
			std::vector<kinfo_proc> procs(size / sizeof(kinfo_proc) + 8);
			size = procs.size() * sizeof(kinfo_proc);
			if (::sysctl(mib, 4, procs.data(), &size, nullptr, 0) == 0) {
				procs.resize(size / sizeof(kinfo_proc));
				const auto started = [](const kinfo_proc& p) {
					const timeval& t = p.kp_proc.p_starttime;
					return std::pair{std::pair{t.tv_sec, t.tv_usec}, p.kp_proc.p_pid};
				};
				std::sort(procs.begin(), procs.end(),
				          [&](const kinfo_proc& a, const kinfo_proc& b) { return started(a) < started(b); });
				for (const kinfo_proc& p : procs)
					::kill(p.kp_proc.p_pid, signo);
				return;
			}
		}
#endif
		::kill(-pid, signo);
	}

	// A child that prints `ready` runs on while the shell is still on its way
	// to the wait for it (back from the spawn, recording the pid), and a SIGINT
	// in that stretch is not the one the terminal sends a shell that is
	// waiting. `blocked` holds the signal until the shell sleeps: it has
	// nothing to do after the spawn but wait, so asleep is that wait.
	static void wait_until_asleep(pid_t pid) {
		const std::string command = "ps -o state= -p " + std::to_string(pid);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
		while (std::chrono::steady_clock::now() < deadline) {
			char state[16] = {};
			if (std::FILE* ps = ::popen(command.c_str(), "r")) {
				const bool got = std::fgets(state, sizeof state, ps) != nullptr;
				::pclose(ps);
				if (!got || state[0] == 'S')
					return;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds{2});
		}
	}

	outcome both(const std::string& script, bool blocked = false, int signo = SIGINT) const {
		const outcome forked = interrupted(script, true, blocked, signo);
		const outcome layered = interrupted(script, false, blocked, signo);
		EXPECT_EQ(forked, layered) << script;
		return layered;
	}
};

} // namespace

TEST_F(SubshellLayerInterrupt, WithAnIntTrapTheTrapRunsAndTheScriptGoesOn) {
	const outcome got = both("trap 'echo caught' INT\n"
	                         "x=$(" + std::string{kReadyLoop} + "); echo \"after $?\"\n");
	EXPECT_EQ(got.out, "ready\ncaught\nafter 130\n");
	EXPECT_EQ(got.status, 0);
}

TEST_F(SubshellLayerInterrupt, AnOutsidersGroupSignalEndsTheBodyAndRunsTheTrap) {
	// #445: a supervisor's killpg(TERM). The subshell had a copy and died of
	// it, the shell had its own: 143 and the trap, not the body going on.
	const outcome got = both("trap 'echo caught' TERM\nf() { :; }\n"
	                         "x=$(f; " + std::string{kReadyWait} + "; echo no);"
	                         " echo \"after $? [$x]\"\n", true, SIGTERM);
	EXPECT_EQ(got.out, "ready\ncaught\nafter 143 []\n");
	EXPECT_EQ(got.status, 0);
}

TEST_F(SubshellLayerInterrupt, ControlCDuringAPipelineRunsTheTrap) {
	// #450: the keyboard's SIGINT while a `$( )` waits on a pipeline, in the
	// layer and as the whole `$( )`.
	for (const char* pipeline : {"f; %; echo no", "%", "f; % | cat; echo no"}) {
		std::string body = pipeline;
		body.replace(body.find('%'), 1, std::string{kReadyWait} + " | cat");
		const outcome got = both("trap 'echo caught' INT\nf() { :; }\n"
		                         "x=$(" + body + "); echo \"after $? [$x]\"\n", true);
		EXPECT_EQ(got.out, "ready\ncaught\nafter 130 []\n") << body;
		EXPECT_EQ(got.status, 0) << body;
	}
}

TEST_F(SubshellLayerInterrupt, ControlCInALastStageRunsTheTrap) {
	// #347: the stage a pipeline ends with, in the layer sh gives it.
	const outcome got = both("emulate sh; trap 'echo caught' INT\n"
	                         "echo a | { read x; " + std::string{kReadyLoop} +
	                         "; echo no; }; echo \"after $? [$x]\"\n");
	EXPECT_EQ(got.out, "ready\ncaught\nafter 130 []\n");
	EXPECT_EQ(got.status, 0);
}

TEST_F(SubshellLayerInterrupt, NestedBodiesAllEnd) {
	const outcome got = both("trap 'echo caught' INT\n"
	                         "x=$(y=$(" + std::string{kReadyLoop} + "); echo inner-after);"
	                         " echo \"after $? [$x]\"\n");
	EXPECT_EQ(got.out, "ready\ncaught\nafter 130 []\n");
}

TEST_F(SubshellLayerInterrupt, WithoutATrapTheScriptDies) {
	const outcome got = both("x=$(" + std::string{kReadyLoop} + "); echo after\n");
	EXPECT_EQ(got.out, "ready\n");
	EXPECT_EQ(got.status, 128 + SIGINT);
}

TEST(SessionRun, NothingACommandStartedIsLeft) {
	// #484: a reader of a fifo nobody writes to, in the background of a shell
	// that is gone, and one in a group of its own.
	lesh::testing::temp_path scratch;
	const lesh::testing::session_output got = lesh::testing::run_in_session(
		"cd '" + scratch.dir() + "' && mkfifo done && { cat done >/dev/null 2>&1 & echo $$; } &&"
		" set -m && { cat done >/dev/null 2>&1 & } && exit 3");
	EXPECT_EQ(got.status, 3);
	const pid_t session = static_cast<pid_t>(std::atoi(got.out.c_str()));
	ASSERT_GT(session, 0) << got.out;
	EXPECT_TRUE(lesh::testing::session_members(session).empty());
}

// --- #331 phase 4: functions, eval and dot in the layer, and the lazy fork ---

TEST_F(SubshellLayerEquivalence, FunctionsEvalAndDot) {
	std::ofstream{scratch.file("small.sh")} << "echo small \"$#\"; v=1; return 4\n";
	EXPECT_EQ(run("f() { echo \"f $1-$2\"; g=1; }\n"
	              "x=$(f a b); echo \"[$x] [${g-unset}]\"\n"
	              "a=1; x=$(eval 'echo $a; a=2'); echo \"[$x] $a\"\n"
	              "x=$(. ./small.sh; echo \"st=$? v=$v\"); echo \"[$x] [${v-unset}]\"\n"
	              "x=$(h() { echo def; }; h); echo \"[$x]\"; h 2>/dev/null || echo no-h\n"
	              "r() { return 3; }; x=$(r; echo \"r=$?\"); echo \"[$x]\"\n"
	              "e() { exit 5; }; x=$(echo a; e; echo b); echo \"[$x] $?\"\n"
	              "x=$(alias q='echo aliased'\nq); echo \"[$x]\"\n")
	              .out,
	          "[f a-b] [unset]\n[1] 1\n[small 0\nst=4 v=1] [unset]\n[def]\nno-h\n"
	          "[r=3]\n[a] 5\n[aliased]\n");
}

TEST_F(SubshellLayerEquivalence, EvalParsesItsWholeStringInEitherLane) {
	// #398: the lesh preset's eval parses its operand whole, inside a layer as in
	// a forked child - while the body around it still reads line by line.
	EXPECT_EQ(run("x=$(eval 'alias q=echo\nq in' 2>/dev/null; echo \"st=$?\"); echo \"[$x]\"\n"
	              "x=$(eval 'echo a\nfi' 2>/dev/null; echo \"st=$?\"); echo \"[$x]\"\n"
	              "(eval 'echo a\nfi' 2>/dev/null; echo \"st=$?\")\n"
	              "x=$(alias p=echo\np body; eval 'alias o=echo\no no' 2>/dev/null; echo \"st=$?\"); "
	              "echo \"[$x]\"\n")
	              .out,
	          "[st=127]\n[st=1]\nst=1\n[body\nst=127]\n");
}

TEST_F(SubshellLayerEquivalence, ALateForkKeepsOrderStateAndStatus) {
	EXPECT_EQ(run("f() { :; }; T=$PWD\n"
	              "x=$(a=1; echo pre; f; cd /; ls -d .; echo \"post $a $PWD\"); echo \"[$x] [${a-unset}]\"\n"
	              "[ \"$PWD\" = \"$T\" ] && echo home\n"
	              "x=$(echo a; /bin/sh -c 'exit 6'; echo \"b $?\"; exit 2); echo \"[$x] $?\"\n"
	              "x=$(echo a; echo b | tr b B; echo c); echo \"[$x]\"\n"
	              "x=$(echo 1; (echo 2; /bin/echo 3; echo 4); echo 5); echo \"[$x]\"\n"
	              "x=$({ echo in; /bin/echo ext; } >file; echo out); echo \"[$x]\"; cat file\n"
	              "x=$(trap 'echo T; /bin/echo X' EXIT; echo body); echo \"[$x]\"\n"
	              "x=$(echo a; trap 'echo T' EXIT; /bin/echo e); echo \"[$x]\"\n"
	              "g() { echo in; /usr/bin/false; }; x=$(set -e; g; echo no); echo \"[$x] $?\"\n"
	              "x=$(echo a; exec /bin/echo b; echo c); echo \"[$x] $?\"\n"
	              "x=$(echo a; echo e >&2; echo b 2>&1); echo \"[$x]\"\n"
	              "x=$([ -t 1 ] && echo tty || echo pipe); echo $x\n"
	              "x=$(echo a; y=$(echo i; /bin/echo j); echo \"$y\"); echo \"[$x]\"\n"
	              "x=$(echo a; set -o | grep -c . >/dev/null; echo b); echo \"[$x]\"\n")
	              .out,
	          "[pre\n.\npost 1 /] [unset]\nhome\n[a\nb 6] 2\n[a\nB\nc]\n[1\n2\n3\n4\n5]\n"
	          "[out]\nin\next\n[body\nT\nX]\n[a\ne\nT]\n[in] 1\n[a\nb] 0\ne\n[a\nb]\npipe\n"
	          "[a\ni\nj]\n[a\nb]\n");
}

TEST_F(SubshellLayerEquivalence, AForkedBodyHoldsNoDescriptorOfTheShells) {
	// #132 item 4: a body that started in the layer and forked for `ls` hands
	// it 0, 1 and 2 and nothing the shell holds for itself - the layer's
	// directory, the saved descriptors, the capture's own ends - exactly what
	// a command the script runs directly sees.
	const outcome got = run("f() { :; }\n"
	                        "ls /dev/fd >direct\n"
	                        "x=$(f; a=1; cd /; ls /dev/fd); echo \"$x\" >layered\n"
	                        "x=$(f; { f; ls /dev/fd; } 2>/dev/null); echo \"$x\" >>layered\n"
	                        "x=$(f; y=$(f; ls /dev/fd); echo \"$y\"); echo \"$x\" >>layered\n"
	                        "cat direct direct direct | cmp -s - layered && echo same\n");
	EXPECT_EQ(got.out, "same\n");
}

TEST_F(SubshellLayerInterrupt, ALazilyForkedBodyEndsAsAForkedOneDoes) {
	const outcome got = both("trap 'echo caught' INT\nf() { :; }\n"
	                         "x=$(f; echo pre; " + std::string{kReadyWait} + "; echo no);"
	                         " echo \"after $? [$x]\"\n", true);
	EXPECT_EQ(got.status, 0);
}

TEST_F(SubshellLayerEquivalence, ACaptureInsideTheLayerAndJobsAfterTheFork) {
	// A `$( )` taking the #291 lanes inside the layer leaves the layer's sink
	// as it found it; a job the forked child started keeps the pipe, and its
	// output comes after what the body printed, as a forked `$( )` read it.
	EXPECT_EQ(run("b() { p=$(printf Ok | tr O o); echo \"p=$p\"; }; x=$(b); echo \"[$x]\"\n"
	              "rm -f gate; mkfifo gate\n"
	              "x=$(echo \"<$( ( (read g <gate; echo after) & ); echo now; echo >gate)>\"); echo \"$x\"\n"
	              "x=$(echo \"<$( exec 3>&1 2>/dev/null; for fd in 4 5 6 7 8 9;"
	              " do /bin/sh -c 'echo hi' 2>&$fd || echo fail; done)>\"); echo $x\n")
	              .out,
	          "[p=ok]\n<now\nafter>\n<fail\nfail\nfail\nfail\nfail\nfail>\n");
}

// --- #331 phase 5: externals and pipelines spawned from the layer ----------

TEST_F(SubshellLayerEquivalence, SpawnedCommandsSeeTheLayersEnvironmentAndDirectory) {
	EXPECT_EQ(run("mkdir -p d; : >d/inside\n"
	              "x=$(a=1; export a; /usr/bin/env | grep '^a='; echo $a); echo \"[$x] [${a-unset}]\"\n"
	              "/usr/bin/env | grep -c '^a=' || :\n"
	              "export E=outer; x=$(E=inner; /usr/bin/env | grep '^E='); echo \"[$x]\"\n"
	              "/usr/bin/env | grep '^E='\n"
	              "x=$(b=2 /usr/bin/env | grep '^b='; echo \"[${b-unset}]\"); echo \"$x\"\n"
	              "T=$PWD; x=$(cd d && ls); echo \"[$x]\"\n"
	              "x=$(cd d; ls; cd ..; ls -d d); echo \"[$x]\"\n"
	              "[ \"$PWD\" = \"$T\" ] && echo home\n")
	              .out,
	          "[a=1\n1] [unset]\n0\n[E=inner]\nE=outer\nb=2\n[unset]\n[inside]\n[inside\nd]\n"
	          "home\n");
}

TEST_F(SubshellLayerEquivalence, SpawnedCommandsKeepOrderStatusAndErrors) {
	EXPECT_EQ(run("f() { :; }\n"
	              "x=$(echo a; /bin/echo b; echo c; printf 'd\\n' | tr d D; echo e); echo \"[$x]\"\n"
	              "x=$(/bin/echo first; echo second); echo \"[$x]\"\n"
	              "x=$(for p in a/x b/y; do basename $p; done); echo \"[$x]\"\n"
	              "x=$(f; /bin/sh -c 'echo out; echo err >&2' 2>&1; echo z); echo \"[$x]\"\n"
	              "x=$(f; /bin/sh -c 'exit 7'; echo \"st=$?\"); echo \"[$x]\"\n"
	              "x=$(f; /bin/sh -c 'kill -TERM $$'; echo \"st=$?\"); echo \"[$x]\"\n"
	              "x=$(set -e; /bin/echo a; /usr/bin/false; echo no); echo \"[$x] $?\"\n"
	              "{ x=$(f; nosuch_command_331; echo \"st=$?\"); } 2>/dev/null; echo \"[$x]\"\n"
	              "x=$(f; /bin/sh -c '[ -t 1 ] && echo tty || echo pipe'); echo $x\n"
	              "x=$(f; { /bin/echo in; } >file; /bin/echo out); echo \"[$x]\"; cat file\n"
	              "x=$(f; seq 1 30000; echo end); echo ${#x}\n"
	              "x=$(a=1; printf '%s\\n' x y | grep y; echo \"$a $?\"); echo \"[$x]\"\n")
	              .out,
	          "[a\nb\nc\nD\ne]\n[first\nsecond]\n[x\ny]\n[out\nerr\nz]\n[st=7]\n[st=143]\n"
	          "[a] 1\n[st=127]\npipe\n[out]\nin\n168897\n[y\n1 0]\n");
}

TEST_F(SubshellLayerEquivalence, ThePathTheBodySetIsTheOneSearched) {
	// The lane's private cache is keyed on PATH's value (#425): two bodies
	// with two PATHs find two commands of one name, and the shell neither.
	EXPECT_EQ(run("mkdir -p a b\n"
	              "printf '#!/bin/sh\\necho in-a\\n' >a/tool; printf '#!/bin/sh\\necho in-b\\n' >b/tool\n"
	              "chmod +x a/tool b/tool\n"
	              "x=$(PATH=$PWD/a:$PATH; tool; echo $?); echo \"[$x]\"\n"
	              "x=$(PATH=$PWD/b:$PATH; tool; echo $?); echo \"[$x]\"\n"
	              "x=$(PATH=$PWD/a:$PATH; tool; PATH=$PWD/b; tool); echo \"[$x]\"\n"
	              "x=$(PATH=/nonexistent; tool 2>/dev/null; echo $?); echo \"[$x]\"\n"
	              "tool 2>/dev/null || echo \"none $?\"\n")
	              .out,
	          "[in-a\n0]\n[in-b\n0]\n[in-a\nin-b]\n[127]\nnone 127\n");
}

TEST_F(SubshellLayerEquivalence, UnderATrapTheCommandsSignalIsTheSubshells) {
	// yash's sigint1-p.tst "cmdsub, other, command -> keep": the command signals
	// its parent, which was a subshell whose traps were reset - so the subshell
	// died and the shell's trap never ran. Since #434 the layer spawns it under
	// a spawn_signal_window and answers the same, in all three lanes. Of two sent
	// at once Darwin gives the first; Linux gives the lowest when both are pending,
	// to a forked subshell as well, so there the first is taken before the second.
#if defined(__APPLE__)
	const std::string first_taken;
#else
	const std::string first_taken = "eval \"$TAKEN\"; ";
#endif
	EXPECT_EQ(run("exec 2>/dev/null\n"
	              "trap 'echo trapped; trap - INT' INT\n"
	              "x=$(/bin/sh -c 'kill -s INT $PPID; eval \"$TAKEN\"'; echo not printed); s=$?; echo \"[$x] $s\"\n"
	              "f() { :; }\n"
	              "x=$(f; /bin/sh -c 'kill -s INT $PPID; eval \"$TAKEN\"'; echo not printed); s=$?; echo \"[$x] $s\"\n"
	              "trap 'echo trapped-term' TERM\n"
	              "x=$(f; /bin/sh -c 'kill -s TERM $PPID; eval \"$TAKEN\"' | cat; echo not printed); s=$?;"
	              " echo \"[$x] $s\"\n"
	              "trap 'echo trapped-hup' HUP\n"
	              "x=$(:; /bin/sh -c 'kill -s HUP $PPID; eval \"$TAKEN\"'; echo not printed); s=$?; echo \"[$x] $s\"\n"
	              "trap 'echo trapped-usr1' USR1\n"
	              "x=$(:; /bin/sh -c 'kill -s USR1 $PPID; " + first_taken + "kill -s HUP $PPID; eval \"$TAKEN\"'; echo not printed);"
	              " s=$?; echo \"[$x] $s\"\n"
	              "echo end\n")
	              .out,
	          "[] 130\n[] 130\n[] 143\n[] 129\n[] " + std::to_string(128 + SIGUSR1) + "\nend\n");
}

TEST_F(SubshellLayerEquivalence, ASenderBelowTheCommandOrGoneIsTheCommands) {
	// A grandchild that has exited by the time the command ends, one that
	// outlives the command, and a pipeline stage's: asked at the delivery,
	// each is below the command (#450). Fifos order the
	// second: the command goes on only once its grandchild has signalled, and
	// the grandchild lives until the script releases it, after the `$( )`.
	EXPECT_EQ(run("exec 2>/dev/null\n"
	              "rm -f sent release; mkfifo sent release\n"
	              "trap 'echo trapped' USR1\n"
	              "x=$(:; /bin/sh -c 'p=$PPID; export p; /bin/sh -c \"kill -s USR1 $p; eval \\\"\\$TAKEN\\\"\"; echo child';"
	              " echo not printed); s=$?; echo \"[$x] $s\"\n"
	              "x=$(:; /bin/sh -c 'p=$PPID; (exec >&-; kill -s USR1 $p; echo >sent;"
	              " read r <release) & read r <sent; sleep 0.5';"
	              " echo not printed); s=$?; echo \"[$x] $s\"; echo >release\n"
	              "x=$(:; /bin/sh -c 'kill -s USR1 $PPID; eval \"$TAKEN\"' | cat; echo not printed); s=$?;"
	              " echo \"[$x] $s\"\n"
	              "echo end\n")
	              .out,
	          "[child] " + std::to_string(128 + SIGUSR1) + "\n[] " + std::to_string(128 + SIGUSR1) +
	              "\n[] " + std::to_string(128 + SIGUSR1) + "\nend\n");
}

TEST_F(SubshellLayerEquivalence, ADefaultIgnoreOrIgnoredSignalFromTheCommandDoesNothing) {
	// The subshell's default action for WINCH and CHLD discards them, and it
	// kept an ignore: the body goes on, and the trap does not run for them. A
	// command's exit still gives the shell its SIGCHLD, as the subshell's did.
	EXPECT_EQ(run("exec 2>/dev/null\n"
	              "trap 'echo trapped-winch' WINCH\n"
	              "x=$(:; /bin/sh -c 'kill -s WINCH $PPID; eval \"$TAKEN\"'; echo printed); s=$?; echo \"[$x] $s\"\n"
	              "trap 'echo trapped-chld' CHLD\n"
	              "x=$(:; /bin/sh -c 'kill -s CHLD $PPID'; echo printed); s=$?; echo \"[$x] $s\"\n"
	              "trap - CHLD\n"
	              "trap '' HUP\n"
	              "x=$(:; /bin/sh -c 'kill -s HUP $PPID; eval \"$TAKEN\"'; echo printed); s=$?; echo \"[$x] $s\"\n")
	              .out,
	          "[printed] 0\ntrapped-chld\n[printed] 0\n[printed] 0\n");
}

TEST_F(SubshellLayerEquivalence, AnOutsidersSignalStillRunsTheTrap) {
	// Sent to the shell by a job, not by the command in `$( )`: the shell's
	// trap runs after the substitution, which goes on, in every lane - the
	// pending ones in signal order.
	// Two fifos order it: the job signals once the body is running, and the
	// body (an external `cat`, as the `sleep` it was) ends once it has. A
	// writer sends a line, never just opens and closes: on macOS a reader whose
	// open returns after that close waits for ever.
	EXPECT_EQ(run("me=$$\n"
	              "rm -f up done; mkfifo up done\n"
	              "trap 'echo trapped-usr1' USR1\n"
	              "trap 'echo trapped-term' TERM\n"
	              "( read r <up; kill -s USR1 $me; kill -s TERM $me; echo >done ) &\n"
	              "x=$(:; echo >up; cat done >/dev/null; echo printed); s=$?; echo \"[$x] $s\"\n"
	              "wait\n")
	              .out,
	          SIGTERM < SIGUSR1 ? "trapped-term\ntrapped-usr1\n[printed] 0\n"
	                            : "trapped-usr1\ntrapped-term\n[printed] 0\n");
}

TEST_F(SubshellLayerEquivalence, AnOutsiderGoneBeforeTheCommandEndsStillRunsTheTrap) {
	// #450: `/bin/kill` from elsewhere, exited and reaped before the command
	// ends, in every wait that holds a window: a pipeline in a `$( )`, one that
	// is the whole `$( )`, one in a `( )`, a command in a `( )`, and one whose
	// output is closed while it runs on. The command says `up` when it is
	// running, and ends once the job says its kill is over.
	const std::string wait = "/bin/sh -c 'echo >up; read r <done'";
	const std::string quiet = "/bin/sh -c 'exec >&-; echo >up; read r <done'";
	for (const auto& [line, expected] : std::initializer_list<std::pair<std::string, const char*>>{
		     {"x=$(:; " + wait + " | cat; echo printed); echo \"[$x] $?\"", "trapped\n[printed] 0\n"},
		     {"x=$(" + wait + " | cat); echo \"[$x] $?\"", "trapped\n[] 0\n"},
		     {"(" + wait + " | cat; echo printed); echo $?", "printed\ntrapped\n0\n"},
		     {"(" + wait + "; echo printed); echo $?", "printed\ntrapped\n0\n"},
		     {"x=$(:; " + quiet + "; echo printed); echo \"[$x] $?\"", "trapped\n[printed] 0\n"},
		     {"x=$(:; " + wait + "; echo printed); echo \"[$x] $?\"", "trapped\n[printed] 0\n"}})
		EXPECT_EQ(run("me=$$\nrm -f up done; mkfifo up done\ntrap 'echo trapped' TERM\n"
		              "( read r <up; /bin/kill -s TERM $me; echo >done ) &\n" +
		              line + "\n")
		              .out,
		          expected)
			<< line;
}

TEST_F(SubshellLayerEquivalence, TheInteractiveDefaultsAreTheSubshells) {
	// `-i` with no terminal: INT caught, QUIT and TERM ignored - and dropped by
	// the subshell, which the command's `kill $PPID` killed (yash's sig*5-p
	// "cmdsub keep -> keep"). An outsider's QUIT and TERM are still ignored.
	const std::string home = "HOME='" + scratch.dir() + "' XDG_CONFIG_HOME='" + scratch.dir() + "' ";
	const std::string script =
		"unsetopt autocd 2>/dev/null\n"
		"x=$(:; /bin/sh -c 'kill -s QUIT $PPID; eval \"$TAKEN\"'; echo not printed); s=$?; echo \"quit [$x] $s\"\n"
		"x=$(:; /bin/sh -c 'kill -s TERM $PPID; eval \"$TAKEN\"'; echo not printed); s=$?; echo \"term [$x] $s\"\n"
		"x=$(:; /bin/sh -c 'kill -s INT $PPID; eval \"$TAKEN\"'; echo not printed); s=$?; echo \"int [$x] $s\"\n"
		"x=$(:; /bin/sh -c 'kill -s TERM $PPID; eval \"$TAKEN\"' | cat; echo no); s=$?; echo \"pipe [$x] $s\"\n"
		"me=$$\n"
		"rm -f up done; mkfifo up done\n"
		"( read r <up; kill -s TERM $me; kill -s QUIT $me; echo >done ) &\n"
		"x=$(:; echo >up; cat done >/dev/null; echo printed); s=$?; echo \"outside [$x] $s\"\n"
		"wait\necho end\n";
	const std::string expected = "quit [] 131\nterm [] 143\nint [] 130\npipe [] 143\n"
	                             "outside [printed] 0\nend\n";
	for (const char* lane : {"LESH_SUBSHELL=fork ", "LESH_SPAWN=fork ", ""}) {
		const outcome got = run_in(script, (home + lane).c_str(), "-i");
		EXPECT_EQ(got.out, expected) << lane;
		EXPECT_EQ(got.status, 0) << lane;
	}
}

TEST_F(SubshellLayerEquivalence, TheBodysLastCommandSignalsTheShellAsAnExecdOneDid) {
	// #438: the forked body exec'd its last command (#306), so that command's
	// parent was the shell and the shell's trap ran for its `kill $PPID`, as in
	// dash and zsh - no window for it. A pipeline's stages had the subshell as
	// their parent, which died: 128+signo, no trap, in the #291 lane as well.
	EXPECT_EQ(run("exec 2>/dev/null\n"
	              "trap 'echo trapped' INT\n"
	              "x=$(/bin/sh -c 'kill -s INT $PPID; eval \"$TAKEN\"' | cat); s=$?; echo \"[$x] $s\"\n"
	              "x=$(echo pre | /bin/sh -c 'cat; kill -s INT $PPID; eval \"$TAKEN\"'); s=$?; echo \"[$x] $s\"\n"
	              "x=$(/bin/sh -c 'kill -s INT $PPID; eval \"$TAKEN\"'); s=$?; echo \"[$x] $s\"\n"
	              "f() { :; }\n"
	              "x=$(f; /bin/sh -c 'kill -s INT $PPID; eval \"$TAKEN\"'); s=$?; echo \"[$x] $s\"\n"
	              "trap 'echo trapped-usr1' USR1\n"
	              "x=$(f; /bin/sh -c 'kill -s USR1 $PPID; eval \"$TAKEN\"; echo out'); s=$?; echo \"[$x] $s\"\n"
	              "x=$(f; true && /bin/sh -c 'kill -s USR1 $PPID; eval \"$TAKEN\"'); s=$?; echo \"[$x] $s\"\n"
	              "x=$(f; /bin/sh -c 'kill -s USR1 $PPID; eval \"$TAKEN\"'; echo after); s=$?; echo \"[$x] $s\"\n"
	              "echo end\n")
	              .out,
	          "[] 130\n[pre] 130\ntrapped\n[] 0\ntrapped\n[] 0\ntrapped-usr1\n[out] 0\n"
	          "trapped-usr1\n[] 0\n[] " + std::to_string(128 + SIGUSR1) + "\nend\n");
}

TEST_F(SubshellLayerEquivalence, AutocdAndTheNotFoundHandlerAgreeAcrossLanes) {
	// #437, interactive (autocd is), with zsh's order: a command found on
	// PATH runs even with a directory of its name here; autocd only when the
	// search finds nothing; the handler only for a name not found.
	const std::string home = "HOME='" + scratch.dir() + "' XDG_CONFIG_HOME='" + scratch.dir() + "' ";
	ASSERT_EQ(::mkdir(scratch.file("somedir").c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(scratch.file("bin").c_str(), 0755), 0);
	ASSERT_EQ(::mkdir(scratch.file("tool437").c_str(), 0755), 0);
	{
		std::ofstream{scratch.file("bin/tool437")} << "#!/bin/sh\necho tool\n";
	}
	ASSERT_EQ(::chmod(scratch.file("bin/tool437").c_str(), 0755), 0);
	const std::string script =
		"setopt autocd\nPATH=$PWD/bin:$PATH\nhere=$PWD\n"
		"x=$(somedir; pwd); echo \"1 ${x#$here}\"\n"
		"x=$(:; somedir; pwd); echo \"2 ${x#$here}\"\n"
		"x=$(:; ./somedir; pwd); echo \"3 ${x#$here}\"\n"
		"x=$(tool437; pwd); [ \"$x\" = \"tool\n$here\" ] && echo '4 tool, here'\n"
		"x=$(:; tool437); echo \"5 $x\"\n"
		"[ \"$PWD\" = \"$here\" ] && echo same\n"
		"command_not_found_handler() { echo \"cnf $*\"; v=set; return 5; }\n"
		"x=$(nosuch_437 a); echo \"6 $? [$x] ${v-unset}\"\n"
		"x=$(:; nosuch_437 b; echo st=$?); echo \"7 [$x]\"\n"
		"x=$(nosuch_437 c | cat); echo \"8 [$x]\"\n"
		"x=$(:; tool437 | cat; echo st=$?); echo \"9 [$x]\"\n"
		"echo end\n";
	const std::string expected = "1 /somedir\n2 /somedir\n3 /somedir\n4 tool, here\n5 tool\nsame\n"
	                             "6 5 [cnf nosuch_437 a] unset\n7 [cnf nosuch_437 b\nst=5]\n"
	                             "8 [cnf nosuch_437 c]\n9 [tool\nst=0]\nend\n";
	for (const char* lane : {"LESH_SUBSHELL=fork ", "LESH_SPAWN=fork ", ""}) {
		const outcome got = run_in(script, (home + lane).c_str(), "-i");
		EXPECT_EQ(got.out, expected) << lane;
		EXPECT_EQ(got.status, 0) << lane;
	}
}

TEST_F(SubshellLayerEquivalence, WithoutATrapAKilledParentIsTheShellInTheSpawnLane) {
	// The owner's open question on #331 phase 5, documented per lane: a command
	// spawned from the layer has this shell as its parent, so `kill $PPID` with
	// the default disposition ends the shell; under either fork switch it ends
	// the subshell and the script goes on.
	const std::string script =
		"exec 2>/dev/null\nx=$(/bin/sh -c 'kill -s TERM $PPID'; echo not printed); echo \"after $?\"\n";
	for (const char* lane : {"LESH_SUBSHELL=fork ", "LESH_SPAWN=fork "}) {
		const outcome forked = run_in(script, lane, "");
		EXPECT_EQ(forked.out, "after 143\n") << lane;
		EXPECT_EQ(forked.status, 0) << lane;
	}
	const outcome spawned = run_in(script, "", "");
	EXPECT_EQ(spawned.out, "");
	EXPECT_EQ(spawned.status, 128 + SIGTERM);
}

TEST_F(SubshellLayerInterrupt, ASpawnedCommandEndsTheBodyAsAForkedOneDoes) {
	const outcome trapped = both("trap 'echo caught' INT\nf() { :; }\n"
	                             "x=$(f; " + std::string{kReadyWait} + "; echo no);"
	                             " echo \"after $? [$x]\"\n", true);
	EXPECT_EQ(trapped.out, "ready\ncaught\nafter 130 []\n");
	const outcome died = both("f() { :; }\nx=$(f; " + std::string{kReadyWait} + "; echo no); echo after\n", true);
	EXPECT_EQ(died.out, "ready\n");
	EXPECT_EQ(died.status, 128 + SIGINT);
}

// --- #331 phase 6: a `( )` with no terminal runs in a layer -----------------

TEST_F(SubshellLayerLane, ParenthesesRunInTheLayer) {
	const std::string before = shell_state::physical_working_directory().c_str();
	EXPECT_EQ(layered_parentheses("a=1; set -- p q; (a=2; b=3; cd /; set -- x; f() { :; };"
	                              " readonly ro=1; export EX=1; alias q=r; umask 077); one=$1"),
	          1u);
	EXPECT_EQ(forked, 0u);
	EXPECT_EQ(value_of("a"), "1");
	EXPECT_EQ(value_of("b"), "<unset>");
	EXPECT_EQ(value_of("ro"), "<unset>");
	EXPECT_EQ(value_of("EX"), "<unset>");
	EXPECT_EQ(value_of("one"), "p");
	EXPECT_FALSE(state.has_function("f"));
	EXPECT_EQ(std::string{shell_state::physical_working_directory().c_str()}, before);
	const mode_t mask = ::umask(022);
	::umask(mask);
	EXPECT_NE(mask, 077);
}

TEST_F(SubshellLayerLane, NestedParenthesesAreLayersInsideTheFirst) {
	// Only the outermost counts: the inner ones are layers of a layer.
	EXPECT_EQ(layered_parentheses("x=1; (x=2; (x=3; (exit 4)); y=$?; [ $x = 2 ] && [ $y = 4 ]); z=$?"),
	          1u);
	EXPECT_EQ(value_of("x"), "1");
	EXPECT_EQ(value_of("y"), "<unset>");
	EXPECT_EQ(value_of("z"), "0");
	EXPECT_EQ(layered_parentheses("(:); (:); x=$( (:) )"), 2u);
}

TEST_F(SubshellLayerLane, StatusAndUnwindsStopAtTheParentheses) {
	EXPECT_EQ(layered_parentheses("(exit 3)"), 1u);
	EXPECT_EQ(last_status, 3);
	EXPECT_EQ(layered_parentheses("(set -e; false; a=no); s=$?"), 1u);
	EXPECT_EQ(value_of("s"), "1");
	EXPECT_FALSE(state.opts().exit_on_error);
	EXPECT_EQ(layered_parentheses("f() { (return 5); r=$?; }; f"), 1u);
	EXPECT_EQ(value_of("r"), "5");
	EXPECT_EQ(layered_parentheses("for i in 1 2; do (break); done"), 2u);
	EXPECT_EQ(value_of("i"), "2");
	EXPECT_EQ(layered_parentheses("e() { exit 6; }; (e; a=no); s=$?"), 1u);
	EXPECT_EQ(value_of("s"), "6");
	EXPECT_EQ(layered_parentheses("(trap 'w=t' EXIT; :); t=${w-unset}"), 1u);
	EXPECT_EQ(value_of("t"), "unset");
}

TEST_F(SubshellLayerLane, CommandsInsideAreSpawnedNotForked) {
	EXPECT_EQ(layered_parentheses("(cd / && /usr/bin/true; /usr/bin/true); s=$?"), 1u);
	EXPECT_EQ(spawned, 2u);
	EXPECT_EQ(forked, 0u);
	EXPECT_EQ(layered_parentheses("(echo a | /usr/bin/tr a b >/dev/null; /bin/sh -c 'exit 7'); s=$?"),
	          1u);
	EXPECT_EQ(spawned, 2u);
	EXPECT_EQ(forked, 0u);
	EXPECT_EQ(value_of("s"), "7");
}

TEST_F(SubshellLayerLane, WhatTheLayerCannotCarryForksTheParentheses) {
	EXPECT_EQ(layered_parentheses("(a=1; exec /bin/sh -c 'exit 4'); s=$?"), 1u);
	EXPECT_EQ(forked, 1u);
	EXPECT_EQ(value_of("s"), "4");
	EXPECT_EQ(layered_parentheses("(ulimit -n 64; exit 2); s=$?"), 1u);
	EXPECT_EQ(forked, 1u);
	EXPECT_EQ(value_of("s"), "2");
}

TEST_F(SubshellLayerLane, ParenthesesNestPastTheLayerCap) {
	// 70 levels in this process: the 65th forks out of the 64th layer (one
	// fork, not 70 - this runs on the debug binary), and the rest are layers
	// of that child, whose status comes back through every boundary.
	std::string script;
	for (int i = 0; i < 70; ++i)
		script += "( a=" + std::to_string(i) + "; ";
	script += "exit 3";
	for (int i = 0; i < 70; ++i)
		script += " )";
	script += "; s=$?";
	EXPECT_EQ(layered_parentheses(script), 1u);
	EXPECT_EQ(forked, 1u);
	EXPECT_EQ(value_of("s"), "3");
	EXPECT_EQ(value_of("a"), "<unset>");
}

TEST_F(SubshellLayerLane, WhatKeepsTheForkOfTheParentheses) {
	EXPECT_EQ(layered_parentheses("{ set -x; (a=1); set +x; } 2>/dev/null"), 0u);
	EXPECT_EQ(layered_parentheses("trap 'echo z' ZERR; (a=1); trap - ZERR"), 0u);
	// A job and a pipeline stage: the child is forked first, and the `( )`
	// replaces it (#306).
	EXPECT_EQ(layered_parentheses("(a=1) & wait"), 0u);
	EXPECT_EQ(layered_parentheses("(a=1) | :"), 0u);
	state.set_subshells_in_layer(false);
	EXPECT_EQ(layered_parentheses("(a=1)"), 0u);
	state.set_subshells_in_layer(true);
}

// #439: in a plain `( )` fd 1 is the shell's own, as it was the forked
// child's, so a builtin refused in a `$( )` only because its output or its
// question would miss the capture runs in the layer. Inside a `$( )` - one in
// the `( )` included - it still forks: the rule follows the innermost layer.
TEST_F(SubshellLayerLane, BuiltinsWritingARealStandardOutputStayInAPlainLayer) {
	for (const char* body :
	     {"type cd", "command -v cd", "command -V cd", "trap", "trap -p", "set", "set -o",
	      "set +o", "export", "export -p", "readonly -p", "alias", "alias q=r; alias q",
	      "alias -g g=h", "hash", "hash -l", "umask", "umask -S", "ulimit -n", "kill -l",
	      "help", "test -t 1", "[ -t 1 ]", "[[ -t 1 ]]", "echo k >/dev/stdout",
	      "echo l >/dev/fd/1", "print -c a b", "print -u 1 x",
	      "read -e v <<< w", "read -E v <<< w", "whence -v cd"}) {
		// Quiet: the listings run in this process. A redirection of fd 1
		// puts no sink in place, so the builtin is asked what it is asked
		// with the shell's own fd 1.
		const std::string src = std::string{"({ "} + body + "; } >/dev/null 2>&1; a=1)";
		EXPECT_EQ(layered_parentheses(src), 1u) << src;
		EXPECT_EQ(forked, 0u) << src;
	}
	EXPECT_EQ(value_of("q"), "<unset>");
	EXPECT_EQ(value_of("a"), "<unset>");
}

TEST_F(SubshellLayerLane, InsideACaptureTheyStillFork) {
	for (const char* body : {"trap", "set", "set -o", "export -p",
	                         "alias", "umask", "ulimit -n", "kill -l", "test -t 1",
	                         "print -c a b", "read -e v <<< w"}) {
		// A `$( )` of its own, and one inside a `( )`: the innermost layer is
		// the capture in both.
		// `; :` so the body is not one pure builtin, which runs in the shell
		// with no layer at all (#291).
		const std::string own = std::string{"x=$("} + body + "; :)";
		(void)layered(own);
		EXPECT_EQ(forked, 1u) << own;
		const std::string nested = std::string{"(x=$("} + body + "; :); a=1)";
		EXPECT_EQ(layered_parentheses(nested), 1u) << nested;
		EXPECT_EQ(forked, 1u) << nested;
	}
	// A `( )` inside the `$( )` is the capture's too.
	(void)layered("x=$( (umask 022; umask) )");
	EXPECT_EQ(forked, 1u);
	EXPECT_EQ(value_of("x"), "022");
	// type and command -v write through the sink.
	(void)layered("x=$( (type cd) )");
	EXPECT_EQ(forked, 0u);
	EXPECT_EQ(value_of("x"), "cd is a shell builtin");
	// fd 1 sent elsewhere around a group inside the capture stands the sink
	// aside before the builtin is asked: fd 1 is real again, nothing forks.
	(void)layered("x=$({ type cd; } >/dev/null; echo y)");
	EXPECT_EQ(forked, 0u);
	EXPECT_EQ(value_of("x"), "y");
}

TEST_F(SubshellLayerLane, WhatIsRefusedForAnotherReasonStillForksAPlainLayer) {
	// The history, the process's own times, an option the layer does not
	// scope, the parent's jobs.
	for (const char* body : {"print -s x", "times", "set -o monitor", "wait"}) {
		const std::string src = std::string{"({ "} + body + "; } >/dev/null 2>&1; a=1)";
		EXPECT_EQ(layered_parentheses(src), 1u) << src;
		EXPECT_EQ(forked, 1u) << src;
	}
}

TEST_F(SubshellLayerEquivalence, ParenthesesHandBackTheState) {
	EXPECT_EQ(run("T=$PWD; a=1; set -- p q r\n"
	              "(a=2; cd /; set -- s t; shift; readonly ro=1; export EX=x; echo \"$a $PWD $1 $#\")\n"
	              "echo \"$a $# $1 ${ro-unset} ${EX-unset}\"\n"
	              "[ \"$PWD\" = \"$T\" ] && echo home\n"
	              "(g() { echo def; }; g); g 2>/dev/null || echo no-g\n"
	              "x=1; (x=2; (echo $x; x=3); echo $x); echo $x\n"
	              "m=$(umask); (umask 077); [ \"$(umask)\" = \"$m\" ] && echo umask-back\n"
	              "(export EE=1); /usr/bin/env | grep -c '^EE=' || :\n"
	              "(exec 3>f3); { echo hi >&3; } 2>/dev/null || echo fd3-closed\n"
	              "(exec >f; echo x); echo \"file: $(cat f)\"\n"
	              "(PATH=/nonexistent; ls 2>/dev/null; echo \"ls $?\"); ls / >/dev/null && echo ls-back\n")
	              .out,
	          "2 / t 1\n1 3 p unset unset\nhome\ndef\nno-g\n2\n2\n1\numask-back\n0\nfd3-closed\n"
	          "file: x\nls 127\nls-back\n");
}

// #439: the listings and fd-1 questions a plain `( )` now answers in its
// layer write what the forked child wrote, in order with what is around them.
TEST_F(SubshellLayerEquivalence, ParenthesesListAndAskOnTheRealStandardOutput) {
	const outcome got = run("myv=1; export MYX=2; alias ll='ls -l'\n"
	                        "trap 'echo t' USR1; trap 'echo e' EXIT\n"
	                        "echo a; (type cd; command -v cd; command -V cd); echo b\n"
	                        "(command -v no_such_cmd_x || echo none)\n"
	                        "(trap); (trap -p USR1); (trap 'echo sub' EXIT; trap)\n"
	                        "(set) >f; grep '^myv=' f\n"
	                        "(set +o) >f; grep -c . f >/dev/null && echo opts\n"
	                        "(export -p) >f; grep -c MYX f\n"
	                        "(alias; alias ll; alias q=r; alias q); alias q 2>/dev/null || echo no-q\n"
	                        "(umask; umask -S); (ulimit -n) >f; [ -s f ] && echo limit\n"
	                        "(kill -l 9)\n"
	                        "(test -t 1 && echo tty || echo notty)\n"
	                        "(echo k >/dev/stdout; echo l >/dev/fd/1)\n"
	                        "(hash -r; hash)\n"
	                        "x=$( (type cd; command -v cd) ); echo \"[$x]\"\n"
	                        "(x=$(trap; command -v cd); echo \"[$x]\")\n"
	                        "(echo before; type cd >&2) 2>&1\n"
	                        "(type cd; exit 3); echo \"st $?\"\n");
	EXPECT_NE(got.out.find("a\ncd is a shell builtin\ncd\n"), std::string::npos) << got.out;
	EXPECT_NE(got.out.find("[cd is a shell builtin\ncd]\n"), std::string::npos) << got.out;
	EXPECT_NE(got.out.find("notty\nk\nl\n"), std::string::npos) << got.out;
	EXPECT_NE(got.out.find("st 3\n"), std::string::npos) << got.out;
}

TEST_F(SubshellLayerEquivalence, ParenthesesPrintReadAndWhence) {
	(void)run("(whence -v cd; which cd) 2>&1\n"
	          "(print -c a b c; print -C 2 a b c d; print -u1 one; print -u 2 two) 2>&1\n"
	          "(read -e v <<< echoed; echo \"[$v]\"; read -E w <<< both; echo \"[$w]\") 2>&1\n");
}

TEST_F(SubshellLayerEquivalence, ParenthesesStatusExitAndTraps) {
	EXPECT_EQ(run("(exit 3); echo $?\n"
	              "(exit 300); echo $?\n"
	              "(set -e; false; echo no); echo \"st=$?\"\n"
	              "(trap 'echo t' EXIT; :); echo after\n"
	              "(trap 'echo T; exit 7' EXIT; echo body); echo $?\n"
	              "( (echo nested; exit 4); echo \"inner $?\"); echo \"outer $?\"\n"
	              "e() { exit 5; }; (e; echo no); echo \"fn $?\"\n"
	              "f() { (return 7); echo \"ret $?\"; }; f\n"
	              "for i in 1 2; do (break); echo \"i=$i\"; done\n"
	              "(false) || echo or-ok\n"
	              "! (true); echo \"neg $?\"\n"
	              "trap 'echo parent-exit' EXIT\n"
	              "(echo inside); echo outside\n"
	              "set -e; (false); echo not-reached\n")
	              .out,
	          "3\n44\nst=1\nt\nafter\nbody\nT\n7\nnested\ninner 4\nouter 0\nfn 5\nret 7\ni=1\ni=2\n"
	          "or-ok\nneg 1\ninside\noutside\nparent-exit\n");
}

TEST_F(SubshellLayerEquivalence, ParenthesesAndTheCommandsInThem) {
	EXPECT_EQ(run("mkdir -p d; : >d/inside\n"
	              "(cd d; ls); (cd /tmp && pwd)\n"
	              "(/bin/echo ext; echo b | tr b B); echo \"pipe $?\"\n"
	              "(sh -c 'exit 6'); echo $?\n"
	              "(printf 'a\\nb\\n' | while read l; do echo \"<$l>\"; done)\n"
	              "(a=1; export a; /usr/bin/env | grep '^a='); /usr/bin/env | grep -c '^a=' || :\n"
	              "(exec /bin/echo exec-ok; echo no)\n"
	              "(echo a; /bin/echo b; echo c) >out; cat out\n"
	              "(echo err >&2; /bin/sh -c 'echo err2 >&2') 2>&1\n"
	              "(x=$(/bin/echo in-cs; echo more); echo \"[$x]\")\n"
	              "(sleep 0.1 &); echo bg-ok\n"
	              "(cat <<EOF\nhere\nEOF\n)\n"
	              "(echo $$) | grep -q \"^$$\\$\" && echo pid-same\n")
	              .out,
	          "inside\n/tmp\next\nB\npipe 0\n6\n<a>\n<b>\na=1\n0\nexec-ok\na\nb\nc\nerr\nerr2\n"
	          "[in-cs\nmore]\nbg-ok\nhere\npid-same\n");
}

TEST_F(SubshellLayerEquivalence, ParenthesesUnderATrap) {
	// A command signalling its parent signals the subshell the layer stands
	// for: it ends with 128+signo and the shell's trap never runs for it
	// (#434). An outsider's signal runs the trap, after the `( )`.
	EXPECT_EQ(run("exec 2>/dev/null\n"
	              "trap 'echo trapped-int' INT\n"
	              "trap 'echo trapped-term' TERM\n"
	              "(/bin/sh -c 'kill -s INT $PPID; eval \"$TAKEN\"'; echo not printed); echo \"int $?\"\n"
	              "(:; /bin/sh -c 'kill -s TERM $PPID; eval \"$TAKEN\"' | cat; echo not printed); echo \"pipe $?\"\n"
	              "( (/bin/sh -c 'kill -s TERM $PPID; eval \"$TAKEN\"'; echo not printed); echo \"inner $?\");"
	              " echo \"outer $?\"\n"
	              "me=$$\n"
	              "rm -f up done; mkfifo up done\n"
	              "(read r <up; kill -s TERM $me; echo >done) &\n"
	              "(:; echo >up; cat done >/dev/null; echo printed); echo \"outsider $?\"\n"
	              "wait\n"
	              "trap - INT TERM\n"
	              "(trap 'echo sub-int' INT; /bin/sh -c 'kill -s INT $PPID; eval \"$TAKEN\"'; echo after-kill);"
	              " echo \"subtrap $?\"\n")
	              .out,
	          "int 130\npipe 143\ninner 143\nouter 0\nprinted\ntrapped-term\noutsider 0\n"
	          "sub-int\nafter-kill\nsubtrap 0\n");
}

TEST_F(SubshellLayerEquivalence, ASigintTheBodySendsToTheShellIsTheShells) {
	// `kill -INT $$` from a lazily forked child (the kill builtin forks the
	// body): the child lives on, so the SIGINT was not the group's keyboard
	// interrupt. The trap runs after the `( )`, which ends as it would have.
	// The bare `exit` in the trap gives zsh's 2; run() compares sh and bash,
	// where it is the status from before the trap, between the lanes.
	EXPECT_EQ(run("trap 'echo trapped $?' INT\n"
	              "k() (trap 'sleep 0' EXIT; (trap 'sleep 0' EXIT; command kill \"$@\"))\n"
	              "(exit 1); k -INT $$; echo \"st=$?\"\n"
	              "trap '(exit 2); exit' INT\n"
	              "(exit 1); k -INT $$; echo not reached\n"),
	          (outcome{"trapped 0\nst=0\n", 2}));
}

TEST_F(SubshellLayerEquivalence, ASigintSentRightBehindTheForkHasASender) {
	// The child is often there before the shell runs again. Its SIGINT was then
	// taken for a key and passed on to it, and the status was 130. Under enough
	// load 5 of 100 went wrong, so many tries in one script.
	std::string script = "trap 'n=$((n + 1))' INT\nk() (command kill -INT $$; exit 3)\nn=0 bad=0\n"
	                     "for i in {1..300}; do k; [ $? = 3 ] || bad=$((bad + 1)); done\necho $n $bad\n";
	EXPECT_EQ(run(script).out, "300 0\n");
}

TEST_F(SubshellLayerEquivalence, WithoutATrapAKilledParentIsTheShellInParentheses) {
	// The divergence #331 phase 5 accepted (spec R08), now for `( )`: a
	// command spawned from the layer has this shell as its parent, so `kill
	// $PPID` with the default disposition ends the shell; under either fork
	// switch it ends the subshell and the script goes on.
	const std::string script =
		"exec 2>/dev/null\n(/bin/sh -c 'kill -s TERM $PPID'; echo not printed); echo \"after $?\"\n";
	for (const char* lane : {"LESH_SUBSHELL=fork ", "LESH_SPAWN=fork "}) {
		const outcome forked = run_in(script, lane, "");
		EXPECT_EQ(forked.out, "after 143\n") << lane;
		EXPECT_EQ(forked.status, 0) << lane;
	}
	const outcome spawned = run_in(script, "", "");
	EXPECT_EQ(spawned.out, "");
	EXPECT_EQ(spawned.status, 128 + SIGTERM);
}

TEST_F(SubshellLayerInterrupt, ParenthesesEndAsAForkedOneDoes) {
	const outcome looping = both("trap 'echo caught' INT\n"
	                             "(" + std::string{kReadyLoop} + "); echo \"after $?\"\n");
	EXPECT_EQ(looping.out, "ready\ncaught\nafter 130\n");
	EXPECT_EQ(looping.status, 0);
	const outcome waiting = both("trap 'echo caught' INT\n"
	                             "(:; " + std::string{kReadyWait} + "; echo no); echo \"after $?\"\n", true);
	EXPECT_EQ(waiting.out, "ready\ncaught\nafter 130\n");
	const outcome died = both("(:; " + std::string{kReadyWait} + "; echo no); echo after\n", true);
	EXPECT_EQ(died.out, "ready\n");
	EXPECT_EQ(died.status, 128 + SIGINT);
}

TEST_F(SubshellLayerEquivalence, EveryStagesStatus) {
	// #421: a `( )` and a `$( )` in a layer leave $pipestatus as a forked one
	// does, in every preset and lane (run asserts them equal).
	EXPECT_EQ(run(lesh::testing::kPipelineStatusScript).out, lesh::testing::kPipelineStatusZsh);
	EXPECT_EQ(run_in(lesh::testing::kPipelineStatusScript, "", "--emulate bash").out,
	          lesh::testing::kPipelineStatusBash);
}

// #417: a function that names $sysparams takes a process where it is called,
// and no other `$( )` pays for it.
TEST_F(SubshellLayerLane, OnlyABodyThatAsksItsProcessForks) {
	EXPECT_EQ(layered("pidf() { echo $sysparams[pid]; }\nplain() { echo p; }\n"
	                  "zmodload zsh/system; late() { echo $sysparams[pid]; }\n"
	                  "ask='echo $sysparams[pid]'; x=$(plain; plain); y=$(eval 'echo e'; plain)"), 2u);
	EXPECT_EQ(forked, 0u);
	EXPECT_EQ(value_of("x"), "p\np");
	for (const char* call : {"pidf", "late", "eval \"$ask\""}) {
		EXPECT_EQ(layered("x=$(plain; " + std::string{call} + ")"), 1u) << call;
		EXPECT_EQ(forked, 1u) << call;
		EXPECT_NE(value_of("x"), "p\n" + std::to_string(::getpid())) << call;
	}
	// Not read once the parameter is gone.
	EXPECT_EQ(layered("zmodload -u zsh/system; later() { echo $sysparams[pid]; }; x=$(plain; later)"), 1u);
	EXPECT_EQ(forked, 0u);
}

TEST_F(SubshellLayerEquivalence, TheProcessABodyAsksFor) {
	EXPECT_EQ(run("early() { [[ $sysparams[pid] == $$ ]] && echo same || echo other; }; zmodload zsh/system\n"
	              "late() { early; }; copy() { :; }; functions -c early copy 2>/dev/null\n"
	              "early; echo $(early) $(echo a; late) $(echo a; copy) $(eval 'early'); (early); (echo b; late)\n"
	              "echo $(trap '[[ $sysparams[pid] == $$ ]] && echo same || echo other' EXIT; echo t)\n"
	              "x=$(v=1; early; v=2; echo $v; exit 3); echo $? $x \"[$v]\"\n"
	              "docs() { cat <<E; }\n$sysparams[pid]\nE\n[[ $(echo d; docs) == *$$* ]] || echo other\n"
	              "functions[made]='echo $(( sysparams[pid] == $$ ))'; made; echo $(echo c; made)\n")
	              .out,
	          "same\nother a other a other other\nother\nb\nother\nt other\n3 other\n2 []\nother\n1\nc 0\n");
}

// #347: the name found in a value, an alias or a nameref. The body leaves where
// it turns up, and what the word would do after it is done once.
TEST_F(SubshellLayerEquivalence, TheProcessABodyAsksForByAnotherName) {
	EXPECT_EQ(run("r() { [[ $1 == $$ ]] && echo \"$2 same\" || echo \"$2 other\"; }; zmodload zsh/system\n"
	              "a=sysparams; b='sysparams[pid]'; alias q='echo $sysparams[pid]'\n"
	              "x=$(echo ${${(P)a}[pid]}); r $x nested; x=$(echo one; echo ${(P)b}); r ${x#one?} later\n"
	              "x=$(y=${(P)b}$(echo hi >>log); echo $y); r $x effects; cat log; rm log\n"
	              "x=$(echo $(( b ))); r $x arithmetic; (r ${(P)b} subshell; exit 3); echo $?\n"
	              "x=$({ echo ${(P)b} } always { echo once >>log2 }); r $x always; cat log2; rm log2\n"
	              "x=$(q); r $x alias; r ${(P)b} top\n")
	              .out,
	          "nested other\nlater other\neffects other\nhi\narithmetic other\nsubshell other\n3\n"
	          "always other\nonce\nalias other\ntop same\n");
	EXPECT_EQ(run_in("r() { [[ $1 == $$ ]] && echo \"$2 same\" || echo \"$2 other\"; }; v=BASHPID\n"
	                 "x=$(echo ${!v}); r $x indirect; x=$(echo one; echo ${!v}$(echo hi >>log3)); r ${x#one?} effects\n"
	                 "cat log3; rm log3; shopt -s expand_aliases; alias p='echo $BASHPID'\n"
	                 "x=$(p); r $x alias; declare -n n=BASHPID; x=$(echo $n); r $x reference; r ${!v} top\n",
	                 "", "--emulate bash")
	              .out,
	          "indirect other\neffects other\nhi\nalias other\nreference other\ntop same\n");
}

// An indirect name that is not the process's keeps its layer.
TEST_F(SubshellLayerLane, AnotherIndirectNameNeedsNoProcess) {
	EXPECT_EQ(layered("zmodload zsh/system; v=w; w=3; x=$(echo a; echo ${(P)v} $(( v )))"), 1u);
	EXPECT_EQ(forked, 0u);
	EXPECT_EQ(value_of("x"), "a\n3 3");
}

// #417: `$(<file)` with a $ZSH_ name in the operand, and the two that differ
// in a subshell.
TEST_F(SubshellLayerEquivalence, AZshNameInAReadFilesOperand) {
	EXPECT_EQ(run("echo dump >d; echo one >1; echo zero >0; ZSH_COMPDUMP=d\n"
	              "echo \"$(<$ZSH_COMPDUMP)\" \"$(<\"$ZSH_COMPDUMP\")\" \"$(<$ZSH_SUBSHELL)\"\n")
	              .out,
	          "dump dump one\n");
}

TEST_F(SubshellLayerLane, AutoloadRunsInTheLayer) {
	std::ofstream{scratch.file("auto417")} << "echo loaded $1";
	EXPECT_EQ(layered("fpath=(" + scratch.dir() + "); x=$(autoload -Uz auto417; auto417 a)"), 1u);
	EXPECT_EQ(forked, 0u);
	EXPECT_EQ(value_of("x"), "loaded a");
	EXPECT_EQ(layered("x=${+functions[auto417]}"), 0u);
	EXPECT_EQ(value_of("x"), "0");
}
