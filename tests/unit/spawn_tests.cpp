// The spawn lane (#290): an external command that needs no terminal handoff
// starts with `posix_spawn`, and must be indistinguishable from fork and exec.
//
// Two kinds of test. `ExecutorSpawnLane` runs in this process and pins WHICH
// lane a shape takes, by the executor's own count. `ExecutorSpawnEquivalence`
// runs the real binary twice per script - once as it is, once under
// `LESH_SPAWN=fork` - and asserts the same output, the same diagnostics and
// the same status, plus the value both must have.

#include "runtime/executor.h"

#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "interactive_signal_guard.h"
#include "signal_before_the_wait.h"
#include "pipeline_status_script.h"
#include "session_run.h"
#include "temp_path.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <langinfo.h>
#include <locale.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <xlocale.h>  // newlocale, nl_langinfo_l
#endif

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

class ExecutorSpawnLane : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	// Runs `src` and answers how many commands took the spawn lane.
	uint64_t spawned(std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source);
		last_status = ex.run(parsed);
		in_process = ex.captured_in_process();
		return ex.spawned_without_fork();
	}

	// Runs `src` and answers how many `$( )` bodies ran as a builtin here (#291).
	uint64_t captured(std::string_view src) {
		(void)spawned(src);
		return in_process;
	}

	std::string_view value_of(std::string_view name) const {
		std::string_view v;
		return state.lookup(name, v) ? v : std::string_view{"<unset>"};
	}

	int last_status = 0;
	uint64_t in_process = 0;
};

// The lowest fd free in this process: equal before and after a command whose
// redirections were applied in the shell means they were all put back.
int lowest_free_fd() {
	const int fd = ::open("/dev/null", O_RDONLY);
	::close(fd);
	return fd;
}

} // namespace

