// The pipeline lane (never-fork phase 1, docs/research/never-fork.md section 8):
// a pipeline of external commands and #291-pure builtins runs with no fork -
// externals spawned with their pipe ends on fds 0 and 1, a pure builtin run in
// the shell and fed to the next stage as a here-string is.
//
// `ExecutorPipelineLane` runs in this process and pins WHICH shapes take the
// lane, by the executor's own count. `ExecutorPipelineEquivalence` runs the real
// binary twice per script - as it is and under `LESH_SPAWN=fork` - in the lesh,
// sh and bash presets, and asserts the same stdout, the same stderr and the
// same status.

#include "runtime/executor.h"

#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "interactive_signal_guard.h"
#include "pipeline_status_script.h"
#include "session_run.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

class ExecutorPipelineLane : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	// Runs `src` and answers how many pipelines took the lane.
	uint64_t laned(std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source);
		last_status = ex.run(parsed);
		return ex.pipelines_without_fork();
	}

	std::string_view value_of(std::string_view name) const {
		std::string_view v;
		return state.lookup(name, v) ? v : std::string_view{"<unset>"};
	}

	int last_status = 0;
};

int lowest_free_fd() {
	const int fd = ::open("/dev/null", O_RDONLY);
	::close(fd);
	return fd;
}

} // namespace

TEST_F(ExecutorPipelineLane, ExternalsAndPureBuiltinsTakeIt) {
	const int before = lowest_free_fd();
	EXPECT_EQ(laned("/usr/bin/true | /usr/bin/true"), 1u);
	EXPECT_EQ(laned("echo a | /usr/bin/grep -q a"), 1u);
	EXPECT_EQ(last_status, 0);
	EXPECT_EQ(laned("printf '%s\\n' a b | /usr/bin/grep -q c"), 1u);
	EXPECT_EQ(last_status, 1);
	EXPECT_EQ(laned("/bin/echo a | : | test -n x | pwd >/dev/null | [ a = a ]"), 0u)
		<< "a pure stage with a redirection is the fork's";
	EXPECT_EQ(laned("/bin/echo a | : | test -n x | [ a = a ] | /usr/bin/true"), 1u);
	EXPECT_EQ(laned("o=" + scratch.file("o") + "; /bin/echo a | /usr/bin/tr a b 2>/dev/null >$o"), 1u);
	EXPECT_EQ(lowest_free_fd(), before);
	std::ifstream in{scratch.file("o")};
	EXPECT_EQ(std::string(std::istreambuf_iterator<char>{in}, {}), "b\n");
}

// #425: the lane searches through a private cache; `hash` never lists what a
// pipeline stage or a `$( )` ran, as a forked child's copy never did.
TEST_F(ExecutorPipelineLane, TheVisibleHashTableIsLeftAlone) {
	state.install_emulation({emulation::sh, true});
	const auto listed = [&](std::string_view name) {
		return state.commands().find(name, state.search_path()) != nullptr;
	};
	EXPECT_EQ(laned("cat /dev/null | wc -l >/dev/null"), 1u);
	EXPECT_FALSE(listed("cat"));
	EXPECT_FALSE(listed("wc"));
	EXPECT_EQ(laned("x=$(cat /dev/null | wc -l)"), 1u);
	EXPECT_FALSE(listed("cat"));
	EXPECT_TRUE(state.commands().empty(state.search_path()));
}

TEST_F(ExecutorPipelineLane, TheKshHashIsolationCases) {
	state.install_emulation({emulation::sh, true});
	const auto listed = [&] { return state.commands().find("ls", state.search_path()) != nullptr; };
	laned("hash -r; (hash ls)");
	EXPECT_FALSE(listed());
	laned("hash -r; (ls / >/dev/null)");
	EXPECT_FALSE(listed());
	laned("hash ls; (hash -r)");
	EXPECT_TRUE(listed());
	laned("hash -r; hash ls; (PATH=$PATH); (unset PATH)");
	EXPECT_TRUE(listed());
}

namespace {
void make_tool(const std::string& dir, int status) {
	::mkdir(dir.c_str(), 0755);
	const std::string path = dir + "/tool425";
	::unlink(path.c_str());
	std::ofstream{path} << "#!/bin/sh\nexit " << status << "\n";
	::chmod(path.c_str(), 0755);
}
} // namespace

