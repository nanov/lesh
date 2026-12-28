#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "interactive_signal_guard.h"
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
	// A scalar made an integer is a new variable, without the width (#494).
	ASSERT_TRUE(state.change_attributes("z", shell_state::attr_integer, 0, 0));
	EXPECT_EQ(value_of(state, "z"), "-43");
	ASSERT_TRUE(state.change_attributes("z", shell_state::attr_zero, 0, 6));
	EXPECT_EQ(value_of(state, "z"), "-00043");
}

// #494: the double is kept, and its text shows only the digits asked for.
namespace {
double float_of(const shell_state& state, std::string_view name) {
	double out = -1;
	EXPECT_TRUE(state.float_value(name, out)) << name;
	return out;
}
void make_float(shell_state& state, std::string_view name, char kind, uint8_t precision) {
	state.set_numeric_format(name, kind, precision);
	ASSERT_TRUE(state.change_attributes(name, shell_state::attr_integer, 0, 0));
}
} // namespace

TEST(ShellStateAttributes, AFloatKeepsItsDouble) {
	shell_state state;
	ASSERT_TRUE(state.set("f", "1.23456"));
	make_float(state, "f", 'f', 2);
	EXPECT_EQ(value_of(state, "f"), "1.23");
	EXPECT_EQ(float_of(state, "f"), 1.23456);

	bool is_set = false;
	std::string_view expression;
	const arith_value read = state.read_value("f", is_set, expression);
	EXPECT_TRUE(is_set);
	EXPECT_TRUE(expression.empty());
	ASSERT_TRUE(read.is_float);
	EXPECT_EQ(read.d, 1.23456);

	arith_value third = arith_value::real(1.0 / 3);
	ASSERT_TRUE(state.set_value("f", third));
	EXPECT_EQ(float_of(state, "f"), 1.0 / 3);
	EXPECT_EQ(value_of(state, "f"), "0.33");
	arith_value whole{4};
	ASSERT_TRUE(state.set_value("f", whole));
	EXPECT_TRUE(whole.is_float) << "the assignment answers what was stored";
	EXPECT_EQ(value_of(state, "f"), "4.00");

	ASSERT_TRUE(state.set("f", "1/3."));
	ASSERT_TRUE(state.append_scalar("f", "1"));
	EXPECT_EQ(float_of(state, "f"), 1.0 / 3 + 1);
	make_float(state, "f", 'f', 6);
	EXPECT_EQ(value_of(state, "f"), "1.333333");
	ASSERT_TRUE(state.change_attributes("f", 0, shell_state::attr_integer, 0));
	EXPECT_EQ(value_of(state, "f"), "1.333333");
	double none = 0;
	EXPECT_FALSE(state.float_value("f", none));
}

TEST(ShellStateAttributes, AFloatSurvivesAScopeALayerAndAPrefix) {
	shell_state state;
	ASSERT_TRUE(state.set("f", "1.23456"));
	make_float(state, "f", 'f', 1);
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("f"));
	ASSERT_TRUE(state.set("f", "9.87654"));
	double none = 0;
	EXPECT_FALSE(state.float_value("f", none)) << "a local starts plain";
	state.leave_function_scope();
	EXPECT_EQ(float_of(state, "f"), 1.23456);

	auto saved = state.save_value("f");
	ASSERT_TRUE(state.set("f", "2.5"));
	state.restore_value(std::move(saved));
	EXPECT_EQ(float_of(state, "f"), 1.23456);
}

TEST(ShellStateAttributes, AWidthCutsTheTextAndNotTheNumber) {
	shell_state state;
	ASSERT_TRUE(state.set("i", ""));
	ASSERT_TRUE(state.change_attributes("i", shell_state::attr_integer | shell_state::attr_zero, 0, 2));
	EXPECT_EQ(state.recorded_mode() & arith_no_narrow, 0) << "nothing is cut yet";
	ASSERT_TRUE(state.set("i", "1234"));
	EXPECT_EQ(value_of(state, "i"), "34");
	EXPECT_NE(state.recorded_mode() & arith_no_narrow, 0);
	bool is_set = false;
	std::string_view expression;
	EXPECT_EQ(state.read_value("i", is_set, expression).i, 1234);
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

// --- the IFS cache and the write hooks (#327) ---------------------------------
//
// ifs() caches IFS's ENTRY, not its value; these walk every edge that writes
// or removes that entry.

TEST(ShellStateIfs, FollowsALocalAndComesBack) {
	shell_state state;
	ASSERT_TRUE(state.set("IFS", ":"));
	EXPECT_EQ(state.ifs(), ":");
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("IFS"));
	EXPECT_EQ(state.ifs(), "") << "a fresh local is set and empty: no splitting";
	ASSERT_TRUE(state.set("IFS", ","));
	EXPECT_EQ(state.ifs(), ",");
	state.leave_function_scope();
	EXPECT_EQ(state.ifs(), ":");
}

