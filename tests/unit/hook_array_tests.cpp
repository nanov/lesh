#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

using namespace lesh::runtime;
using namespace lesh::syntax;

// zsh's hook Arrays, `chpwd` from `cd`, `zshexit`, and the parameter forms
// add-zsh-hook needs (#368). What zsh prints for each is pinned against
// `zsh -f` in tests/spec_zsh_native/hooks.spec and subscript_flags.spec; these
// pin the state underneath, and the forms through the executor.

namespace {

using hf = shell_state::hook_function;

class HookArrays : public ::testing::Test {
protected:
	// Every case may cd; the guard puts the directory back.
	const lesh::testing::working_directory_guard restore;
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	int run(std::string_view src) {
		const tree t = parse(pool, src);
		tree_walking_executor ex{pool, state};
		return ex.run(t);
	}
	std::string read(const std::string& path) {
		std::ifstream in{path};
		std::ostringstream text;
		text << in.rdbuf();
		return text.str();
	}
	std::string capture(std::string_view src) {
		const std::string path = scratch.file("hook_capture.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } >";
		wrapped += path;
		wrapped += " 2>&1";
		(void)run(wrapped);
		std::string text = read(path);
		std::remove(path.c_str());
		return text;
	}
	std::string value(std::string_view name) {
		std::string_view v;
		return state.lookup(name, v) ? std::string{v} : std::string{"<unset>"};
	}
};

} // namespace

// --- the fast check ---------------------------------------------------------------

TEST_F(HookArrays, AShellWithNoHooksHasNoBitSet) {
	(void)run("a=(x y); b_functions=(z); functions=(q); precmd_function=(r)");
	for (const hf which : {hf::preexec, hf::precmd, hf::chpwd, hf::periodic, hf::zshexit})
		EXPECT_FALSE(state.has_hook(which)) << shell_state::hook_name(which);
}

TEST_F(HookArrays, EveryArrayWriteToAHookNameSetsItsBit) {
	(void)run("precmd_functions=(a)");
	EXPECT_TRUE(state.has_hook_array(hf::precmd));
	EXPECT_FALSE(state.has_hook_function(hf::precmd));
	(void)run("preexec_functions+=(a)");
	EXPECT_TRUE(state.has_hook_array(hf::preexec));
	(void)run("chpwd_functions[2]=a");
	EXPECT_TRUE(state.has_hook_array(hf::chpwd));
	(void)run("set -A zshexit_functions a");
	EXPECT_TRUE(state.has_hook_array(hf::zshexit));
	(void)run("typeset -a periodic_functions");
	EXPECT_TRUE(state.has_hook_array(hf::periodic));
	// A scalar is not the hook's Array, and zsh reads none.
	shell_state fresh;
	tree_walking_executor ex{pool, fresh};
	(void)ex.run(parse(pool, "chpwd_functions=a"));
	EXPECT_FALSE(fresh.has_hook(hf::chpwd));
}

TEST_F(HookArrays, ARunThatFindsTheArrayGoneAtTheTopLevelClearsTheBit) {
	(void)run("chpwd_functions=(a); unset chpwd_functions");
	EXPECT_TRUE(state.has_hook_array(hf::chpwd));
	(void)run("cd .");
	EXPECT_FALSE(state.has_hook(hf::chpwd));
	(void)run("chpwd_functions=()");
	EXPECT_TRUE(state.has_hook_array(hf::chpwd));
	(void)run("cd .");
	EXPECT_FALSE(state.has_hook(hf::chpwd));
}

TEST_F(HookArrays, InsideAFunctionAnEmptyLocalKeepsTheBit) {
	// The global comes back when the function returns, so the bit must stay.
	EXPECT_EQ(capture("a() { echo a; }; chpwd_functions=(a); "
	                  "f() { local -a chpwd_functions; cd .; }; f; cd ."),
	              "a\n");
	EXPECT_TRUE(state.has_hook_array(hf::chpwd));
}

// --- the runner -------------------------------------------------------------------

TEST_F(HookArrays, TheFunctionRunsFirstThenTheArrayInOrder) {
	EXPECT_EQ(capture("chpwd() { echo plain; }; a() { echo a $#; }; b() { echo b; return 1; }; "
	                  "chpwd_functions=(a b nosuch a ls); cd /; echo $?"),
	          "plain\na 0\nb\na 0\n0\n");
}

TEST_F(HookArrays, PreexecTakesThreeArgumentsAndDollarQuestionIsKept) {
	tree_walking_executor ex{pool, state};
	(void)ex.run(parse(pool, "p() { got=\"$#:$1:$2:$3:$?\"; return 4; }; preexec_functions=(p)"));
	state.set_last_status(7);
	const std::string_view args[] = {"ls -l", "ls -l", "ls -l"};
	EXPECT_FALSE(state.run_hook(hf::preexec, args));
	EXPECT_EQ(value("got"), "3:ls -l:ls -l:ls -l:7");
	EXPECT_EQ(state.last_status(), 7);
}

TEST_F(HookArrays, AHookIsOneFlagWithNoRunnerInstalled) {
	// No executor alive: the state answers without one.
	shell_state bare;
	EXPECT_FALSE(bare.run_hook(hf::precmd));
}

TEST_F(HookArrays, CdRunsChpwdInAScriptAndCdQDoesNot) {
	EXPECT_EQ(capture("chpwd() { echo \"moved $PWD\"; return 3; }; cd /; echo $?; cd -q /usr; "
	                  "cd .; echo done"),
	          "moved /\n0\nmoved /usr\ndone\n");
}

TEST_F(HookArrays, PushdAndPopdRunChpwdOnceTheStackHasMoved) {
	EXPECT_EQ(capture("cd /; chpwd() { dirs; }; pushd /usr; popd"),
	          "/usr /\n/\n");
}

TEST_F(HookArrays, ErrexitInAHookLeavesWithItsStatus) {
	EXPECT_EQ(capture("chpwd() { false; echo not; }; set -e; cd /; echo not either"), "");
}

TEST_F(HookArrays, ZshexitRunsAfterTheExitTrapInTheMainShellOnly) {
	const std::string path = scratch.file("hook_exit.txt");
	std::remove(path.c_str());
	const std::string src = "zshexit() { echo \"bye $?\" >>" + path + "; }; trap 'echo trap >>" + path +
	                        "' EXIT; (exit 1); x=$(:); f() { :; }; f; false";
	EXPECT_EQ(run(src), 1);
	EXPECT_EQ(read(path), "trap\nbye 1\n");
	std::remove(path.c_str());
}

// --- the forms add-zsh-hook needs -------------------------------------------------

TEST_F(HookArrays, SubscriptFlagsSearchAnArrayAndAScalar) {
	EXPECT_EQ(capture("a=(x y z y); echo ${a[(i)y]} ${a[(I)y]} ${a[(i)q]} ${a[(I)q]} "
	                  "${a[(r)y]} ${a[(R)?]} ${a[(r)q]-unset}"),
	          "2 4 5 0 y y unset\n");
	EXPECT_EQ(capture("s=hello; echo ${s[(i)l]} ${s[(I)l]} ${s[(r)l*]} ${s[(I)*]} ${s[(i)x]}"),
	          "3 4 l 6 6\n");
}

TEST_F(HookArrays, IndirectionAndIsSetAndFilter) {
	EXPECT_EQ(capture("h=arr; echo ${(P)+h}; arr=(ab ac b); echo ${(P)+h} ${(P)#h} ${(P)h:#a*} "
	                  "${${(P)h}[(I)b]} ${+arr} ${+nosuch}"),
	          "0\n1 3 b 3 1 0\n");
}

TEST_F(HookArrays, AFlagZshDoesNotHaveIsAnErrorInFlags) {
	EXPECT_NE(capture("a=(x y); echo ${(Y)a}").find("error in flags near position 4"),
	          std::string::npos);
}

TEST_F(HookArrays, SetDashAAssignsAnArray) {
	EXPECT_EQ(capture("set -A a 1 2 3; echo $a; set +A a x; echo $a ${#a}; set -A a; echo ${#a}"),
	          "1 2 3\nx 2 3 3\n0\n");
}

TEST_F(HookArrays, PrintDashUWritesToTheDescriptor) {
	EXPECT_EQ(capture("print -u2 two 2>&1; print -u 1 one"), "two\none\n");
}
