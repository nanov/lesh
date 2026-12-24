// #331 phase 2: the layer a virtual subshell runs in. Nothing in the shell
// opens one yet, so these tests are its callers: each enters a layer, changes
// one kind of state (or many), leaves, and asserts the shell is as it was -
// by the shell's own account of itself, every listing it can print, and the
// environment an external command is handed.

#include "runtime/executor.h"
#include "runtime/shell_state.h"

#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace lesh::runtime;

namespace {

class LayerTest : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	tree_walking_executor ex{pool, state};
	lesh::testing::temp_path scratch;
	lesh::testing::working_directory_guard cwd;

	int run(std::string_view src) { return ex.run_eval(src); }

	std::string output_of(std::string_view src) {
		const std::string path = scratch.file("layer_capture.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "\n} > ";
		wrapped += path;
		(void)run(wrapped);
		std::ifstream in{path};
		std::string out{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
		std::remove(path.c_str());
		return out;
	}

	// Everything the shell can say about its own state, less the lines that
	// change by themselves (`$_`, the clocks, the random numbers, the line) and
	// `$pipestatus`, which the dump moves itself: its `{ } > file` records.
	// The environment an external command is handed goes in as its NAMES and
	// the values of this file's own variables only: the test's environment is
	// the user's, and a failure message must not print it.
	std::vector<std::string> dump() {
		const std::string raw = output_of(
			"typeset -p; print -- '--- functions'; functions; print -- '--- aliases'; alias;"
			"print -- '--- options'; set -o; setopt; print -- '--- traps'; trap;"
			"print -- '--- positional'; print -r -- $# \"$@\";"
			"print -- '--- umask'; umask; print -- '--- cwd'; pwd; print -r -- \"$PWD|$OLDPWD\";"
			"print -- '--- dirs'; dirs -v; print -- '--- hash'; hash;"
			"print -- '--- getopts'; print -r -- \"$OPTIND\";"
			"print -- '--- environment'; /usr/bin/env | /usr/bin/sed -E "
			"'/^(EXPORTED|NEWLY|KEEP|GONE_LATER|ADDED)=/!s/=.*//' | /usr/bin/sort");
		std::istringstream lines{raw};
		std::vector<std::string> out;
		bool in_environment = false;
		for (std::string line; std::getline(lines, line);) {
			if (line == "--- environment")
				in_environment = true;
			bool volatile_line = false;
			for (const std::string_view name :
			     {"_", "RANDOM", "SECONDS", "LINENO", "EPOCHREALTIME", "EPOCHSECONDS", "SRANDOM",
			      "?", "!", "pipestatus"}) {
				std::string with{name};
				with += '=';
				const size_t at = line.find(with);
				if ((at != std::string::npos && (at == 0 || line[at - 1] == ' ')) ||
				    (in_environment && line == name)) {
					volatile_line = true;
					break;
				}
			}
			if (!volatile_line)
				out.push_back(line);
		}
		return out;
	}

	// The lines one dump has and the other lacks, for a failure message that
	// names a few lines and not the whole shell.
	static std::string difference(const std::vector<std::string>& before,
	                              const std::vector<std::string>& after) {
		std::string out;
		for (const auto& [from, to, mark] :
		     {std::tuple{&before, &after, "- "}, std::tuple{&after, &before, "+ "}}) {
			for (const std::string& line : *from) {
				if (std::find(to->begin(), to->end(), line) == to->end()) {
					out += mark;
					out += line.substr(0, 160);
					out += '\n';
				}
			}
		}
		return out.empty() ? "(same lines, another order)" : out;
	}

	// `body` in a layer, with the full dump before and after compared.
	int layer_keeps_everything(std::string_view body) {
		const std::vector<std::string> before = dump();
		const int status = ex.run_in_layer(body);
		const std::vector<std::string> after = dump();
		EXPECT_TRUE(before == after) << "the layer leaked: " << body << "\n"
		                             << difference(before, after);
		EXPECT_EQ(state.layer_depth(), 0u);
		return status;
	}

	std::string value(std::string_view name) {
		std::string_view v;
		return state.lookup(name, v) ? std::string{v} : std::string{"<unset>"};
	}
};

// The parent state every dump test starts from: one of each kind.
constexpr std::string_view kParent =
	"g=global; integer i=5; typeset -x EXPORTED=yes; readonly RO=fixed;"
	"typeset -a arr=(one two three); typeset -A map=([k]=v [k2]=v2);"
	"typeset -F 3 fl=1.5; typeset -l lower=abc;"
	"f() { print old f; }; alias ll='ls -l' ; set -- p1 p2 p3;"
	"trap 'print parent exit' EXIT; umask 022";

} // namespace