#ifndef NDEBUG
// A CAUGHT SIGNAL JUST BEFORE A WAIT OF THE SHELL'S OWN (#472): raised after the
// last look at the flags. Nothing else would end the first of these.
TEST_F(ExecutorSpawnLane, ASignalJustBeforeAWaitOfTheShellEndsIt) {
	const lesh::testing::interactive_disposition_guard guard;  // TERM ends a sleep
	const lesh::testing::saved_disposition saved{SIGHUP};
	saved.default_action();
	shell_state fresh;
	const std::string out = scratch.file("out");
	const std::string fifo = scratch.file("fifo");
	ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
	const auto run = [&](emulation shell, const std::string& src) {
		fresh.install_emulation({shell, true});
		const lesh::testing::signal_before_the_wait sent{SIGHUP, fifo};
		tree_walking_executor ex{pool, fresh};
		(void)ex.run_input("{ trap 'echo T' HUP; " + src + "; } >" + out + " 2>&1; trap - HUP");
		EXPECT_TRUE(sent.raised()) << src;
		std::ifstream in{out};
		std::string text{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
		// Where it happened is not what is asked here.
		if (const size_t at = text.find("lesh:"); at != std::string::npos)
			text.erase(at, text.find(fifo) - at);
		return text;
	};
	EXPECT_EQ(run(emulation::zsh, "sleep 100 & wait $!; echo st=$?; kill $!; wait"), "T\nst=129\n");
	int held[2];
	ASSERT_EQ(::pipe(held), 0);
	(void)::fcntl(held[1], F_SETFD, FD_CLOEXEC);
	EXPECT_EQ(run(emulation::zsh, "/bin/cat <&" + std::to_string(held[0]) +
	                                  " | sleep 100 & wait $!; echo st=$?; kill $!"),
	          "T\nst=129\n");
	::close(held[0]);
	::close(held[1]);
	// A redirection that waits for a fifo's writer, as each shell has it.
	EXPECT_EQ(run(emulation::zsh, "{ echo in; } <" + fifo + "; echo st=$?"), "T\nst=1\n");
	EXPECT_EQ(run(emulation::bash, "{ echo in; } <" + fifo + "; echo st=$?"), "T\nin\nst=0\n");
	EXPECT_EQ(run(emulation::sh, "{ echo in; } <" + fifo + "; echo st=$?"),
	          fifo + ": Interrupted system call\nT\nst=2\n");
	EXPECT_EQ(run(emulation::zsh, "/bin/cat <" + fifo + "; echo st=$?"), "T\nst=129\n");
	// Any other file is opened all the same.
	EXPECT_EQ(run(emulation::zsh, "echo x >" + scratch.file("plain") + "; echo st=$?"), "T\nst=0\n");
}

// A TRAP DURING `read` AND `select` RUNS AT ONCE (#472), measured in zsh 5.9,
// bash 5.3 and dash. The input holds `ab`, the signal comes at the wait for the
// third byte, and the trap writes the rest itself: a trap that waited for the
// line would wait for ever.
TEST_F(ExecutorSpawnLane, ATrapRunsDuringAReadThatGoesOn) {
	const lesh::testing::saved_disposition saved{SIGUSR1};
	saved.default_action();
	const std::string out = scratch.file("out");
	struct one {
		emulation shell;
		std::string trap;
		std::string line;
		const char* expected;
		int at = 3;
	};
	const auto run = [&](const one& c) {
		int ends[2];
		EXPECT_EQ(::pipe(ends), 0);
		EXPECT_EQ(::write(ends[1], "ab", 2), 2);
		shell_state fresh;
		fresh.install_emulation({c.shell, true});
		const lesh::testing::signal_before_the_wait sent{SIGUSR1, {}, c.at};
		tree_walking_executor ex{pool, fresh};
		(void)ex.run_input("{ x=old; trap '" + c.trap + "' USR1; { " + c.line + "; } <&" +
		                   std::to_string(ends[0]) + " 7>&" + std::to_string(ends[1]) + "; } >" + out +
		                   " 2>&1; trap - USR1");
		EXPECT_TRUE(sent.raised()) << c.line;
		::close(ends[0]);
		::close(ends[1]);
		std::ifstream in{out};
		return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	};
	const std::string rest = "echo \"T$?[$x]\"; echo cd >&7";
	const std::string say = "; echo \"s=$? [$x]\"";
	const std::string in_f = "f() { read x" + say + "; }; f" + say;
	const std::string in_loop = "for i in 1 2; do read x" + say + "; done" + say;
	for (const one& c : std::initializer_list<one>{
		     // What was read is kept, and `$?` is the last command's before and after.
		     {emulation::zsh, rest, "false; read x" + say, "T1[old]\ns=0 [abcd]\n"},
		     {emulation::bash, rest, "false; read x" + say, "T1[old]\ns=0 [abcd]\n"},
		     {emulation::sh, rest, "false; read x" + say, "T1[ab]\ns=1 [ab]\n"},
		     {emulation::zsh, rest, "read -u0 -k3 x" + say, "T0[old]\ns=0 [abc]\n"},
		     {emulation::zsh, "echo cd: >&7", "read -d : x" + say, "s=0 [abcd]\n"},
		     {emulation::zsh, "IFS=b; echo \"c d\" >&7", "read x y" + say, "s=0 [abc]\n"},
		     // The trap's own `read` takes the next line, and the first goes on.
		     {emulation::zsh, "echo cd >&7; read y; echo \"y=$y\"; echo ef >&7", "read x" + say,
		      "y=cd\ns=0 [abef]\n"},
		     // Only zsh gives a `read -t` up before its first byte.
		     {emulation::zsh, "echo T", "read -t 100 x" + say, "T\ns=1 [old]\n", 1},
		     {emulation::bash, "echo T", "read -t 100 -d b x" + say, "T\ns=0 [a]\n", 1},
		     // What the body does to the command around it.
		     {emulation::zsh, "return 6", in_f, "s=1 [ab]\n"},
		     {emulation::bash, "return 6", in_f, "s=6 [old]\n"},
		     {emulation::sh, "return 6", in_f, "s=6 [ab]\n"},
		     {emulation::zsh, "break", in_loop, "s=1 [ab]\n"},
		     {emulation::bash, "echo cd >&7; break", in_loop, "s=0 [abcd]\n"},
		     {emulation::zsh, "echo T; exit 5", "read x" + say, "T\n"},
		     {emulation::zsh, "echo 1 >&7",
		      "select w in aa bb; do echo \"[$REPLY]\"; break; done 2>/dev/null; echo \"s=$?\"",
		      "[ab1]\ns=0\n"},
		     {emulation::zsh, "break",
		      "select w in aa bb; do echo no; done 2>/dev/null; echo \"s=$?\"", "s=0\n"}})
		EXPECT_EQ(run(c), c.expected) << static_cast<int>(c.shell) << " " << c.trap << " | " << c.line;
}

// `while return 5` in a function, which a trap's `return` meets too.
TEST_F(ExecutorSpawnLane, AReturnInALoopsConditionIsTheFunctions) {
	(void)spawned("f() { while return 5; do :; done; }; f; s=$?");
	EXPECT_EQ(value_of("s"), "5");
}
#endif

TEST_F(ExecutorSpawnLane, PlainExternalSpawns) {
	EXPECT_EQ(spawned("/usr/bin/true"), 1u);
	EXPECT_EQ(last_status, 0);
	EXPECT_EQ(spawned("/usr/bin/false"), 1u);
	EXPECT_EQ(last_status, 1);
}

TEST_F(ExecutorSpawnLane, ForcedForkNeverSpawns) {
	state.set_spawns_without_fork(false);
	EXPECT_EQ(spawned("/usr/bin/true; /usr/bin/false"), 0u);
	EXPECT_EQ(last_status, 1);
}

TEST_F(ExecutorSpawnLane, ATerminalKeepsTheForkLane) {
	// Any fd stands in for the terminal: the lane only asks whether there is one.
	const int fd = ::open("/dev/null", O_RDWR);
	state.set_tty_fd(fd);
	EXPECT_EQ(spawned("/usr/bin/true"), 0u);
	EXPECT_EQ(last_status, 0);
	state.set_tty_fd(-1);
	::close(fd);
}

TEST_F(ExecutorSpawnLane, PlainRedirectionsSpawnAndArePutBack) {
	const int before = lowest_free_fd();
	const std::string out = scratch.file("out");
	EXPECT_EQ(spawned("/bin/echo hi >" + out + " 3>" + scratch.file("three") +
	                  "; /bin/cat <" + out + " >>" + scratch.file("copy") +
	                  "; /bin/echo x 2>&1 >|" + out),
	          3u);
	EXPECT_EQ(lowest_free_fd(), before);
	const auto read = [](const std::string& path) {
		std::ifstream in{path};
		return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	};
	EXPECT_EQ(read(out), "x\n");
	EXPECT_EQ(read(scratch.file("copy")), "hi\n");
}

TEST_F(ExecutorSpawnLane, AFailedRedirectionReportsTwoWithoutAProcess) {
	const int before = lowest_free_fd();
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null </no/such/file"), 1u);
	EXPECT_EQ(last_status, 1);  // zsh's, the lesh preset's: sh answers 2
	EXPECT_EQ(lowest_free_fd(), before);
}

TEST_F(ExecutorSpawnLane, ExecFailuresAreReportedByTheShell) {
	EXPECT_EQ(spawned("no_such_command_290 2>/dev/null"), 1u);
	EXPECT_EQ(last_status, 127);
	EXPECT_EQ(spawned(scratch.dir() + " 2>/dev/null"), 1u);
	EXPECT_EQ(last_status, 126);
}

// #352: the shell writes a here-document's body and a here-string's line
// before the command starts, so neither needs the fork - unless expanding the
// text could assign, fail or run something, which the child keeps.
TEST_F(ExecutorSpawnLane, HereDocumentsAndHereStringsSpawn) {
	const int before = lowest_free_fd();
	EXPECT_EQ(spawned("/bin/cat >/dev/null <<EOF\nx $HOME ${u:-d}\nEOF\n"), 1u);
	EXPECT_EQ(spawned("/bin/cat >/dev/null <<'EOF'\n$(x) ${y=1}\nEOF\n"), 1u);
	EXPECT_EQ(spawned("/bin/cat >/dev/null <<< \"$HOME ${u:-d}\""), 1u);
	EXPECT_EQ(spawned("/bin/cat >/dev/null 3<<< x <&3"), 1u);
	EXPECT_EQ(lowest_free_fd(), before);
	EXPECT_EQ(spawned("/bin/cat >/dev/null <<EOF\n${y=1}\nEOF\n"), 0u);
	EXPECT_EQ(spawned("/bin/cat >/dev/null <<< $(/usr/bin/true)"), 0u);
	EXPECT_EQ(spawned("/bin/cat >/dev/null <<< ${z=1}"), 0u);
	std::string_view v;
	EXPECT_FALSE(state.lookup("y", v));
	EXPECT_FALSE(state.lookup("z", v));
	// Under multios, a second input for one fd needs a writer.
	EXPECT_EQ(spawned("/bin/cat >/dev/null </dev/null <<< x"), 0u);
	EXPECT_EQ(spawned("/bin/cat >/dev/null <<EOF <<< x\nh\nEOF\n"), 0u);
}

TEST_F(ExecutorSpawnLane, AnExpandingOperandForksAndKeepsItsEffectsThere) {
	EXPECT_EQ(spawned("/usr/bin/true >" + scratch.dir() + "/${x=f}"), 0u);
	std::string_view x;
	EXPECT_FALSE(state.lookup("x", x));
	EXPECT_EQ(spawned("/usr/bin/true >" + scratch.dir() + "/$(echo g)"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true >" + scratch.dir() + "/`echo h`"), 0u);
}

// #303: an operand whose expansion cannot assign, fail or run anything is
// expanded by the shell, around the spawn, as it is around a builtin.
TEST_F(ExecutorSpawnLane, AnOperandWithoutEffectsSpawns) {
	const std::string d = scratch.dir();
	EXPECT_EQ(spawned("out='" + d + "/a b'; /bin/echo q >\"$out\"; /bin/cat <$out >/dev/null"), 2u);
	EXPECT_EQ(spawned("o=" + d + "/o; /usr/bin/true >${o} 2>${o}e <${o:-x} 3>>${u-$o}"), 1u);
	EXPECT_EQ(spawned("/usr/bin/true >${u:+x}" + d + "/p 3>" + d + "/${#HOME}"), 1u);
	// Two words, so two files: `d/x` and `yz`.
	EXPECT_EQ(spawned("a=(x y); cd " + d + "; /usr/bin/true 2>/dev/null >" + d + "/${a}z; cd \"$OLDPWD\""), 0u);
	EXPECT_EQ(spawned("o=" + d + "/q.txt; /usr/bin/true >${o%.*} 3>${o%%.txt}r "
	                  "4>${o%/*}/s${o##*/} 5>/${o#/}x 6>${u:-${o}}"),
	          1u);
	EXPECT_EQ(spawned("/usr/bin/true >" + d + "/$1$#$?"), 1u);
	// Unset: an empty pathname, refused by the open the shell makes.
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >$no_such_var"), 1u);
	EXPECT_EQ(last_status, 1);  // zsh's, the lesh preset's: sh answers 2
}

TEST_F(ExecutorSpawnLane, AnOperandWithAnEffectStillForks) {
	const std::string d = scratch.dir();
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >" + d + "/${x:=f}"), 0u);
	EXPECT_EQ(value_of("x"), "<unset>");
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >" + d + "/${x?}"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >" + d + "/${x:?}"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >" + d + "/${u:-$(echo g)}"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >" + d + "/$((1))"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >" + d + "/$LINENO"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >" + d + "/${HOME/x/y}"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >" + d + "/${HOME:1}"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true 2>/dev/null >" + d + "/${#HOME:-x}"), 0u);
	EXPECT_EQ(spawned("set -u; /usr/bin/true 2>/dev/null >" + d + "/$HOME; set +u"), 0u);
}

TEST_F(ExecutorSpawnLane, OnlyALiteralSubscriptSpawns) {
	// A subscript is arithmetic under `set -o zsh` (#283), and arithmetic assigns.
	const std::string d = scratch.dir();
	EXPECT_EQ(spawned("set -o zsh; f=(a b); i=1; /usr/bin/true >" + d + "/$f[i++]"), 0u);
	EXPECT_EQ(value_of("i"), "1");
	EXPECT_EQ(spawned("/usr/bin/true >" + d + "/${f[i]}"), 0u);
	// Two words, so two files: `d/a` and `b`.
	EXPECT_EQ(spawned("cd " + d + "; /usr/bin/true >" + d + "/$f[1,2]; cd \"$OLDPWD\""), 0u);
	EXPECT_EQ(spawned("/usr/bin/true >" + d + "/$f[1] 3>" + d + "/${f[2]}"), 1u);
}

TEST_F(ExecutorSpawnLane, NoclobberReadWriteAndSelfDupFork) {
	EXPECT_EQ(spawned("set -C; /usr/bin/true >" + scratch.file("c")), 0u);
	EXPECT_EQ(spawned("set +C; /usr/bin/true <>" + scratch.file("rw")), 0u);
	EXPECT_EQ(spawned("/usr/bin/true >&1"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true 0<&0"), 0u);
	EXPECT_EQ(spawned("/usr/bin/true 2>&1"), 1u);
}

TEST_F(ExecutorSpawnLane, AMultioForks) {
	// #353: its writer is reaped after the command, which a spawn restored at
	// once cannot wait for. One target per fd still spawns.
	const std::string a = scratch.file("a");
	const std::string b = scratch.file("b");
	EXPECT_EQ(spawned("/bin/echo hi >" + a + " >" + b), 0u);
	EXPECT_EQ(spawned("/bin/cat <" + a + " <" + b + " >/dev/null"), 0u);
	EXPECT_EQ(spawned("/bin/echo hi >" + a + " 2>" + b), 1u);
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(spawned("/bin/echo hi >" + a + " >" + b), 1u);
}

TEST_F(ExecutorSpawnLane, PipelineStagesSpawn) {
	// Never-fork phase 1: a pipeline of externals spawns every stage. One whose
	// stage could not be told apart from its fork (#50) forks them all.
	EXPECT_EQ(spawned("/usr/bin/true | /usr/bin/true"), 2u);
	EXPECT_EQ(spawned("/bin/echo $(/usr/bin/true) | /usr/bin/true"), 0u);
}

namespace {

struct outcome {
	std::string out;
	int status = -1;
	bool operator==(const outcome&) const = default;
};

class ExecutorSpawnEquivalence : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;

	// The binary inherits THIS process's dispositions through `popen`, and a
	// test elsewhere in the suite may leave one ignored - which a non-
	// interactive `sh` cannot undo. Defaulted for the test, put back after.
	lesh::testing::saved_disposition _int{SIGINT}, _quit{SIGQUIT}, _term{SIGTERM},
		_pipe{SIGPIPE}, _usr1{SIGUSR1};
	void SetUp() override {
		for (const int signo : {SIGINT, SIGQUIT, SIGTERM, SIGPIPE, SIGUSR1})
			(void)std::signal(signo, SIG_DFL);
	}

	// `lesh SCRIPT` in the scratch directory, stdout and stderr together, in
	// the given lane. `prelude` runs in the `sh` that starts lesh - an ignore
	// set there is one lesh inherits on entry.
	outcome run_in(const std::string& script, bool fork_lane, const std::string& options,
	               const std::string& prelude = "") const {
		const std::string path = scratch.file("script.sh");
		std::ofstream{path} << script;
		const std::string command = prelude + " cd '" + scratch.dir() + "' && " +
		                            (fork_lane ? "LESH_SPAWN=fork " : "") + "'" LESH_BINARY
		                            "' " + options + " script.sh 2>&1 </dev/null";
		outcome result;
		lesh::testing::session_output ran = lesh::testing::run_in_session(command);
		result.out = std::move(ran.out);
		result.status = ran.status;
		return result;
	}

	// Both lanes, asserted equal, and the spawn lane's answer returned.
	outcome run(const std::string& script, const std::string& prelude = "",
	            const std::string& options = "") const {
		const outcome forked = run_in(script, true, options, prelude);
		const outcome spawned = run_in(script, false, options, prelude);
		EXPECT_EQ(forked.out, spawned.out) << script;
		EXPECT_EQ(forked.status, spawned.status) << script;
		return spawned;
	}
};

} // namespace

TEST_F(ExecutorSpawnEquivalence, Status) {
	EXPECT_EQ(run("/usr/bin/false; echo $?; /bin/sh -c 'exit 7'; echo $?\n").out, "1\n7\n");
}

TEST_F(ExecutorSpawnLane, ACommandThatIsFoundSpawnsWithAHandlerDefined) {
	// #384: only a name the search does not find needs the forked child.
	EXPECT_EQ(spawned("command_not_found_handler() { return 5; }; sleep 0; /usr/bin/true; :"), 2u);
	EXPECT_EQ(spawned("nosuch_384"), 0u);
	EXPECT_EQ(last_status, 5);
	EXPECT_EQ(spawned("PATH=/usr/bin:/bin sleep 0"), 0u);
	EXPECT_EQ(last_status, 0);
}

TEST_F(ExecutorSpawnEquivalence, ACommandThatIsNotFoundRunsTheHandler) {
	const std::string body = "() { echo \"h $* $A\"; /bin/echo ext; return 5; }\n"
	                         "A=1 nosuch a; echo $?; nosuch b | cat; x=$(nosuch c); echo \"$? $x\"\n"
	                         "nosuch d & wait $!; echo $?; (nosuch e; echo $?) >f; cat f; nosuch g\n";
	const std::string expected = "h nosuch a 1\next\n5\nh nosuch b \next\n5 h nosuch c \next\nh nosuch d \next\n5\n"
	                             "h nosuch e \next\n5\nh nosuch g \next\n";
	const outcome zsh = run("command_not_found_handler" + body);
	EXPECT_EQ(zsh.out, expected);
	EXPECT_EQ(zsh.status, 5);
	const outcome bash = run("command_not_found_handle" + body, "", "--emulate bash");
	EXPECT_EQ(bash.out, expected);
	EXPECT_EQ(bash.status, 5);
}

TEST_F(ExecutorSpawnEquivalence, KilledBySignal) {
	EXPECT_EQ(run("/bin/sh -c 'kill -TERM $$'; echo $?\n/bin/sh -c 'kill -KILL $$'; echo $?\n").out,
	          "143\n137\n");
}

TEST_F(ExecutorSpawnEquivalence, ASubstitutedPipelinesSignalIsTheSubshells) {
	// #438: `$( )` of a pipeline on the pipeline lane has the shell as its
	// stages' parent, where the forked one had a subshell whose trap was reset.
	// A one-command body was exec'd in place there, so the shell's trap runs.
	//
	// The first stage waits for the second (5 seconds at most). The trap gives the
	// body a real subshell, and one that dies of the signal between its two forks
	// never starts `cat`: nobody reads the text, and the value is empty, in zsh,
	// bash and dash as well.
	EXPECT_EQ(run("exec 2>/dev/null\nrm -f reads\ntrap 'echo trapped' INT\n"
	              // Exits once the shell took the signal: asleep again, or dead (#445).
	              "x=$(/bin/sh -c 'echo a; i=0;"
	              " while [ ! -e reads ] && [ $i -lt 500 ]; do sleep .01; i=$((i + 1)); done;"
	              " kill -s INT $PPID; echo b;"
	              " while case $(ps -o state= -p $PPID) in R*|U*) ;; *) false;; esac; do :; done'"
	              " | /bin/sh -c ': >reads; exec cat'); echo \"$? [$x]\"\n"
	              "x=$(/bin/sh -c 'kill -s INT $PPID'); echo \"$? [$x]\"\n")
	              .out,
	          "130 [a\nb]\ntrapped\n0 []\n");
}

TEST_F(ExecutorSpawnEquivalence, ScriptWithoutShebangRunsAsShellScript) {
	const std::string path = scratch.file("plain");
	std::ofstream{path} << "echo plain \"$@\"\n";
	::chmod(path.c_str(), 0755);
	EXPECT_EQ(run("./plain a b; echo $?\nPATH=.:$PATH plain c; echo $?\n").out,
	          "plain a b\n0\nplain c\n0\n");
}

TEST_F(ExecutorSpawnEquivalence, NotFoundNotExecutableAndADirectory) {
	std::ofstream{scratch.file("noexec")} << "x\n";
	::mkdir(scratch.file("adir").c_str(), 0755);
	EXPECT_EQ(run("no_such_command_290; echo $?\n./noexec; echo $?\n./adir; echo $?\n").out,
	          "script.sh:1: command not found: no_such_command_290\n127\n"
	          "script.sh:2: permission denied: ./noexec\n126\n"
	          "script.sh:3: permission denied: ./adir\n126\n");
}

TEST_F(ExecutorSpawnEquivalence, Redirections) {
	// `>&-` reaches the command closed: its status says so. Its complaint is the
	// C library's words - BSD's `echo: fflush`, GNU's `write error` (#380) - and
	// the two lanes are compared on it above, so only the words are dropped.
	EXPECT_EQ(run("/bin/echo one >f; /bin/echo two >>f; /bin/cat <f\n"
	              "/bin/echo err >&2 2>&1\n"
	              "/bin/sh -c 'echo three >&3' 3>g; /bin/cat g\n"
	              "/bin/echo gone >&- 2>e; echo $?; [ -s e ] && echo complained\n"
	              "/bin/cat </no/such; echo $?\n"
	              "no_such_command_290 2>/dev/null; echo $?\n")
	              .out,
	          "one\ntwo\nerr\nthree\n1\ncomplained\n"
	          "script.sh:5: no such file or directory: /no/such\n1\n127\n");
}

TEST_F(ExecutorSpawnEquivalence, Multios) {
	// #353, in the lesh preset the script runs under.
	EXPECT_EQ(run("/bin/echo hi >a >b; /bin/cat a b\n"
	              ": >d; /bin/cat <a <b >c >>d; /bin/cat d\n"
	              "/bin/sh -c 'echo e >&2; exit 3' 2>d 2>e; echo $?; /bin/cat d e\n"
	              "/bin/echo p >f | /bin/cat; /bin/cat f\n")
	              .out,
	          "hi\nhi\nhi\nhi\n3\ne\ne\np\np\n");
}

TEST_F(ExecutorSpawnEquivalence, FallbackShapesStillAgree) {
	EXPECT_EQ(run("/usr/bin/true >${x=f}; echo \"[$x]\"\n"
	              "set -C; /bin/echo a >f; /bin/echo b >f; echo $?; set +C\n"
	              "/bin/cat <<EOF\nhere\nEOF\n")
	              .out,
	          "[]\nscript.sh:2: file exists: f\nscript.sh:2: file exists: f\n1\nhere\n");
}

TEST_F(ExecutorSpawnEquivalence, HereStrings) {
	// #352: the lesh preset, so a second input joins the first (multios).
	EXPECT_EQ(run("/bin/cat <<< hi; /bin/cat <<< \"a  b\"; x='p  *'; /bin/cat <<< $x\n"
	              "/bin/cat 3<<< three <&3; /bin/cat <<< ''; echo $?\n"
	              "/bin/cat <<< $(echo sub); /bin/cat <<< ${u:-dflt}\n"
	              "echo A >a; /bin/cat <a <<< x; /bin/cat <<< y | /bin/cat\n"
	              "x=$(/bin/cat <<< cap); echo \"[$x]\"\n"
	              // BSD's wc pads its count and GNU's does not (#380): the blanks go.
	              "big=$(printf '%0100000d' 0); /bin/cat <<< \"$big\" | /usr/bin/wc -c | /usr/bin/tr -d ' '\n"
	              "/bin/cat <<EOF | /usr/bin/wc -c | /usr/bin/tr -d ' '\n$big\nEOF\n"
	              "/bin/cat <<EOF\nhd $u\nEOF\n")
	              .out,
	          "hi\na  b\np  *\nthree\n\n0\nsub\ndflt\nA\nx\ny\n[cap]\n"
	          "100001\n100001\nhd \n");
}

TEST_F(ExecutorSpawnEquivalence, PrefixAssignments) {
	EXPECT_EQ(run("x=1 /bin/sh -c 'echo $x'; echo \"[$x]\"\n"
	              "PATH=/no/where /bin/sh -c 'echo $PATH'\n")
	              .out,
	          "1\n[]\n/no/where\n");
}

TEST_F(ExecutorSpawnEquivalence, BackgroundJobsIgnoreSigint) {
	EXPECT_EQ(run("/bin/sh -c 'kill -INT $$; kill -QUIT $$; echo survived' & wait $!; echo $?\n"
	              "/bin/sh -c 'kill -INT $$; echo survived'; echo $?\n")
	              .out,
	          "survived\n0\n130\n");
}

// A `( )` in a script is a layer since #331 phase 6, and a command it runs has
// the shell as its parent (the $PPID divergence the owner accepted for phase
// 5). The tests below pin #306's claim in a FORKED `( )`, so they ask for one.
constexpr const char kForkedSubshell[] = "export LESH_SUBSHELL=fork;";

// THE LAST COMMAND OF A CHILD BECOMES THE CHILD (#306). `cmd &` and `( cmd )`
// forked a subshell that forked `cmd` again, so `$!` named the subshell and a
// `kill $!` left the command running. Now the command replaces the child, as
// in dash: its pid is `$!`, and its parent is the shell.
TEST_F(ExecutorSpawnEquivalence, TheLastCommandOfAChildIsTheChild) {
	EXPECT_EQ(run(R"sh(same() { [ -s "$1" ] && [ "$(cat "$1")" = "$2" ] && echo same || echo differs; }
/bin/sh -c 'echo $$ >p' & wait $!; same p $!
true && /bin/sh -c 'echo $$ >p' & wait $!; same p $!
{ :; /bin/sh -c 'echo $$ >p'; } & wait $!; same p $!
( /bin/sh -c 'echo $$ >p' ) & wait $!; same p $!
/bin/sh -c 'echo $PPID >p' & wait $!; same p $$
( /bin/sh -c 'echo $PPID >p' ); same p $$
( :; /bin/sh -c 'echo $PPID >p' ); same p $$
( ( /bin/sh -c 'echo $PPID >p' ) ); same p $$
( /bin/sh -c 'echo $PPID' ) | /bin/cat >p; same p $$
{ :; /bin/sh -c 'echo $PPID'; } | /bin/cat >p; same p $$
( /bin/sh -c 'echo $PPID >p' ) >/dev/null; same p $$
( /bin/sh -c 'echo $PPID >p'; : ); same p $$
)sh", kForkedSubshell)
	              .out,
	          "same\nsame\nsame\nsame\nsame\nsame\nsame\nsame\nsame\nsame\nsame\ndiffers\n");
}

TEST_F(ExecutorSpawnEquivalence, InALayeredSubshellEveryCommandsParentIsTheShell) {
	// What the shapes above that fork a second time answer with the layer,
	// in the spawn lane: under LESH_SPAWN=fork the body forks out at the
	// command and the subshell is its parent again.
	EXPECT_EQ(run_in(R"sh(same() { [ -s "$1" ] && [ "$(cat "$1")" = "$2" ] && echo same || echo differs; }
( /bin/sh -c 'echo $PPID >p'; : ); same p $$
( trap 'echo exit-trap' EXIT; /bin/sh -c 'echo $PPID >p' ); same p $$
( if /bin/sh -c 'echo $PPID >p'; then :; fi ); same p $$
f() { /bin/sh -c 'echo $PPID >p'; }; ( f ); same p $$
)sh", false, "")
	              .out,
	          "same\nexit-trap\nsame\nsame\nsame\n");
}

TEST_F(ExecutorSpawnEquivalence, KillingTheLastCommandReleasesItsPipe) {
	// Before #306 the subshell died and `sleep` held the pipe for all its 60 s. The
	// command writes `p` once it runs, so the kill cannot beat the exec.
	const auto start = std::chrono::steady_clock::now();
	EXPECT_EQ(run("{ /bin/sh -c 'echo $$ >p; exec /bin/sleep 60' &\n"
	              "  while [ ! -s p ]; do :; done; kill $!; } | /bin/cat; echo released\n"
	              "/bin/sleep 60 & kill $!; wait $!; echo $?\n")
	              .out,
	          "released\n143\n");
	EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds{45});
}

TEST_F(ExecutorSpawnEquivalence, AReplacedChildKeepsItsStatusAndSignals) {
	EXPECT_EQ(run("( /bin/sh -c 'exit 7' ); echo $?\n"
	              "( /bin/sh -c 'kill -TERM $$' ); echo $?\n"
	              "( ( /bin/sh -c 'kill -KILL $$' ) ); echo $?\n"
	              "/bin/sh -c 'exit 5' & wait $!; echo $?\n"
	              "( no_such_command_306 ) 2>/dev/null; echo $?\n"
	              "x=1; ( x=2; /bin/sh -c 'exit 3' ); echo \"$x $?\"\n")
	              .out,
	          "7\n143\n137\n5\n127\n1 3\n");
}

TEST_F(ExecutorSpawnEquivalence, ATrapKeepsTheChildAShell) {
	// dash: a trap is the shell's to run, so the command forks and the EXIT
	// trap runs after it, whatever ended it.
	EXPECT_EQ(run(R"sh(( trap 'echo exit-trap' EXIT; /bin/sh -c 'echo $PPID >p' ); [ "$(cat p)" = "$$" ] && echo same || echo differs
( trap 'echo exit-trap' EXIT; /bin/sh -c 'kill -TERM $$' ); echo $?
( trap 'echo usr1' USR1; /bin/sh -c 'kill -USR1 $PPID' ); echo $?
( trap '' INT; /bin/sh -c 'echo $PPID >p' ); [ "$(cat p)" = "$$" ] && echo same || echo differs
( ( trap 'echo inner' EXIT; /usr/bin/true ) ); echo $?
)sh", kForkedSubshell)
	              .out,
	          "exit-trap\ndiffers\nexit-trap\n143\nusr1\n0\nsame\ninner\n0\n");
}

// zsh's ZERR keeps a subshell a shell, as any trap with an action does: its
// last command fails inside it, and the subshell then fails as a command.
TEST_F(ExecutorSpawnEquivalence, AZerrTrapKeepsTheChildAShell) {
	EXPECT_EQ(run("trap 'echo zerr' ZERR; ( /usr/bin/false ); echo $?\n"
	              "x=$( /usr/bin/false ); echo \"[$x] $?\"\n"
	              "/usr/bin/false; echo $?\n")
	              .out,
	          "zerr\nzerr\n1\nzerr\n[zerr] 1\nzerr\n1\n");
}

// POSIX XCU 2.11: a trapped signal that arrives while `wait` blocks ends the
// wait at once with a status above 128, the trap runs, and the child is still
// there to be waited for.
TEST_F(ExecutorSpawnEquivalence, ATrappedSignalCutsAWaitShort) {
	EXPECT_EQ(run("trap 'echo got' USR1\n"
	              "/bin/sh -c 'kill -USR1 $PPID; sleep 1; exit 7' & p=$!\n"
	              "wait $p; kill -l $?; wait $p; echo $?\n")
	              .out,
	          "got\nUSR1\n7\n");
}

TEST_F(ExecutorSpawnEquivalence, AReplacedBackgroundJobStillIgnoresSigint) {
	EXPECT_EQ(run("( /bin/sh -c 'kill -INT $$; kill -QUIT $$; echo survived' ) & wait $!; echo $?\n"
	              "{ :; /bin/sh -c 'kill -INT $$; echo survived'; } & wait $!; echo $?\n")
	              .out,
	          "survived\n0\nsurvived\n0\n");
}

// THE BRANCH AN `if` OR A `case` TAKES IS LAST TOO (#307), as in dash. A
// condition, a branch with work after it and a function call still fork; so
// does a trap set inside the branch, which is checked where the command is.
TEST_F(ExecutorSpawnEquivalence, TheLastBranchOfAChildIsTheChild) {
	EXPECT_EQ(run(R"sh(same() { [ -s "$1" ] && [ "$(cat "$1")" = "$2" ] && echo same || echo differs; }
( if true; then /bin/sh -c 'echo $PPID >p'; fi ); same p $$
( if false; then :; else /bin/sh -c 'echo $PPID >p'; fi ); same p $$
( if false; then :; elif true; then :; /bin/sh -c 'echo $PPID >p'; fi ); same p $$
( case a in a) /bin/sh -c 'echo $PPID >p';; esac ); same p $$
( case a in b) :;; *) :; /bin/sh -c 'echo $PPID >p';; esac ); same p $$
( case a in a) : ;& b) /bin/sh -c 'echo $PPID >p';; esac ); same p $$
if true; then /bin/sh -c 'echo $$ >p'; fi & wait $!; same p $!
/bin/sh -c 'echo $PPID' | if true; then /bin/cat; fi >p; same p $$
( if /bin/sh -c 'echo $PPID >p'; then :; fi ); same p $$
( if true; then /bin/sh -c 'echo $PPID >p'; fi; : ); same p $$
( case a in a) /bin/sh -c 'echo $PPID >p' ;& b) :;; esac ); same p $$
( if true; then trap 'echo trap' EXIT; /bin/sh -c 'echo $PPID >p'; fi ); same p $$
f() { /bin/sh -c 'echo $PPID >p'; }; ( f ); same p $$
( if true; then /bin/sh -c 'exit 7'; fi ); echo $?
( case x in x) /bin/sh -c 'kill -TERM $$';; esac ); echo $?
( if false; then :; fi ); echo $?
)sh", kForkedSubshell)
	              .out,
	          "same\nsame\nsame\nsame\nsame\nsame\nsame\nsame\n"
	          "differs\ndiffers\ndiffers\ntrap\ndiffers\ndiffers\n7\n143\n0\n");
}

