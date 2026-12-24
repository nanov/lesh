// The exported environment, cached in the parent and rebuilt only when an
// export changes (#288).
//
// Two halves. `EnvironmentCache` pins the cache on shell_state alone: every
// write that changes what a child sees moves the generation, and every write
// that does not leaves the block alone. `EnvironmentExec` runs real commands,
// so the prefix overlay, subshells and the redirection that assigns are
// asserted against what a child actually received.

#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "syntax/parser.h"

#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <tuple>

using namespace lesh::runtime;
using namespace lesh::syntax;

namespace {

std::map<std::string, std::string> entries(char** block) {
	std::map<std::string, std::string> out;
	for (char** e = block; *e != nullptr; ++e) {
		const std::string_view entry{*e};
		const size_t eq = entry.find('=');
		out.emplace(std::string(entry.substr(0, eq)), std::string(entry.substr(eq + 1)));
	}
	return out;
}

// Builds the block once, then answers whether `write` made the next build a
// rebuild.
template <typename Write>
bool rebuilds(shell_state& state, Write&& write) {
	(void)state.environment_block();
	const uint64_t before = state.environment_rebuilds();
	write();
	(void)state.environment_block();
	return state.environment_rebuilds() != before;
}

} // namespace

TEST(EnvironmentCache, AnUnchangedEnvironmentIsTheSameBlock) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_ONE", "1"));
	char** first = state.environment_block();
	const uint64_t built = state.environment_rebuilds();
	EXPECT_EQ(state.environment_block(), first);
	EXPECT_EQ(state.environment_rebuilds(), built);
	EXPECT_EQ(entries(first).at("E_ONE"), "1");
}

TEST(EnvironmentCache, AssigningAnExportedNameRebuilds) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_X", "old"));
	EXPECT_TRUE(rebuilds(state, [&] { ASSERT_TRUE(state.set("E_X", "new")); }));
	EXPECT_EQ(entries(state.environment_block()).at("E_X"), "new");
}

TEST(EnvironmentCache, TheSameValueAgainDoesNotRebuild) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_X", "same"));
	EXPECT_FALSE(rebuilds(state, [&] { ASSERT_TRUE(state.set("E_X", "same")); }));
	EXPECT_FALSE(rebuilds(state, [&] { ASSERT_TRUE(state.set_exported("E_X", "same")); }));
}

TEST(EnvironmentCache, AnUnexportedNameNeverRebuilds) {
	shell_state state;
	EXPECT_FALSE(rebuilds(state, [&] { ASSERT_TRUE(state.set("E_LOCAL", "1")); }));
	EXPECT_FALSE(rebuilds(state, [&] { ASSERT_TRUE(state.set("E_LOCAL", "2")); }));
	EXPECT_FALSE(rebuilds(state, [&] { ASSERT_TRUE(state.unset("E_LOCAL")); }));
	EXPECT_EQ(entries(state.environment_block()).count("E_LOCAL"), 0u);
}

TEST(EnvironmentCache, ExportingASetNameRebuilds) {
	shell_state state;
	ASSERT_TRUE(state.set("E_LATER", "v"));
	EXPECT_TRUE(rebuilds(state, [&] { state.mark_exported("E_LATER"); }));
	EXPECT_EQ(entries(state.environment_block()).at("E_LATER"), "v");
	// Exporting it again changes nothing.
	EXPECT_FALSE(rebuilds(state, [&] { state.mark_exported("E_LATER"); }));
}

TEST(EnvironmentCache, AnExportedButUnsetNameIsNotInTheEnvironment) {
	shell_state state;
	state.mark_exported("E_MARKED");
	EXPECT_EQ(entries(state.environment_block()).count("E_MARKED"), 0u);
	// The mark catches the first assignment.
	EXPECT_TRUE(rebuilds(state, [&] { ASSERT_TRUE(state.set("E_MARKED", "now")); }));
	EXPECT_EQ(entries(state.environment_block()).at("E_MARKED"), "now");
}

TEST(EnvironmentCache, UnsettingAnExportedNameRemovesIt) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_GONE", "v"));
	EXPECT_TRUE(rebuilds(state, [&] { ASSERT_TRUE(state.unset("E_GONE")); }));
	EXPECT_EQ(entries(state.environment_block()).count("E_GONE"), 0u);
}

