#include "runtime/executor.h"
#include "runtime/invocation.h"
#include "runtime/shell_state.h"
#include "runtime/zsh_options.h"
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

// `emulate`, sticky emulation, LOCAL_OPTIONS and LOCAL_TRAPS (#286). What zsh
// prints for each is pinned against `zsh -f` in
// tests/spec_zsh_native/emulate.spec; these pin the state underneath.

namespace {

size_t row_of(std::string_view name) {
	const int row = zsh_opt::row(name);
	EXPECT_GE(row, 0) << name;
	return static_cast<size_t>(row);
}

bool on(const shell_state& state, std::string_view name) {
	return state.zsh_option_on(row_of(name));
}

} // namespace

// --- the table ------------------------------------------------------------------

TEST(EmulationTable, TheMasksAreZshs) {
	// Spot checks against `zsh -f -c 'emulate -lR X'`.
	EXPECT_TRUE(zsh_opt::kTable[row_of("shwordsplit")].on_in(emulation::sh));
	EXPECT_TRUE(zsh_opt::kTable[row_of("shwordsplit")].on_in(emulation::ksh));
	EXPECT_FALSE(zsh_opt::kTable[row_of("shwordsplit")].on_in(emulation::zsh));
	EXPECT_TRUE(zsh_opt::kTable[row_of("banghist")].on_in(emulation::csh));
	EXPECT_FALSE(zsh_opt::kTable[row_of("banghist")].emulated(false));
	EXPECT_TRUE(zsh_opt::kTable[row_of("banghist")].emulated(true));
	EXPECT_FALSE(zsh_opt::kTable[row_of("interactive")].emulated(true));
	EXPECT_TRUE(zsh_opt::kTable[row_of("localoptions")].on_in(emulation::ksh));
}

// The two lesh columns (#329): lesh is zsh on every row, bash is sh but for
// a few rows (#347 added ignoreclosebraces, #469 the last three), and lesh's own rows carry all six columns.
TEST(EmulationTable, TheLeshColumnsAreDerived) {
	for (size_t row = 0; row < zsh_opt::kRowCount; ++row) {
		const zsh_option& o = zsh_opt::at(row);
		EXPECT_EQ(o.on_in(emulation::lesh), o.on_in(emulation::zsh)) << o.name;
		if (row < zsh_opt::kTable.size() && o.name != "banghist" && o.name != "bashrematch" &&
		    o.name != "ignorebraces" && o.name != "ignoreclosebraces" && o.name != "aliases" &&
		    o.name != "appendhistory" && o.name != "posixbuiltins")
			EXPECT_EQ(o.on_in(emulation::bash), o.on_in(emulation::sh)) << o.name;
	}
	EXPECT_TRUE(zsh_opt::kTable[row_of("bashrematch")].on_in(emulation::bash));
	EXPECT_TRUE(zsh_opt::kTable[row_of("banghist")].on_in(emulation::bash));
	EXPECT_TRUE(zsh_opt::kTable[row_of("ignorebraces")].on_in(emulation::sh));
	EXPECT_FALSE(zsh_opt::kTable[row_of("ignorebraces")].on_in(emulation::bash));
	// bash reads a sole `}` as a word, so its column turns the other half on (#347).
	EXPECT_TRUE(zsh_opt::kTable[row_of("ignoreclosebraces")].on_in(emulation::bash));
	EXPECT_FALSE(zsh_opt::kTable[row_of("ignoreclosebraces")].on_in(emulation::lesh));
	EXPECT_EQ(zsh_opt::kRowCount, zsh_opt::kTable.size() + 9);
	EXPECT_GE(zsh_opt::row("errorabort"), static_cast<int>(zsh_opt::kTable.size()));
}

