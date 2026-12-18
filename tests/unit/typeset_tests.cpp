#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "temp_path.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace lesh::runtime;
using namespace lesh::syntax;

// `local`, `typeset` and their attributes (#285): the scope the state keeps,
// and the builtins over it. What zsh prints for each listing is pinned
// against `zsh -f` in tests/spec_zsh_native/typeset.spec.

namespace {

std::string value_of(const shell_state& state, std::string_view name) {
	std::string_view v;
	return state.lookup(name, v) ? std::string{v} : std::string{"<unset>"};
}

std::vector<std::string> elements_of(const shell_state& state, std::string_view name) {
	parameter_value v;
	std::vector<std::string> out;
	if (!state.lookup_value(name, v) || !v.is_array)
		return {"<not an array>"};
	for (uint32_t i = 0; i < v.elements.count; ++i)
		out.emplace_back(v.elements[i]);
	return out;
}

using strings = std::vector<std::string>;

} // namespace

// --- the state ----------------------------------------------------------------

TEST(ShellStateScope, ALocalHidesTheGlobalUntilTheCallReturns) {
	shell_state state;
	ASSERT_TRUE(state.set("x", "global"));
	state.enter_function_scope();
	EXPECT_TRUE(state.make_local("x"));
	EXPECT_EQ(value_of(state, "x"), "");
	ASSERT_TRUE(state.set("x", "local"));
	EXPECT_EQ(value_of(state, "x"), "local");
	EXPECT_EQ(state.binding_level("x"), 1u);
	state.leave_function_scope();
	EXPECT_EQ(value_of(state, "x"), "global");
	EXPECT_EQ(state.binding_level("x"), 0u);
}

TEST(ShellStateScope, ALocalOfANameNobodyHadIsGoneAfterTheCall) {
	shell_state state;
	state.enter_function_scope();
	EXPECT_TRUE(state.make_local("x"));
	ASSERT_TRUE(state.set("x", "v"));
	state.leave_function_scope();
	EXPECT_EQ(value_of(state, "x"), "<unset>");
}

TEST(ShellStateScope, DeclaringTwiceInOneCallKeepsTheBinding) {
	shell_state state;
	state.enter_function_scope();
	EXPECT_TRUE(state.make_local("x"));
	ASSERT_TRUE(state.set("x", "1"));
	EXPECT_FALSE(state.make_local("x"));
	EXPECT_EQ(value_of(state, "x"), "1");
	state.leave_function_scope();
}

TEST(ShellStateScope, NestedCallsRestoreInnermostFirst) {
	shell_state state;
	ASSERT_TRUE(state.set("x", "0"));
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("x"));
	ASSERT_TRUE(state.set("x", "1"));
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("x"));
	ASSERT_TRUE(state.set("x", "2"));
	EXPECT_EQ(state.binding_level("x"), 2u);
	state.leave_function_scope();
	EXPECT_EQ(value_of(state, "x"), "1");
	EXPECT_EQ(state.binding_level("x"), 1u);
	state.leave_function_scope();
	EXPECT_EQ(value_of(state, "x"), "0");
}

TEST(ShellStateScope, AnArrayIsHiddenWholeAndComesBack) {
	shell_state state;
	const std::string_view in[] = {"a", "b"};
	ASSERT_TRUE(state.set_array("f", in));
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("f"));
	EXPECT_FALSE(state.is_array("f"));
	const std::string_view mine[] = {"z"};
	ASSERT_TRUE(state.set_array("f", mine));
	state.leave_function_scope();
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b"}));
}

TEST(ShellStateScope, AReadonlyGlobalCanBeHiddenAndStaysReadonly) {
	shell_state state;
	ASSERT_TRUE(state.set("r", "1"));
	state.mark_readonly("r");
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("r"));
	EXPECT_TRUE(state.set("r", "2"));
	state.leave_function_scope();
	EXPECT_EQ(value_of(state, "r"), "1");
	EXPECT_FALSE(state.set("r", "3"));
}