TEST_F(ExecutorPipelineLane, HashRAndAPathChangeEmptyThePrivateCache) {
	state.install_emulation({emulation::sh, true});
	const std::string a = scratch.file("a"), e = scratch.file("e");
	make_tool(a, 3);
	laned("PATH=" + a + ":/usr/bin:/bin; : | tool425; s=$?");
	EXPECT_EQ(value_of("s"), "3");
	make_tool(e, 5);
	laned("PATH=" + e + ":" + a + ":/usr/bin:/bin; : | tool425; s=$?");
	EXPECT_EQ(value_of("s"), "5") << "a changed PATH is a different key";
	laned("PATH=" + a + ":/usr/bin:/bin; : | tool425; s=$?");
	EXPECT_EQ(value_of("s"), "3");
	make_tool(e, 9);
	laned("PATH=" + e + ":" + a + ":/usr/bin:/bin; hash -r; : | tool425; s=$?");
	EXPECT_EQ(value_of("s"), "9");
}

TEST_F(ExecutorPipelineLane, AStaleCachedEntryIsSearchedAgain) {
	state.install_emulation({emulation::sh, true});
	const std::string a = scratch.file("a"), b = scratch.file("b");
	make_tool(a, 3);
	::mkdir(b.c_str(), 0755);
	laned("PATH=" + a + ":" + b + ":/usr/bin:/bin; : | tool425; s=$?");
	EXPECT_EQ(value_of("s"), "3");
	::unlink((a + "/tool425").c_str());
	make_tool(b, 4);
	laned(": | tool425; s=$?");
	EXPECT_EQ(value_of("s"), "4");
	laned("x=$(: | tool425); s=$?");
	EXPECT_EQ(value_of("s"), "4");
}

TEST_F(ExecutorPipelineLane, APathAssigningPrefixRemembersNothing) {
	EXPECT_EQ(laned("PATH=/usr/bin:/bin cat /dev/null | PATH=/usr/bin:/bin wc -l >/dev/null"), 1u);
	EXPECT_EQ(state.commands().find("cat", state.search_path()), nullptr);
	EXPECT_EQ(state.commands().find("wc", state.search_path()), nullptr);
}

// #425: a failed posix_spawn per PATH directory is what the lane paid; the
// probe skips missing candidates and must change nothing else.
TEST_F(ExecutorPipelineLane, ALongPathFindsLateAndReportsMissingAsTheForkDoes) {
	std::string path;
	for (int i = 0; i < 20; ++i)
		path += "/nonexistent_425_" + std::to_string(i) + ":";
	path += "/usr/bin:/bin";
	const std::string head = "PATH=" + path + "; ";
	EXPECT_EQ(laned(head + "x=$(echo a | cat | tr a b); y=$x"), 1u);
	EXPECT_EQ(value_of("y"), "b");
	EXPECT_EQ(laned(head + "echo a | cat >/dev/null; s=$?"), 1u);
	EXPECT_EQ(value_of("s"), "0");
	EXPECT_EQ(laned(head + "echo a | nosuch_425; s=$?"), 1u);
	EXPECT_EQ(value_of("s"), "127");
	EXPECT_EQ(laned(head + "x=$(nosuch_425 2>/dev/null); s=$?"), 0u);
	EXPECT_EQ(value_of("s"), "127");
}

TEST_F(ExecutorPipelineLane, AWholeCaptureBodyTakesIt) {
	EXPECT_EQ(laned("x=$(echo a | /usr/bin/tr a b)"), 1u);
	EXPECT_EQ(value_of("x"), "b");
	EXPECT_EQ(laned("x=$(/bin/echo a | echo z)"), 1u);
	EXPECT_EQ(value_of("x"), "z");
	EXPECT_EQ(laned("x=$(printf '%s\\n' a b c | /usr/bin/grep b | /usr/bin/cut -c1)"), 1u);
	EXPECT_EQ(value_of("x"), "b");
	EXPECT_EQ(laned("x=$(/usr/bin/false | /usr/bin/true); y=$?"), 1u);
	EXPECT_EQ(value_of("y"), "0");
	EXPECT_EQ(laned("set -o pipefail; x=$(/usr/bin/false | /usr/bin/true); y=$?; set +o pipefail"), 1u);
	EXPECT_EQ(value_of("y"), "1");
	// Not the whole body: the layer around it takes the lane from there
	// (#331 phase 5), and without the layer the body forks.
	EXPECT_EQ(laned("x=$(echo a | /usr/bin/tr a b; :)"), 1u);
	EXPECT_EQ(value_of("x"), "b");
	state.set_subshells_in_layer(false);
	EXPECT_EQ(laned("x=$(echo a | /usr/bin/tr a b; :)"), 0u);
	EXPECT_EQ(value_of("x"), "b");
}