TEST(ShellStateIfs, UnsetFallsBackAndAReSetIsSeen) {
	shell_state state;
	EXPECT_EQ(state.ifs(), std::string_view(" \t\n\0", 4));
	ASSERT_TRUE(state.unset("IFS"));
	EXPECT_EQ(state.ifs(), std::string_view(" \t\n\0", 4)) << "unset splits as the default";
	ASSERT_TRUE(state.set("IFS", "-"));
	EXPECT_EQ(state.ifs(), "-") << "the entry the cache had was erased";
	ASSERT_TRUE(state.unset("IFS"));
	EXPECT_EQ(state.ifs(), std::string_view(" \t\n\0", 4));
}

TEST(ShellStateIfs, ALocalOfAnUnsetIfsIsGoneAfterTheCall) {
	shell_state state;
	ASSERT_TRUE(state.unset("IFS"));
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("IFS"));
	ASSERT_TRUE(state.set("IFS", ":"));
	EXPECT_EQ(state.ifs(), ":");
	state.leave_function_scope();
	EXPECT_EQ(state.ifs(), std::string_view(" \t\n\0", 4)) << "the local's entry was erased on return";
	ASSERT_TRUE(state.set("IFS", "/"));
	EXPECT_EQ(state.ifs(), "/");
}

TEST(ShellStateIfs, SaveAndRestoreAroundAPrefix) {
	shell_state state;
	ASSERT_TRUE(state.set("IFS", ":"));
	EXPECT_EQ(state.ifs(), ":");
	shell_state::saved_value saved = state.save_value("IFS");
	ASSERT_TRUE(state.set("IFS", ","));
	EXPECT_EQ(state.ifs(), ",");
	state.restore_value(std::move(saved));
	EXPECT_EQ(state.ifs(), ":");
}

TEST(ShellStateIfs, AnArrayOrAReadonlyOnlyEntryIsNotAValue) {
	shell_state state;
	EXPECT_EQ(state.ifs(), std::string_view(" \t\n\0", 4));
	const std::string_view in[] = {":"};
	ASSERT_TRUE(state.set_array("IFS", in));
	EXPECT_EQ(state.ifs(), std::string_view(" \t\n\0", 4));
	ASSERT_TRUE(state.unset("IFS"));
	state.mark_readonly("IFS");
	EXPECT_EQ(state.ifs(), std::string_view(" \t\n\0", 4));
}

TEST(ShellStateWriteHooks, OrdinaryNamesStoreAndSpecialNamesStillHook) {
	shell_state state;
	ASSERT_TRUE(state.set("x", "1"));
	EXPECT_EQ(value_of(state, "x"), "1");
	// PATH: every write forgets the remembered commands, a first one included.
	ASSERT_TRUE(state.unset("PATH"));
	state.commands().assign("ls", "/a/ls", "");
	ASSERT_TRUE(state.set("PATH", "/a"));
	EXPECT_EQ(state.commands().find("ls", ""), nullptr);
	state.commands().assign("ls", "/a/ls", "/a");
	ASSERT_TRUE(state.set("PATH", "/a"));
	EXPECT_EQ(state.commands().find("ls", "/a"), nullptr);
	// A history count still refuses a non-count, new name or not.
	ASSERT_TRUE(state.unset("HISTSIZE"));
	EXPECT_FALSE(state.set("HISTSIZE", "many"));
	EXPECT_EQ(value_of(state, "HISTSIZE"), "<unset>");
	ASSERT_TRUE(state.set("HISTSIZE", "10"));
	EXPECT_FALSE(state.set("HISTSIZE", "-1"));
	EXPECT_EQ(value_of(state, "HISTSIZE"), "10");
	// Lengths shared with a hooked name are ordinary unless they ARE one.
	ASSERT_TRUE(state.set("PATHS", "x"));
	ASSERT_TRUE(state.set("HISTSIZ", "many"));
	ASSERT_TRUE(state.set("HISTSIZEX", "many"));
}

// The colour variables move their own generation (#377), and only it: the
// session recomputes the colour depth when it moves, and a write of one of
// them must not push $WORDCHARS over a `lesh.opt.wordchars` (#375).
TEST(ShellStateWriteHooks, TheColourVariablesMoveTheTerminalGeneration) {
	shell_state state;
	for (const char* name : {"TERM", "COLORTERM", "NO_COLOR"}) {
		const std::uint64_t terminal = state.terminal_settings_generation();
		const std::uint64_t editor = state.editor_settings_generation();
		ASSERT_TRUE(state.set(name, "1"));
		EXPECT_GT(state.terminal_settings_generation(), terminal) << name << ": assign";
		const std::uint64_t assigned = state.terminal_settings_generation();
		ASSERT_TRUE(state.set_exported(name, "2"));
		EXPECT_GT(state.terminal_settings_generation(), assigned) << name << ": export";
		const std::uint64_t exported = state.terminal_settings_generation();
		ASSERT_TRUE(state.unset(name));
		EXPECT_GT(state.terminal_settings_generation(), exported) << name << ": unset";
		EXPECT_EQ(state.editor_settings_generation(), editor) << name;
	}
	const std::uint64_t terminal = state.terminal_settings_generation();
	ASSERT_TRUE(state.set("WORDCHARS", ""));
	ASSERT_TRUE(state.set("TERMS", "x"));
	ASSERT_TRUE(state.set("NO_COLOUR", "x"));
	EXPECT_EQ(state.terminal_settings_generation(), terminal);
}

