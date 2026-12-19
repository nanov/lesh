#include "runtime/executor.h"
#include "runtime/invocation.h"
#include "runtime/shell_state.h"
#include "runtime/zsh_options.h"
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

TEST(EmulationTable, ANameIsReadAsZshReadsIt) {
	EXPECT_EQ(zsh_opt::emulation_named("sh"), emulation::sh);
	EXPECT_EQ(zsh_opt::emulation_named("bash"), emulation::sh);
	EXPECT_EQ(zsh_opt::emulation_named("rksh"), emulation::ksh);
	EXPECT_EQ(zsh_opt::emulation_named("csh"), emulation::csh);
	EXPECT_EQ(zsh_opt::emulation_named("lesh"), emulation::zsh);
	EXPECT_EQ(zsh_opt::emulation_named(""), emulation::zsh);
	EXPECT_EQ(zsh_opt::emulation_named("r"), emulation::zsh);
}

// --- the state ------------------------------------------------------------------

TEST(ShellStateEmulation, InstallingAnEmulationWritesEveryRowItCovers) {
	shell_state state;
	state.mutable_opts().zsh = true;
	state.mutable_opts().exit_on_error = true;
	state.install_emulation({emulation::sh, false});
	EXPECT_TRUE(on(state, "shwordsplit"));
	EXPECT_TRUE(on(state, "banghist"));  // not OPT_EMULATE: only -R resets it
	EXPECT_FALSE(state.opts().exit_on_error);  // lesh's own errexit, reached by name
	EXPECT_FALSE(state.opts().zsh);
	EXPECT_EQ(state.current_emulation().shell, emulation::sh);
	state.install_emulation({emulation::sh, true});
	EXPECT_FALSE(on(state, "banghist"));
	state.install_emulation({emulation::csh, false});
	EXPECT_TRUE(state.opts().zsh);
	EXPECT_TRUE(on(state, "cshnullglob"));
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
	lesh::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	void SetUp() override { state.mutable_opts().zsh = true; }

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
	EXPECT_EQ(capture("emulate; emulate sh; emulate; emulate -R ksh; emulate; emulate bash; emulate"),
	          "zsh\nsh\nksh\nsh\n");
}

TEST_F(Emulate, ItSwitchesLeshsZshReadings) {
	EXPECT_EQ(capture("s=abc; echo $s[1]; emulate sh; echo $s[1]; emulate zsh; echo $s[1]"),
	          "a\nabc[1]\na\n");
}

TEST_F(Emulate, DashLIsLocalToTheFunction) {
	EXPECT_EQ(run("f() { emulate -L sh; }; f"), 0);
	EXPECT_EQ(state.current_emulation().shell, emulation::zsh);
	EXPECT_TRUE(state.opts().zsh);
	EXPECT_FALSE(on(state, "shwordsplit"));
	EXPECT_FALSE(on(state, "localoptions"));
	EXPECT_EQ(run("g() { emulate sh; }; g"), 0);
	EXPECT_EQ(state.current_emulation().shell, emulation::sh);
	EXPECT_TRUE(on(state, "shwordsplit"));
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
	EXPECT_EQ(state.current_emulation().shell, emulation::zsh);
	EXPECT_EQ(capture("emulate zsh -o nosuch", "2"), "lesh:emulate:1: no such option: nosuch\n");
}

TEST_F(Emulate, DashLListsWithoutChangingAnything) {
	const std::string listed = capture("emulate -lL sh");
	EXPECT_NE(listed.find("\nshwordsplit\n"), std::string::npos);
	EXPECT_NE(listed.find("\nlocaloptions\n"), std::string::npos);
	EXPECT_EQ(listed.find("banghist"), std::string::npos);
	EXPECT_EQ(state.current_emulation().shell, emulation::zsh);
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
	EXPECT_EQ(*inv.emulate, emulation::sh);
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