TEST_F(ExecutorPipelineLane, APureStageOverTheCapIsFedByAWriter) {
	// Owner decision 1: 64 KiB in the shell, beyond it today's process.
	EXPECT_EQ(laned("x=$(printf '%060000d' 0 | /usr/bin/wc -c)"), 1u);
	EXPECT_EQ(std::stoi(std::string{value_of("x")}), 60000);
	EXPECT_EQ(laned("x=$(printf '%070000d' 0 | /usr/bin/wc -c)"), 1u);
	EXPECT_EQ(std::stoi(std::string{value_of("x")}), 70000);
	EXPECT_EQ(laned("x=$(printf '%070000d' 0 | /usr/bin/head -c 1)"), 1u);
	EXPECT_EQ(value_of("x"), "0");
}

TEST_F(ExecutorPipelineLane, ShapesThatKeepTheirFork) {
	// A function, a compound stage, a builtin off the pure list, a stage with
	// no command name.
	EXPECT_EQ(laned("f() { :; }; f | /usr/bin/true"), 0u);
	EXPECT_EQ(laned("{ :; } | /usr/bin/true"), 0u);
	EXPECT_EQ(laned("cd . | /usr/bin/true"), 0u);
	EXPECT_EQ(laned("a=1 | /usr/bin/true"), 0u);
	EXPECT_EQ(laned("printf -v v x | /usr/bin/true"), 0u);
	EXPECT_EQ(laned("test -t 1 | /usr/bin/true"), 0u);
	// Words whose expansion would leave something behind (#50, #303).
	// In a first stage: under lastpipe (#399) the last one's words are the
	// shell's to expand in either lane.
	EXPECT_EQ(laned("/bin/echo ${y=1} | /usr/bin/true"), 0u);
	EXPECT_EQ(value_of("y"), "<unset>");
	EXPECT_EQ(laned("/bin/echo $(/usr/bin/true) | /usr/bin/true"), 0u);
	EXPECT_EQ(laned("/bin/echo $((1)) | /usr/bin/true"), 0u);
	EXPECT_EQ(laned("set -u; /bin/echo $HOME | /usr/bin/true; set +u"), 0u);
	EXPECT_EQ(laned("set -u; /bin/echo home | /usr/bin/true; set +u"), 1u);
	EXPECT_EQ(laned("readonly r=1; r=2 /usr/bin/true 2>/dev/null | /usr/bin/true"), 0u);
	// `set -x`, the switch, a terminal, a background pipeline.
	EXPECT_EQ(laned("set -x; /usr/bin/true | /usr/bin/true 2>/dev/null; set +x"), 0u);
	EXPECT_EQ(laned("/usr/bin/true | /usr/bin/true &\nwait"), 0u);
	const int fd = ::open("/dev/null", O_RDWR);
	state.set_tty_fd(fd);
	EXPECT_EQ(laned("/usr/bin/true | /usr/bin/true"), 0u);
	state.set_tty_fd(-1);
	::close(fd);
	state.set_spawns_without_fork(false);
	EXPECT_EQ(laned("/usr/bin/true | /usr/bin/true"), 0u);
	EXPECT_EQ(laned("x=$(/usr/bin/true | /usr/bin/true)"), 0u);
}