// The control: each change the next test makes, made with no layer, shows in
// the dump - so a dump that compares equal is a restore, not a blind spot.
TEST_F(LayerTest, TheDumpSeesEachKindOfChange) {
	ASSERT_EQ(run(kParent), 0);
	for (const std::string_view change :
	     {"g=changed", "typeset +x EXPORTED", "arr[2]=TWO", "unset 'map[k]'", "fl=9.25",
	      "typeset -u lower", "typeset -i g", "f() { print new f; }", "unalias ll", "shift",
	      "setopt ksharrays", "trap - EXIT", "umask 077", "cd /", "pushd /tmp >/dev/null",
	      "hash -p /bin/echo myecho", "OPTIND=7", "export NEWLY=1"}) {
		const std::vector<std::string> before = dump();
		ASSERT_EQ(run(change), 0) << change;
		EXPECT_FALSE(before == dump()) << "the dump does not see: " << change;
		(void)run("setopt noksharrays");
	}
	(void)run("trap - EXIT");
}

TEST_F(LayerTest, AnEmptyLayerChangesNothing) {
	ASSERT_EQ(run(kParent), 0);
	EXPECT_EQ(layer_keeps_everything(":"), 0);
}

TEST_F(LayerTest, EveryKindOfStateComesBack) {
	ASSERT_EQ(run(kParent), 0);
	EXPECT_EQ(0, layer_keeps_everything(
		"g=changed; unset i; EXPORTED=no; export NEWLY=1; typeset +x EXPORTED;"
		"arr[2]=TWO; arr+=(four); unset 'map[k]'; map[k3]=v3; fl=9.25; typeset -u lower;"
		"typeset -i g; typeset -r g; fresh=made; typeset -a fresh_arr=(x);"
		"f() { print new f; }; h() { :; }; unalias ll; alias zz=yy;"
		"set -- a; shift; set -o noglob; setopt ksharrays; trap 'print layer usr' USR2;"
		"trap - USR2; trap 'print layer exit' EXIT; trap - EXIT; umask 077;"
		"cd /; pushd /tmp >/dev/null; hash -p /bin/echo myecho; OPTIND=7; marker=1"));
}

TEST_F(LayerTest, ALocalInsideAFunctionInsideTheLayerIsUndoneInOrder) {
	ASSERT_EQ(run("v=global; w=parent_w"), 0);
	EXPECT_EQ(0, layer_keeps_everything(
		"f() { local v=local; v=again; w=from_f; neu=1; g2; };"
		"g2() { local w=inner; typeset -g nested=1; }; f; v=after"));
}

TEST_F(LayerTest, ExitInsideAFunctionUnwindsToTheMark) {
	ASSERT_EQ(run("v=global"), 0);
	const int status = layer_keeps_everything(
		"f() { local v=local; set -- a b; g3; print -r unreached; };"
		"g3() { v=from_g; exit 4; }; f; v=unreached");
	EXPECT_EQ(status, 4);
	// The parent goes on running.
	EXPECT_EQ(run("print -r ok >/dev/null"), 0);
	EXPECT_EQ(value("v"), "global");
}

TEST_F(LayerTest, ErrexitAndExpansionErrorsStopAtTheBoundary) {
	ASSERT_EQ(run("x=parent"), 0);
	EXPECT_EQ(layer_keeps_everything("set -e; x=1; false; x=2"), 1);
	EXPECT_NE(layer_keeps_everything("x=3; : ${nosuch?gone}; x=4"), 0);
	EXPECT_EQ(value("x"), "parent");
	EXPECT_EQ(run("print -r alive >/dev/null"), 0);
}

TEST_F(LayerTest, ReturnAndBreakWithNothingToTakeThemStopAtTheBoundary) {
	EXPECT_EQ(layer_keeps_everything("x=1; return 3; x=2"), 3);
	(void)layer_keeps_everything("x=1; break; x=2");
	EXPECT_EQ(value("x"), "<unset>");
}

