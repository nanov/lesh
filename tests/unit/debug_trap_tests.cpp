// #428: the DEBUG trap, zsh's under the lesh preset, bash's under `--emulate
// bash`, and none under `--emulate sh`, which refuses it as dash does.
//
// `TrapDebugFlag` runs in this process and pins the one byte the executor
// tests on every command: zero unless a DEBUG trap with an action is set, and
// which style it is. `TrapDebug` runs the real binary per script in all three
// lanes - as it is, under LESH_SUBSHELL=fork and under LESH_SPAWN=fork - and
// asserts the same output and status in each, and the reference shell's.

#include "runtime/executor.h"

#include "runtime/shell_state.h"
#include "runtime/signals.h"
#include "syntax/parser.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/wait.h>

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

class TrapDebugFlag : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;

	int run(std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source, &state);
		return ex.run(parsed);
	}
	uint8_t flag() const { return state.signals().debug_trap(); }
};

} // namespace

TEST_F(TrapDebugFlag, ZeroUntilATrapWithAnActionIsSet) {
	EXPECT_EQ(flag(), 0);
	EXPECT_EQ(run("trap '' DEBUG"), 0);
	EXPECT_EQ(flag(), 0);
	EXPECT_EQ(run("trap ': x' DEBUG"), 0);
	EXPECT_EQ(flag(), signal_state::kDebugList | signal_state::kDebugSubshell);
	EXPECT_EQ(run("trap - DEBUG"), 0);
	EXPECT_EQ(flag(), 0);
	EXPECT_EQ(run("TRAPDEBUG() { :; }"), 0);
	EXPECT_EQ(flag(), signal_state::kDebugList | signal_state::kDebugSubshell);
	EXPECT_EQ(run("unfunction TRAPDEBUG"), 0);
	EXPECT_EQ(flag(), 0);
}

TEST_F(TrapDebugFlag, TheStyleFollowsThePreset) {
	EXPECT_EQ(run("trap ': x' DEBUG"), 0);
	EXPECT_EQ(flag(), signal_state::kDebugList | signal_state::kDebugSubshell);
	state.install_emulation({emulation::bash, true});
	EXPECT_EQ(flag(), signal_state::kDebugNode);
	EXPECT_EQ(state.signals().call_traps(), signal_state::kCallDebug);
	EXPECT_EQ(run("set -T"), 0);
	EXPECT_EQ(flag(), signal_state::kDebugNode | signal_state::kDebugSubshell);
	EXPECT_EQ(run("set +T; trap - DEBUG; trap x ERR RETURN"), 0);
	EXPECT_EQ(state.signals().call_traps(), signal_state::kCallErr | signal_state::kCallReturn);
	EXPECT_EQ(run("trap - ERR RETURN; trap ': x' DEBUG"), 0);
	state.install_emulation({emulation::zsh, true});
	EXPECT_EQ(state.signals().call_traps(), 0);  // so a call there tests one zero byte
	EXPECT_EQ(flag(), signal_state::kDebugList | signal_state::kDebugSubshell);
}

TEST_F(TrapDebugFlag, ShRefusesItAndAFunctionIsNotATrap) {
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(run("trap ': x' DEBUG"), 1);
	EXPECT_EQ(flag(), 0);
	EXPECT_EQ(run("TRAPDEBUG() { :; }"), 0);
	EXPECT_EQ(flag(), 0);
}

namespace {

struct outcome {
	std::string out;
	int status = -1;
};

class TrapDebug : public ::testing::Test {
protected:
	lesh::testing::temp_path scratch;