TEST(ShellStateScope, AnExportedLocalLeavesTheEnvironmentOnReturn) {
	shell_state state;
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("LESH_SCOPE_TEST"));
	ASSERT_TRUE(state.set_exported("LESH_SCOPE_TEST", "in"));
	bool seen = false;
	for (char** e = state.environment_block(); *e != nullptr; ++e)
		seen = seen || std::string_view{*e} == "LESH_SCOPE_TEST=in";
	EXPECT_TRUE(seen);
	state.leave_function_scope();
	for (char** e = state.environment_block(); *e != nullptr; ++e)
		EXPECT_FALSE(std::string_view{*e}.starts_with("LESH_SCOPE_TEST="));
}

TEST(ShellStateScope, RestoringPathForgetsTheCommandsTheLocalOneFound) {
	shell_state state;
	ASSERT_TRUE(state.set("PATH", "/usr/bin:/bin"));
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("PATH"));
	ASSERT_TRUE(state.set("PATH", "/nowhere"));
	state.commands().assign("ls", "/nowhere/ls", "/usr/bin:/bin");
	ASSERT_NE(state.commands().find("ls", "/usr/bin:/bin"), nullptr);
	state.leave_function_scope();
	EXPECT_EQ(state.commands().find("ls", "/usr/bin:/bin"), nullptr);
	EXPECT_EQ(value_of(state, "PATH"), "/usr/bin:/bin");
}

TEST(ShellStateScope, AtTheTopLevelThereIsNothingToHide) {
	shell_state state;
	EXPECT_TRUE(state.make_local("x"));
	ASSERT_TRUE(state.set("x", "1"));
	EXPECT_FALSE(state.make_local("x"));
	EXPECT_EQ(value_of(state, "x"), "1");
}

TEST(ShellStateAttributes, IntegerEvaluatesEveryAssignment) {
	shell_state state;
	ASSERT_TRUE(state.set("i", "1+2"));
	ASSERT_TRUE(state.change_attributes("i", shell_state::attr_integer, 0, 0));
	EXPECT_EQ(value_of(state, "i"), "3");
	ASSERT_TRUE(state.set("i", "i*4"));
	EXPECT_EQ(value_of(state, "i"), "12");
	ASSERT_TRUE(state.append_scalar("i", "3"));
	EXPECT_EQ(value_of(state, "i"), "15");
}

TEST(ShellStateAttributes, CaseIsShownAndTheAssignedTextKept) {
	shell_state state;
	ASSERT_TRUE(state.set("u", "MiXed"));
	ASSERT_TRUE(state.change_attributes("u", shell_state::attr_upper, 0, 0));
	EXPECT_EQ(value_of(state, "u"), "MIXED");
	std::string_view raw;
	ASSERT_TRUE(state.assigned_text("u", raw));
	EXPECT_EQ(raw, "MiXed");
	ASSERT_TRUE(state.change_attributes("u", 0, shell_state::attr_upper, 0));
	EXPECT_EQ(value_of(state, "u"), "MiXed");
}

TEST(ShellStateAttributes, JustificationFollowsZsh) {
	shell_state state;
	ASSERT_TRUE(state.set("l", ""));
	ASSERT_TRUE(state.change_attributes("l", shell_state::attr_left, 0, 5));
	ASSERT_TRUE(state.set("l", "  ab"));
	EXPECT_EQ(value_of(state, "l"), "ab   ");
	ASSERT_TRUE(state.set("l", "abcdefg"));
	EXPECT_EQ(value_of(state, "l"), "abcde");

	ASSERT_TRUE(state.set("r", ""));
	ASSERT_TRUE(state.change_attributes("r", shell_state::attr_right, 0, 5));
	ASSERT_TRUE(state.set("r", "abcdefg"));
	EXPECT_EQ(value_of(state, "r"), "cdefg");

	ASSERT_TRUE(state.set("z", ""));
	ASSERT_TRUE(state.change_attributes("z", shell_state::attr_zero, 0, 6));
	ASSERT_TRUE(state.set("z", " 43"));
	EXPECT_EQ(value_of(state, "z"), " 00043");
	ASSERT_TRUE(state.set("z", "-43"));
	EXPECT_EQ(value_of(state, "z"), "   -43");
	ASSERT_TRUE(state.change_attributes("z", shell_state::attr_integer, 0, 0));
	EXPECT_EQ(value_of(state, "z"), "-00043");
}