TEST(EnvironmentCache, ReadonlyOnAnExportedNameKeepsItAndItsValue) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_RO", "v"));
	EXPECT_FALSE(rebuilds(state, [&] { state.mark_readonly("E_RO"); }));
	EXPECT_EQ(entries(state.environment_block()).at("E_RO"), "v");
	// `readonly E_RO2=w` on an exported name is an assignment first.
	ASSERT_TRUE(state.set_exported("E_RO2", "v"));
	EXPECT_TRUE(rebuilds(state, [&] {
		ASSERT_TRUE(state.set("E_RO2", "w"));
		state.mark_readonly("E_RO2");
	}));
	EXPECT_EQ(entries(state.environment_block()).at("E_RO2"), "w");
}

TEST(EnvironmentCache, AllexportRebuildsOnACreatingAssignment) {
	shell_state state;
	state.mutable_opts().all_export = true;
	EXPECT_TRUE(rebuilds(state, [&] { ASSERT_TRUE(state.set("E_ALL", "a")); }));
	EXPECT_EQ(entries(state.environment_block()).at("E_ALL"), "a");
	// And on a name that existed unexported before `set -a`.
	state.mutable_opts().all_export = false;
	ASSERT_TRUE(state.set("E_BEFORE", "b"));
	state.mutable_opts().all_export = true;
	EXPECT_TRUE(rebuilds(state, [&] { ASSERT_TRUE(state.set("E_BEFORE", "c")); }));
	EXPECT_EQ(entries(state.environment_block()).at("E_BEFORE"), "c");
}

TEST(EnvironmentCache, AnArrayOverAnExportedScalarLeavesTheEnvironment) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_ARR", "scalar"));
	const std::string_view ab[] = {"a", "b"};
	EXPECT_TRUE(rebuilds(state, [&] { ASSERT_TRUE(state.set_array("E_ARR", ab)); }));
	EXPECT_EQ(entries(state.environment_block()).count("E_ARR"), 0u);
	// Element writes on the Array change nothing a child sees.
	EXPECT_FALSE(rebuilds(state, [&] { ASSERT_TRUE(state.set_element("E_ARR", 1, "z")); }));
	// A scalar over it comes back, still exported.
	EXPECT_TRUE(rebuilds(state, [&] { ASSERT_TRUE(state.set("E_ARR", "back")); }));
	EXPECT_EQ(entries(state.environment_block()).at("E_ARR"), "back");
}

TEST(EnvironmentCache, AnAppendThatMakesAnExportedScalarAnArrayRebuilds) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_APP", "x"));
	const std::string_view more[] = {"y"};
	EXPECT_TRUE(rebuilds(state, [&] { ASSERT_TRUE(state.append_array("E_APP", more)); }));
	EXPECT_EQ(entries(state.environment_block()).count("E_APP"), 0u);
}

TEST(EnvironmentCache, ASavedValuePutBackRebuilds) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_SAVED", "before"));
	auto saved = state.save_value("E_SAVED");
	ASSERT_TRUE(state.set("E_SAVED", "during"));
	EXPECT_EQ(entries(state.environment_block()).at("E_SAVED"), "during");
	EXPECT_TRUE(rebuilds(state, [&] { state.restore_value(std::move(saved)); }));
	EXPECT_EQ(entries(state.environment_block()).at("E_SAVED"), "before");
}

TEST(EnvironmentCache, TheLuaWritersMoveIt) {
	shell_state state;
	lesh_shell* const shell = abi_handle(state);
	const char* names[] = {"E_LUA"};
	const size_t name_lens[] = {5};
	const char* values[] = {"lua"};
	const size_t value_lens[] = {3};
	int32_t status[1] = {};
	EXPECT_TRUE(rebuilds(state, [&] {
		EXPECT_EQ(lesh_env_set(shell, names, name_lens, values, value_lens, 1, nullptr, status), 0);
	}));
	EXPECT_EQ(entries(state.environment_block()).at("E_LUA"), "lua");
	const char* again[] = {"two"};
	EXPECT_TRUE(rebuilds(state, [&] {
		EXPECT_EQ(lesh_var_set(shell, names, name_lens, again, value_lens, 1, nullptr, status), 0);
	}));
	EXPECT_EQ(entries(state.environment_block()).at("E_LUA"), "two");
	const char* none[] = {nullptr};
	EXPECT_TRUE(rebuilds(state, [&] {
		EXPECT_EQ(lesh_env_set(shell, names, name_lens, none, value_lens, 1, nullptr, status), 0);
	}));
	EXPECT_EQ(entries(state.environment_block()).count("E_LUA"), 0u);
}