// THE CLAIM NAMES A TREE, NOT AN ADDRESS (#332). An `eval`'s, a dot script's
// and a function call's commands are trees built one after another in the same
// frame, so they share an address; a command in one of them that is not the
// child's last still forks, and the child's real last command still execs once
// they are gone.
TEST_F(ExecutorSpawnEquivalence, TheClaimOutlivesNoTree) {
	EXPECT_EQ(run(R"sh(same() { [ -s "$1" ] && [ "$(cat "$1")" = "$2" ] && echo same || echo differs; }
printf '%s\n' '/bin/sh -c "echo \$PPID >p"' ':' >s
( . ./s ); same p $$
( eval "$(cat s)" ); same p $$
( . ./s; . ./s ); same p $$
g() { /bin/sh -c 'echo $PPID >p'; }; f() { eval :; g; :; }
( f; f ); same p $$
( eval :; /bin/sh -c 'echo $PPID >p'; eval : ); same p $$
( . ./s; eval "$(cat s)"; f; /bin/sh -c 'echo $PPID >p' ); same p $$
)sh", kForkedSubshell)
	              .out,
	          "differs\ndiffers\ndiffers\ndiffers\ndiffers\nsame\n");
}

// `a | b &` FORKS ITS STAGES FROM THE SHELL (#307), as dash does: `$!` is the
// last stage, `kill $!` reaches it, `wait $!` waits for every stage and answers
// the pipeline's status, and no subshell sits between them.
TEST_F(ExecutorSpawnEquivalence, ABackgroundPipelineIsItsStages) {
	EXPECT_EQ(run(R"sh(same() { [ -s "$1" ] && [ "$(cat "$1")" = "$2" ] && echo same || echo differs; }
/bin/sleep 0 | /bin/sh -c 'echo $$ >p' & wait $!; same p $!
/bin/sh -c 'echo $PPID >p' | /bin/cat & wait; same p $$
: | /bin/sh -c 'echo $PPID >p' & wait; same p $$
/bin/sh -c 'exit 3' | /bin/sh -c 'exit 4' & wait $!; echo $?
/bin/sh -c 'exit 3' | /usr/bin/true & wait $!; echo $?
set -o pipefail; /bin/sh -c 'exit 3' | /usr/bin/true & set +o pipefail; wait $!; echo $?
/bin/sh -c 'exit 3' | /usr/bin/true & set -o pipefail; wait $!; echo $?; set +o pipefail
/bin/sh -c 'kill -INT $$; echo s1' | /bin/sh -c 'kill -QUIT $$; cat; echo s2' & wait $!; echo $?
/bin/sh -c 'sleep 1; echo first' | /bin/cat & wait $!; echo $?
/usr/bin/yes | /bin/sh -c 'echo $$ >p; exec /bin/sleep 20' & while [ ! -s p ] || [ "$(cat p)" != $! ]; do :; done; kill $!; wait $!; echo $?
)sh")
	              .out,
	          "same\nsame\nsame\n4\n0\n3\n0\ns1\ns2\n0\nfirst\n0\n143\n");
}