TEST(ShellStateAttributes, UniqueKeepsTheFirstOfEqualElements) {
	shell_state state;
	const std::string_view in[] = {"a", "b", "a", "c", "b"};
	ASSERT_TRUE(state.set_array("f", in));
	ASSERT_TRUE(state.change_attributes("f", shell_state::attr_unique, 0, 0));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b", "c"}));
	const std::string_view more[] = {"a", "d"};
	ASSERT_TRUE(state.append_array("f", more));
	EXPECT_EQ(elements_of(state, "f"), (strings{"a", "b", "c", "d"}));
}

TEST(ShellStateAttributes, AReadonlyNameRefusesAnAttribute) {
	shell_state state;
	ASSERT_TRUE(state.set("r", "1"));
	state.mark_readonly("r");
	EXPECT_FALSE(state.change_attributes("r", shell_state::attr_integer, 0, 0));
}

TEST(ShellStateAttributes, AttributesAreHiddenWithTheBinding) {
	shell_state state;
	ASSERT_TRUE(state.set("u", "abc"));
	ASSERT_TRUE(state.change_attributes("u", shell_state::attr_upper, 0, 0));
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("u"));
	ASSERT_TRUE(state.set("u", "def"));
	EXPECT_EQ(value_of(state, "u"), "def");
	state.leave_function_scope();
	EXPECT_EQ(value_of(state, "u"), "ABC");
	EXPECT_EQ(state.attributes("u"), shell_state::attr_upper);
}

// --- the builtins ---------------------------------------------------------------