TEST(ShellStateWriteHooks, IntegerWritesTheDigits) {
	shell_state state;
	ASSERT_TRUE(state.set("n", int64_t{-9223372036854775807 - 1}));
	EXPECT_EQ(value_of(state, "n"), "-9223372036854775808");
	ASSERT_TRUE(state.set("n", int64_t{0}));
	EXPECT_EQ(value_of(state, "n"), "0");
	ASSERT_TRUE(state.set("n", int64_t{9223372036854775807}));
	EXPECT_EQ(value_of(state, "n"), "9223372036854775807");
}

// --- the builtins ---------------------------------------------------------------

namespace {

class ExecutorTypeset : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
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
	// It ends the script, as in zsh, unless `eval` contains it.
	EXPECT_EQ(capture("a=(x); f() { local a[1]=y; echo in; }; eval f 2>/dev/null; echo $? $a"),
	          "1 x\n");
	EXPECT_EQ(capture("a=(x); f() { local a[1]=y; }; f 2>/dev/null; echo not reached"), "");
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

// `-A` is built (#365); its `+A` is not.
TEST_F(ExecutorTypeset, UnsupportedLettersAreRefused) {
	EXPECT_EQ(capture("typeset +A m 2>/dev/null; echo $?"), "1\n");
	EXPECT_EQ(capture("typeset -i 37 h 2>/dev/null; echo $?"), "1\n") << "no such base";
}

// zsh's `typeset -i N`: the integer shown in base N, and `typeset -p` and
// `+m` say which; -Z pads after the base's prefix.
TEST_F(ExecutorTypeset, AnIntegerTakesAnOutputBase) {
	EXPECT_EQ(capture("integer -i 16 x=-255; echo $x; typeset -p x; typeset +m x"),
	          "-16#FF\ntypeset -i16 x=-255\ninteger 16 x\n");
	EXPECT_EQ(capture("integer -Z 8 -i 2 b=5; echo $b; integer -i2 b; echo $b"), "2#000101\n2#000101\n");
	EXPECT_EQ(capture("setopt cbases; integer -Z 10 -i 16 c=42; echo $c; c=-42; echo $c"),
	          "0x0000002A\n-0x000002A\n");
}

TEST_F(ExecutorTypeset, LocalRefusesDashG) {
	EXPECT_EQ(capture("f() { local -g x 2>/dev/null; echo $?; }; f"), "1\n");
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
	// zsh's parse error: status 1, where the sh preset's is POSIX's 2.
	EXPECT_EQ(run("echo f=(a b) 2>/dev/null"), 1);
}

// --- under `set -o zsh`: readonly, and the options lesh records (#285 follow-up)

// zsh's error abort (#285, owner 2026-12-19): what `zsh -f` does, measured.
TEST_F(ExecutorTypeset, ZshReadonlyAssignmentAbandonsTheScript) {
	EXPECT_EQ(run("readonly r=1; { r=2; } 2>/dev/null; echo not reached"), 1);
	EXPECT_EQ(capture("readonly r=1; { r=2; } 2>/dev/null; echo not reached"), "");
	// Out of a function, a loop and a brace group alike.
	EXPECT_EQ(capture("readonly r=1; f() { r=2; echo in; }; "
	                  "while :; do { f; } 2>/dev/null; echo loop; break; done; echo after"),
	          "");
}

TEST_F(ExecutorTypeset, EveryReadonlyWriteAbortsAndAnEvalContainsIt) {
	EXPECT_EQ(capture("readonly r=1; f() { :; }; "
	                  "for c in 'r=2' 'r=2 true' 'r=2 f' 'r=2 eval :' 'typeset r=2' 'export r=2' "
	                  "'readonly r=2' 'local r=2' 'unset r' 'r+=x' 'for r in a; do :; done' "
	                  "'read r </dev/null' 'printf -v r x'; do "
	                  "eval \"$c; echo not reached\" 2>/dev/null; echo $?; done; echo $r"),
	          "1\n1\n1\n1\n1\n1\n1\n1\n1\n1\n1\n1\n1\n1\n");
}

TEST_F(ExecutorTypeset, TheAbortStopsAtTheNearestEvalDotScriptOrSubshell) {
	const std::string dot = scratch.file("ro_dot.sh");
	{
		std::ofstream out{dot};
		out << "r=2\necho not reached\n";
	}
	EXPECT_EQ(capture("readonly r=1; { "
	                  "eval 'eval \"r=2; echo no\"; echo mid $?'; echo eval $?; "
	                  "f() { r=2; echo no; }; eval f; echo func $?; "
	                  ". " + dot + "; echo dot $?; "
	                  "(r=2; echo no); echo subshell $?; "
	                  "x=$(r=2 echo no); echo substitution $? \"$x\"; } 2>/dev/null"),
	          "mid 1\neval 0\nfunc 1\ndot 126\nsubshell 1\nsubstitution 1 \n");
}

TEST_F(ExecutorTypeset, AnExternalCommandsPrefixFailsOnlyThatCommand) {
	// And zsh's `command` names an external command even where a builtin has
	// the name.
	EXPECT_EQ(capture("readonly r=1; { r=2 /bin/echo no; echo after $?; "
	                  "r=2 command true; echo command $?; } 2>/dev/null"),
	          "after 1\ncommand 1\n");
}

TEST_F(ExecutorTypeset, TheExitTrapRunsAfterTheAbortAndItsEvalIsItsOwn) {
	const std::string path = scratch.file("ro_trap.txt");
	EXPECT_EQ(run("readonly r=1; trap '{ eval \"echo trap\"; echo $?; } >" + path + "' EXIT; "
	              "{ r=2; } 2>/dev/null; echo not reached"),
	          1);
	std::ifstream in{path};
	std::ostringstream text;
	text << in.rdbuf();
	EXPECT_EQ(text.str(), "trap\n0\n");
}

TEST_F(ExecutorTypeset, AnInteractiveAbortAbandonsTheLine) {
	const lesh::testing::interactive_disposition_guard signals;
	state.set_interactive(true);
	const std::string path = scratch.file("ro_interactive.txt");
	const std::string source = "readonly r=1\n{ r=2; echo no; } >" + path +
	                           " 2>/dev/null; echo no\necho next $? >>" + path + "\n";
	tree_walking_executor ex{pool, state};
	EXPECT_EQ(ex.run_input(source, false), 0);
	EXPECT_FALSE(ex.exit_requested());
	std::ifstream in{path};
	std::ostringstream text;
	text << in.rdbuf();
	EXPECT_EQ(text.str(), "next 1\n");
}

TEST_F(ExecutorTypeset, PosixEvalDoesNotContainAReadonlyError) {
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("readonly r=1; eval 'r=2' 2>/dev/null; echo not reached"), "");
	EXPECT_EQ(capture("readonly r=1; r=2 /bin/echo no 2>/dev/null; echo not reached"), "");
}