TEST(EmulationTable, EachPresetSetsTheOptionsLeshReads) {
	using zsh_opt::opt;
	const auto in = [](emulation e, opt o) {
		return zsh_opt::option_flags{zsh_opt::preset_flags(e)}.on(o);
	};
	EXPECT_EQ(zsh_opt::preset_flags(emulation::lesh), zsh_opt::preset_flags(emulation::zsh));
	for (const opt o : {opt::shwordsplit, opt::globsubst, opt::ksharrays, opt::posixidentifiers,
	                    opt::posixbuiltins, opt::ignorebraces, opt::newerthanmissing}) {
		EXPECT_TRUE(in(emulation::sh, o));
		EXPECT_FALSE(in(emulation::lesh, o));
	}
	for (const opt o : {opt::errorabort, opt::zshdiagnostics, opt::lastpipe}) {
		EXPECT_TRUE(in(emulation::lesh, o));
		EXPECT_FALSE(in(emulation::sh, o));
	}
	for (const opt o : {opt::bashrematch, opt::rematchquoteliteral, opt::rematcherrorstatus,
	                    opt::errorabort, opt::newerthanmissing, opt::shwordsplit, opt::basharrays}) {
		EXPECT_TRUE(in(emulation::bash, o));
	}
	EXPECT_FALSE(in(emulation::lesh, opt::basharrays));
	EXPECT_TRUE(in(emulation::lesh, opt::zshexpansion));
	for (const emulation e : {emulation::sh, emulation::ksh, emulation::bash})
		EXPECT_FALSE(in(e, opt::zshexpansion));
	EXPECT_FALSE(in(emulation::sh, opt::basharrays));
	EXPECT_FALSE(in(emulation::bash, opt::ignorebraces));
	EXPECT_FALSE(in(emulation::bash, opt::zshdiagnostics));
	EXPECT_TRUE(in(emulation::lesh, opt::casematch));
}

TEST(EmulationTable, ANameIsReadAsD3Says) {
	EXPECT_EQ(zsh_opt::emulation_named("sh"), emulation::sh);
	EXPECT_EQ(zsh_opt::emulation_named("dash"), emulation::sh);
	EXPECT_EQ(zsh_opt::emulation_named("bash"), emulation::bash);
	EXPECT_EQ(zsh_opt::emulation_named("rbash"), emulation::bash);
	EXPECT_EQ(zsh_opt::emulation_named("bash5"), emulation::bash);
	EXPECT_EQ(zsh_opt::emulation_named("rksh"), emulation::ksh);
	EXPECT_EQ(zsh_opt::emulation_named("csh"), emulation::csh);
	EXPECT_EQ(zsh_opt::emulation_named("zsh"), emulation::zsh);
	EXPECT_EQ(zsh_opt::emulation_named("zsh-5.9"), emulation::zsh);
	EXPECT_EQ(zsh_opt::emulation_named("lesh"), emulation::lesh);
	EXPECT_EQ(zsh_opt::emulation_named("whatever"), emulation::lesh);
	EXPECT_EQ(zsh_opt::emulation_named(""), emulation::lesh);
	EXPECT_EQ(zsh_opt::emulation_named("r"), emulation::lesh);
}

// --- the state ------------------------------------------------------------------

// D11: what a plain `lesh script` gets is what `emulate -R lesh` installs.
TEST(ShellStateEmulation, ANewStateIsTheLeshPreset) {
	const shell_state fresh;
	shell_state installed;
	installed.install_emulation({emulation::lesh, true});
	EXPECT_EQ(fresh.current_emulation().shell, emulation::lesh);
	EXPECT_EQ(fresh.opts().flags, installed.opts().flags);
	for (size_t row = 0; row < zsh_opt::kRowCount; ++row)
		EXPECT_EQ(fresh.zsh_option_on(row), installed.zsh_option_on(row)) << zsh_opt::at(row).name;
}

TEST(ShellStateEmulation, InstallingAnEmulationWritesEveryRowItCovers) {
	shell_state state;
	state.mutable_opts().exit_on_error = true;
	state.install_emulation({emulation::sh, false});
	EXPECT_TRUE(on(state, "shwordsplit"));
	EXPECT_TRUE(state.opts().on(zsh_opt::opt::shwordsplit));  // homed in the word
	EXPECT_FALSE(state.opts().on(zsh_opt::opt::errorabort));  // a lesh row, OPT_EMULATE
	EXPECT_TRUE(on(state, "banghist"));  // not OPT_EMULATE: only -R resets it
	EXPECT_FALSE(state.opts().exit_on_error);  // lesh's own errexit, reached by name
	EXPECT_EQ(state.current_emulation().shell, emulation::sh);
	state.install_emulation({emulation::sh, true});
	EXPECT_FALSE(on(state, "banghist"));
	state.install_emulation({emulation::csh, false});
	EXPECT_FALSE(state.opts().on(zsh_opt::opt::shwordsplit));
	EXPECT_TRUE(on(state, "cshnullglob"));
	state.install_emulation({emulation::csh, true});
	EXPECT_TRUE(state.opts().error_on_unset);  // csh's `nounset`
}

TEST(ShellStateEmulation, AFlagRowIsReadAndWrittenThroughTheWord) {
	shell_state state;
	const size_t row = row_of("globsubst");
	EXPECT_FALSE(state.zsh_option_on(row));
	state.set_zsh_option(row, true);
	EXPECT_TRUE(state.opts().on(zsh_opt::opt::globsubst));
	EXPECT_TRUE(state.zsh_option_on(row));
	EXPECT_FALSE(state.recorded_option_flipped(row));
}

