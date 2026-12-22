// zsh's $pipestatus and bash's $PIPESTATUS (#421): every stage's status of the
// last pipeline, where what counts as a pipeline is each shell's own.
//
// zsh records each command of a list and each side of `&&`/`||` after it
// ran, unless its parser marked the command simple - assignments alone,
// `(( ))`, `[[ ]]`, a function definition and the compound commands holding
// only those - and records a `!` command's status before the `!`. bash
// records every simple command, `(( ))`, `[[ ]]` (after a `!`) and `( )`,
// and no compound command. Both record a pipeline's stages. Every expected
// value here is what `zsh -f` 5.9 or bash 5.3 prints for the same script.
//
// The lanes (fork, spawn, layer) are asserted equal by the equivalence suites
// in pipeline_lane_tests, spawn_tests and subshell_layer_tests.

#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

class PipelineStatus : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;

	void preset(emulation e) { state.install_emulation({e, true}); }

	// The array `name` after `src` ran, its elements joined by spaces, or
	// "<unset>".
	std::string after(std::string_view src, std::string_view name = "pipestatus") {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		(void)ex.run(parse(pool, source));
		return value(name);
	}

	std::string value(std::string_view name) const {
		parameter_value v;
		if (!state.lookup_value(name, v))
			return "<unset>";
		if (!v.is_array)
			return "<scalar " + std::string{v.scalar} + ">";
		std::string out;
		for (uint32_t i = 0; i < v.elements.count; ++i) {
			if (i != 0)
				out += ' ';
			out += v.elements[i];
		}
		return out;
	}

	std::string zsh(std::string_view src) { return after(src, "pipestatus"); }
	std::string bash(std::string_view src) {
		preset(emulation::bash);
		return after(src, "PIPESTATUS");
	}
};

} // namespace

// --- what both shells agree on ---------------------------------------------------

TEST_F(PipelineStatus, EveryStagesStatusInOrder) {
	EXPECT_EQ(zsh("true | false | (exit 3)"), "0 1 3");
	EXPECT_EQ(zsh("/usr/bin/true | /usr/bin/false | /bin/sh -c 'exit 4'"), "0 1 4");
	EXPECT_EQ(bash("true | false | (exit 3)"), "0 1 3");
}

TEST_F(PipelineStatus, ACommandAloneIsAPipelineOfOne) {
	EXPECT_EQ(zsh("true | false; (exit 5)"), "5");
	EXPECT_EQ(zsh("true | false; /usr/bin/false"), "1");
	EXPECT_EQ(bash("true | false; (exit 5)"), "5");
	EXPECT_EQ(bash("true | false; false"), "1");
}

TEST_F(PipelineStatus, ASignalledStageIs128PlusTheSignal) {
	EXPECT_EQ(zsh("/bin/sh -c 'kill -9 $$' | true"), "137 0");
	EXPECT_EQ(bash("true | /bin/sh -c 'kill -9 $$'"), "0 137");
}

TEST_F(PipelineStatus, ABangRecordsTheStagesBeforeItInverts) {
	EXPECT_EQ(zsh("! true | false"), "0 1");
	EXPECT_EQ(zsh("! false"), "1");
	EXPECT_EQ(bash("! true | false"), "0 1");
	EXPECT_EQ(bash("! false"), "1");
}

TEST_F(PipelineStatus, PipefailChangesTheStatusNotTheArray) {
	EXPECT_EQ(zsh("set -o pipefail; true | false | true"), "0 1 0");
	EXPECT_EQ(bash("set -o pipefail; true | false | true"), "0 1 0");
}

TEST_F(PipelineStatus, MoreStagesThanTheInlineRecordHolds) {
	EXPECT_EQ(zsh("true | true | true | true | true | true | true | true | true | (exit 9)"),
	          "0 0 0 0 0 0 0 0 0 9");
	EXPECT_EQ(zsh("true | true | true | true | true | true | true | true | true | (exit 9)\n"
	              "true | (exit 2)"),
	          "0 2");
}

TEST_F(PipelineStatus, ASubshellIsOneStatus) {
	EXPECT_EQ(zsh("false | false; ( true | (exit 7) )"), "7");
	EXPECT_EQ(bash("false | false; ( true | (exit 7) )"), "7");
}

TEST_F(PipelineStatus, AFunctionCallIsItsStatus) {
	EXPECT_EQ(zsh("false | false; f() { true | (exit 6); }; f"), "6");
	EXPECT_EQ(bash("false | false; f() { true | (exit 6); }; f"), "6");
}