TEST_F(ExecutorSpawnEquivalence, ABackgroundPipelineReadsDevNullAndLeavesNoZombie) {
	// Only the FIRST stage reads /dev/null; the rest read the pipe. `wait` with
	// no operand reaps every stage, and `wait $!` after it still has the status (#275).
	EXPECT_EQ(run("echo data >in; exec <in\n"
	              "/bin/cat | /bin/cat & wait; echo [\n"
	              "echo piped | /bin/cat & wait\n"
	              "/usr/bin/true | /usr/bin/true & /usr/bin/true | /usr/bin/true & wait; echo $?\n"
	              "/bin/ps -A -o ppid=,stat= | /usr/bin/awk -v me=$$ '$1 == me && $2 ~ /Z/' | "
	              "/usr/bin/wc -l | /usr/bin/tr -d ' '\n"
	              "wait $! 2>/dev/null; echo $?\n")
	              .out,
	          "[\npiped\n0\n0\n0\n");
}

// A SHELL WITHOUT JOB CONTROL CREATES NO PROCESS GROUPS (#304). Every child a
// script runs - a foreground command, both ends of a pipeline, the command in a
// `( )`, an `&` job and an `&` subshell - is in the script's own group, as in
// dash. A group of its own put the command a script waits on out of reach of a
// terminal Ctrl-C and of a `killpg` of the script.
//
// `-n "$me"` FIRST: a `ps` that printed nothing would otherwise make every
// comparison an empty string against an empty string.
constexpr const char* kGroupProbeScript = R"sh(me=$(ps -o pgid= -p $$)
probe='ps -o pgid= -p $$'
/bin/sh -c "$probe" >fg
/bin/sh -c "$probe" | /bin/cat >stage1
/bin/echo | /bin/sh -c "$probe" >stage2
(/bin/sh -c "$probe" >sub; :)
/bin/sh -c "$probe" >bg & wait $!
(/bin/sh -c "$probe" >bgsub; :) & wait $!
for f in fg stage1 stage2 sub bg bgsub; do
  [ -n "$me" ] && [ "$(cat $f)" = "$me" ] && echo "$f same" || echo "$f differs"
done
)sh";
constexpr const char* kGroupProbeExpected =
	"fg same\nstage1 same\nstage2 same\nsub same\nbg same\nbgsub same\n";

TEST_F(ExecutorSpawnEquivalence, AScriptsChildrenStayInItsProcessGroup) {
	EXPECT_EQ(run(kGroupProbeScript).out, kGroupProbeExpected);
}

TEST_F(ExecutorSpawnEquivalence, ACommandStringsChildrenStayInItsProcessGroup) {
	// The same script as `-c`: `$0` is `script.sh` and nothing else changes.
	EXPECT_EQ(run(kGroupProbeScript, "", "-c \"$(cat script.sh)\"").out, kGroupProbeExpected);
}