// The last stage may be any shell code: the shell runs it, under lastpipe as it
// is and otherwise in a layer (#347).
TEST_F(ExecutorPipelineLane, ALastStageOfShellCodeTakesIt) {
	const char* const shapes[] = {
		"echo a | read v",
		"/bin/echo a | while read v; do w=$v; done",
		"echo a | { read v; }",
		"f() { read v; }; echo a | f",
		"echo a | /usr/bin/tr a b | read v",
	};
	for (const char* shape : shapes) {
		EXPECT_EQ(laned(shape), 1u) << shape;
		EXPECT_EQ(last_status, 0) << shape;
	}
	EXPECT_EQ(value_of("v"), "b");
	// Behind a modifier the lane is the same (#510), but a stage with a `-` that
	// is not the last forks: the name it runs under changes.
	const auto laned_in_zsh = [&](const char* src) {
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, src, &state);
		EXPECT_EQ(ex.run(parsed), 0) << src;
		return ex.pipelines_without_fork();
	};
	EXPECT_EQ(laned_in_zsh("echo c | noglob read v"), 1u);
	EXPECT_EQ(value_of("v"), "c");
	EXPECT_EQ(laned_in_zsh("echo d | - read v"), 1u);
	EXPECT_EQ(value_of("v"), "d");
	EXPECT_EQ(laned_in_zsh("- echo e | read v"), 0u);
	EXPECT_EQ(value_of("v"), "e");
	// `print -v` leaves something behind, and `print` does not.
	EXPECT_EQ(laned("print e | read v"), 1u);
	EXPECT_EQ(laned("print -v w e | read v"), 0u);
	state.install_emulation({emulation::sh, true});
	(void)state.set("v", "out");
	for (const char* shape : shapes) {
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, shape);
		EXPECT_EQ(ex.run(parsed), 0) << shape;
		EXPECT_EQ(ex.pipelines_without_fork(), 1u) << shape;
		EXPECT_EQ(ex.stages_layered(), 1u) << shape;
		EXPECT_EQ(value_of("v"), "out") << shape;
	}
	// One of the lane's own needs no layer, and a `( )` makes its own.
	for (const char* shape : {"echo a | :", "echo a | (read v)"}) {
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, shape);
		EXPECT_EQ(ex.run(parsed), 0) << shape;
		EXPECT_EQ(ex.pipelines_without_fork(), 1u) << shape;
		EXPECT_EQ(ex.stages_layered(), 0u) << shape;
	}
	// The first stage is a fork's; the last is still a layer.
	{
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, "g() { echo a; }; g | read v");
		EXPECT_EQ(ex.run(parsed), 0);
		EXPECT_EQ(ex.pipelines_without_fork(), 0u);
		EXPECT_EQ(ex.stages_layered(), 1u);
	}
	// Under pipefail a layer would be over, and the pipe closed, before a stage
	// that is a process has written: 141 for `f | { read v; }`. It forks there.
	state.mutable_opts().pipefail = true;
	for (const auto& [shape, layers] : {std::pair{"echo a | read v", 1u},
	                                    std::pair{"echo a | /usr/bin/tr a b | read v", 0u},
	                                    std::pair{"/bin/echo a | { read v; }", 0u},
	                                    std::pair{"g() { echo a; }; g | read v", 0u},
	                                    std::pair{"x=$(g | { read v; echo $v; })", 0u}}) {
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, shape);
		EXPECT_EQ(ex.run(parsed), 0) << shape;
		EXPECT_EQ(ex.stages_layered(), layers) << shape;
		EXPECT_EQ(value_of("v"), "out") << shape;
	}
	EXPECT_EQ(value_of("x"), "a");
	state.mutable_opts().pipefail = false;
	state.set_subshells_in_layer(false);
	EXPECT_EQ(laned("echo a | read v"), 0u);
	EXPECT_EQ(value_of("v"), "out");
}

TEST_F(ExecutorPipelineLane, MultiosOnAStagePipeKeepsTheFork) {
	// `echo hi >a | cat` writes both under multios (#353); the shell's spawn
	// knows no stage pipes. fd 2, and the ends that are not pipes, are free.
	const std::string a = scratch.file("a");
	EXPECT_EQ(laned("/bin/echo hi >" + a + " | /usr/bin/true"), 0u);
	EXPECT_EQ(laned("/bin/echo hi | /bin/cat <" + a + " >/dev/null"), 0u);
	EXPECT_EQ(laned("/bin/echo hi 2>/dev/null | /usr/bin/true"), 1u);
	EXPECT_EQ(laned("/bin/cat <" + a + " | /bin/cat >/dev/null"), 1u);
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(laned("/bin/echo hi >" + a + " | /usr/bin/true"), 1u);
}

namespace {

struct outcome {
	std::string out;
	std::string err;
	int status = -1;
};

class ExecutorPipelineEquivalence : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;
	lesh::testing::saved_disposition _int{SIGINT}, _quit{SIGQUIT}, _term{SIGTERM},
		_pipe{SIGPIPE}, _usr1{SIGUSR1};
	void SetUp() override {
		for (const int signo : {SIGINT, SIGQUIT, SIGTERM, SIGPIPE, SIGUSR1})
			(void)std::signal(signo, SIG_DFL);
	}