TEST_F(ExecutorTypeset, ZshPlusRMakesAReadonlyWritableAgain) {
	EXPECT_EQ(capture("readonly r=1; typeset +r r; echo $?; r=2; echo $r; "
	                  "readonly q=1; typeset +r q=7; echo $? $q; typeset -p q; "
	                  "readonly g=1; f() { typeset +r g; g=5; echo $g; }; f; echo $g; "
	                  "readonly h=1; f() { typeset -g +r h; }; f; h=2; echo $h"),
	          "0\n2\n0 7\ntypeset q=7\n5\n1\n2\n");
}

TEST_F(ExecutorTypeset, PosixPlusRIsStillRefused) {
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(run("readonly r=1; typeset +r r 2>/dev/null"), 1);
	EXPECT_TRUE(state.is_readonly("r"));
}

TEST_F(ExecutorTypeset, ZshReadonlyAssignmentIsWordedAsZshWordsIt) {
	EXPECT_EQ(capture("readonly r=1; eval 'echo; r=2'; "
	                  "f() {\n  :\n  r=4\n}; eval f; typeset r=3",
	                  "2"),
	          "(eval):1: read-only variable: r\n"
	          "f:2: read-only variable: r\n"
	          "lesh:4: read-only variable: r\n");
}

TEST_F(ExecutorTypeset, PosixReadonlyAssignmentStillExitsWithDashsWords) {
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("readonly r=1; r=2; echo not reached"), "");
	EXPECT_NE(capture("readonly r=1; r=2", "2").find("r: is read only"), std::string::npos);
	EXPECT_EQ(run("readonly q=1; q=2; echo not reached"), 2);
}

TEST_F(ExecutorTypeset, ZshReadonlyInAFunctionIsLocal) {
	EXPECT_EQ(capture("g=1; f() { readonly g=2 l=3; echo $g $l; }; f; echo $g ${l-unset}; g=4; "
	                  "echo $g"),
	          "2 3\n1 unset\n4\n");
}

TEST_F(ExecutorTypeset, ZshReadonlyListsAsTypesetDashR) {
	EXPECT_EQ(capture("x=1; readonly foo=bar novalue; a=(x y); readonly a; readonly -p; readonly"),
	          "typeset -ar a=( x y )\ntypeset -r foo=bar\ntypeset -r novalue=''\n"
	          "a=( x y )\nfoo=bar\nnovalue=''\n");
	EXPECT_EQ(capture("readonly g=1; f() { readonly l=1; readonly -p; }; f"),
	          "typeset -g -ar a=( x y )\ntypeset -g -r foo=bar\ntypeset -g -r g=1\n"
	          "typeset -r l=1\ntypeset -g -r novalue=''\n");
}