TEST_F(ExecutorSpawnEquivalence, AKillpgOfAScriptReachesItsChildren) {
	// What tools/conformance.py's per-case group kill, a CI timeout and a
	// terminal's SIGINT all rely on: one signal to the script's group ends the
	// command it waits on and its `&` jobs, not just the shell.
	const std::string path = scratch.file("script.sh");
	std::ofstream{path} << "/bin/sleep 30 & echo $! >bg\n"
	                       "/bin/sh -c 'echo $$ >fg; exec /bin/sleep 30'\n"
	                       "echo not-reached\n";
	for (const bool fork_lane : {false, true}) {
		const std::string bg_file = scratch.file("bg");
		const std::string fg_file = scratch.file("fg");
		std::remove(bg_file.c_str());
		std::remove(fg_file.c_str());
		const pid_t shell = ::fork();
		ASSERT_NE(shell, -1);
		if (shell == 0) {
			(void)::setsid();
			if (::chdir(scratch.dir().c_str()) != 0)
				::_exit(120);
			if (fork_lane)
				::setenv("LESH_SPAWN", "fork", 1);
			else
				::unsetenv("LESH_SPAWN");
			::execl(LESH_BINARY, "lesh", "script.sh", static_cast<char*>(nullptr));
			::_exit(121);
		}
		const lesh::testing::session_leash leash{shell};

		auto read_pid = [](const std::string& file) {
			pid_t pid = 0;
			std::ifstream{file} >> pid;
			return pid;
		};
		pid_t bg = 0;
		pid_t fg = 0;
		for (int i = 0; i < 500 && (bg <= 0 || fg <= 0); ++i) {
			::usleep(10'000);
			bg = read_pid(bg_file);
			fg = read_pid(fg_file);
		}
		EXPECT_GT(bg, 0) << "fork lane: " << fork_lane;
		EXPECT_GT(fg, 0) << "fork lane: " << fork_lane;

		EXPECT_EQ(::killpg(shell, SIGTERM), 0);
		int status = 0;
		EXPECT_EQ(::waitpid(shell, &status, 0), shell);

		// Reparented and reaped once the shell is gone, so ESRCH is the answer
		// for a child the signal reached. Polled: the reaping is not ours.
		auto gone = [](pid_t pid) {
			for (int i = 0; i < 500; ++i) {
				if (::kill(pid, 0) == -1 && errno == ESRCH)
					return true;
				::usleep(10'000);
			}
			return false;
		};
		for (const pid_t child : {bg, fg}) {
			if (child <= 0)
				continue;
			const bool reached = gone(child);
			EXPECT_TRUE(reached) << "fork lane: " << fork_lane
			                     << ": a killpg of the script missed " << child;
			if (!reached)
				(void)::kill(child, SIGKILL);
		}
	}
}

TEST_F(ExecutorSpawnEquivalence, SigpipeFollowsTheShellsRule) {
	EXPECT_EQ(run("/bin/sh -c 'kill -PIPE $$; echo survived'; echo $?\n"
	              "trap '' PIPE; /bin/sh -c 'kill -PIPE $$; echo survived'; echo $?\n")
	              .out,
	          "141\nsurvived\n0\n");
}

TEST_F(ExecutorSpawnEquivalence, AnIgnoreInheritedOnEntryReachesTheCommand) {
	EXPECT_EQ(run("/bin/sh -c 'kill -USR1 $$; kill -TERM $$; echo survived'; echo $?\n",
	              "trap '' USR1 TERM;")
	              .out,
	          "survived\n0\n");
}

TEST_F(ExecutorSpawnEquivalence, CommandSubstitution) {
	EXPECT_EQ(run("echo \"[$(/bin/echo sub)]\"\nx=$(/bin/sh -c 'exit 3'); echo $?\n"
	              "echo \"[$(no_such_command_290 2>&1)]\"\n")
	              .out,
	          "[sub]\n3\n[script.sh:3: command not found: no_such_command_290]\n");
}

TEST_F(ExecutorSpawnEquivalence, Pipelines) {
	EXPECT_EQ(run("/bin/echo abc | /usr/bin/tr a x | /bin/cat; echo $?\n").out, "xbc\n0\n");
}

TEST_F(ExecutorSpawnEquivalence, InteractiveDefaultsDoNotReachTheCommand) {
	// `-i` with no terminal: the interactive defaults are on, and the lane is
	// still the spawn lane, so the command must get INT, QUIT and TERM back at
	// their defaults exactly as `become_command` gives them.
	EXPECT_EQ(run("/bin/sh -c 'kill -TERM $$'; echo $?\n/bin/sh -c 'kill -QUIT $$'; echo $?\n"
	              "/bin/sh -c 'kill -INT $$'; echo $?\n"
	              "trap '' TERM; /bin/sh -c 'kill -TERM $$; echo survived'; echo $?\n",
	              "", "-i")
	              .out,
	          "143\n131\n130\nsurvived\n0\n");
}

// #302: a command sees the three standard descriptors, the ones the user
// opened, and nothing of the shell's. The lister is `/bin/sh -c`, which opens
// nothing of its own, testing every fd below 256 with `[ -e /dev/fd/N ]` - a
// stat, not an open, so it never counts itself. It runs as a plain command, in
// `$( )`, as a first and a middle pipeline stage, in a subshell and in the
// background, then once more after `exec 3>f`, whose 3 must reach it.
//
// The expectation is the lister run straight from `popen`'s `sh`: whatever this
// test process holds without close-on-exec reaches lesh as well, and is not
// lesh's leak. The one #302 found was the script's own stream, which `main`
// held open as fd 3 for the whole run.
TEST_F(ExecutorSpawnEquivalence, ACommandInheritsOnlyTheStandardAndTheUsersDescriptors) {
	const std::string lister =
		"n=0; while [ $n -lt 256 ]; do [ -e /dev/fd/$n ] && printf \"%s \" $n; n=$((n+1)); done; echo";
	std::string baseline;
	{
		const std::string command = "/bin/sh -c '" + lister + "' 2>&1 </dev/null";
		std::FILE* pipe = ::popen(command.c_str(), "r");
		ASSERT_NE(pipe, nullptr);
		char chunk[4096];
		std::size_t got = 0;
		while ((got = std::fread(chunk, 1, sizeof(chunk), pipe)) > 0)
			baseline.append(chunk, got);
		(void)::pclose(pipe);
	}
	ASSERT_EQ(baseline.rfind("0 1 2 ", 0), 0u) << baseline;
	// The same set with the user's 3 in its sorted place.
	const std::string with_three =
		baseline.rfind("0 1 2 3 ", 0) == 0 ? baseline : "0 1 2 3 " + baseline.substr(6);

	const std::string script = "l='" + lister + "'\n"
	                           "/bin/sh -c \"$l\"\n"
	                           "echo \"$(/bin/sh -c \"$l\")\"\n"
	                           "/bin/sh -c \"$l\" | /bin/cat\n"
	                           ": | /bin/sh -c \"$l\" | /bin/cat\n"
	                           "(/bin/sh -c \"$l\")\n"
	                           "/bin/sh -c \"$l\" & wait\n"
	                           "exec 3>f\n"
	                           "/bin/sh -c \"$l\"\n";
	std::string expected;
	for (int k = 0; k < 6; ++k)
		expected += baseline;
	expected += with_three;
	EXPECT_EQ(run(script).out, expected);
}

// --- #291: a `$( )` of one simple external command spawns it, no subshell ---

TEST_F(ExecutorSpawnLane, ACaptureOfOneExternalCommandSpawnsIt) {
	// Counted HERE only when the shell spawned it: the forked subshell's own
	// spawns happen in a copy of the executor this test cannot see.
	EXPECT_EQ(spawned("x=$(/usr/bin/true)"), 1u);
	EXPECT_EQ(last_status, 0);
	EXPECT_EQ(spawned("x=$(/bin/sh -c 'exit 3')"), 1u);
	EXPECT_EQ(last_status, 3);
	EXPECT_EQ(spawned("y=a; x=$(/bin/echo \"$y\" ${y} $1 $? 2>&1 </dev/null)"), 1u);
	std::string_view x;
	ASSERT_TRUE(state.lookup("x", x));
	EXPECT_EQ(x, "a a 0");
	EXPECT_EQ(spawned("x=$(LC_ALL=C /usr/bin/true)"), 1u);
}

TEST_F(ExecutorSpawnLane, ACaptureThatFailsBeforeRunningReportsTheSubshellsStatus) {
	const int before = lowest_free_fd();
	EXPECT_EQ(spawned("x=$(no_such_command_291 2>/dev/null)"), 1u);
	EXPECT_EQ(last_status, 127);
	EXPECT_EQ(spawned("x=$(/usr/bin/true 2>/dev/null </no/such/file)"), 1u);
	EXPECT_EQ(last_status, 1);  // zsh's, the lesh preset's: sh answers 2
	EXPECT_EQ(lowest_free_fd(), before);
}

// #352: a body that reads a here-document or a here-string spawns onto the
// capture pipe like any other redirected command.
TEST_F(ExecutorSpawnLane, ACaptureWithAHereDocumentOrAHereStringSpawns) {
	EXPECT_EQ(spawned("x=$(/bin/cat <<EOF\nh\nEOF\n)"), 1u);
	EXPECT_EQ(value_of("x"), "h");
	EXPECT_EQ(spawned("x=$(/bin/cat <<< \"$HOME\")"), 1u);
	EXPECT_EQ(value_of("x"), value_of("HOME"));
	EXPECT_EQ(spawned("x=$(/bin/cat <<< $(echo y))"), 0u);
	EXPECT_EQ(value_of("x"), "y");
}

TEST_F(ExecutorSpawnLane, ACaptureTheSubshellCouldBeToldApartFromForks) {
	// Two commands, a negation, a compound command, an async list. A pipeline
	// is the pipeline lane's (never-fork phase 1). What this lane refuses, the
	// layer spawns from its own process since #331 phase 5 (its count is
	// spawned_in_layer, SubshellLayerLane); off here, this is the #291 lane's.
	state.set_subshells_in_layer(false);
	EXPECT_EQ(spawned("x=$(/usr/bin/true; /usr/bin/true)"), 0u);
	EXPECT_EQ(spawned("x=$(! /usr/bin/true)"), 0u);
	EXPECT_EQ(spawned("x=$({ /usr/bin/true; })"), 0u);
	EXPECT_EQ(spawned("x=$(/usr/bin/true &)"), 0u);
	// Expansions with an effect, or with a value that is the subshell's own.
	EXPECT_EQ(spawned("x=$(/bin/echo ${y=1})"), 0u);
	std::string_view y;
	EXPECT_FALSE(state.lookup("y", y));
	EXPECT_EQ(spawned("x=$(/bin/echo $(/usr/bin/true))"), 0u);
	EXPECT_EQ(spawned("x=$(/bin/echo `/usr/bin/true`)"), 0u);
	EXPECT_EQ(spawned("x=$(/bin/echo $((1+1)))"), 0u);
	EXPECT_EQ(spawned("x=$(/bin/echo $LINENO)"), 0u);
	EXPECT_EQ(spawned("set -u; x=$(/bin/echo $HOME); set +u"), 0u);
	// A function, `set -x`, an unsuitable redirection, a
	// readonly prefix, and a body that names no command.
	EXPECT_EQ(spawned("f() { /usr/bin/true; }; x=$(f)"), 0u);
	EXPECT_EQ(spawned("set -x; x=$(/usr/bin/true) 2>/dev/null; set +x"), 0u);
	EXPECT_EQ(spawned("x=$(/usr/bin/true >&1)"), 0u);
	EXPECT_EQ(spawned("readonly r=1; x=$(r=2 /usr/bin/true 2>/dev/null)"), 0u);
	EXPECT_EQ(spawned("x=$(z=1)"), 0u);
	state.set_spawns_without_fork(false);
	EXPECT_EQ(spawned("x=$(/usr/bin/true)"), 0u);
}

// #303: the operators that only choose or trim a value, in a body's words.
TEST_F(ExecutorSpawnLane, ACaptureWithValueOperatorsTakesItsLane) {
	EXPECT_EQ(spawned("y=; x=$(/bin/echo ${y:-a} ${y-b} ${u+c} ${y:+d} ${#HOME} ${HOME#/} "
	                  "${HOME##*/} ${HOME%/*} ${HOME%%/*} ${u:-${HOME}})"),
	          1u);
	EXPECT_EQ(captured("x=$(echo ${u:-z} \"${u-w}\" ${#u})"), 1u);
	EXPECT_EQ(value_of("x"), "z w 0");
	EXPECT_EQ(spawned("x=$(z=${u:-1} /usr/bin/true)"), 1u);
	// Assigning, failing and running stay the subshell's.
	EXPECT_EQ(captured("x=$(echo ${v:=1})"), 0u);
	EXPECT_EQ(value_of("v"), "<unset>");
	EXPECT_EQ(spawned("x=$(/bin/echo ${v?} 2>/dev/null)"), 0u);
	EXPECT_EQ(spawned("x=$(/bin/echo ${v:?} 2>/dev/null)"), 0u);
	// Running: the body is the layer's (#331 phase 4), and the `$( )` inside
	// it is the one that takes this lane.
	EXPECT_EQ(captured("x=$(echo ${v:-$(echo n)})"), 1u);
	EXPECT_EQ(captured("x=$(echo ${v:-`echo n`})"), 1u);
	EXPECT_EQ(value_of("x"), "n");
	EXPECT_EQ(captured("x=$(echo ${v:-$((1))})"), 0u);
	EXPECT_EQ(captured("set -u; x=$(echo ${v:-1}); set +u"), 0u);
}

TEST_F(ExecutorSpawnLane, ACaptureSubscriptIsALiteralOrForks) {
	// `$f[i++]` was taken as a plain read by #291 and assigned i in the shell.
	EXPECT_EQ(captured("set -o zsh; f=(a b c); i=1; x=$(echo $f[i++])"), 0u);
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(value_of("i"), "1");
	EXPECT_EQ(captured("x=$(echo ${f[i++]})"), 0u);
	EXPECT_EQ(captured("x=$(echo $#f[i++])"), 0u);
	EXPECT_EQ(value_of("i"), "1");
	EXPECT_EQ(captured("x=$(echo $f[2] ${f[3]} $#f)"), 1u);
	EXPECT_EQ(value_of("x"), "b c 3");
}

TEST_F(ExecutorSpawnLane, ACapturedCommandIsNotRememberedInTheHashTable) {
	EXPECT_EQ(spawned("hash -r; x=$(ls /)"), 1u);
	EXPECT_TRUE(state.commands().empty(state.search_path()));  // the private cache's (#425)
}

TEST_F(ExecutorSpawnEquivalence, CaptureOfOneCommand) {
	EXPECT_EQ(run("x=$(/usr/bin/printf 'a\\n\\n\\n'); echo \"[$x] $?\"\n"
	              "x=$(no_such_command_291); echo \"[$x] $?\"\n"
	              "x=$(/bin/sh -c 'kill -TERM $$'); echo $?\n"
	              "x=$(/bin/echo hi >&2); echo \"[$x]\"\n"
	              "x=$(/bin/cat </no/such); echo \"[$x] $?\"\n"
	              "x=$(/bin/echo a 2>&1 1>&2); echo \"[$x]\"\n"
	              "x=$(/bin/echo f >f); echo \"[$x] $(/bin/cat f)\"\n"
	              "readonly R=1; x=$(R=2 /bin/echo r); echo \"[$x] $?\"\n")
	              .out,
	          "[a] 0\nscript.sh:2: command not found: no_such_command_291\n[] 127\n143\nhi\n[]\n"
	          "script.sh:5: no such file or directory: /no/such\n[] 1\n[a]\n[] f\n"
	          "script.sh:8: read-only variable: R\n[] 1\n");  // the lesh preset: zsh's (#329)
}

TEST_F(ExecutorSpawnEquivalence, CaptureLargerThanThePipeAndClosedEarly) {
	EXPECT_EQ(run("x=$(/usr/bin/head -c 300000 /dev/zero | /usr/bin/tr '\\0' a); echo ${#x}\n"
	              "x=$(/usr/bin/head -c 300000 /dev/random); echo $?\n"
	              "x=$(/bin/sh -c 'echo a; exec 1>&-; echo late >&2'); echo \"[$x] $?\"\n")
	              .out,
	          "300000\n0\nlate\n[a] 0\n");
}

TEST_F(ExecutorSpawnEquivalence, CaptureSignalsFollowTheSubshellsTraps) {
	// A handler is the subshell's to reset and exec's to drop; an ignore stays.
	EXPECT_EQ(run("trap 'echo T' TERM; x=$(/bin/sh -c 'kill -TERM $$; echo s'); echo \"[$x] $?\"\n"
	              "trap '' TERM; x=$(/bin/sh -c 'kill -TERM $$; echo s'); echo \"[$x] $?\"\n"
	              "x=$(/bin/sh -c 'kill -PIPE $$; echo s'); echo \"[$x] $?\"\n"
	              "trap '' PIPE; x=$(/bin/sh -c 'kill -PIPE $$; echo s'); echo \"[$x] $?\"\n")
	              .out,
	          "[] 143\n[s] 0\n[] 141\n[s] 0\n");
}

TEST_F(ExecutorSpawnEquivalence, CaptureInAnInteractiveShell) {
	EXPECT_EQ(run("x=$(/bin/sh -c 'kill -INT $$'); echo $?\n"
	              "x=$(/bin/sh -c 'kill -QUIT $$'); echo $?\n"
	              "x=$(/bin/echo in); echo \"[$x]\"\n",
	              "", "-i")
	              .out,
	          "130\n131\n[in]\n");
}

TEST_F(ExecutorSpawnEquivalence, CaptureReadsTheShellsStdin) {
	std::ofstream{scratch.file("input")} << "line1\n";
	EXPECT_EQ(run("x=$(/bin/cat <input); echo \"[$x]\"\nexec <input; x=$(/bin/cat); echo \"[$x]\"\n").out,
	          "[line1]\n[line1]\n");
}

// --- #289: a forked `$( )` body's last command becomes the child ---
//
// A body no in-process or spawn lane takes forks a subshell, and its last
// command replaced that subshell rather than forking again, as `( )`'s does
// (#306): the command's parent is the shell. `:` first keeps every body off the
// one-command lanes.
TEST_F(ExecutorSpawnEquivalence, TheLastCommandOfAForkedCaptureIsTheChild) {
	EXPECT_EQ(run(R"sh(same() { [ "$1" = "$2" ] && echo same || echo differs; }
same "$(: ; /bin/sh -c 'echo $PPID')" $$
same "$(: ; true && /bin/sh -c 'echo $PPID')" $$
same "$(: ; { :; /bin/sh -c 'echo $PPID'; })" $$
same "$(: ; if true; then /bin/sh -c 'echo $PPID'; fi)" $$
same "$(: ; case a in a) /bin/sh -c 'echo $PPID';; esac)" $$
same "$(: ; ( /bin/sh -c 'echo $PPID' ))" $$
same "$(:
/bin/sh -c 'echo $PPID'
)" $$
same "$(x=1; /bin/sh -c 'echo $PPID' 2>/dev/null)" $$
same "$(: ; /bin/sh -c 'echo $PPID' <<EOF
here
EOF
)" $$
)sh")
	              .out,
	          "same\nsame\nsame\nsame\nsame\nsame\nsame\nsame\nsame\n");
}