	outcome run_in(const std::string& script, bool fork_lane, const std::string& options,
	               const std::string& variables = "") const {
		const std::string path = scratch.file("script.sh");
		std::ofstream{path} << script;
		const std::string err = scratch.file("stderr");
		const std::string command = "cd '" + scratch.dir() + "' && " +
		                            (fork_lane ? "LESH_SPAWN=fork " : "") + variables + "'" LESH_BINARY "' " +
		                            options + " script.sh 2>'" + err + "' </dev/null";
		outcome result;
		lesh::testing::session_output ran = lesh::testing::run_in_session(command);
		result.out = std::move(ran.out);
		result.status = ran.status;
		std::ifstream in{err};
		result.err.assign(std::istreambuf_iterator<char>{in}, {});
		return result;
	}

	// Both lanes in the lesh, sh and bash presets, asserted equal; the lesh
	// preset's spawn-lane answer returned.
	outcome run(const std::string& script) const {
		outcome first;
		for (const char* options : {"", "--emulate sh", "--emulate bash"}) {
			const outcome forked = run_in(script, true, options);
			const outcome spawned = run_in(script, false, options);
			EXPECT_EQ(forked.out, spawned.out) << options << ": " << script;
			EXPECT_EQ(forked.err, spawned.err) << options << ": " << script;
			EXPECT_EQ(forked.status, spawned.status) << options << ": " << script;
			if (*options == '\0')
				first = spawned;
		}
		return first;
	}
};

} // namespace

TEST_F(ExecutorPipelineEquivalence, TheYardstickShapes) {
	EXPECT_EQ(run("s=abc; x=$(echo \"$s\" | sed 's/a/b/'); echo \"$x\"\n").out, "bbc\n");
	EXPECT_EQ(run("x=$(printf '%s\\n' a b c | grep b | cut -c1); echo $x\n").out, "b\n");
	EXPECT_EQ(run("printf 'x\\ny\\nx\\n' >f; cat f | grep x | wc -l | tr -d ' '\n").out, "2\n");
	EXPECT_EQ(run("x=$(echo a | grep a); echo \"[$x] $?\"\necho a | grep -q a; echo $?\n"
	              "/bin/echo a | grep -q a; echo $?\n")
	              .out,
	          "[a] 0\n0\n0\n");
	EXPECT_EQ(run("/bin/echo abc | tr a x | cat; echo $?\n").out, "xbc\n0\n");
}

TEST_F(ExecutorPipelineEquivalence, StatusAndPipefail) {
	EXPECT_EQ(run("false | true; echo $?\ntrue | false; echo $?\n"
	              "/usr/bin/false | /usr/bin/true; echo $?\n/usr/bin/true | /usr/bin/false; echo $?\n"
	              "set -o pipefail\n/usr/bin/false | /usr/bin/true; echo $?\n"
	              "/bin/sh -c 'exit 3' | /bin/sh -c 'exit 4' | cat; echo $?\n"
	              "test 1 = 2 | cat; echo $?\n: | /bin/sh -c 'exit 5' | true; echo $?\n")
	              .out,
	          "0\n1\n0\n1\n1\n4\n1\n5\n");
	EXPECT_EQ(run("set -e\n/usr/bin/false | /usr/bin/false\necho not reached\n").status, 1);
	EXPECT_EQ(run("/bin/echo a | cat\nexit 3\n").status, 3);
	EXPECT_EQ(run("/usr/bin/false; echo $? | cat\n").out, "1\n");
}

TEST_F(ExecutorPipelineEquivalence, CommandsThatCannotRun) {
	::mkdir(scratch.file("dir").c_str(), 0755);
	run("nosuch_399 | cat; echo $?\necho x | nosuch_399; echo $?\n"
	    "echo x | ./dir; echo $?\nx=$(nosuch_399 | cat); echo \"[$x] $?\"\n"
	    "echo \"[$(nosuch_399 2>&1 | cat)]\"\ncat </no/such | cat; echo $?\n"
	    "echo a | cat </no/such; echo $?\n");
}