TEST(ShellStateEmulation, LocalOptionsPutsBackWhatTheCallWasEnteredWith) {
	shell_state state;
	const size_t cbases = row_of("cbases");
	state.enter_function_scope();
	state.set_zsh_option(cbases, true);
	state.set_zsh_option(row_of("localoptions"), true);
	state.leave_function_scope();
	EXPECT_FALSE(on(state, "cbases"));
	EXPECT_FALSE(on(state, "localoptions"));

	// Without it the change outlives the call.
	state.enter_function_scope();
	state.set_zsh_option(cbases, true);
	state.leave_function_scope();
	EXPECT_TRUE(on(state, "cbases"));
}

TEST(ShellStateEmulation, OneSnapshotIsTheEntryStateOfEveryCallItCovers) {
	shell_state state;
	state.enter_function_scope();   // f
	state.enter_function_scope();   // g, called by f
	state.mutable_opts().no_glob = true;  // g's write saves for f and g at once
	state.leave_function_scope();   // g keeps it
	EXPECT_TRUE(state.opts().no_glob);
	state.set_zsh_option(row_of("localoptions"), true);
	state.leave_function_scope();   // f puts back what f was entered with
	EXPECT_FALSE(state.opts().no_glob);
}

TEST(ShellStateEmulation, AWriteAtTheTopLevelSavesNothing) {
	shell_state state;
	state.set_zsh_option(row_of("localoptions"), true);
	state.mutable_opts().no_glob = true;
	state.enter_function_scope();
	state.leave_function_scope();
	EXPECT_TRUE(state.opts().no_glob);
}

TEST(ShellStateEmulation, AStickyEmulationIsInternedOnce) {
	shell_state state;
	const uint32_t a = state.intern_sticky({{emulation::sh, false}, {}});
	const uint32_t b = state.intern_sticky({{emulation::sh, false}, {}});
	const uint32_t c = state.intern_sticky({{emulation::sh, true}, {}});
	const uint32_t d = state.intern_sticky({{emulation::sh, false}, {{1, true}}});
	EXPECT_NE(a, 0u);
	EXPECT_EQ(a, b);
	EXPECT_NE(a, c);
	EXPECT_NE(a, d);
	EXPECT_NE(c, d);
}

TEST(ShellStateEmulation, AFunctionDefinitionIsTheSizeItWas) {
	EXPECT_EQ(sizeof(shell_state::function_definition), 3 * sizeof(void*));
}

// --- the builtin ----------------------------------------------------------------