namespace {

class ExecutorTypeset : public ::testing::Test {
protected:
	lesh::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	int run(std::string_view src) {
		const tree t = parse(pool, src);
		tree_walking_executor ex{pool, state};
		return ex.run(t);
	}
	std::string capture(std::string_view src, std::string_view fd = "1") {
		const std::string path = scratch.file("typeset_capture.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } ";
		wrapped.append(fd);
		wrapped += "> ";
		wrapped += path;
		(void)run(wrapped);
		std::ifstream in{path};
		std::ostringstream text;
		text << in.rdbuf();
		std::remove(path.c_str());
		return text.str();
	}
};

} // namespace

TEST_F(ExecutorTypeset, LocalIsDynamicallyScoped) {
	EXPECT_EQ(capture("x=g; f() { local x=f; g; echo $x; }; g() { echo $x; x=changed; }; "
	                  "f; echo $x"),
	          "f\nchanged\ng\n");
}

TEST_F(ExecutorTypeset, TypesetInAFunctionIsLocalAndDashGIsNot) {
	EXPECT_EQ(capture("x=0 y=0; f() { typeset x=1; typeset -g y=1; }; f; echo $x $y"), "0 1\n");
}

TEST_F(ExecutorTypeset, ReturnRestoresHowEverTheBodyEnded) {
	EXPECT_EQ(capture("x=0; f() { local x=1; return 3; }; f; echo $? $x"), "3 0\n");
}

TEST_F(ExecutorTypeset, AnArrayListIsAnOperand) {
	EXPECT_EQ(capture("f=(g l); h() { local f=(a 'b c') n=1; echo ${#f} $n; }; h; echo ${#f}"),
	          "2 1\n2\n");
}

TEST_F(ExecutorTypeset, ElementOperandsWriteTheLocalMadeBeforeThem) {
	EXPECT_EQ(capture("a=(x y z); f() { typeset a=() a[2]=two a[4]=four; typeset -p a; }; f; "
	                  "echo $a"),
	          "typeset -a a=( '' two '' four )\nx y z\n");
}

TEST_F(ExecutorTypeset, AnElementOperandCannotMakeALocal) {
	EXPECT_EQ(capture("a=(x); f() { local a[1]=y; echo $?; }; f 2>/dev/null; echo $a"),
	          "1\nx\n");
}

TEST_F(ExecutorTypeset, AnOperandValueIsNotSplit) {
	EXPECT_EQ(capture("v='a  b'; f() { local x=$v; echo \"$x\"; }; f"), "a  b\n");
}

TEST_F(ExecutorTypeset, PrintsDeclarationsAsZshDoes) {
	EXPECT_EQ(capture("s=v; a=(x 'y z'); f() { local l=1; typeset -p s a l; }; f"),
	          "typeset -g s=v\ntypeset -g -a a=( x 'y z' )\ntypeset l=1\n");
	EXPECT_EQ(capture("export e=1; typeset -p e"), "export e=1\n");
	EXPECT_EQ(capture("typeset -R10 r=x; typeset -p r; typeset +m r"),
	          "typeset -R10 r=x\nright justified 10 r\n");
}

TEST_F(ExecutorTypeset, DashPOfAMissingNameFails) {
	EXPECT_EQ(capture("typeset -p nosuch 2>/dev/null; echo $?"), "1\n");
}

TEST_F(ExecutorTypeset, RedeclaringAnExistingNameListsIt) {
	EXPECT_EQ(capture("f() { local x=2; local x; typeset -g x; }; f"), "x=2\n");
}

TEST_F(ExecutorTypeset, IntegerAddsOnAppend) {
	EXPECT_EQ(capture("integer n=5; n+=3; echo $n; n=n*2; echo $n"), "8\n16\n");
}

TEST_F(ExecutorTypeset, UnsupportedLettersAreRefused) {
	EXPECT_EQ(capture("typeset -A m 2>/dev/null; echo $?; typeset -F f 2>/dev/null; echo $?"),
	          "2\n2\n");
	EXPECT_EQ(capture("typeset -i 16 h 2>/dev/null; echo $?"), "2\n");
}

TEST_F(ExecutorTypeset, LocalRefusesDashG) {
	EXPECT_EQ(capture("f() { local -g x 2>/dev/null; echo $?; }; f"), "2\n");
}

TEST_F(ExecutorTypeset, SetoptTakesZshSpellings) {
	EXPECT_EQ(run("setopt NO_GLOB"), 0);
	EXPECT_TRUE(state.opts().no_glob);
	EXPECT_EQ(run("setopt glob"), 0);
	EXPECT_FALSE(state.opts().no_glob);
	EXPECT_EQ(run("setopt No_Clobber Err_Exit"), 0);
	EXPECT_TRUE(state.opts().no_clobber);
	EXPECT_TRUE(state.opts().exit_on_error);
	EXPECT_EQ(run("unsetopt errexit; setopt clobber"), 0);
	EXPECT_FALSE(state.opts().exit_on_error);
	EXPECT_FALSE(state.opts().no_clobber);
	EXPECT_EQ(run("unsetopt nonotify"), 0);
	EXPECT_TRUE(state.opts().notify);
	EXPECT_EQ(run("setopt nosuchoption 2>/dev/null"), 1);
}

TEST_F(ExecutorTypeset, OperandsSurviveACommandRunInProcessBeforeTheBuiltin) {
	// `$(echo ...)` runs in the shell (#291), after argv was built and before
	// `local` runs: the operands it publishes must not touch these.
	EXPECT_EQ(capture("f() { local a=(1) b=($(echo y) z) >$(echo /dev/null); typeset -p a b; }; f"),
	          "typeset -a a=( 1 )\ntypeset -a b=( y z )\n");
}

TEST_F(ExecutorTypeset, AFunctionNamedLocalGetsTheNamesAndNoStaleOperands) {
	EXPECT_EQ(capture("local() { echo \"$@\"; }; local a=(1 2) b; unset -f local; "
	                  "f() { local a; echo \"[$a]\"; }; f"),
	          "a b\n[]\n");
}

TEST_F(ExecutorTypeset, OnlyTheDeclarationBuiltinsTakeAList) {
	EXPECT_EQ(run("echo f=(a b) 2>/dev/null"), 2);
}

// --- under `set -o zsh`: readonly, and the options lesh records (#285 follow-up)

TEST_F(ExecutorTypeset, ZshReadonlyAssignmentIsStatusOneAndCarriesOn) {
	state.opts().zsh = true;
	EXPECT_EQ(capture("readonly r=1; r=2 2>/dev/null; echo $? $r; r=3 true 2>/dev/null; echo $?; "
	                  "export r=4 2>/dev/null; echo $?; unset r 2>/dev/null; echo $?; "
	                  "for r in a; do echo body; done 2>/dev/null; echo $? $r"),
	          "1 1\n1\n1\n1\n1 1\n");
}

TEST_F(ExecutorTypeset, ZshReadonlyAssignmentIsWordedAsZshWordsIt) {
	state.opts().zsh = true;
	EXPECT_EQ(capture("readonly r=1; eval 'echo; r=2'; typeset r=3; "
	                  "f() {\n  :\n  r=4\n}; f",
	                  "2"),
	          "(eval):1: read-only variable: r\n"
	          "lesh:1: read-only variable: r\n"
	          "f:2: read-only variable: r\n");
}

TEST_F(ExecutorTypeset, PosixReadonlyAssignmentStillExitsWithDashsWords) {
	ASSERT_FALSE(state.opts().zsh);
	EXPECT_EQ(capture("readonly r=1; r=2; echo not reached"), "");
	EXPECT_NE(capture("readonly r=1; r=2", "2").find("r: is read only"), std::string::npos);
	EXPECT_EQ(run("readonly q=1; q=2; echo not reached"), 2);
}

TEST_F(ExecutorTypeset, ZshReadonlyInAFunctionIsLocal) {
	state.opts().zsh = true;
	EXPECT_EQ(capture("g=1; f() { readonly g=2 l=3; echo $g $l; }; f; echo $g ${l-unset}; g=4; "
	                  "echo $g"),
	          "2 3\n1 unset\n4\n");
}

TEST_F(ExecutorTypeset, ZshReadonlyListsAsTypesetDashR) {
	state.opts().zsh = true;
	EXPECT_EQ(capture("x=1; readonly foo=bar novalue; a=(x y); readonly a; readonly -p; readonly"),
	          "typeset -ar a=( x y )\ntypeset -r foo=bar\ntypeset -r novalue=''\n"
	          "a=( x y )\nfoo=bar\nnovalue=''\n");
	EXPECT_EQ(capture("readonly g=1; f() { readonly l=1; readonly -p; }; f"),
	          "typeset -g -ar a=( x y )\ntypeset -g -r foo=bar\ntypeset -g -r g=1\n"
	          "typeset -r l=1\ntypeset -g -r novalue=''\n");
}

TEST_F(ExecutorTypeset, PosixReadonlyIsGlobalAndListsAsReadonly) {
	EXPECT_EQ(capture("f() { readonly l=1; }; f; echo $l; readonly -p"), "1\nreadonly l='1'\n");
}

TEST_F(ExecutorTypeset, SetoptRecordsTheZshOptionsLeshDoesNotImplement) {
	EXPECT_EQ(run("setopt cbases TYPESET_SILENT posix_builtins nonomatch"), 0);
	EXPECT_EQ(capture("setopt"),
	          "autosuggest\ncbases\nhighlight\nnonomatch\nposixbuiltins\ntypesetsilent\n");
	// Not shown by `set -o`, which lists the options lesh implements.
	EXPECT_EQ(capture("set -o").find("cbases"), std::string::npos);
	EXPECT_EQ(run("unsetopt cbases; setopt nomatch notypesetsilent"), 0);
	EXPECT_EQ(capture("setopt"), "autosuggest\nhighlight\nposixbuiltins\n");
	// An option lesh implements keeps its real behaviour.
	EXPECT_EQ(run("setopt noglob"), 0);
	EXPECT_TRUE(state.opts().no_glob);
	EXPECT_EQ(capture("setopt"), "autosuggest\nnoglob\nhighlight\nposixbuiltins\n");
	// A name zsh does not have is still refused, and `set -o` has no recorded one.
	EXPECT_EQ(run("setopt nosuchoption 2>/dev/null"), 1);
	EXPECT_NE(run("set -o cbases 2>/dev/null"), 0);
}