// What `( )` keeps forking for, a `$( )` keeps forking for under
// LESH_SPAWN=fork: a trap set in the body, work after the command, a function,
// a loop, a background job the body waits for, and a command that is not on
// the last line. With the spawn lane on, the body runs in a layer and spawns
// the command from the shell itself (#331 phase 5), so its parent is the
// shell's pid - except where the layer still forks: a trap on a real signal
// and a job. The two lanes differ here by design, so each is asserted alone.
TEST_F(ExecutorSpawnEquivalence, AForkedCaptureKeepsItsExclusions) {
	const std::string script = R"sh(same() { [ "$1" = "$2" ] && echo same || echo differs; }
same "$(trap ': ' EXIT; /bin/sh -c 'echo $PPID')" $$
same "$(trap ': ' USR1; : ; /bin/sh -c 'echo $PPID')" $$
same "$(: ; /bin/sh -c 'echo $PPID'; :)" $$
same "$(: ; /bin/sh -c 'echo $PPID' || :)" $$
f() { /bin/sh -c 'echo $PPID'; }
same "$(: ; f)" $$
same "$(: ; for i in 1; do /bin/sh -c 'echo $PPID'; done)" $$
same "$(: ; ! /bin/sh -c 'echo $PPID')" $$
same "$(: ; /bin/sh -c 'echo $PPID' | /bin/cat)" $$
same "$(: ; /bin/sh -c 'echo $PPID' &
wait)" $$
same "$(/bin/sh -c 'echo $PPID'
:)" $$
same "$(: ; eval "/bin/sh -c 'echo \$PPID'")" $$
same "$(trap '' INT; : ; /bin/sh -c 'echo $PPID')" $$
)sh";
	EXPECT_EQ(run_in(script, true, "").out,
	          "differs\ndiffers\ndiffers\ndiffers\ndiffers\ndiffers\ndiffers\ndiffers\ndiffers\n"
	          "differs\ndiffers\nsame\n");
	EXPECT_EQ(run_in(script, false, "").out,
	          "same\ndiffers\nsame\nsame\nsame\nsame\nsame\nsame\ndiffers\nsame\nsame\nsame\n");
}

TEST_F(ExecutorSpawnEquivalence, AReplacedCaptureKeepsItsStatusTrapsAndSignals) {
	EXPECT_EQ(run(R"sh(x=$(: ; /bin/sh -c 'echo a; exit 7'); echo "[$x] $?"
x=$(: ; /bin/sh -c 'kill -TERM $$'); echo $?
x=$(: ; ( /bin/sh -c 'kill -KILL $$' )); echo $?
x=$(: ; no_such_command_289); echo $?
x=$(: ; /bin/echo f >/no/such/dir/f); echo $?
x=$(set -e; : ; /usr/bin/false); echo $?
x=$(trap 'echo T' EXIT; : ; /bin/echo body); echo "[$x]"
trap 'echo T' TERM; x=$(: ; /bin/sh -c 'kill -TERM $$; echo s'); echo "[$x] $?"; trap - TERM
trap '' TERM; x=$(: ; /bin/sh -c 'kill -TERM $$; echo s'); echo "[$x] $?"; trap - TERM
x=$(: ; /bin/sh -c 'kill -PIPE $$; echo s'); echo "[$x] $?"
x=$(: ; /bin/echo "[$(: ; /bin/echo in)]"); echo "$x"
x=$(: ; /bin/sh -c "exit $(: ; /bin/sh -c 'echo 4')"); echo $?
x=$(: ; /bin/sh -c 'echo $$ >p' & wait $!; echo $!); [ "$x" = "$(cat p)" ] && echo bang
y=1; x=$(y=2; /bin/sh -c 'exit 3'); echo "$y $?"
)sh")
	              .out,
	          "[a] 7\n143\n137\nscript.sh:4: command not found: no_such_command_289\n127\n"
	          "script.sh:5: no such file or directory: /no/such/dir/f\n1\n1\n[body\nT]\n"
	          "[] 143\n[s] 0\n[] 141\n[in]\n4\nbang\n1 3\n");
}

TEST_F(ExecutorSpawnEquivalence, AReplacedCaptureInAnInteractiveShell) {
	EXPECT_EQ(run("x=$(: ; /bin/sh -c 'kill -INT $$'); echo $?\n"
	              "x=$(: ; /bin/sh -c 'kill -QUIT $$'); echo $?\n"
	              "x=$(: ; /bin/sh -c 'echo $PPID'); [ \"$x\" = $$ ] && echo same\n",
	              "", "-i")
	              .out,
	          "130\n131\nsame\n");
}

// --- #291: a `$( )` of one state-pure builtin runs it in this process ---

TEST_F(ExecutorSpawnLane, ACaptureOfAPureBuiltinRunsInProcess) {
	EXPECT_EQ(captured("x=$(echo a b)"), 1u);
	EXPECT_EQ(value_of("x"), "a b");
	EXPECT_EQ(captured(R"(x=$(printf '%s-%s' y "$x"))"), 1u);
	EXPECT_EQ(value_of("x"), "y-a b");
	EXPECT_EQ(captured(R"(x=$(print -r 'a\tb'))"), 1u);
	EXPECT_EQ(value_of("x"), R"(a\tb)");
	EXPECT_EQ(captured("x=$(pwd)"), 1u);
	EXPECT_EQ(value_of("x"), state.logical_working_directory());
	EXPECT_EQ(captured("x=$(false)"), 1u);
	EXPECT_EQ(last_status, 1);
	EXPECT_EQ(captured("x=$([ a = a ]); y=$(test 1 -gt 2); z=$(:)"), 3u);
	EXPECT_EQ(last_status, 0);
	EXPECT_EQ(captured("x=$(printf %d 1x 2>/dev/null)"), 0u);  // redirected: forks
	EXPECT_EQ(captured("x=$(printf %d 1x)"), 1u);
	EXPECT_EQ(value_of("x"), "0");
	EXPECT_EQ(last_status, 1);
}