TEST_F(LayerTest, TheStatusIsTheBodysAsAChildsWouldBe) {
	EXPECT_EQ(ex.run_in_layer("exit 300"), 300 & 0xFF);
	EXPECT_EQ(ex.run_in_layer("/usr/bin/false"), 1);
	EXPECT_EQ(state.last_status(), 1);
}

// att/ast#73: a function unset in a virtual subshell must not run, and one
// redefined there must not leak out.
TEST_F(LayerTest, AFunctionUnsetInTheLayerDoesNotRunInsideIt) {
	ASSERT_EQ(run("f() { print -r old; }"), 0);
	EXPECT_EQ(output_of("print -r -- $(:)"), "\n");  // sanity: the capture works
	const std::string path = scratch.file("f.txt");
	std::string body = "unset -f f; f > ";
	body += path;
	EXPECT_EQ(ex.run_in_layer(body), 127);
	std::ifstream in{path};
	const std::string seen{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	EXPECT_EQ(seen.find("old"), std::string::npos);
	EXPECT_EQ(output_of("f"), "old\n");
}

TEST_F(LayerTest, AFunctionRedefinedOrMadeInTheLayerDoesNotLeak) {
	ASSERT_EQ(run("f() { print -r old; }"), 0);
	EXPECT_EQ(0, layer_keeps_everything("f() { print -r new; }; f >/dev/null; made() { :; }; unset -f f"));
	EXPECT_EQ(output_of("f"), "old\n");
	EXPECT_EQ(state.lookup_function("made"), nullptr);
}

TEST_F(LayerTest, NestedLayersEachRestoreTheirOwnMark) {
	ASSERT_EQ(run("x=0; f() { print -r zero; }"), 0);
	ASSERT_TRUE(state.enter_layer());
	ASSERT_EQ(run("x=1; y=1; f() { print -r one; }; alias a1=one"), 0);
	ASSERT_TRUE(state.enter_layer());
	EXPECT_EQ(state.layer_depth(), 2u);
	ASSERT_EQ(run("x=2; y=2; z=2; unset -f f; alias a1=two"), 0);
	EXPECT_EQ(state.leave_layer(), shell_state::layer_exit::restored);
	EXPECT_EQ(value("x"), "1");
	EXPECT_EQ(value("y"), "1");
	EXPECT_EQ(value("z"), "<unset>");
	EXPECT_EQ(output_of("f; alias a1"), "one\na1=one\n");
	EXPECT_EQ(state.leave_layer(), shell_state::layer_exit::restored);
	EXPECT_EQ(value("x"), "0");
	EXPECT_EQ(value("y"), "<unset>");
	EXPECT_EQ(output_of("f; alias a1 || print -r none"), "zero\nnone\n");
}

TEST_F(LayerTest, TheDepthIsCapped) {
	for (uint32_t i = 0; i < shell_state::kMaxLayerDepth; ++i)
		ASSERT_TRUE(state.enter_layer()) << i;
	EXPECT_FALSE(state.enter_layer());
	EXPECT_EQ(ex.run_in_layer("x=1"), tree_walking_executor::kLayerRefused);
	for (uint32_t i = 0; i < shell_state::kMaxLayerDepth; ++i)
		(void)state.leave_layer();
	EXPECT_EQ(state.layer_depth(), 0u);
	EXPECT_EQ(value("x"), "<unset>");
}

// --- caches the restore must re-derive -----------------------------------------

TEST_F(LayerTest, IfsComesBackForSplitting) {
	ASSERT_EQ(run("s='a b:c'"), 0);
	(void)ex.run_in_layer("IFS=:; set -- $s");
	EXPECT_EQ(output_of("set -o shwordsplit; set -- $s; print -r $#"), "2\n");
	(void)ex.run_in_layer("unset IFS; IFS=:");
	EXPECT_EQ(output_of("set -- $s; print -r $#"), "2\n");
}

TEST_F(LayerTest, AnExternalCommandSeesTheParentsEnvironment) {
	ASSERT_EQ(run("export KEEP=parent; export GONE_LATER=1"), 0);
	(void)ex.run_in_layer("KEEP=child; unset GONE_LATER; export ADDED=1; /usr/bin/true");
	EXPECT_EQ(output_of("/usr/bin/env | /usr/bin/grep -E '^(KEEP|GONE_LATER|ADDED)=' | /usr/bin/sort"),
	          "GONE_LATER=1\nKEEP=parent\n");
}

TEST_F(LayerTest, TheCommandHashIsThePathsAfterwards) {
	ASSERT_EQ(run("hash -p /usr/bin/true mytrue; hash ls"), 0);
	const std::string before = output_of("hash");
	(void)ex.run_in_layer("PATH=/nonexistent; hash -r; hash -p /bin/echo other");
	EXPECT_EQ(output_of("hash"), before);
	EXPECT_EQ(run("mytrue"), 0);
}

TEST_F(LayerTest, GetoptsCarriesOnWhereTheParentLeftIt) {
	ASSERT_EQ(run("set -- -a -b -c; getopts abc o; print -r $o >/dev/null"), 0);
	(void)ex.run_in_layer("getopts abc o; getopts abc o; OPTIND=1");
	EXPECT_EQ(output_of("getopts abc o; print -r $o $OPTIND"), "b 2\n");
}

TEST_F(LayerTest, FuncnestComesBack) {
	ASSERT_EQ(run("FUNCNEST=50; r() { r; }"), 0);
	(void)ex.run_in_layer("FUNCNEST=3");
	EXPECT_EQ(value("FUNCNEST"), "50");
	EXPECT_EQ(run("FUNCNEST=5; r 2>/dev/null"), 1);
}

TEST_F(LayerTest, HistorySettingsComeBack) {
	ASSERT_EQ(run("HISTSIZE=123; SAVEHIST=45"), 0);
	EXPECT_EQ(0, layer_keeps_everything("HISTSIZE=1; unset SAVEHIST; HISTFILE=/dev/null"));
}

// --- descriptors, traps, jobs and the working directory -------------------------

TEST_F(LayerTest, ExecRedirectionsLastUntilTheBoundary) {
	const std::string path = scratch.file("exec.txt");
	ASSERT_EQ(fcntl(7, F_GETFD), -1);
	struct stat out_before{};
	ASSERT_EQ(fstat(1, &out_before), 0);
	std::string body = "exec 7>";
	body += path;
	body += "; print -r -u7 seven; exec 1>&7; print -r one; print -r ok >&2 2>/dev/null";
	EXPECT_EQ(ex.run_in_layer(body), 0);
	errno = 0;
	EXPECT_EQ(fcntl(7, F_GETFD), -1);
	EXPECT_EQ(errno, EBADF);
	struct stat out_after{};
	ASSERT_EQ(fstat(1, &out_after), 0);
	EXPECT_EQ(out_before.st_ino, out_after.st_ino);
	EXPECT_EQ(out_before.st_dev, out_after.st_dev);
	std::ifstream in{path};
	EXPECT_EQ((std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}}),
	          "seven\none\n");
}