TEST_F(ExecutorTypeset, PosixReadonlyIsGlobalAndListsAsReadonly) {
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("f() { readonly l=1; }; f; echo $l; readonly -p"), "1\nreadonly l='1'\n");
}

TEST_F(ExecutorTypeset, SetoptRecordsTheZshOptionsLeshDoesNotImplement) {
	EXPECT_EQ(run("setopt cbases TYPESET_SILENT posix_builtins nonomatch"), 0);
	EXPECT_EQ(capture("setopt"),
	          "autosuggest\ncbases\nhighlight\nnonomatch\nposixbuiltins\nsound\ntypesetsilent\n");
	// `set -o` names every option, as zsh's does.
	EXPECT_NE(capture("set -o").find("\ncbases                on\n"), std::string::npos);
	EXPECT_EQ(run("unsetopt cbases; setopt nomatch notypesetsilent"), 0);
	EXPECT_EQ(capture("setopt"), "autosuggest\nhighlight\nposixbuiltins\nsound\n");
	// An option lesh implements keeps its real behaviour.
	EXPECT_EQ(run("setopt noglob"), 0);
	EXPECT_TRUE(state.opts().no_glob);
	EXPECT_EQ(capture("setopt"), "autosuggest\nnoglob\nhighlight\nposixbuiltins\nsound\n");
	// A name zsh does not have is still refused, and `set -o` takes zsh's.
	EXPECT_EQ(run("setopt nosuchoption 2>/dev/null"), 1);
	EXPECT_NE(run("set -o nosuchoption 2>/dev/null"), 0);
	EXPECT_EQ(run("set -o cbases; unsetopt cbases"), 0);
}

TEST_F(ExecutorTypeset, SetoptRefusesToChangeAStateOption) {
	EXPECT_EQ(capture("for o in interactive monitor zle shinstdin singlecommand stdin onecmd; do "
	                  "setopt $o; echo $?; unsetopt $o; echo $?; done",
	                  "2"),
	          "lesh:setopt:1: can't change option: interactive\n"
	          "lesh:setopt:1: can't change option: monitor\n"
	          "lesh:setopt:1: can't change option: zle\n"
	          "lesh:setopt:1: can't change option: shinstdin\n"
	          "lesh:setopt:1: can't change option: singlecommand\n"
	          "lesh:setopt:1: can't change option: stdin\n"
	          "lesh:setopt:1: can't change option: onecmd\n");
	EXPECT_EQ(capture("for o in interactive monitor zle shinstdin singlecommand; do "
	                  "setopt $o 2>/dev/null; echo $?; unsetopt $o; echo $?; done"),
	          "1\n0\n1\n0\n1\n0\n1\n0\n1\n0\n");
	EXPECT_FALSE(state.opts().monitor);
	// Nothing was recorded: the listing says what is true of the shell.
	EXPECT_EQ(capture("setopt"), "autosuggest\nhighlight\nsound\n");
}

TEST_F(ExecutorTypeset, SetoptListsTheStateOptionsFromTheShell) {
	state.set_interactive(true);
	state.set_reads_commands_from_stdin(true);
	EXPECT_EQ(capture("setopt"), "autosuggest\nhighlight\ninteractive\nshinstdin\nsound\n");
	// What is already true can be set; turning it off is refused, and so is
	// turning off `exec` at a prompt.
	EXPECT_EQ(run("setopt interactive stdin"), 0);
	EXPECT_EQ(run("unsetopt interactive 2>/dev/null"), 1);
	EXPECT_EQ(run("setopt noexec 2>/dev/null"), 1);
	EXPECT_FALSE(state.opts().no_exec);
	state.set_forms_process_groups(true);
	EXPECT_EQ(run("setopt monitor"), 0);
	EXPECT_EQ(capture("setopt"), "autosuggest\nhighlight\ninteractive\nmonitor\nshinstdin\nsound\n");
	state.set_forms_process_groups(false);
	state.set_interactive(false);
}

TEST_F(ExecutorTypeset, SetoptTakesZshsAlternativeNames) {
	EXPECT_EQ(run("setopt dotglob braceexpand hash_all TRACKALL nolog"), 0);
	EXPECT_EQ(capture("setopt"), "autosuggest\nglobdots\nhighlight\nhistnofunctions\nsound\n");
	EXPECT_EQ(run("unsetopt braceexpand; setopt nodotglob log"), 0);
	EXPECT_EQ(capture("setopt"), "autosuggest\nhighlight\nignorebraces\nsound\n");
	EXPECT_EQ(run("setopt no_brace_expand physical mail_warn prompt_vars histappend histexpand"), 0);
	EXPECT_EQ(capture("setopt"),
	          "autosuggest\nchaselinks\nhighlight\nignorebraces\nmailwarning\npromptsubst\nsound\n");
}