TEST(EnvironmentCache, ARehashOfTheTableLeavesTheBlockIntact) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_KEEP", "kept"));
	char** block = state.environment_block();
	const uint64_t built = state.environment_rebuilds();
	// Enough unexported names to rehash the table several times over.
	for (int i = 0; i < 2000; ++i)
		ASSERT_TRUE(state.set("E_FILL_" + std::to_string(i), "x"));
	EXPECT_EQ(state.environment_block(), block);
	EXPECT_EQ(state.environment_rebuilds(), built);
	EXPECT_EQ(entries(block).at("E_KEEP"), "kept");
}

TEST(EnvironmentCache, AValueWithAnEqualsSignOrNothingAtAll) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_EQ", "a=b=c"));
	ASSERT_TRUE(state.set_exported("E_EMPTY", ""));
	bool eq = false, empty = false;
	for (char** e = state.environment_block(); *e != nullptr; ++e) {
		eq = eq || std::string_view{*e} == "E_EQ=a=b=c";
		empty = empty || std::string_view{*e} == "E_EMPTY=";
	}
	EXPECT_TRUE(eq);
	EXPECT_TRUE(empty);
}

TEST(EnvironmentCache, APrefixIsLaidOverWithoutTouchingTheCache) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_OVER", "old"));
	ASSERT_TRUE(state.set_exported("E_STAY", "s"));
	(void)state.environment_block();
	const uint64_t built = state.environment_rebuilds();
	const std::string_view prefix[] = {"E_OVER=new", "E_NEW=1", "E_NEW=2"};
	const auto over = entries(state.environment_block(prefix));
	EXPECT_EQ(over.at("E_OVER"), "new");
	EXPECT_EQ(over.at("E_NEW"), "2") << "a repeated name takes its last value";
	EXPECT_EQ(over.at("E_STAY"), "s");
	// The shell's own block and table are as they were.
	EXPECT_EQ(state.environment_rebuilds(), built);
	const auto base = entries(state.environment_block());
	EXPECT_EQ(base.at("E_OVER"), "old");
	EXPECT_EQ(base.count("E_NEW"), 0u);
	std::string_view value;
	EXPECT_FALSE(state.lookup("E_NEW", value));
}

TEST(EnvironmentCache, APrefixOnAReadonlyNameIsSkipped) {
	shell_state state;
	ASSERT_TRUE(state.set_exported("E_FIXED", "fixed"));
	state.mark_readonly("E_FIXED");
	const std::string_view prefix[] = {"E_FIXED=changed"};
	EXPECT_EQ(entries(state.environment_block(prefix)).at("E_FIXED"), "fixed");
	std::string_view out;
	EXPECT_FALSE(state.prefix_value(prefix, "E_FIXED", out));
}

// --- through the executor -----------------------------------------------------

namespace {

class EnvironmentExec : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	shell_state state;
	lesh::testing::temp_path scratch;

	int run(std::string_view src) {
		const std::string source{src};
		tree_walking_executor ex{pool, state};
		const auto parsed = parse(pool, source);
		return ex.run(parsed);
	}

	std::string capture(std::string_view src) {
		const std::string path = scratch.file("environment_capture.txt");
		std::remove(path.c_str());
		std::string wrapped{"{ "};
		wrapped.append(src);
		wrapped += "; } > ";
		wrapped += path;
		(void)run(wrapped);
		std::ifstream in{path};
		const std::string out{std::istreambuf_iterator<char>{in},
		                      std::istreambuf_iterator<char>{}};
		std::remove(path.c_str());
		return out;
	}
};

} // namespace