TEST_F(LayerTest, AnExecCloseOfAParentDescriptorIsUndone) {
	const std::string path = scratch.file("parent_fd.txt");
	std::string open_it = "exec 8>";
	open_it += path;
	ASSERT_EQ(run(open_it), 0);
	ASSERT_NE(fcntl(8, F_GETFD), -1);
	EXPECT_EQ(ex.run_in_layer("exec 8>&-; print -u8 x 2>/dev/null"), 1);
	EXPECT_NE(fcntl(8, F_GETFD), -1);
	EXPECT_EQ(run("print -r -u8 still; exec 8>&-"), 0);
	std::ifstream in{path};
	EXPECT_EQ((std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}}),
	          "still\n");
}

TEST_F(LayerTest, TheLayersExitTrapRunsAtTheBoundaryAndNotTheParents) {
	ASSERT_EQ(run("trap 'print -r parent' EXIT"), 0);
	EXPECT_EQ(output_of("print -r $(:)"), "\n");
	const std::string path = scratch.file("trap.txt");
	std::string body = "trap 'print -r layer >> ";
	body += path;
	body += "' EXIT; x=1";
	(void)layer_keeps_everything(body);
	std::ifstream in{path};
	EXPECT_EQ((std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}}),
	          "layer\n");
	EXPECT_EQ(output_of("trap"), "trap -- 'print -r parent' EXIT\n");
}