TEST_F(PipelineStatus, AFunctionDefinitionRecordsNothing) {
	EXPECT_EQ(zsh("false | false; f() { :; }"), "1 1");
	EXPECT_EQ(bash("false | false; f() { :; }"), "1 1");
}

TEST_F(PipelineStatus, ABackgroundJobRecordsNothing) {
	EXPECT_EQ(zsh("false | (exit 2); true & wait"), "0");
	EXPECT_EQ(bash("false | (exit 2); true & wait"), "0");
}

TEST_F(PipelineStatus, TheLastStageInTheShell) {
	EXPECT_EQ(zsh("echo a | read x"), "0 0");
	EXPECT_EQ(zsh("f() { true | (exit 7); return 2; }; true | f"), "0 2");
	EXPECT_EQ(zsh("true | { true | (exit 7); }"), "0 7");
	EXPECT_EQ(zsh("true | ((0))"), "0 1");
}

// --- zsh ------------------------------------------------------------------------

TEST_F(PipelineStatus, ZshLeavesItAloneForWhatItsParserCallsSimple) {
	EXPECT_EQ(zsh("false | false; x=1"), "1 1");
	EXPECT_EQ(zsh("false | false; x+=1; y=2"), "1 1");
	EXPECT_EQ(zsh("false | false; x=$(true | (exit 4))"), "1 1");
	EXPECT_EQ(zsh("false | false; ((0))"), "1 1");
	EXPECT_EQ(zsh("false | false; [[ a == b ]]"), "1 1");
	EXPECT_EQ(zsh("false | false; ((0)) || x=1"), "1 1");
	EXPECT_EQ(zsh("false | false; if ((1)); then x=1; fi"), "1 1");
	EXPECT_EQ(zsh("false | false; if ((0)); then x=1; else ((0)); fi"), "1 1");
	EXPECT_EQ(zsh("false | false; case x in y) ;; esac"), "1 1");
	EXPECT_EQ(zsh("false | false; case x in x) x=1;; esac"), "1 1");
	EXPECT_EQ(zsh("false | false; { x=1; }"), "1 1");
	EXPECT_EQ(zsh("false | false; for i in a; do x=1; done"), "1 1");
	EXPECT_EQ(zsh("false | false; for ((i=0; i<1; i++)); do x=1; done"), "1 1");
	EXPECT_EQ(zsh("false | false; while ((0)); do x=1; done"), "1 1");
}

TEST_F(PipelineStatus, ZshRecordsWhatItsParserCallsComplex) {
	EXPECT_EQ(zsh("false | false; :"), "0");
	EXPECT_EQ(zsh("false | false; x=1 true"), "0");
	EXPECT_EQ(zsh("false | false; x=(1 2)"), "0");
	EXPECT_EQ(zsh("false | false; x=1 >/dev/null"), "0");
	EXPECT_EQ(zsh("false | false; [[ a = b ]] >/dev/null"), "1");
	EXPECT_EQ(zsh("false | false; { x=1; } >/dev/null"), "0");
	EXPECT_EQ(zsh("false | false; ( x=1 )"), "0");
	EXPECT_EQ(zsh("false | false; ! ((0))"), "1");
	EXPECT_EQ(zsh("false | false; ! x=1"), "0");
	EXPECT_EQ(zsh("false | false; ! (exit 3)"), "3");
}

TEST_F(PipelineStatus, ZshRecordsACompoundCommandAsOneStatus) {
	EXPECT_EQ(zsh("false | false; { true | (exit 2); }"), "2");
	EXPECT_EQ(zsh("false | false; { true; (exit 2); }"), "2");
	EXPECT_EQ(zsh("false | false; if false; then :; fi"), "0");
	EXPECT_EQ(zsh("false | false; for i in; do :; done"), "0");
	EXPECT_EQ(zsh("false | false; while ((0)); do :; done"), "0");
	EXPECT_EQ(zsh("false | false; for i in 1; do (exit 2) | true; done"), "0");
	EXPECT_EQ(zsh("false | false; case x in x) (exit 9);; esac"), "9");
}

TEST_F(PipelineStatus, ZshRecordsOneStatusForAnAssignmentAsTheLastStage) {
	EXPECT_EQ(zsh("true | x=1"), "0");
}

TEST_F(PipelineStatus, ZshsArrayIsThereFromTheStart) {
	EXPECT_EQ(value("pipestatus"), "");
	EXPECT_EQ(value("PIPESTATUS"), "<unset>");
	EXPECT_TRUE(state.is_array("pipestatus"));
}