// #511: zsh's modifiers with nothing behind them, a last stage that runs nothing,
// and a bad pattern, which is one message and not one from each lane.
TEST_F(ExecutorPipelineEquivalence, StagesThatRunNothing) {
	EXPECT_EQ(run("- | cat; echo $? $pipestatus\nnoglob | cat; echo $? $pipestatus\n"
	              "c=noglob; $c echo a* | cat\nx=$(-); echo $?\n"
	              "(exit 3) | x=5; echo $? $pipestatus\n(exit 3) | -; echo $? $pipestatus\n")
	              .out,
	          "0 0 0\n0 0 0\na*\n0\n3 3\n3 3\n");
	const outcome bad = run("v=ab\necho ${v#[a} | cat\necho on\n");
	EXPECT_EQ(bad.out, "on\n");
	EXPECT_EQ(bad.err, "script.sh:2: bad pattern: [a\n");
	EXPECT_EQ(run("noglob >f | cat\n").err, "script.sh:1: redirection with no command\n");
}

// #511: a line for every process of a timed pipeline, in the order written.
TEST_F(ExecutorPipelineEquivalence, TimeReportsEveryProcess) {
	const std::string script = "TIMEFMT='T %J'\ntime echo a | cat | tr a b\n"
	                           "time echo a | cat | read x\necho $x\n";
	for (const bool forked : {false, true}) {
		const outcome got = run_in(script, forked, "");
		EXPECT_EQ(got.out, "b\na\n");
		EXPECT_EQ(got.err, "T echo a\nT cat\nT tr a b\nT echo a\nT cat\n") << forked;
	}
}

TEST_F(ExecutorPipelineEquivalence, RedirectionsAndHereInput) {
	EXPECT_EQ(run("printf 'abc\\n' >in\necho a | cat >out; cat out\n"
	              "cat <in | tr a b\n/bin/echo e 2>/dev/null | cat\n"
	              "/bin/sh -c 'echo to-err >&2' 2>&1 | tr a-z A-Z\n"
	              "cat <<< hi | tr h H\ncat <<EOF | tr a A\nabc $HOME\nEOF\n"
	              "o=out2; /bin/echo q | cat >\"$o\"; cat out2\n")
	              .out.substr(0, 5),
	          "a\nbbc");
}

TEST_F(ExecutorPipelineEquivalence, Multios) {
	EXPECT_EQ(run("/bin/echo hi >m | cat; cat m\necho a >m2 | cat; cat m2\n").err, "");
}

TEST_F(ExecutorPipelineEquivalence, WordsPrefixesAndGlobs) {
	run("x='a  b'; /bin/echo $x \"$x\" | cat\ntouch g1 g2; echo g* | cat\n"
	    "FOO=bar /usr/bin/env | grep '^FOO='\nset -- p q; /bin/echo \"$@\" $# | cat\n"
	    "echo ${u:-dflt} ${#HOME} | cat\ncd /tmp && pwd | cat\nprint -r -- pr 2>/dev/null | cat\n");
}

TEST_F(ExecutorPipelineEquivalence, PureStagesAndTheCap) {
	EXPECT_EQ(run("printf '%060000d\\n' 0 | wc -c | tr -d ' '\n"
	              "printf '%070000d\\n' 0 | wc -c | tr -d ' '\n"
	              "x=$(printf '%070000d' 0 | wc -c); echo $x\n"
	              "printf '%d\\n' notanumber | cat; echo $?\n: | :; echo $?\n"
	              "echo a | echo b\nx=$(/bin/echo a | echo b); echo $x\n")
	              .out.substr(0, 12),
	          "60001\n70001\n");
}

TEST_F(ExecutorPipelineEquivalence, EarlyReadersAndSignals) {
	EXPECT_EQ(run("yes | head -1; echo $?\nset -o pipefail; yes | head -1; echo $?\n").out,
	          "y\n0\ny\n141\n");
	EXPECT_EQ(run("/bin/sh -c 'kill -TERM $$' | cat; echo $?\n"
	              "/bin/echo a | /bin/sh -c 'kill -TERM $$'; echo $?\n")
	              .out,
	          "0\n143\n");
	EXPECT_EQ(run("trap '' PIPE; yes | head -1 >/dev/null; echo $?\n").out, "0\n");
	run("trap 'echo T' EXIT; /bin/echo a | cat\n");
}

TEST_F(ExecutorPipelineEquivalence, StdinAndTheLastStage) {
	EXPECT_EQ(run("cat | wc -c | tr -d ' '\n").out, "0\n");
	run("/bin/echo q | read v; echo \"[$v]\"\n/bin/echo q | while read l; do echo \"<$l>\"; done\n");
}