TEST_F(LayerTest, TheParentsTrapsAreNotTheLayers) {
	ASSERT_EQ(run("trap 'print -r usr2' USR2"), 0);
	// A forked subshell resets caught signals to their default and still
	// REPORTS them (`saved=$(trap)`, POSIX.1-2024); the layer does the same,
	// and a trap it sets is its own.
	const std::string path = scratch.file("traps.txt");
	std::string body = "trap > ";
	body += path;
	body += "; trap 'print -r mine' USR2";
	EXPECT_EQ(ex.run_in_layer(body), 0);
	std::ifstream in{path};
	EXPECT_EQ((std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}}),
	          "trap -- 'print -r usr2' USR2\n");
	EXPECT_EQ(output_of("trap"), "trap -- 'print -r usr2' USR2\n");
	ASSERT_EQ(run("trap - USR2"), 0);
}

TEST_F(LayerTest, TheWorkingDirectoryComesBack) {
	const std::string here = lesh::testing::current_directory();
	EXPECT_EQ(0, layer_keeps_everything("cd /; cd /tmp; cd - >/dev/null"));
	EXPECT_EQ(lesh::testing::current_directory(), here);
}

TEST_F(LayerTest, AJobStartedInsideIsNotTheParentsToWaitFor) {
	EXPECT_EQ(ex.run_in_layer("/bin/sleep 0 & x=1"), 0);
	EXPECT_EQ(run("wait"), 0);
	// Reaped here, as the executor would at its next `&`: a zombie left in
	// this process hangs a later test that ignores SIGCHLD and waits (the
	// kernel's wait then blocks until every child is gone, and a zombie never
	// goes).
	for (int tries = 0; tries < 500; ++tries) {
		const pid_t reaped = waitpid(-1, nullptr, WNOHANG);
		if (reaped < 0)
			break;
		if (reaped == 0)
			usleep(10 * 1000);
	}
}

// --- what a layer cannot keep to itself -----------------------------------------

TEST_F(LayerTest, WhatTheLayerCannotTakeBackIsFlagged) {
	EXPECT_EQ(state.layer_must_fork(), shell_state::unscoped::none);
	ASSERT_TRUE(state.enter_layer());
	ASSERT_EQ(run("x=1; umask 077; cd /; hash -r; alias a=b; f() { :; }"), 0);
	EXPECT_EQ(state.layer_must_fork(), shell_state::unscoped::none)
		<< "state the layer saves is no reason to fork";
	ASSERT_EQ(run("trap ':' USR2"), 0);
	EXPECT_EQ(state.layer_must_fork(), shell_state::unscoped::signal_trap);
	ASSERT_TRUE(state.enter_layer());
	EXPECT_EQ(state.layer_must_fork(), shell_state::unscoped::none) << "each layer its own";
	ASSERT_EQ(run("ulimit -S -n $(ulimit -S -n)"), 0);
	EXPECT_EQ(state.layer_must_fork(), shell_state::unscoped::rlimit);
	(void)state.leave_layer();
	(void)state.leave_layer();
	EXPECT_EQ(state.layer_must_fork(), shell_state::unscoped::none);
	EXPECT_EQ(output_of("trap"), "");
}

// `f() { (local x=1) }`: the layer opens inside a call, and the body's `local`
// is made at that call's level - above the layer's mark, beside its copies.
TEST_F(LayerTest, ALocalAtTheEnclosingCallsLevelEndsWithTheLayer) {
	ASSERT_EQ(run("g=global; typeset -a ga=(1 2)"), 0);
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("outer"));
	ASSERT_TRUE(state.set("outer", "o"));
	ASSERT_TRUE(state.enter_layer());
	ASSERT_EQ(run("local g=in_layer; local ga=(x); local fresh=1; outer=changed; g=again"), 0);
	EXPECT_EQ(value("g"), "again");
	EXPECT_EQ(state.leave_layer(), shell_state::layer_exit::restored);
	EXPECT_EQ(value("g"), "global");
	EXPECT_EQ(value("outer"), "o");
	EXPECT_EQ(value("fresh"), "<unset>");
	EXPECT_EQ(output_of("print -r -- $ga"), "1 2\n");
	(void)state.leave_function_scope();
	EXPECT_EQ(value("outer"), "<unset>");
	EXPECT_EQ(value("g"), "global");
}