namespace {

class Emulate : public ::testing::Test {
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
		const std::string path = scratch.file("emulate_capture.txt");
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

TEST_F(Emulate, WithNoOperandItNamesTheEmulation) {
	EXPECT_EQ(capture("emulate; emulate sh; emulate; emulate -R ksh; emulate; emulate bash; emulate; "
	                  "emulate zsh; emulate"),
	          "zsh\nsh\nksh\nbash\nzsh\n");
}

// #486: a file tells lesh from zsh by $LESH_VERSION; sh and bash have neither.
TEST_F(Emulate, TheVersionsAreSetInTheZshLikePresetsOnly) {
	EXPECT_EQ(capture("echo $ZSH_VERSION ${+LESH_VERSION}; emulate zsh; echo $ZSH_VERSION ${+LESH_VERSION}; "
	                  "emulate sh; echo x${ZSH_VERSION-}x${LESH_VERSION-}x; emulate bash; "
	                  "echo x${ZSH_VERSION-}x${LESH_VERSION-}x"),
	          "5.9 1\n5.9 1\nxxx\nxxx\n");
}

TEST_F(Emulate, AnInheritedZshVersionIsReplacedAndStaysExported) {
	ASSERT_TRUE(state.set("ZSH_VERSION", "4.3"));
	state.mark_exported("ZSH_VERSION");
	state.start_as_zsh(false);
	EXPECT_EQ(capture("echo $ZSH_VERSION; typeset -p ZSH_VERSION"), "5.9\nexport ZSH_VERSION=5.9\n");
}

TEST_F(Emulate, ItSwitchesLeshsZshReadings) {
	EXPECT_EQ(capture("s=abc; echo $s[1]; emulate sh; echo $s[1]; emulate zsh; echo $s[1]"),
	          "a\nabc[1]\na\n");
	// Under ksharrays not even an Array is subscripted unbraced (D6), and
	// `$a` is its first element (#345).
	EXPECT_EQ(capture("a=(x y); emulate bash; echo $a[2] $#a; emulate lesh; echo $a[2] $#a"),
	          "x[2] 0a\ny 2\n");
}

// `set -o zsh` is `emulate zsh`, `set +o zsh` is `emulate sh` (#329), and
// `set -o` lists no `zsh`.
TEST_F(Emulate, SetDashOZshIsAnAlias) {
	EXPECT_EQ(capture("set +o zsh; emulate; set -o zsh; emulate; set -o | grep -c '^zsh '"),
	          "sh\nzsh\n0\n");
	EXPECT_FALSE(state.opts().on(zsh_opt::opt::shwordsplit));
}

TEST_F(Emulate, IgnoreBracesTurnsBraceExpansionOff) {
	EXPECT_EQ(capture("echo {a,b}; setopt ignorebraces; echo {a,b}; emulate bash; echo {a,b}"),
	          "a b\n{a,b}\na b\n");
}

TEST_F(Emulate, DashLIsLocalToTheFunction) {
	EXPECT_EQ(run("f() { emulate -L sh; }; f"), 0);
	EXPECT_EQ(state.current_emulation().shell, emulation::lesh);
	EXPECT_FALSE(on(state, "shwordsplit"));
	EXPECT_FALSE(on(state, "localoptions"));
	EXPECT_EQ(run("g() { emulate sh; }; g"), 0);
	EXPECT_EQ(state.current_emulation().shell, emulation::sh);
	EXPECT_TRUE(on(state, "shwordsplit"));
}

TEST_F(Emulate, AnySwitchIntoBashSetsBanghistAndBashrematch) {
	const lesh::testing::interactive_disposition_guard signals;
	state.set_interactive(true);  // bash's histexpand is off in a script (#469)
	state.install_emulation({emulation::sh, true});
	EXPECT_FALSE(on(state, "banghist"));
	EXPECT_FALSE(on(state, "bashrematch"));
	state.install_emulation({emulation::bash, false});  // plain, not -R (#346)
	EXPECT_TRUE(on(state, "banghist"));
	EXPECT_TRUE(on(state, "bashrematch"));
	state.install_emulation({emulation::sh, false});  // zsh's rule: left alone
	EXPECT_TRUE(on(state, "banghist"));
	EXPECT_TRUE(on(state, "bashrematch"));
	EXPECT_EQ(capture("emulate -R sh; emulate bash -c '[[ ab =~ (a)b ]]; echo \"${BASH_REMATCH[@]}\"'; "
	                  "[[ -o bashrematch ]]; echo $?"),
	          "ab a\n1\n");
}

TEST_F(Emulate, DashCPutsEverythingBack) {
	EXPECT_EQ(capture("emulate -R sh -o cbases -c 'emulate; set -o noglob'; emulate"), "sh\nzsh\n");
	EXPECT_FALSE(state.opts().no_glob);
	EXPECT_FALSE(on(state, "cbases"));
	EXPECT_TRUE(on(state, "banghist"));
	EXPECT_EQ(state.current_sticky(), 0u);
}

TEST_F(Emulate, AFunctionDefinedUnderDashCIsSticky) {
	EXPECT_EQ(capture("emulate -R sh -c 'f() { emulate; setopt | grep -c nobanghist; }'; f; emulate"),
	          "sh\n0\nzsh\n");
	// Not listed under sh, where off is the default; and back on afterwards.
	EXPECT_TRUE(on(state, "banghist"));
	EXPECT_NE(state.lookup_function("f")->sticky, 0u);
	EXPECT_EQ(run("g() { :; }"), 0);
	EXPECT_EQ(state.lookup_function("g")->sticky, 0u);
}

TEST_F(Emulate, TheSameStickyEmulationIsNotReinstalled) {
	EXPECT_EQ(capture("emulate sh -c 'inner() { setopt cbases; }'; "
	                  "emulate sh -c 'out() { inner; setopt | grep -c cbases; }'; out; "
	                  "setopt | grep -c cbases"),
	          "1\n0\n");
}

TEST_F(Emulate, LocalTrapsPutsBackATrapTheCallSet) {
	const lesh::testing::saved_disposition saved{SIGUSR1};
	EXPECT_EQ(capture("trap 'echo a' USR1; f() { setopt localtraps; trap 'echo b' USR1; "
	                  "trap - USR2; }; f; trap"),
	          "trap -- 'echo a' USR1\n");
	// Under emulate -L too, and only the first change of a signal is saved.
	EXPECT_EQ(capture("g() { emulate -L zsh; trap 'echo c' USR1; trap 'echo d' USR1; }; g; trap"),
	          "trap -- 'echo a' USR1\n");
}

TEST_F(Emulate, ABadFlagChangesNothing) {
	EXPECT_EQ(run("emulate sh -o nosuch -c 'exit 9' 2>/dev/null"), 1);
	EXPECT_EQ(run("emulate sh -x 2>/dev/null"), 1);
	EXPECT_EQ(state.current_emulation().shell, emulation::lesh);
	EXPECT_EQ(capture("emulate zsh -o nosuch", "2"), "lesh:emulate:1: no such option: nosuch\n");
}

TEST_F(Emulate, DashLListsWithoutChangingAnything) {
	const std::string listed = capture("emulate -lL sh");
	EXPECT_NE(listed.find("\nshwordsplit\n"), std::string::npos);
	EXPECT_NE(listed.find("\nlocaloptions\n"), std::string::npos);
	EXPECT_EQ(listed.find("banghist"), std::string::npos);
	EXPECT_EQ(state.current_emulation().shell, emulation::lesh);
	EXPECT_FALSE(on(state, "shwordsplit"));
}

// --- the command line -----------------------------------------------------------

namespace {

invocation parse_words(std::initializer_list<const char*> words) {
	static std::vector<const char*> storage;
	storage.assign(words.begin(), words.end());
	storage.push_back(nullptr);
	return parse_invocation(static_cast<int>(words.size()), const_cast<char**>(storage.data()));
}

} // namespace

TEST(EmulateInvocation, DashDashEmulateNamesTheEmulation) {
	const invocation inv = parse_words({"lesh", "--emulate", "bash", "-c", "emulate"});
	ASSERT_EQ(inv.error, nullptr);
	ASSERT_TRUE(inv.emulate.has_value());
	EXPECT_EQ(*inv.emulate, emulation::bash);
	EXPECT_STREQ(inv.command_string, "emulate");
}

TEST(EmulateInvocation, DashDashEmulateMustComeFirstWithItsArgument) {
	const invocation late = parse_words({"lesh", "-f", "--emulate", "sh"});
	ASSERT_NE(late.error, nullptr);
	EXPECT_STREQ(late.error, "--emulate: must precede other options");
	EXPECT_EQ(late.error_status, 1);
	const invocation bare = parse_words({"lesh", "--emulate"});
	ASSERT_NE(bare.error, nullptr);
	EXPECT_STREQ(bare.error, "--emulate: argument required");
	EXPECT_EQ(bare.error_status, 1);
}

// #329: the command line says which options it WROTE, so main() can apply
// them over the preset instead of overwriting the preset with defaults.
TEST(EmulateInvocation, OnlyTheNamedOptionsAreMarked) {
	const invocation inv = parse_words({"lesh", "-e", "+o", "notify", "-c", ":"});
	ASSERT_EQ(inv.error, nullptr);
	const auto& table = shell_state::option_table();
	for (size_t i = 0; i < table.size(); ++i) {
		const bool named = (inv.options_named >> i & 1U) != 0;
		EXPECT_EQ(named, table[i].name == "errexit" || table[i].name == "notify") << table[i].name;
	}
	EXPECT_TRUE(inv.options.exit_on_error);
	EXPECT_FALSE(inv.options.notify);
}

// #319 item 8: zsh's option names on the command line, as spec_zsh runs lesh.
TEST(EmulateInvocation, DashOTakesZshOptionNames) {
	const invocation inv =
		parse_words({"lesh", "-o", "shwordsplit", "-o", "globsubst", "+o", "nomatch", "-c", ":"});
	ASSERT_EQ(inv.error, nullptr);
	ASSERT_EQ(inv.zsh_options.size(), 3u);
	EXPECT_EQ(inv.zsh_options[0], std::make_pair(static_cast<uint16_t>(row_of("shwordsplit")), true));
	EXPECT_EQ(inv.zsh_options[2], std::make_pair(static_cast<uint16_t>(row_of("nomatch")), false));
	EXPECT_EQ(inv.options_named, 0u);
	EXPECT_NE(parse_words({"lesh", "-o", "nosuchoption"}).error, nullptr);
}

TEST(EmulateInvocation, DashOZshNamesAPreset) {
	const invocation on = parse_words({"lesh", "-o", "zsh", "-c", ":"});
	ASSERT_EQ(on.error, nullptr);
	EXPECT_EQ(on.zsh, std::optional<bool>{true});
	EXPECT_EQ(parse_words({"lesh", "+o", "zsh", "-c", ":"}).zsh, std::optional<bool>{false});
}