TEST_F(ExecutorSpawnLane, ACaptureOfAnyOtherBuiltinForks) {
	EXPECT_EQ(captured("x=$(cd /)"), 0u);
	EXPECT_EQ(captured("x=$(printf -v v hi)"), 0u);
	EXPECT_EQ(value_of("v"), "<unset>");
	EXPECT_EQ(captured("x=$(test -t 1)"), 0u);
	EXPECT_EQ(captured("x=$([ -p /dev/stdout ])"), 0u);
	EXPECT_EQ(captured("x=$(echo a >/dev/null)"), 0u);
	EXPECT_EQ(captured("x=$(v=1 echo a)"), 0u);
	EXPECT_EQ(captured("x=$(echo ${v=1})"), 0u);
	EXPECT_EQ(value_of("v"), "<unset>");
	EXPECT_EQ(captured("echo() { :; }; x=$(echo a); unset -f echo"), 0u);
	EXPECT_EQ(captured("x=$(command echo a)"), 0u);
	EXPECT_EQ(captured("x=$(echo a; echo b)"), 0u);
	state.set_spawns_without_fork(false);
	EXPECT_EQ(captured("x=$(echo a)"), 0u);
}

TEST_F(ExecutorSpawnEquivalence, CaptureOfAPureBuiltin) {
	EXPECT_EQ(run(R"(x=$(echo a b); echo "[$x] $?"
x=$(printf '%s-%d\n' a 1 b 2); echo "[$x] $?"
x=$(printf %d 1x); echo "[$x] $?"
x=$(printf %z 1); echo "[$x] $?"
x=$(printf '%b' 'a\cb'); echo "[$x]"
x=$(print 'a\tb' 'é'); echo "[$x]"
x=$(print -s a); echo "[$x] $?"
x=$(pwd -Z); echo "[$x] $?"
mkdir -p d; cd d; x=$(pwd); echo "${x##*/}"; cd ..
x=$(cd d; pwd); echo "${x##*/}"
x=$(test 1 -gt); echo $?
x=$([ a ); echo $?
x=$(test -t 1); echo $?
y=w; x=$(echo "h $y" $#); echo "[$x]"
)")
	              .out,
	          "[a b] 0\n[a-1\nb-2] 0\n"
	          "script.sh:3: bad math expression: operator expected at `x'\n[0] 1\n"
	          "script.sh:printf:4: %z: invalid directive\n[] 1\n[a]\n[a\tb é]\n"
	          "[] 0\n"
	          "script.sh:pwd:8: bad option: -Z\n[] 1\nd\nd\n"
	          "script.sh:11:1: test: 1: unexpected operator\n2\n"
	          "script.sh:12:1: [: missing ]\n2\n1\n[h w 0]\n");
}

// --- #303: expansions that cannot assign, fail or run anything ---

TEST_F(ExecutorSpawnEquivalence, OperandsWithValueOperators) {
	// Unset and empty under each operator, patterns with `*`, a nested default,
	// an unquoted operand holding a space and one holding a `*` - one field,
	// never globbed - and an unset or empty operand, which no open can take.
	EXPECT_EQ(run(R"(d=d$$; mkdir $d; cd $d
e=; o=out.txt; s='a b'; g='*.txt'
/bin/echo 1 >"$o"; /bin/echo 2 >>$o; /bin/cat <${o}
/bin/echo >${u:-u1}; /bin/echo >${e:-e1}; /bin/echo >${u-u2}; /bin/echo >${e-e2}x
/bin/echo >${u:+u3}p; /bin/echo >${e:+e3}q; /bin/echo >${u+u4}r; /bin/echo >${e+e4}s
/bin/echo >${o%.*}.a; /bin/echo >${o%%t*}b; /bin/echo >z${o#*t}c; /bin/echo >${o##*t}d
/bin/echo >${u:-${e:-${o}}}n
/bin/echo >$s; /bin/echo >$g; /bin/echo >${#o}
printf '[%s]' *; echo
/bin/echo >$unset_303; echo $?
/bin/echo >"$e"; echo $?
)")
	              .out,
	          "1\n2\n"
	          "[*.txt][7][a b][d][e1][e4s][oub][out.a][out.txt][out.txtn][p][q][r][u1][u2][x]"
	          "[z.txtc]\n"
	          "script.sh:10: no such file or directory: \n1\n"
	          "script.sh:11: no such file or directory: \n1\n");
}

TEST_F(ExecutorSpawnEquivalence, OperandsWithEffectsKeepTheirLane) {
	EXPECT_EQ(run("/bin/echo a >${x:=f1}; echo \"[$x]\"; /bin/cat f1\n"
	              "/bin/echo b >${y?unset}; echo $?\n")
	              .out,
	          "[]\na\nscript.sh:2: y: unset\n1\n");
	EXPECT_EQ(run("set -u; /bin/echo a >${o:-f}; echo $?; /bin/echo b >$o; echo $?\n").out,
	          "0\nscript.sh:1: o: parameter not set\n1\n");
}

TEST_F(ExecutorSpawnEquivalence, CaptureWithValueOperators) {
	EXPECT_EQ(run(R"(e=; o=out.txt
x=$(/bin/echo ${u:-a} ${e:-b} ${u-c} "${e-d}" ${u:+f} ${e:+g} ${o+h}); echo "[$x]"
x=$(printf %s "${u:-z}"); echo "[$x]"
x=$(echo ${o%.*} ${o%%t*} ${o#*t} ${o##*t} ${#o} ${u:-${e:-${o}}}); echo "[$x]"
x=$(/bin/echo "${o%*}" ${o#"*"}); echo "[$x]"
x=$(echo ${v:=1}); echo "[$x] [$v]"
)")
	              .out,
	          "[a b c  h]\n[z]\n[out ou .txt 7 out.txt]\n[out.txt out.txt]\n[1] []\n");
}

TEST_F(ExecutorSpawnEquivalence, ZshSubscripts) {
	EXPECT_EQ(run(R"(f=(a b c); i=1
x=$(echo $f[i++]); echo "[$x] $i"
x=$(/bin/echo $f[2] ${f[3]}); echo "[$x] $i"
/bin/echo w >$f[1]; /bin/cat a
)",
	              "", "-o zsh")
	              .out,
	          "[a] 1\n[b c] 1\nw\n");
}

// --- #296: `$(<file)` is read by the shell, with no fork ---

TEST_F(ExecutorSpawnLane, ACaptureOfALoneInputRedirectionReadsInProcess) {
	const std::string f = scratch.file("f");
	std::ofstream{f} << "a\nb\n\n\n";
	const int before = lowest_free_fd();
	EXPECT_EQ(captured("x=$(<" + f + ")"), 1u);
	EXPECT_EQ(value_of("x"), "a\nb");
	EXPECT_EQ(last_status, 0);
	EXPECT_EQ(captured("g=" + f + "; x=$(< \"$g\")"), 1u);
	EXPECT_EQ(value_of("x"), "a\nb");
	EXPECT_EQ(captured("x=$(0<${u:-" + f + "})"), 1u);
	EXPECT_EQ(value_of("x"), "a\nb");
	EXPECT_EQ(captured("x=$(</no/such/file 2>/dev/null)"), 0u);
	EXPECT_EQ(lowest_free_fd(), before);
}

TEST_F(ExecutorSpawnLane, ACaptureOfAnyOtherRedirectionForks) {
	const std::string f = scratch.file("f");
	std::ofstream{f} << "a\n";
	// An operand with an effect, a second redirection, another fd or operator.
	EXPECT_EQ(captured("x=$(<${y=" + f + "})"), 0u);
	EXPECT_EQ(value_of("y"), "<unset>");
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(captured("x=$(<$(echo " + f + "))"), 0u);
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(captured("f=" + f + "; set -u; x=$(<$f); set +u"), 0u);
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(captured("x=$(<" + f + " 2>/dev/null)"), 0u);
	// Under the lesh preset these two run a null command on the inherited stdin,
	// as zsh does: `3<f` is $READNULLCMD (`more`), `<&0` is $NULLCMD (`cat`).
	// They finish because test_main makes that stdin /dev/null.
	EXPECT_EQ(captured("x=$(3<" + f + ")"), 0u);
	EXPECT_EQ(captured("x=$(<>" + f + ")"), 0u);
	EXPECT_EQ(captured("x=$(<&0)"), 0u);
	state.set_spawns_without_fork(false);
	EXPECT_EQ(captured("x=$(<" + f + ")"), 0u);
	EXPECT_EQ(value_of("x"), "a");
}

TEST_F(ExecutorSpawnLane, ACaptureFileReadLeavesAClosedStdinClosed) {
	const std::string f = scratch.file("f");
	std::ofstream{f} << "a\n";
	const int saved = ::dup(STDIN_FILENO);
	::close(STDIN_FILENO);
	const uint64_t read_here = captured("x=$(<" + f + ")");
	errno = 0;
	const int flags = ::fcntl(STDIN_FILENO, F_GETFD);
	const int error = errno;
	::dup2(saved, STDIN_FILENO);
	::close(saved);
	EXPECT_EQ(read_here, 1u);
	EXPECT_EQ(flags, -1);
	EXPECT_EQ(error, EBADF);
	EXPECT_EQ(value_of("x"), "a");
}

// Both lanes: with LESH_SPAWN=fork the forked child reads the file.
TEST_F(ExecutorSpawnEquivalence, CaptureOfAFile) {
	std::ofstream{scratch.file("f")} << "a\nb\n\n\n";
	std::ofstream{scratch.file("nn")} << "no newline";
	std::ofstream{scratch.file("big")} << std::string(300000, 'x') << "\n";
	::mkdir(scratch.file("adir").c_str(), 0755);
	EXPECT_EQ(run(R"X(x=$(<f); echo "[$x] $?"
x=$(< "nn"); echo "[$x] $?"
x=$(<big); echo "${#x}"
x=$(<nosuch); echo "[$x] $?"
x=$(<adir); echo "[$x] $?"
x=$(<$(echo f)); echo "[$x] $?"
x=$(<${y=nn}); echo "[$x] [$y]"
exec 3<f; x=$(<nn); read -r l <&3; echo "[$l] [$x]"
echo "$(<f)$(<nn)"
)X")
	              .out,
	          "[a\nb] 0\n[no newline] 0\n300000\n"
	          "script.sh:4: no such file or directory: nosuch\n[] 1\n"
	          "script.sh:5:1: adir: Is a directory\n[] 1\n"
	          "[a\nb] 0\n[no newline] []\n[a] [no newline]\na\nbno newline\n");
}

// #400: a process substitution among a command's WORDS is started by the
// shell before either lane, so the command keeps the spawn lane and holds the
// fd across `posix_spawn` as it would across exec; one as a redirection's
// OPERAND is expanded in the forked child, as `$( )` there is.
TEST_F(ExecutorSpawnLane, AProcessSubstitutionAmongTheWordsKeepsTheLane) {
	const auto run_parsed = [this](std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source, &state);
		last_status = ex.run(parsed);
		return ex.spawned_without_fork();
	};
	const int before = lowest_free_fd();
	EXPECT_EQ(run_parsed("/bin/cat <(echo a) >/dev/null"), 1u);
	EXPECT_EQ(last_status, 0);
	EXPECT_EQ(run_parsed("/bin/cat < <(echo a) >/dev/null"), 0u);
	EXPECT_EQ(last_status, 0);
	EXPECT_EQ(run_parsed("x=$(/bin/cat <(echo a)); y=$(< <(echo b))"), 0u);
	EXPECT_EQ(value_of("x"), "a");
	EXPECT_EQ(value_of("y"), "b");
	EXPECT_EQ(lowest_free_fd(), before);
}

TEST_F(ExecutorSpawnEquivalence, ProcessSubstitution) {
	EXPECT_EQ(run(R"X(/bin/cat <(echo a) <(/bin/echo b)
/usr/bin/wc -c < <(echo hi) | tr -d ' '
x=$(/bin/cat <(echo in)); echo $x
/bin/cat =(echo file)
f() { /bin/cat $1; }; f <(echo fn)
)X")
	              .out,
	          "a\nb\n3\nin\nfile\nfn\n");
	// bash's `$!` and `wait`.
	EXPECT_EQ(run("/usr/bin/true <(exit 4); wait $!; echo $?\n", "", "--emulate bash").out,
	          "4\n");
}

// A substitution's child holds none of the fds its siblings in the same
// command are about to hand over: the second `<(...)`'s body, a builtin that
// never execs, sees only its own pipe and the standard three.
TEST_F(ExecutorSpawnEquivalence, ASubstitutionsChildHoldsNoSiblingsFd) {
	EXPECT_EQ(run("/bin/cat <(true) <(echo /dev/fd/<10->(N)) <(true); echo end\n").out,
	          "\nend\n");
}

// ksh93u+m subshell.sh:1465-1498 (#427, cases H15 and H16 of
// docs/research/ksh93-tests-for-never-fork.md). A `$( )` reads its pipe until
// EVERY writer has closed it, not until its body returns: a background child
// that closes or redirects its stdout lets the substitution end at once, and
// one that keeps it holds the substitution for as long as it lives. When `$( )`
// stops forking (#331) the capture is the shell's own read loop and has to get
// both right. Timed in both lanes; the bounds are loose (the binary is ASan).
namespace {

double seconds_of(const std::function<outcome()>& run_once, outcome& result) {
	const auto begin = std::chrono::steady_clock::now();
	result = run_once();
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
}

} // namespace

TEST_F(ExecutorSpawnEquivalence, ACaptureEndsWhenTheBackgroundWriterClosesOrRedirectsStdout) {
	// Each background child sleeps 30 s with stderr off the pipe `run_in` reads,
	// so the wait measured here is the capture's alone. The limit is far from
	// both: a busy machine needed 2 s where nothing waited (#443).
	const std::string script =
		": $( (exec >&-; sleep 30) 2>/dev/null & )\n"
		": $( (exec >/dev/null; sleep 30) 2>/dev/null & )\n"
		": $( /bin/sh -c 'exec >&-; sleep 30' 2>/dev/null & )\n"
		"echo done\n";
	for (const bool fork_lane : {true, false}) {
		outcome result;
		const double took = seconds_of([&] { return run_in(script, fork_lane, ""); }, result);
		EXPECT_EQ(result.out, "done\n") << (fork_lane ? "fork" : "spawn");
		EXPECT_LT(took, 20) << (fork_lane ? "fork" : "spawn") << " lane waited for a closed writer";
	}
}

TEST_F(ExecutorSpawnEquivalence, ACaptureWaitsForABackgroundWriterThatKeepsStdout) {
	const std::string script = ": $( (exec 3>&1; exec 1>&3; sleep 1) 2>/dev/null & )\necho done\n";
	for (const bool fork_lane : {true, false}) {
		outcome result;
		const double took = seconds_of([&] { return run_in(script, fork_lane, ""); }, result);
		EXPECT_EQ(result.out, "done\n") << (fork_lane ? "fork" : "spawn");
		EXPECT_GE(took, 0.9) << (fork_lane ? "fork" : "spawn") << " lane stopped reading early";
	}
}

TEST_F(ExecutorSpawnEquivalence, EveryStagesStatus) {
	// #421: $pipestatus and $PIPESTATUS, spawned and forked.
	EXPECT_EQ(run(lesh::testing::kPipelineStatusScript).out, lesh::testing::kPipelineStatusZsh);
	EXPECT_EQ(run(lesh::testing::kPipelineStatusScript, "", "--emulate bash").out,
	          lesh::testing::kPipelineStatusBash);
}

// #417: `&>` and `&>>`.
TEST_F(ExecutorSpawnLane, BothOutputsToAFileSpawn) {
	const std::string out = scratch.file("both");
	const auto spawned = [&](const std::string& line) {
		tree_walking_executor ex{pool, state};
		last_status = ex.run_input(line);
		return ex.spawned_without_fork();
	};
	const int before = lowest_free_fd();
	EXPECT_EQ(spawned("/bin/sh -c 'echo o; echo e >&2' &>" + out), 1u);
	EXPECT_EQ(spawned("/bin/sh -c 'echo o; echo e >&2' &>>" + out), 1u);
	EXPECT_EQ(lowest_free_fd(), before);
	std::ifstream in{out};
	EXPECT_EQ((std::string{std::istreambuf_iterator<char>{in}, {}}), "o\ne\no\ne\n");
	EXPECT_EQ(spawned("set -C; /usr/bin/true &>" + out), 0u);
	EXPECT_NE(last_status, 0);
}

TEST_F(ExecutorSpawnEquivalence, BothOutputsToAFile) {
	EXPECT_EQ(run("t() { /bin/sh -c 'echo o; echo e >&2'; }\n"
	              "/bin/sh -c 'echo o; echo e >&2' &>f; cat f; /bin/sh -c 'echo o; echo e >&2' &>>f; cat f\n"
	              "/bin/sh -c 'echo o; echo e >&2' &>a 2>b; cat a; echo -; cat b\n"
	              "/bin/sh -c 'echo o; echo e >&2' &>a >c; echo -; cat a; echo -; cat c\n"
	              "/bin/sh -c 'echo o; echo e >&2' &>/dev/null; echo $?; /usr/bin/true &>/nonexistent/x; echo $?\n")
	              .out.substr(0, 12),
	          "o\ne\no\ne\no\ne\n");
}

// #347: the computed parameters share one buffer, so a target made of two of
// them, or a second target, must not write over the first.
TEST_F(ExecutorSpawnEquivalence, TargetsMadeOfComputedParameters) {
	EXPECT_EQ(run("names=(CPUTYPE OSTYPE MACHTYPE VENDOR HOST LOGNAME USERNAME ZSH_VERSION ZSH_NAME ZSH_SUBSHELL ARGC\n"
	              "  HISTCMD COLUMNS LINES status LINENO SHLVL)\n"
	              "mkdir d$$; cd d$$\n"
	              "for a in $names; do for b in $names; do\n"
	              "  eval \"/bin/echo 1 >1-\\$$a\\$$b; w=1-\\$$a\\$$b; [[ -s \\$w ]] || echo \\\"$a $b: no \\$w\\\"\"\n"
	              "done; done; echo done\n")
	              .out,
	          "done\n");
	EXPECT_EQ(run("c=$CPUTYPE o=$OSTYPE\n"
	              "/bin/echo 1 >$CPUTYPE$OSTYPE; cat $c$o\n"
	              "/bin/echo 2 >\"$OSTYPE$CPUTYPE\"; cat $o$c\n"
	              "/bin/echo 3 >${CPUTYPE%64}${OSTYPE#darwin}; cat ${c%64}${o#darwin}\n"
	              "/bin/echo 4 >${CPUTYPE:-w}-${OSTYPE:-w}-${nope:-w}; cat $c-$o-w\n"
	              "/bin/sh -c 'echo 5; echo 6 >&2' >$OSTYPE 2>$CPUTYPE; cat $o $c\n"
	              "/bin/cat <$CPUTYPE$OSTYPE >$OSTYPE$OSTYPE; cat $o$o\n"
	              "x=$(/bin/echo 7 >$CPUTYPE$OSTYPE); cat $c$o\n"
	              "/bin/echo 8 >$CPUTYPE$OSTYPE & wait; cat $c$o\n"
	              "set -C; /bin/echo 9 >$CPUTYPE$OSTYPE; echo $?; cat $c$o\n")
	              .out.substr(0, 18),
	          "1\n2\n3\n4\n5\n6\n1\n7\n8\n");
}

// #417: a sourced file and a function's file are read whole, whatever they are.
TEST_F(ExecutorSpawnEquivalence, FilesThatAreSourced) {
	EXPECT_EQ(run("printf 'echo no newline' >a; . ./a; : >e; . ./e; echo $?\n"
	              "{ for i in {1..3000}; do echo \"v=$i # padding padding padding\"; done; echo 'echo $v'; } >big; . ./big\n"
	              "rm -f p; mkfifo p; cat big >p & . ./p; wait; . /dev/fd/3 3<a\n"
	              "mkdir -p fn; { for i in {1..3000}; do echo \"v=$i\"; done; printf 'echo fn $v $1'; } >fn/long; : >fn/none\n"
	              "fpath=($PWD/fn); autoload -Uz long none; long x; none; echo $?\n")
	              .out,
	          "no newline\n0\n3000\n3000\nno newline\nfn 3000 x\n0\n");
}

// #417: one function's text from `$functions`, without the others'.
TEST_F(ExecutorSpawnEquivalence, OneFunctionsText) {
	EXPECT_EQ(run("a() { echo A; }; b() { echo B; }; echo ${+functions[a]}${+functions[c]}\n"
	              "echo ${functions[a]/A/${functions[b]}}; [[ $functions[a] == $functions[b] ]] || echo differ\n"
	              "functions[a]+='; echo more'; a; functions[n]+='echo new'; n; unset 'functions[b]'; echo ${+functions[b]}\n"
	              "autoload -Uz stub; echo $functions[stub]; all=(\"${(@)functions}\"); echo ${all[(Ie)$functions[a]]:+in}\n")
	              .out,
	          "10\n\techo \techo B\ndiffer\nA\nmore\nnew\n0\nbuiltin autoload -XU\nin\n");
}

// $langinfo's locale is kept between questions, and made again for a script
// that runs in this process with another environment (#417).
TEST_F(ExecutorSpawnEquivalence, LanginfoFollowsTheEnvironment) {
	for (const char* name : {"de_DE.UTF-8", "fr_FR.UTF-8"}) {
		const locale_t there = ::newlocale(LC_ALL_MASK, name, nullptr);
		if (there == nullptr)
			GTEST_SKIP() << "no locale " << name << " on this system";
		::freelocale(there);
	}
	// US-ASCII, or glibc's ANSI_X3.4-1968.
	const locale_t c = ::newlocale(LC_ALL_MASK, "C", nullptr);
	const std::string ascii = ::nl_langinfo_l(CODESET, c);
	::freelocale(c);
	EXPECT_EQ(run("echo 'zmodload zsh/langinfo; echo $langinfo[CODESET] $langinfo[DAY_1] $langinfo[DAY_1]' >day; chmod +x day\n"
	              ". ./day; LC_TIME=de_DE.UTF-8 ./day; LC_ALL=C ./day; (LANG=fr_FR.UTF-8 ./day); ./day\n",
	              "unset LC_ALL LC_TIME LC_CTYPE; export LANG=en_US.UTF-8;")
	              .out,
	          "UTF-8 Sunday Sunday\nUTF-8 Sonntag Sonntag\n" + ascii + " Sunday Sunday\nUTF-8 dimanche dimanche\nUTF-8 Sunday Sunday\n");
}