// --- ksh93u+m's cases that constrain the layer (docs/research/ksh93-tests-for-never-fork.md)

// I19: a layer's `trap '' SIG` records intent; the kernel keeps the parent's
// handler, so a signal sent to $$ from the body reaches the parent's trap.
TEST_F(LayerTest, I19ALayersIgnoreDoesNotReachTheKernel) {
	const std::string path = scratch.file("i19.txt");
	std::string parent = "trap 'print -r SIGUSR1 >> ";
	parent += path;
	parent += "' USR1";
	ASSERT_EQ(run(parent), 0);
	ASSERT_TRUE(state.enter_layer());
	ASSERT_EQ(run("trap '' USR1"), 0);
	struct sigaction now{};
	ASSERT_EQ(sigaction(SIGUSR1, nullptr, &now), 0);
	EXPECT_NE(now.sa_handler, SIG_IGN) << "the layer's ignore was installed";
	ASSERT_EQ(run("kill -USR1 $$; :; :"), 0);
	EXPECT_EQ(state.leave_layer(), shell_state::layer_exit::restored);
	ASSERT_EQ(run(":"), 0);
	std::ifstream in{path};
	EXPECT_EQ((std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}}),
	          "SIGUSR1\n");
	ASSERT_EQ(run("trap - USR1"), 0);
}

// I20: a layer's own handler does not catch a signal sent to $$; the
// parent's does, after the boundary.
TEST_F(LayerTest, I20TheParentsTrapTakesASignalSentFromTheLayer) {
	const std::string path = scratch.file("i20.txt");
	std::string parent = "trap 'print -r parent >> ";
	parent += path;
	parent += "' USR1";
	ASSERT_EQ(run(parent), 0);
	std::string body = "trap 'print -r wrong >> ";
	body += path;
	body += "' USR1; kill -USR1 $$; :; :";
	EXPECT_EQ(ex.run_in_layer(body), 0);
	ASSERT_EQ(run(":"), 0);
	std::ifstream in{path};
	EXPECT_EQ((std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}}),
	          "parent\n");
	ASSERT_EQ(run("trap - USR1"), 0);
}

// E05: the directory comes back by the descriptor, not the path: a parent
// renamed and replaced inside a nested layer is still where the outer one is.
TEST_F(LayerTest, E05TheWorkingDirectoryComesBackByDescriptor) {
	const std::string top = scratch.file("e05");
	std::string setup = "mkdir ";
	setup += top;
	setup += " && mkdir ";
	setup += top;
	setup += "/t1 && cd ";
	setup += top;
	ASSERT_EQ(run(setup), 0);
	ASSERT_TRUE(state.enter_layer());
	ASSERT_EQ(run("cd t1 && : > real_t1"), 0);
	EXPECT_EQ(ex.run_in_layer("cd .. && /bin/mv t1 t2 && /bin/mkdir t1"), 0);
	EXPECT_EQ(output_of("[ -f real_t1 ] && print -r found || print -r lost"), "found\n");
	EXPECT_EQ(state.leave_layer(), shell_state::layer_exit::restored);
}

// E03/E04: a directory deleted and made again under the shell is still the
// shell's after a layer's `cd`: the same inode, and $PWD unchanged.
TEST_F(LayerTest, E03E04ARecreatedCwdIsKeptByInode) {
	const std::string dir = scratch.file("rec");
	std::string setup = "mkdir ";
	setup += dir;
	setup += " && cd ";
	setup += dir;
	ASSERT_EQ(run(setup), 0);
	struct stat before{};
	ASSERT_EQ(stat(".", &before), 0);
	std::string recreate = "/bin/sh -c 'cd / && rmdir ";
	recreate += dir;
	recreate += " && mkdir ";
	recreate += dir;
	recreate += "'";
	ASSERT_EQ(run(recreate), 0);
	const std::string pwd = value("PWD");
	EXPECT_EQ(ex.run_in_layer("cd /"), 0);
	EXPECT_EQ(value("PWD"), pwd);
	struct stat after{};
	ASSERT_EQ(stat(".", &after), 0);
	EXPECT_EQ(before.st_ino, after.st_ino) << "the layer came back to the new directory";
}

