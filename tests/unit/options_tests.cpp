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

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

// Shell options. See issue #31.
//
// Four of the POSIX letters were parsed, recorded, and then read by nothing at
// all: `set -u`, `set -x`, `set -a` and `set -C` were accepted and had no effect,
// and the header claimed two of them were honoured. These tests exist so that
// cannot happen again silently - each one asserts the EFFECT, not the flag.
class OptionsTest : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	// POSIX's `set` and `$-`, so the sh preset (#329, D11): the lesh preset
	// has zsh's `notify` on, which `$-` reports as `b`.
	void SetUp() override { state.install_emulation({emulation::sh, true}); }

	int run(std::string_view src) {
		const tree t = parse(pool, src);
		tree_walking_executor ex{pool, state};
		return ex.run(t);
	}

	// Runs `src` with its standard output in a file and returns what it wrote.
	// A redirection rather than freopen, because the shell's own stdio is what is
	// under test and swapping it out from underneath would change the thing measured.
	std::string capture(std::string_view src) {
		const std::string path = scratch.file("options_capture.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } > ";
		wrapped += path;
		(void)run(wrapped);
		std::ifstream in{path};
		std::ostringstream text;
		text << in.rdbuf();
		std::remove(path.c_str());
		return text.str();
	}

	[[nodiscard]] std::string var(std::string_view name) const {
		std::string_view value;
		return state.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}

	std::string capture_stderr(std::string_view src) {
		const std::string path = scratch.file("options_stderr.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } 2> ";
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

TEST_F(OptionsTest, EveryTableRowIsReachableByItsLetterAndItsName) {
	// The table is the only place an option is declared. If a row were reachable
	// by letter but not by name - which is what two hand-written switch statements
	// drifting apart looks like - `sh -o noglob` and `sh -f` would disagree.
	for (const auto& row : shell_state::option_table()) {
		shell_state::options o;
		if (row.letter != '\0') {
			ASSERT_TRUE(shell_state::apply_option_letter(o, row.letter, true))
				<< "letter " << row.letter;
			EXPECT_TRUE(o.*row.field) << "letter " << row.letter;
			ASSERT_TRUE(shell_state::apply_option_letter(o, row.letter, false));
			EXPECT_FALSE(o.*row.field);
		}
		if (!row.name.empty()) {
			ASSERT_TRUE(shell_state::apply_option_name(o, row.name, true)) << row.name;
			EXPECT_TRUE(o.*row.field) << row.name;
			ASSERT_TRUE(shell_state::apply_option_name(o, row.name, false));
			EXPECT_FALSE(o.*row.field);
		}
	}
}

TEST_F(OptionsTest, AnOptionPOSIXDoesNotNameIsRejected) {
	shell_state::options o;
	EXPECT_FALSE(shell_state::apply_option_letter(o, 'Z', true));
	EXPECT_FALSE(shell_state::apply_option_letter(o, 'o', true))
		<< "`-o` introduces a name; it is not an option of its own";
	EXPECT_FALSE(shell_state::apply_option_name(o, "bogus", true));
	EXPECT_FALSE(shell_state::apply_option_name(o, "", true));
}

TEST_F(OptionsTest, DollarDashReportsTheLettersThatAreOn) {
	EXPECT_EQ(state.option_flags(), "");
	state.mutable_opts().exit_on_error = true;
	state.mutable_opts().error_on_unset = true;
	state.mutable_opts().trace = true;
	EXPECT_EQ(state.option_flags(), "eux") << "table order, so it is stable per call";
	// `$-` was not a parameter at all: the lexer produced it and the expander had
	// no case for it, so it expanded to nothing and every `$-` case in option-p.tst
	// and set-p.tst failed on a shell that had recorded the options correctly.
	state.install_emulation({emulation::sh, true});
	EXPECT_EQ(capture("set -aef; echo \"[$-]\""), "[aef]\n");
}

TEST_F(OptionsTest, InteractiveIsReportedInDollarDashThoughSetCannotToggleIt) {
	// POSIX lists `i` among the flags `$-` reports and dash prints it, but `set`
	// has no `-i`: interactive is decided at invocation.
	//
	// The guard is not tidiness: set_interactive also installs the interactive
	// SIGNAL defaults (#52), so without it this test leaves the test binary itself
	// ignoring SIGTERM and changes what a later signal_state believes it inherited.
	const lesh::testing::interactive_disposition_guard dispositions;
	state.set_interactive(true);
	EXPECT_EQ(state.option_flags(), "i");
	shell_state::options o;
	EXPECT_FALSE(shell_state::apply_option_letter(o, 'i', true));
}

TEST_F(OptionsTest, SetMinusOListsEveryNamedOptionWithItsSetting) {
	const std::string listing = capture("set -e; set -o");
	EXPECT_NE(listing.find("Current option settings\n"), std::string::npos);
	EXPECT_NE(listing.find("errexit         on\n"), std::string::npos);
	EXPECT_NE(listing.find("noglob          off\n"), std::string::npos);
	EXPECT_EQ(listing.find("hashondef"), std::string::npos)
		<< "POSIX gives -h no `-o` spelling, so `set -o` has no name to print";
}

TEST_F(OptionsTest, LeshniciIsListedAndTogglesLikeTheOthers) {
	// LESH'S OWN OPTION (#165), and the reason it is in this file rather than only
	// in the leshnici suite: what it gates lives above the runtime, but the option
	// itself is a row of `shell_state::option_table()` like any other, and the
	// three readers of that table - `set -o`, `set +o` and `$-` - must all have
	// found it. A name that reached `apply_option_name` but not the listing would
	// break set-p.tst's round trip, which reads the listing back as commands.
	const std::string listing = capture("set -o leshnici; set -o");
	EXPECT_NE(listing.find("leshnici        on\n"), std::string::npos) << listing;
	EXPECT_TRUE(state.opts().leshnici);
	EXPECT_EQ(run("set +o leshnici"), 0);
	EXPECT_FALSE(state.opts().leshnici);
	EXPECT_NE(capture("set +o").find("set +o leshnici\n"), std::string::npos);
	// POSIX gives it no letter and neither does lesh, so `$-` must not grow one.
	EXPECT_EQ(capture("set -o leshnici; echo $-").find('l'), std::string::npos);
}

// #262: the editing-mode pair. bash's and zsh's rule: each selects ONE keymap,
// so turning one on turns the other off; turning one off leaves the other as it
// was. Through every writer of the table, because the exclusion lives in the
// one place they all share.
TEST_F(OptionsTest, ViAndEmacsExcludeEachOther) {
	EXPECT_FALSE(state.opts().vi);
	EXPECT_FALSE(state.opts().emacs) << "a script starts with neither, as zsh -f and bash -c do";
	EXPECT_EQ(run("set -o emacs; set -o vi"), 0);
	EXPECT_TRUE(state.opts().vi);
	EXPECT_FALSE(state.opts().emacs);
	EXPECT_EQ(run("set -o emacs"), 0);
	EXPECT_TRUE(state.opts().emacs);
	EXPECT_FALSE(state.opts().vi);
	EXPECT_EQ(run("set +o vi"), 0);
	EXPECT_TRUE(state.opts().emacs) << "turning the other one off changes nothing";
	EXPECT_EQ(run("set +o emacs"), 0);
	EXPECT_FALSE(state.opts().emacs);
	EXPECT_FALSE(state.opts().vi);

	// The Lua door's writer (`set_option`) and the command line's
	// (`apply_option_name`) are the same rows.
	EXPECT_TRUE(state.set_option("vi", true, {}));
	EXPECT_TRUE(state.set_option("emacs", true, {}));
	EXPECT_FALSE(state.opts().vi);
	shell_state::options o;
	EXPECT_TRUE(shell_state::apply_option_name(o, "emacs", true));
	EXPECT_TRUE(shell_state::apply_option_name(o, "vi", true));
	EXPECT_FALSE(o.emacs);
}

TEST_F(OptionsTest, TheRestorableListingPutsTheEditingModeBack) {
	const std::string saved = capture("set -o vi; set +o");
	EXPECT_NE(saved.find("set +o emacs\n"), std::string::npos) << saved;
	EXPECT_NE(saved.find("set -o vi\n"), std::string::npos) << saved;
	EXPECT_EQ(run("set -o emacs"), 0);
	EXPECT_EQ(run(saved), 0);
	EXPECT_TRUE(state.opts().vi);
	EXPECT_FALSE(state.opts().emacs);
}

// #262: lesh's own editor switches. On by default everywhere, so `set -o` in a
// script says what an interactive shell would do, and they toggle like any row.
TEST_F(OptionsTest, AutosuggestAndHighlightAreListedOnAndToggle) {
	const std::string listing = capture("set -o");
	EXPECT_NE(listing.find("autosuggest     on\n"), std::string::npos) << listing;
	EXPECT_NE(listing.find("highlight       on\n"), std::string::npos) << listing;
	EXPECT_EQ(run("set +o autosuggest +o highlight"), 0);
	EXPECT_FALSE(state.opts().autosuggest);
	EXPECT_FALSE(state.opts().highlight);
	const std::string saved = capture("set +o");
	EXPECT_NE(saved.find("set +o autosuggest\n"), std::string::npos) << saved;
	EXPECT_NE(saved.find("set +o highlight\n"), std::string::npos) << saved;
	EXPECT_EQ(run("set -o autosuggest"), 0);
	EXPECT_TRUE(state.opts().autosuggest);
}

// #262: SAVEHIST and HISTSIZE take counts, and anything else is refused the
// way a readonly write is - status 2, the variable named, the old value kept -
// where zsh would coerce it silently. SAVEHIST is decoded into a field the
// session reads; every write or unset of it or LESH_HISTDIR moves a generation.
TEST_F(OptionsTest, TheHistoryCountsRefuseAnythingButACount) {
	EXPECT_FALSE(state.save_history_set()) << "nothing is preset";
	EXPECT_EQ(run("SAVEHIST=1000 HISTSIZE=10"), 0);
	EXPECT_TRUE(state.save_history_set());
	EXPECT_EQ(state.save_history(), 1000u);

	for (const char* bad : {"SAVEHIST=abc", "SAVEHIST=-3", "SAVEHIST=", "SAVEHIST=+4",
	                        "SAVEHIST=99999999999999999999999", "HISTSIZE=x",
	                        "export SAVEHIST=1x"}) {
		const std::string err = capture_stderr(bad);
		EXPECT_NE(err.find("is not a non-negative integer"), std::string::npos) << bad << ": " << err;
	}
	EXPECT_NE(capture_stderr("SAVEHIST=abc").find("SAVEHIST: 'abc' is not a non-negative integer"),
	          std::string::npos);
	EXPECT_EQ(var("SAVEHIST"), "1000");
	EXPECT_EQ(var("HISTSIZE"), "10");
	EXPECT_EQ(state.save_history(), 1000u);

	const std::uint64_t before = state.history_settings_generation();
	EXPECT_EQ(run("unset SAVEHIST"), 0);
	EXPECT_FALSE(state.save_history_set());
	EXPECT_GT(state.history_settings_generation(), before);
	const std::uint64_t unset = state.history_settings_generation();
	EXPECT_EQ(run("LESH_HISTDIR=/tmp/h"), 0);
	EXPECT_GT(state.history_settings_generation(), unset);
	const std::uint64_t moved = state.history_settings_generation();
	EXPECT_EQ(run("HISTSIZE=4 x=1"), 0);
	EXPECT_EQ(state.history_settings_generation(), moved) << "HISTSIZE is ignored";
	EXPECT_EQ(run("SAVEHIST=0"), 0);
	EXPECT_TRUE(state.save_history_set());
	EXPECT_EQ(state.save_history(), 0u);
}

TEST_F(OptionsTest, SetPlusOPrintsCommandsThatRestoreTheSettings) {
	// POSIX requires the `+o` form to be RE-INPUTTABLE, and set-p.tst's round trip
	// is the only test of it: save with `set +o`, change everything, read it back,
	// and the listing must match again.
	const std::string saved = capture("set -aeu; set +o");
	EXPECT_NE(saved.find("set -o allexport\n"), std::string::npos);
	EXPECT_NE(saved.find("set +o noglob\n"), std::string::npos);

	EXPECT_EQ(run("set +aeu -f"), 0);
	EXPECT_EQ(run(saved), 0);
	EXPECT_TRUE(state.opts().all_export);
	EXPECT_TRUE(state.opts().exit_on_error);
	EXPECT_TRUE(state.opts().error_on_unset);
	EXPECT_FALSE(state.opts().no_glob) << "the saved listing must turn -f back off";
}

// #273 B-13: bare `set` printed nothing. POSIX: every variable, sorted, in a
// form that can be re-input. The quoting is bash's and zsh's - bare where no
// character needs it, single quotes otherwise; dash quotes every value.
TEST_F(OptionsTest, BareSetListsTheVariablesReinputtably) {
	const std::string listed =
		capture("unset x y z e; x=1; y='a b'; z=\"it's\"; e=; set");
	EXPECT_NE(listed.find("\nx=1\n"), std::string::npos) << listed;
	EXPECT_NE(listed.find("\ny='a b'\n"), std::string::npos) << listed;
	EXPECT_NE(listed.find("\nz='it'\\''s'\n"), std::string::npos) << listed;
	EXPECT_NE(listed.find("\ne=''\n"), std::string::npos) << listed;
	EXPECT_LT(listed.find("\ne=''\n"), listed.find("\nx=1\n")) << "sorted by name";
	// The round trip is what "re-input" means.
	EXPECT_EQ(capture("x=1; y='a b'; z=\"it's\"; s=$(set); unset x y z; eval \"$s\"; "
	                  "printf '[%s]' \"$x\" \"$y\" \"$z\""),
	          "[1][a b][it's]");
}

TEST_F(OptionsTest, ALoneHyphenEndsTheOptionsAndTurnsOffXtraceAndVerbose) {
	// bash and dash: `-` is not an operand. It ends the options and clears -x
	// and -v, and the words after it are the positional parameters.
	EXPECT_EQ(capture("set - a b; echo \"$# $1\""), "2 a\n");
	EXPECT_EQ(capture("set -xv; set - a 2>/dev/null; echo \"$-\" $#"), " 1\n");
	EXPECT_EQ(capture("set -- p q; set -; echo $#"), "2\n") << "alone, it keeps them";
}

TEST_F(OptionsTest, EveryLetterInTheOptionTableIsARowOfSetsSpec) {
	// THE GUARD ON THE ONE THING kSet DUPLICATES. `set`'s rows name the option
	// fields directly, so the letters live in builtins.cpp while the `-o` names and
	// the `$-` order live in shell_state::option_table(). A letter added to the
	// table and forgotten in the spec would be `Illegal option`, and one added to
	// the spec and forgotten in the table would have no name and no `$-` - which is
	// exactly the drift the registry static_assert (#35) exists to catch one layer
	// up. option_table() is not a constant expression, so this is a test rather
	// than a static_assert; it is otherwise the same guard.
	for (const auto& row : shell_state::option_table()) {
		if (row.letter == '\0')
			continue;  // pipefail, vi, nolog, ignoreeof: an `-o` name and no letter
		if (row.letter == 'n')
			continue;  // noexec would stop this shell running the rest of the loop;
			           // NoExecReadsWithoutRunning is where that letter is asserted
		const std::string on = std::string{"set -"} + row.letter;
		const std::string off = std::string{"set +"} + row.letter;
		EXPECT_EQ(run(on + " 2>/dev/null"), 0) << "set -" << row.letter << " is a row";
		EXPECT_TRUE(state.opts().*row.field) << "and -" << row.letter << " turns it on";
		EXPECT_EQ(run(off + " 2>/dev/null"), 0) << "set +" << row.letter << " is a row";
		EXPECT_FALSE(state.opts().*row.field) << "and +" << row.letter << " turns it off";
	}
}

TEST_F(OptionsTest, EverySubOptionIsAppliedAsItArrivesRatherThanOnlyTheLast) {
	// `-o NAME` binds a string_view, and a string_view holds ONE name. `set` is
	// therefore driven one option word at a time (next_option_word), so each
	// occurrence is applied with its own sigil as it arrives. dash applies both of
	// these too; taking only the last would silently drop allexport.
	EXPECT_EQ(run("set -o allexport -o noglob"), 0);
	EXPECT_TRUE(state.opts().all_export) << "the FIRST -o is not lost to the second";
	EXPECT_TRUE(state.opts().no_glob);

	// The sigil is per occurrence, not per command.
	EXPECT_EQ(run("set -o errexit +o allexport -o nounset"), 0);
	EXPECT_TRUE(state.opts().exit_on_error);
	EXPECT_FALSE(state.opts().all_export) << "+o clears where -o in the same word sets";
	EXPECT_TRUE(state.opts().error_on_unset);
}

TEST_F(OptionsTest, TheSubOptionTakesItsNameAttachedAsWellAsSeparate) {
	// DELIBERATE DIVERGENCE, recorded per ADR-0001. `set -oerrexit` used to LIST the
	// options and discard the attached name entirely - dash and bash do the same,
	// zsh sets errexit. Routing the scan through the table takes XBD 12.2
	// Guideline 7 with it, which gives a row no say in which of the two spellings it
	// accepts, so the attached form now means what it says. A silent discard is the
	// stub-that-succeeds shape this project keeps paying for; no corpus case covers
	// either answer.
	EXPECT_EQ(run("set -oerrexit"), 0);
	EXPECT_TRUE(state.opts().exit_on_error);
	EXPECT_EQ(run("set +oerrexit"), 0);
	EXPECT_FALSE(state.opts().exit_on_error);

	// A BARE `-o` still lists, which is what set-p.tst's round trip needs. The
	// parser reports a missing argument only when argv really holds no next word,
	// so the two cases stay apart.
	EXPECT_NE(capture("set +o").find("set +o errexit\n"), std::string::npos);
}

TEST_F(OptionsTest, AnUnknownOptionIsAnErrorThatExitsANonInteractiveShell) {
	// The return value of apply_option_letter was discarded with a `(void)`, so
	// `set -Z` succeeded silently. `set` is a special builtin, so dash reports
	// `Illegal option -Z`, exits 2, and never reaches the next command.
	EXPECT_EQ(run("set -Z; exit 42"), 2);
	EXPECT_EQ(run("set -o bogus; exit 42"), 2);
	EXPECT_EQ(run("set +o bogus; exit 42"), 2);
	EXPECT_EQ(run("set -e; exit 42"), 42) << "a known option still works";
}

TEST_F(OptionsTest, NoExecReadsWithoutRunning) {
	EXPECT_EQ(run("set -n; exit 42"), 0)
		<< "`exit 42` must not run, so the status is the shell's own zero";
	const std::string path = scratch.file("noexec_marker.txt");
	std::remove(path.c_str());
	state.mutable_opts() = {};
	EXPECT_EQ(run("set -n; > " + path), 0);
	std::ifstream created{path};
	EXPECT_FALSE(created.good()) << "a redirection ran under -n";
	std::remove(path.c_str());
}

TEST_F(OptionsTest, NoClobberRefusesToTruncateAnExistingFile) {
	const std::string path = scratch.file("noclobber.txt");
	std::remove(path.c_str());
	EXPECT_EQ(run("set -C; echo first > " + path), 0)
		<< "-C still creates a file that does not exist";
	EXPECT_EQ(run("echo second > " + path), 2)
		<< "the second `>` must fail rather than truncate";
	EXPECT_EQ(run("echo third >| " + path), 0)
		<< "`>|` is the override, which is why the operator exists";
	std::ifstream in{path};
	std::string line;
	std::getline(in, line);
	EXPECT_EQ(line, "third");
	std::remove(path.c_str());
	// An existing file that is NOT REGULAR is fair game: redir-p.tst checks
	// `echo bar >/dev/null` under -C, and O_EXCL alone would refuse it.
	EXPECT_EQ(run("echo bar > /dev/null"), 0);
}

TEST_F(OptionsTest, AllExportMarksAssignedVariablesForExport) {
	EXPECT_EQ(run("plain=1"), 0);
	EXPECT_FALSE(state.is_exported("plain"));
	EXPECT_EQ(run("set -a; exported=1"), 0);
	EXPECT_TRUE(state.is_exported("exported"));
	// A `for` variable and `${x=default}` are assignments too, which is why -a is
	// applied in shell_state::set rather than at each assignment site.
	EXPECT_EQ(run("for loop in 1; do :; done"), 0);
	EXPECT_TRUE(state.is_exported("loop"));
	EXPECT_EQ(run("echo ${defaulted=x} > /dev/null"), 0);
	EXPECT_TRUE(state.is_exported("defaulted"));
}

TEST_F(OptionsTest, NounsetMakesAnUnsetParameterFatal) {
	// The flag was recorded and read by nothing: `sh -u -c 'echo ${x}'` printed a
	// blank line and reported success.
	EXPECT_EQ(run("set -u; echo ${x}; exit 42"), 2);
	EXPECT_EQ(run("set -u; echo \"${#x}\"; exit 42"), 2);
	EXPECT_EQ(run("set -u; echo \"${x#y}\"; exit 42"), 2);
	// POSIX applies -u inside arithmetic too. dash does not, and fails
	// option-p.tst's 'nounset on: unset variable $((foo))' for it.
	EXPECT_EQ(run("set -u; echo \"$((x))\"; exit 42"), 2);
}

TEST_F(OptionsTest, NounsetLeavesTheDefaultingExpansionsAlone) {
	// `${x-d}`, `${x+d}` and `${x=d}` are the forms whose whole purpose is an
	// unset parameter, so -u must not fire on them.
	EXPECT_EQ(run("set -u; echo ${x-d} ${x+d} ${x=d} > /dev/null; exit 42"), 42);
	EXPECT_EQ(run("set -u; echo \"$@\" $# > /dev/null; exit 42"), 42)
		<< "$@ with no positional parameters is not an unset parameter";
}

TEST_F(OptionsTest, TheQuestionMarkExpansionIsFatalWhateverNounsetSays) {
	// `${x?}` is the caller asking for the shell to stop. The message was printed
	// and the command ran anyway, so `echo "${x?}"` printed a blank line and
	// reported success.
	EXPECT_EQ(run("echo \"${x?}\"; exit 42"), 2);
	EXPECT_EQ(run("empty=; echo \"${empty:?}\"; exit 42"), 2);
	EXPECT_EQ(run("empty=; echo \"${empty?}\" > /dev/null; exit 42"), 42)
		<< "without the colon an empty value is set";
}

TEST_F(OptionsTest, PipefailReportsTheRightmostFailingStage) {
	// POSIX Issue 8 added `pipefail`. Without it a pipeline's status is its LAST
	// command's, which is why `exit 1 | exit 0` succeeds. dash has no pipefail and
	// fails both of pipeline-p.tst's cases for it.
	EXPECT_EQ(run("exit 1 | exit 2 | exit 0"), 0);
	EXPECT_EQ(run("set -o pipefail; exit 1 | exit 2 | exit 0"), 2);
	state.mutable_opts() = {};
	SetUp();  // and the sh preset again: lastpipe (#399) would make `exit 0` the shell
	EXPECT_EQ(run("set -o pipefail; exit 3 | exit 0 | exit 0"), 3);
	state.mutable_opts() = {};
	SetUp();  // and the sh preset again: lastpipe (#399) would make `exit 0` the shell
	EXPECT_EQ(run("set -o pipefail; exit 0 | exit 0 | exit 0"), 0);
}

TEST_F(OptionsTest, APipelineThatEnablesPipefailDoesNotAffectItself) {
	// Every stage forks, so `false | set -o pipefail` leaves the shell's own option
	// off - and the pipeline's status is read with the option as it stood, which is
	// pipeline-p.tst's case of the same name. dash fails it by rejecting the name.
	EXPECT_EQ(run("false | set -o pipefail"), 0);
	EXPECT_FALSE(state.opts().pipefail) << "the option escaped the pipeline stage";
}

TEST_F(OptionsTest, XtraceWritesTheExpandedCommandToStandardError) {
	EXPECT_EQ(capture_stderr("PS4='+ '; set -x; foo=bar; echo $foo > /dev/null"),
	          "+ foo=bar\n+ echo bar\n")
		<< "the trace shows what runs, not the source text";
}

TEST_F(OptionsTest, XtraceExpandsPS4OnEveryLine) {
	// option-p.tst's `$PS4` case sets PS4 to `${foo#X} `, so the prompt is
	// expanded rather than printed literally.
	EXPECT_EQ(capture_stderr("foo=XY; PS4='${foo#X} '; set -x; echo t > /dev/null"),
	          "Y echo t\n");
}