// #327's invalidation edges, end to end: splitting reads the cached IFS entry.

TEST_F(ExecutorTypeset, SplittingFollowsALocalIfsAndComesBack) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336, #337)
	EXPECT_EQ(capture("v='a:b:c d'; f() { local IFS=:; set -- $v; echo $#; }; "
	                  "set -- $v; echo $#; f; set -- $v; echo $#"),
	          "2\n3\n2\n");
	EXPECT_EQ(capture("v='a:b:c d'; f() { typeset IFS=:; set -- $v; echo $#; }; f; "
	                  "set -- $v; echo $#"),
	          "3\n2\n");
}

TEST_F(ExecutorTypeset, AnIfsPrefixIsUndoneAfterTheCommand) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336, #337)
	EXPECT_EQ(capture("v='a:b:c d'; g() { set -- $v; echo $#; }; IFS=: g; g; "
	                  "IFS=: /usr/bin/true; set -- $v; echo $#"),
	          "3\n2\n2\n");
}

TEST_F(ExecutorTypeset, SplittingSeesAssignAndUnsetOfIfs) {
	state.install_emulation({emulation::sh, true});  // POSIX's answer (#336, #337)
	EXPECT_EQ(capture("v='a:b c:d'; set -- $v; echo $#; IFS=:; set -- $v; echo $#; "
	                  "unset IFS; set -- $v; echo $#; IFS=; set -- $v; echo $#"),
	          "2\n3\n2\n1\n");
}

TEST_F(ExecutorTypeset, ALocalPathHidesTheHashedCommandAndGivesItBack) {
	EXPECT_EQ(capture("PATH=/usr/bin:/bin; ls / >/dev/null; echo $?; "
	                  "f() { local PATH=/nowhere; ls / >/dev/null 2>&1; echo $?; }; f; "
	                  "ls / >/dev/null; echo $?"),
	          "0\n127\n0\n");
	EXPECT_EQ(capture("PATH=/usr/bin:/bin; f() { PATH=/nowhere; }; ls / >/dev/null; f; "
	                  "ls / >/dev/null 2>&1; echo $?"),
	          "127\n");
}

// --- tied parameters (#367) ---------------------------------------------------
//
// Both sides are stored; a write to either rewrites the other. What zsh prints
// is pinned against `zsh -f` in tests/spec_zsh_native/tied.spec.

TEST(ShellStateTie, PathIsPathSplitAndAPathWriteRewritesPath) {
	shell_state state;
	ASSERT_TRUE(state.set("PATH", "/a::/b"));
	EXPECT_EQ(elements_of(state, "path"), (strings{"/a", "", "/b"}));
	const std::string_view three[] = {"/x", "/y", "/z"};
	ASSERT_TRUE(state.set_array("path", three));
	EXPECT_EQ(value_of(state, "PATH"), "/x:/y:/z");
	EXPECT_EQ(state.search_path(), "/x:/y:/z");
	ASSERT_TRUE(state.set_element("path", 2, "/q"));
	EXPECT_EQ(value_of(state, "PATH"), "/x:/q:/z");
	ASSERT_TRUE(state.append_scalar("PATH", ":/w"));
	EXPECT_EQ(elements_of(state, "path"), (strings{"/x", "/q", "/z", "/w"}));
}

TEST(ShellStateTie, AWriteThroughPathForgetsTheHashedCommands) {
	shell_state state;
	ASSERT_TRUE(state.set("PATH", "/usr/bin:/bin"));
	state.commands().assign("ls", "/bin/ls", "/usr/bin:/bin");
	const std::string_view one[] = {"/nowhere"};
	ASSERT_TRUE(state.append_array("path", one));
	EXPECT_EQ(state.commands().find("ls", "/usr/bin:/bin"), nullptr);
	EXPECT_EQ(value_of(state, "PATH"), "/usr/bin:/bin:/nowhere");
}

TEST(ShellStateTie, TheExportedScalarCarriesAnArrayWriteToTheEnvironment) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("PATH", "/a"));
	const std::string_view two[] = {"/b", "/c"};
	ASSERT_TRUE(state.set_array("path", two));
	bool found = false;
	for (char** e = state.environment_block(); *e != nullptr; ++e) {
		EXPECT_FALSE(std::string_view{*e}.starts_with("path="));
		found = found || std::string_view{*e} == "PATH=/b:/c";
	}
	EXPECT_TRUE(found);
}

TEST(ShellStateTie, UnsettingEitherSideUnsetsBothAndAWriteTiesAgain) {
	shell_state state;
	ASSERT_TRUE(state.set("FPATH", "/f"));
	ASSERT_TRUE(state.unset("fpath"));
	EXPECT_EQ(value_of(state, "FPATH"), "<unset>");
	const std::string_view one[] = {"/g"};
	ASSERT_TRUE(state.set_array("fpath", one));
	EXPECT_EQ(value_of(state, "FPATH"), "/g");
}