	outcome run_in(const std::string& script, const char* lane, const char* options) const {
		const std::string path = scratch.file("script.sh");
		std::ofstream{path} << script;
		const std::string command = "cd '" + scratch.dir() + "' && " + lane + "'" LESH_BINARY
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

	// All three lanes asserted equal; the default lane's answer returned.
	outcome run(const std::string& script, const char* options = "") const {
		const outcome mine = run_in(script, "", options);
		for (const char* lane : {"LESH_SUBSHELL=fork ", "LESH_SPAWN=fork "}) {
			const outcome other = run_in(script, lane, options);
			EXPECT_EQ(mine.out, other.out) << "[" << lane << options << "] " << script;
			EXPECT_EQ(mine.status, other.status) << "[" << lane << options << "] " << script;
		}
		return mine;
	}
	std::string zsh(const std::string& script) const { return run(script).out; }
	std::string bash(const std::string& script) const { return run(script, "--emulate bash").out; }
};

} // namespace

// zsh: before each command of a list, with the status of the one before, which
// it leaves alone; $ZSH_DEBUG_CMD is the command as zsh prints it.
TEST_F(TrapDebug, ZshRunsItBeforeEachCommandOfAList) {
	EXPECT_EQ(zsh("trap 'echo \"D$?:$ZSH_DEBUG_CMD\"' DEBUG; false; x=1; echo $x\n"),
	          "D0:false\nD1:x=1 \nD0:echo $x\n1\n");
	EXPECT_EQ(zsh("trap 'false' DEBUG; true; echo $?\n"), "0\n");
	EXPECT_EQ(zsh("trap 'echo D' DEBUG; true && true || true\n"), "D\n");
	EXPECT_EQ(zsh("trap 'echo \"D:$ZSH_DEBUG_CMD\"' DEBUG; if true; then :; fi\n"),
	          "D:if true\nthen\n\t:\nfi\nD:true\nD::\n");
}

TEST_F(TrapDebug, ZshRunsItInAFunctionASubshellAndASubstitution) {
	EXPECT_EQ(zsh("f() { echo in; }; trap 'echo D' DEBUG; f\n"), "D\nD\nin\n");
	EXPECT_EQ(zsh("trap 'echo D' DEBUG; echo a | cat\n"), "D\na\n");
	EXPECT_EQ(zsh("trap 'echo D' DEBUG; (echo s)\n"), "D\nD\ns\n");
	EXPECT_EQ(zsh("trap 'echo D >&2' DEBUG; x=$(echo hi); echo $x\n"), "D\nD\nD\nhi\n");
	EXPECT_EQ(zsh("echo f >file; trap 'echo D >&2' DEBUG; x=$(<file); echo $x\n"), "D\nD\nf\n");
}

TEST_F(TrapDebug, ZshNotInsideATrap) {
	EXPECT_EQ(zsh("trap 'echo D' DEBUG; trap 'echo z; echo zz' ZERR; false\n"),
	          "D\nD\nz\nzz\n");
}

TEST_F(TrapDebug, ZshErrexitSkipsTheCommandAndReturnLeaves) {
	EXPECT_EQ(zsh("trap 'setopt errexit' DEBUG; echo a; echo b\n"), "");
	// The trap stays after f, and a return at the top level ends the script.
	const outcome returned = run("f() { trap 'return 3' DEBUG; echo in; }; f; echo \"st $?\"\n");
	EXPECT_EQ(returned.out, "");
	EXPECT_EQ(returned.status, 3);
	EXPECT_EQ(run("trap 'exit 4' DEBUG; echo a\n").status, 4);
	EXPECT_EQ(run("TRAPDEBUG() { return 5; }; echo a\n").status, 5);
}

TEST_F(TrapDebug, ZshWithoutDebugBeforeCmdRunsItAfter) {
	EXPECT_EQ(zsh("setopt nodebugbeforecmd; trap 'echo \"D$?\"' DEBUG; false; echo a\n"),
	          "D0\nD1\na\nD0\n");
}

// bash: before each simple command and the compound commands that have one;
// not in a function body, a subshell or a substitution without `set -T`.
TEST_F(TrapDebug, BashRunsItBeforeEachSimpleCommand) {
	EXPECT_EQ(bash("trap 'echo \"D$?:$BASH_COMMAND\"' DEBUG; false; x=1; echo $x\n"),
	          "D0:false\nD1:x=1\nD0:echo $x\n1\n");
	EXPECT_EQ(bash("trap 'echo \"D:$BASH_COMMAND\"' DEBUG; true && echo a\n"),
	          "D:true\nD:echo a\na\n");
	EXPECT_EQ(bash("trap 'echo \"D:$BASH_COMMAND\"' DEBUG; echo a | cat\n"),
	          "D:echo a\nD:cat\na\n");
}

TEST_F(TrapDebug, BashRunsItBeforeTheCompoundCommandsThatHaveOne) {
	EXPECT_EQ(bash("trap 'echo \"D:$BASH_COMMAND\"' DEBUG; for i in 1 2; do :; done\n"),
	          "D:for i in 1 2\nD::\nD:for i in 1 2\nD::\n");
	EXPECT_EQ(bash("trap 'echo \"D:$BASH_COMMAND\"' DEBUG; [[ -n 1 ]]; (( 1 ))\n"),
	          "D:[[ -n 1 ]]\nD:(( 1 ))\n");
	EXPECT_EQ(bash("trap 'echo \"D:$BASH_COMMAND\"' DEBUG; case a in a) :;; esac\n"),
	          "D:case a in \nD::\n");
	EXPECT_EQ(bash("trap 'echo \"D:$BASH_COMMAND\"' DEBUG; { echo a; }; (echo b)\n"),
	          "D:echo a\na\nb\n");
}

TEST_F(TrapDebug, BashHidesItFromAFunctionBody) {
	EXPECT_EQ(bash("trap 'echo \"D:$BASH_COMMAND\"' DEBUG; f() { echo in; }; f; echo out\n"),
	          "D:f\nin\nD:echo out\nout\n");
	EXPECT_EQ(bash("f() { trap 'echo D' DEBUG; }; f; echo out\n"), "D\nout\n");
	EXPECT_EQ(bash("f() { trap '[[ $BASH_COMMAND == \"echo in\" ]] && return 3' DEBUG; echo in; };"
	               " f; echo \"st $?\"\n"),
	          "st 3\n");
}

TEST_F(TrapDebug, BashRunsItInsideAnotherTrap) {
	EXPECT_EQ(bash("trap 'echo \"D:$BASH_COMMAND\"' DEBUG; trap 'echo z' ERR; false\n"),
	          "D:trap 'echo z' ERR\nD:false\nD:false\nz\n");
}

// dash has no DEBUG trap: a bad trap, status 1, and the script goes on.
TEST_F(TrapDebug, ShRefusesIt) {
	const outcome refused = run("trap ': x' DEBUG; echo \"st $?\"\n", "--emulate sh");
	EXPECT_NE(refused.out.find("DEBUG"), std::string::npos) << refused.out;
	EXPECT_NE(refused.out.find("st 1\n"), std::string::npos) << refused.out;
	EXPECT_EQ(run("TRAPDEBUG() { echo D; }; echo a\n", "--emulate sh").out, "a\n");
	// `trap -p` lists no condition that `trap` would then refuse (yash's trap-p.tst).
	EXPECT_EQ(run("trap -p | grep DEBUG\n", "--emulate sh").out, "");
	EXPECT_EQ(run("trap : DEBUG; trap -p | grep DEBUG\n", "--emulate bash").out, "trap -- ':' DEBUG\n");
}