// A10/A11: the environment block is derived again after a restore.
TEST_F(LayerTest, A10A11TheEnvironmentBlockIsRebuilt) {
	ASSERT_EQ(run("export H=outer; child() { /bin/sh -c 'echo \"H=$H myvar=$myvar\"'; }"), 0);
	const std::string path = scratch.file("a10.txt");
	std::string body = "H=inner; export myvar=bla; child > ";
	body += path;
	EXPECT_EQ(ex.run_in_layer(body), 0);
	std::ifstream in{path};
	EXPECT_EQ((std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}}),
	          "H=inner myvar=bla\n");
	EXPECT_EQ(output_of("child"), "H=outer myvar=\n");
}

// C08: lesh's RANDOM follows zsh's (no reseed in a subshell): the parent's
// sequence goes on as if the layer had never drawn from it.
TEST_F(LayerTest, C08RandomIsTheParentsAfterwards) {
	ASSERT_EQ(run("RANDOM=7"), 0);
	const std::string path = scratch.file("c08.txt");
	std::string body = "print -r $RANDOM > ";
	body += path;
	body += "; RANDOM=99; : $RANDOM";
	EXPECT_EQ(ex.run_in_layer(body), 0);
	std::ifstream in{path};
	const std::string inside{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	EXPECT_EQ(output_of("print -r $RANDOM"), inside);
}

// C11: getopts in a layer that resets OPTIND leaves the parent's at 1.
TEST_F(LayerTest, C11OptindInALayerIsTheLayers) {
	ASSERT_EQ(run("sub() { OPTIND=1; while getopts :abc o \"$@\"; do print -r OPTIND=$OPTIND; done; }"),
	          0);
	const std::string path = scratch.file("c11.txt");
	std::string body = "sub -a -b >> ";
	body += path;
	EXPECT_EQ(ex.run_in_layer(body), 0);
	EXPECT_EQ(ex.run_in_layer(body), 0);
	std::ifstream in{path};
	EXPECT_EQ((std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}}),
	          "OPTIND=1\nOPTIND=2\nOPTIND=1\nOPTIND=2\n");
	EXPECT_EQ(value("OPTIND"), "1");
}

// I24: options set in a layer stay there.
TEST_F(LayerTest, I24OptionsSetInTheLayerStayThere) {
	EXPECT_EQ(ex.run_in_layer("set -o pipefail; false | true"), 1);
	EXPECT_EQ(run("false | true"), 0);
	EXPECT_EQ(ex.run_in_layer("set -e"), 0);
	EXPECT_EQ(run("false; true"), 0);
	EXPECT_EQ(ex.run_in_layer("set -u"), 0);
	EXPECT_EQ(output_of("print -r \"[$nosuch]\""), "[]\n");
	EXPECT_EQ(ex.run_in_layer("set -f"), 0);
	EXPECT_EQ(output_of("print -r /bi?"), "/bin\n");
}

// B12: the command hash is the layer's own - `hash`, a lookup, `hash -r`, a
// PATH write and an unset PATH all leave the parent's table as it was.
TEST_F(LayerTest, B12TheCommandHashIsIsolated) {
	const auto count = [this] { return output_of("hash | /usr/bin/grep -c /ls"); };
	ASSERT_EQ(run("hash -r"), 0);
	(void)ex.run_in_layer("hash ls");
	EXPECT_EQ(count(), "0\n");
	ASSERT_EQ(run("hash -r"), 0);
	(void)ex.run_in_layer("ls / >/dev/null");
	EXPECT_EQ(count(), "0\n");
	ASSERT_EQ(run("hash ls"), 0);
	(void)ex.run_in_layer("hash -r");
	EXPECT_EQ(count(), "1\n");
	(void)ex.run_in_layer("PATH=$PATH");
	(void)ex.run_in_layer("unset PATH");
	EXPECT_EQ(count(), "1\n");
}

// F02: `ulimit` cannot be taken back - a lowered hard limit stays lowered -
// so a layer that sets one says it must fork.
TEST_F(LayerTest, F02UlimitIsAForkTrigger) {
	ASSERT_TRUE(state.enter_layer());
	ASSERT_EQ(run("ulimit -S -t $(ulimit -S -t)"), 0);
	EXPECT_EQ(state.layer_must_fork(), shell_state::unscoped::rlimit);
	(void)state.leave_layer();
}