TEST_F(PipelineStatus, ZshsArrayTakesAWriteUntilTheNextRecord) {
	EXPECT_EQ(zsh("true | true; pipestatus[2]=7"), "0 7");
	EXPECT_EQ(zsh("pipestatus=5"), "5");
	EXPECT_EQ(zsh("true | false"), "0 1");
	EXPECT_EQ(zsh("pipestatus=(a b); true | (exit 3)"), "0 3");
}

TEST_F(PipelineStatus, ZshsUnsetIsForGood) {
	EXPECT_EQ(zsh("true | false; unset pipestatus"), "<unset>");
	EXPECT_EQ(zsh("true | (exit 2)"), "<unset>");
}

TEST_F(PipelineStatus, ZshsCommandSubstitutionLeavesTheCallersArray) {
	EXPECT_EQ(zsh("false | (exit 3); x=$(echo hi)"), "1 3");
	EXPECT_EQ(zsh("false | (exit 3); x=$(/usr/bin/false)"), "1 3");
	EXPECT_EQ(zsh("false | (exit 3); x=$(echo a | /usr/bin/false)"), "1 3");
	EXPECT_EQ(zsh("false | (exit 3); x=$(true; (exit 4))"), "1 3");
}

TEST_F(PipelineStatus, ListedAsAnArray) {
	(void)zsh("true | (exit 3)");
	bool listed = false;
	for (const auto& row : state.variables())
		if (row.name == "pipestatus") {
			listed = true;
			EXPECT_TRUE(row.is_array);
			EXPECT_EQ(row.elements.count, 2u);
		}
	EXPECT_TRUE(listed);
}

// --- bash -----------------------------------------------------------------------

TEST_F(PipelineStatus, BashRecordsEverySimpleCommand) {
	EXPECT_EQ(bash("false | false; x=1"), "0");
	EXPECT_EQ(bash("false | false; x=$(true | (exit 4))"), "4");
	EXPECT_EQ(bash("false | false; x=1 y=$(exit 3)"), "3");
	EXPECT_EQ(bash("false | false; ((0))"), "1");
	EXPECT_EQ(bash("false | false; ((1))"), "0");
	EXPECT_EQ(bash("false | false; [[ a == b ]]"), "1");
	EXPECT_EQ(bash("false | false; ((0)) && x=1"), "1");
	EXPECT_EQ(bash("true | x=1"), "0 0");
}

TEST_F(PipelineStatus, BashRecordsArithmeticAndConditionalsAfterTheBang) {
	EXPECT_EQ(bash("! ((0))"), "0");
	EXPECT_EQ(bash("! [[ a == b ]]"), "0");
	EXPECT_EQ(bash("! x=1"), "0");
	EXPECT_EQ(bash("! (exit 3)"), "3");
}

TEST_F(PipelineStatus, BashsCompoundCommandsRecordNothingOfTheirOwn) {
	EXPECT_EQ(bash("false | false; { true | (exit 2); }"), "0 2");
	EXPECT_EQ(bash("false | false; for i in; do :; done"), "1 1");
	EXPECT_EQ(bash("false | false; case x in y) ;; esac"), "1 1");
	EXPECT_EQ(bash("false | false; while false; do :; done"), "1");
	EXPECT_EQ(bash("false | false; if false; then :; fi"), "1");
	EXPECT_EQ(bash("false | false; for i in 1; do (exit 2) | true; done"), "2 0");
}

TEST_F(PipelineStatus, BashsArrayIsUnsetUntilTheFirstCommand) {
	preset(emulation::bash);
	EXPECT_EQ(value("PIPESTATUS"), "<unset>");
	EXPECT_EQ(value("pipestatus"), "<unset>");
	EXPECT_EQ(after(":", "PIPESTATUS"), "0");
}

TEST_F(PipelineStatus, BashsUnsetLastsUntilTheNextRecord) {
	// `unset` is a simple command: it records its own status after it ran.
	EXPECT_EQ(bash("true | false; unset PIPESTATUS"), "0");
	EXPECT_EQ(bash("true | (exit 2)"), "0 2");
}

// --- sh ---------------------------------------------------------------------------

TEST_F(PipelineStatus, ShHasNeither) {
	preset(emulation::sh);
	EXPECT_EQ(after("true | false", "pipestatus"), "<unset>");
	EXPECT_EQ(value("PIPESTATUS"), "<unset>");
	for (const auto& row : state.variables())
		EXPECT_NE(row.name, "pipestatus");
}