TEST(ShellStateTie, TheTiedScalarTakesNoArray) {
	shell_state state;
	ASSERT_TRUE(state.set("CDPATH", "/a"));
	const std::string_view one[] = {"/b"};
	EXPECT_FALSE(state.set_array("CDPATH", one));
	EXPECT_EQ(value_of(state, "CDPATH"), "/a");
}

TEST(ShellStateTie, ALocalSpecialHidesBothSidesAndBothComeBack) {
	shell_state state;
	ASSERT_TRUE(state.set("PATH", "/a:/b"));
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("path"));
	EXPECT_EQ(value_of(state, "PATH"), "");
	EXPECT_EQ(state.binding_level("PATH"), 1u);
	const std::string_view one[] = {"/l"};
	ASSERT_TRUE(state.set_array("path", one));
	EXPECT_EQ(value_of(state, "PATH"), "/l");
	state.leave_function_scope();
	EXPECT_EQ(value_of(state, "PATH"), "/a:/b");
	EXPECT_EQ(elements_of(state, "path"), (strings{"/a", "/b"}));
}

TEST(ShellStateTie, UniqueIsPerSide) {
	shell_state state;
	ASSERT_TRUE(state.set("PATH", "/a:/a:/b"));
	ASSERT_TRUE(state.change_attributes("path", shell_state::attr_unique, 0, 0));
	EXPECT_EQ(value_of(state, "PATH"), "/a:/b");
	ASSERT_TRUE(state.set("PATH", "/c:/c"));
	EXPECT_EQ(elements_of(state, "path"), (strings{"/c", "/c"}));
	ASSERT_TRUE(state.change_attributes("PATH", shell_state::attr_unique, 0, 0));
	ASSERT_TRUE(state.set("PATH", "/d:/e:/d"));
	EXPECT_EQ(value_of(state, "PATH"), "/d:/e");
}

TEST(ShellStateTie, UntiedSpecialsArePlainNames) {
	shell_state state;
	ASSERT_TRUE(state.set("PATH", "/a:/b"));
	state.untie_specials();
	EXPECT_FALSE(state.specials_tied());
	EXPECT_EQ(elements_of(state, "path"), (strings{"<not an array>"}));
	const std::string_view one[] = {"/x"};
	ASSERT_TRUE(state.set_array("path", one));
	EXPECT_EQ(value_of(state, "PATH"), "/a:/b");
	ASSERT_TRUE(state.set("PATH", "/c"));
	EXPECT_EQ(elements_of(state, "path"), (strings{"/x"}));
}

TEST(ShellStateTie, AUserTieFollowsItsSeparatorAndUnsetEndsIt) {
	shell_state state;
	ASSERT_EQ(state.tie("FOO", "foo", ';'), shell_state::tie_refusal::none);
	const std::string_view two[] = {"a", "b"};
	ASSERT_TRUE(state.set_array("foo", two));
	EXPECT_EQ(value_of(state, "FOO"), "a;b");
	EXPECT_EQ(state.tie("FOO", "bar", ':'), shell_state::tie_refusal::scalar_tied);
	EXPECT_EQ(state.tie("PATH", "bar", ':'), shell_state::tie_refusal::special);
	EXPECT_EQ(state.tie("X", "X", ':'), shell_state::tie_refusal::itself);
	ASSERT_TRUE(state.unset("FOO"));
	EXPECT_EQ(elements_of(state, "foo"), (strings{"<not an array>"}));
	ASSERT_TRUE(state.set("FOO", "x;y"));
	EXPECT_EQ(elements_of(state, "foo"), (strings{"<not an array>"}));
}

TEST(ShellStateTie, AHiddenUserSideCatchesUpWhenTheCallReturns) {
	shell_state state;
	ASSERT_EQ(state.tie("FOO", "foo", ':'), shell_state::tie_refusal::none);
	ASSERT_TRUE(state.set("FOO", "a:b"));
	state.enter_function_scope();
	ASSERT_TRUE(state.make_local("FOO"));
	const std::string_view one[] = {"q"};
	ASSERT_TRUE(state.set_array("foo", one));
	EXPECT_EQ(value_of(state, "FOO"), "");
	state.leave_function_scope();
	EXPECT_EQ(value_of(state, "FOO"), "q");
}

TEST_F(ExecutorTypeset, TypesetTTiesAPairAndPrintsIt) {
	EXPECT_EQ(capture("typeset -T FOO foo ';'; foo=(a b); echo $FOO; typeset -p FOO foo"),
	          "a;b\ntypeset -T FOO foo=( a b ) ';'\ntypeset -aT FOO foo=( a b ) ';'\n");
	EXPECT_EQ(capture("typeset -T A=x:y a=(p) 2>/dev/null; echo $?"), "1\n");
	EXPECT_EQ(capture("typeset +T A 2>/dev/null; echo $?"), "1\n");
}