TEST_F(ExecutorPipelineEquivalence, ShellsWhereTheLaneStepsAside) {
	run("f() { echo f; }; f | cat; /bin/echo a | f\n");
	run("command_not_found_handler() { echo cnf \"$1\"; return 3; }\nnosuch_399 | cat; echo $?\n");
	run("rm -f nc; set -C; /bin/echo a >nc | cat; /bin/echo b >nc | cat; echo $?\n");
}

// The last stage in a layer against the same stage in a process (#347): each
// switch alone and both, in the three presets.
TEST_F(ExecutorPipelineEquivalence, ALastStageInALayer) {
	const char* const scripts[] = {
		"x=1; echo a b | while read x y; do echo $y$x; cd /; z=5; done; echo \"$x [$z]\"\n",
		"echo a | { read x; exit 4; }; echo $?; echo a | (exit 3); echo $?\n",
		"set -o pipefail; { exit 6; } | read x; echo $?; test 1 = 2 | read x; echo $?\n",
		"f() { echo a | { read q; return 5; }; echo st $?; }; f; echo after\n",
		"for i in 1 2; do echo a | break; echo in $i; done\n",
		"set -e; echo a | { read x; false; echo no; }; echo reached\n",
		"trap 'echo bye' EXIT; echo a | { read x; trap 'echo inner' EXIT; }; echo b\n",
		"seq 1 3 | while read n; do /bin/echo \"n $n\"; done; echo done\n",
		"printf '%s\\n' 1 2 3 | { read a; cat; read b; echo \"$a [$b]\"; }\n",
		"x=$(echo a b | while read p q; do echo $q $p; /bin/echo ext; done; echo tail); echo \"$x\"\n",
		"c=cat; x=$(:; echo hi | $c); echo \"[$x]\"; echo hi | $c\n",
		"yes | { read a; echo $a; }; echo $?\n",
		"s=$(seq 1 20000); echo \"$s\" | { n=0; while read a; do n=$((n+1)); done; echo $n $a; }\n",
		"s=$(seq 1 20000); echo \"$s\" | read q; echo $?\n",
		"sleep 0.05 & p=$!; echo a | read x; [ $p = $! ] && echo same; wait $p; echo $?\n",
		"echo a | { sleep 0.05 & wait $!; echo $?; }\n",
		"echo a | exec cat; echo after; echo zz | read v </dev/null; echo $?\n",
		"exec <&-; echo a | read x; echo $?; echo a | { read x; echo $x; }\n",
	};
	for (const char* const script : scripts)
		for (const char* options : {"", "--emulate sh", "--emulate bash"}) {
			const outcome base = run_in(script, true, options, "LESH_SUBSHELL=fork ");
			for (const bool fork_lane : {true, false})
				for (const char* variables : {"", "LESH_SUBSHELL=fork "}) {
					const outcome got = run_in(script, fork_lane, options, variables);
					EXPECT_EQ(got.out, base.out) << options << variables << fork_lane << script;
					EXPECT_EQ(got.err, base.err) << options << variables << fork_lane << script;
					EXPECT_EQ(got.status, base.status) << options << variables << fork_lane << script;
				}
		}
}

TEST_F(ExecutorPipelineEquivalence, EveryStageIsTraced) {
	// Each stage is a child that writes its own line, so either may come
	// first, as in dash and bash (#469).
	for (const bool fork_lane : {true, false}) {
		for (const char* options : {"--emulate sh", "--emulate bash"}) {
			const outcome ran = run_in("set -x; /bin/echo a | cat\n", fork_lane, options);
			EXPECT_EQ(ran.out, "a\n") << options;
			EXPECT_TRUE(ran.err == "+ /bin/echo a\n+ cat\n" || ran.err == "+ cat\n+ /bin/echo a\n")
				<< options << ": " << ran.err;
		}
	}
}

TEST_F(ExecutorPipelineEquivalence, EveryStagesStatus) {
	// #421: the spawn lane and the fork lane record the same $pipestatus, in
	// the lesh, sh and bash presets (run asserts each pair equal).
	EXPECT_EQ(run(lesh::testing::kPipelineStatusScript).out, lesh::testing::kPipelineStatusZsh);
	EXPECT_EQ(run_in(lesh::testing::kPipelineStatusScript, false, "--emulate bash").out,
	          lesh::testing::kPipelineStatusBash);
}