TEST_F(EnvironmentExec, AWarmExternalCommandBuildsNoEnvironment) {
	ASSERT_EQ(run("/usr/bin/true"), 0);  // warm: the first launch builds it
	const uint64_t built = state.environment_rebuilds();
	ASSERT_EQ(run("/usr/bin/true; /usr/bin/true"), 0);
	EXPECT_EQ(state.environment_rebuilds(), built);
	// A prefix is an overlay, not a rebuild.
	ASSERT_EQ(run("E_PFX=1 /usr/bin/true"), 0);
	EXPECT_EQ(state.environment_rebuilds(), built);
	// One exported assignment, then two launches: exactly one rebuild.
	ASSERT_EQ(run("export E_ONCE=1; /usr/bin/true; /usr/bin/true"), 0);
	EXPECT_EQ(state.environment_rebuilds(), built + 1);
}

TEST_F(EnvironmentExec, APrefixReachesTheCommandAndNotTheNext) {
	EXPECT_EQ(capture("E_P=1 /bin/sh -c 'echo \"[$E_P]\"'; /bin/sh -c 'echo \"[${E_P-unset}]\"'"),
	          "[1]\n[unset]\n");
	std::string_view value;
	EXPECT_FALSE(state.lookup("E_P", value));
}

TEST_F(EnvironmentExec, APrefixOverridesAnExportedValueForOneCommand) {
	EXPECT_EQ(capture("export E_O=old; E_O=new /bin/sh -c 'echo $E_O'; /bin/sh -c 'echo $E_O'"),
	          "new\nold\n");
}

TEST_F(EnvironmentExec, APrefixOnAPipelineStage) {
	EXPECT_EQ(capture("E_S=staged /bin/sh -c 'echo $E_S' | /bin/cat; "
	                  "/bin/sh -c 'echo \"[${E_S-unset}]\"'"),
	          "staged\n[unset]\n");
}

TEST_F(EnvironmentExec, APrefixPathIsSearched) {
	// `sh` is found on the prefix's PATH, and the child is handed it.
	EXPECT_EQ(capture("PATH=/bin sh -c 'echo $PATH'"), "/bin\n");
}

TEST_F(EnvironmentExec, APrefixOnAFunctionOrBuiltinBehavesAsBefore) {
	EXPECT_EQ(capture("f() { echo \"[$E_F]\"; /bin/sh -c 'echo \"<$E_F>\"'; }; E_F=1 f; "
	                  "echo \"[${E_F-unset}]\""),
	          "[1]\n<1>\n[unset]\n");  // the call's environment has it, as in zsh
}

TEST_F(EnvironmentExec, ASubshellsChangesStayInTheSubshell) {
	EXPECT_EQ(capture("export E_SUB=1; (export E_SUB=2; /bin/sh -c 'echo $E_SUB'); "
	                  "/bin/sh -c 'echo $E_SUB'"),
	          "2\n1\n");
	EXPECT_EQ(capture("export E_CS=1; v=$(E_CS=3; /bin/sh -c 'echo $E_CS'); echo $v; "
	                  "/bin/sh -c 'echo $E_CS'"),
	          "3\n1\n");
}

TEST_F(EnvironmentExec, CdUpdatesTheExportedPwd) {
	const lesh::testing::working_directory_guard restore;
	EXPECT_EQ(capture("cd / && /bin/sh -c 'echo $PWD'"), "/\n");
}

TEST_F(EnvironmentExec, AnExportedUnsetNameNeverReachesAChild) {
	EXPECT_EQ(capture("export E_U; /bin/sh -c 'echo \"[${E_U-unset}]\"'"), "[unset]\n");
	EXPECT_EQ(capture("E_U=v; /bin/sh -c 'echo \"[${E_U-unset}]\"'"), "[v]\n");
	EXPECT_EQ(capture("unset E_U; /bin/sh -c 'echo \"[${E_U-unset}]\"'"), "[unset]\n");
}

TEST_F(EnvironmentExec, ARedirectionThatAssignsAnExportedNameReachesTheCommand) {
	// The operand is expanded in the child, after the plan was made, so the
	// child reads its plan again.
	EXPECT_EQ(capture("export E_R; /bin/sh -c 'echo \"[$E_R]\"' 2>${E_R=/dev/null}"),
	          "[/dev/null]\n");
}

TEST_F(EnvironmentExec, ValuesWithEqualsAndEmptyValuesReachAChild) {
	EXPECT_EQ(capture("export E_EQ=a=b E_EMPTY=; /bin/sh -c 'echo \"[$E_EQ][${E_EMPTY-unset}]\"'"),
	          "[a=b][]\n");
}