TEST_F(ExecutorTypeset, TypesetUPathThenAppendStaysUnique) {
	EXPECT_EQ(capture("PATH=/a:/b:/a; typeset -U path; path+=(/b /c); echo $PATH"), "/a:/b:/c\n");
}

// The base an integer is shown in (#319). What zsh prints is pinned in
// tests/spec_zsh_native/number_bases.spec; here is what the state keeps.

TEST_F(ExecutorTypeset, AnIntegerKeepsItsBaseBesideItsDigits) {
	ASSERT_EQ(run("(( x = 0xff ))"), 0);
	EXPECT_EQ(value_of(state, "x"), "16#FF");
	EXPECT_EQ(state.numeric_base("x"), 16);
	EXPECT_EQ(state.get("x"), 255);
	ASSERT_EQ(run("(( x += 1 )); y=$x; (( z = x ))"), 0);
	EXPECT_EQ(value_of(state, "x"), "16#100");
	EXPECT_EQ(value_of(state, "z"), "256");
	EXPECT_EQ(state.numeric_base("y"), 0);
	EXPECT_EQ(state.numeric_base("z"), 0);
}

TEST_F(ExecutorTypeset, AConstantReadInOneEvaluationIsForgottenInTheNext) {
	ASSERT_EQ(run("integer i; : $(( 0x1f )); (( i = 3 )); a=(1 2); (( j = a[0x1] )); for (( k = 0; k < 2; k++ )); do :; done"), 0);
	EXPECT_EQ(value_of(state, "i"), "3");
	EXPECT_EQ(value_of(state, "j"), "1");
	EXPECT_EQ(value_of(state, "k"), "2");
}

TEST_F(ExecutorTypeset, TheSmallestIntegerInABase) {
	ASSERT_EQ(run("(( x = -0x7fffffffffffffff - 1 )); (( y = x ))"), 0);
	EXPECT_EQ(value_of(state, "x"), "-16#8000000000000000");
	EXPECT_EQ(value_of(state, "y"), "-9223372036854775808");
	ASSERT_EQ(run("typeset -i 2 x"), 0);
	EXPECT_EQ(value_of(state, "x"), "-2#1" + std::string(63, '0'));
}

TEST_F(ExecutorTypeset, TheBaseFollowsCbasesAndLocals) {
	ASSERT_EQ(run("(( x = 0xff )); setopt cbases"), 0);
	EXPECT_EQ(value_of(state, "x"), "0xFF");
	ASSERT_EQ(run("unsetopt cbases; f() { local x; x=5; setopt localoptions cbases; g; }; g() { seen=$x; }; f"), 0);
	EXPECT_EQ(value_of(state, "x"), "16#FF");
	EXPECT_EQ(value_of(state, "seen"), "5");
	ASSERT_EQ(run("y=$(x=1; unset x; echo ${x-gone})"), 0);
	EXPECT_EQ(value_of(state, "y"), "gone");
	EXPECT_EQ(value_of(state, "x"), "16#FF");
}

TEST_F(ExecutorTypeset, AnExpressionStartedAgainReadsItsBasesOnce) {
	// The float makes the evaluator begin again in its wide pass.
	ASSERT_EQ(run("(( x = 0xff, f = 1.5, y = 3 ))"), 0);
	EXPECT_EQ(value_of(state, "x"), "16#FF");
	EXPECT_EQ(value_of(state, "y"), "16#3");
}

TEST_F(ExecutorTypeset, TheShAndBashPresetsShowDecimal) {
	for (const auto shell : {emulation::sh, emulation::bash}) {
		state.install_emulation({shell, true});
		ASSERT_EQ(run("unset x; (( x = 0xff )) || : $(( x = 0xff ))"), 0);
		EXPECT_EQ(value_of(state, "x"), "255");
	}
}

TEST_F(ExecutorTypeset, AWriteAfterAnOutputBaseIsUndoneAndMadeOnce) {
	// The integer pass writes `a` before it meets the base; the wide one makes both writes.
	ASSERT_EQ(run("a=1 b=1 n=0; (( n++, a = 20, b = [#16] 30 ))"), 0);
	EXPECT_EQ(value_of(state, "n"), "1");
	EXPECT_EQ(value_of(state, "a"), "20");
	EXPECT_EQ(value_of(state, "b"), "16#1E");
	EXPECT_EQ(state.output_form, nullptr);
	ASSERT_EQ(run("(( b = [#2_1] -0x7fffffffffffffff - 1 ))"), 0);
	EXPECT_EQ(value_of(state, "b").size(), 3 + 64 + 63u);
	ASSERT_EQ(run("a=(1 2); (( a[1] = [#16] 30 ))"), 0);
	EXPECT_EQ(elements_of(state, "a"), (strings{"16#1E", "2"}));
	EXPECT_EQ(state.output_form, nullptr);
}
