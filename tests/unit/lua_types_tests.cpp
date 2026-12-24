#include <gtest/gtest.h>

#include "leshnici/leshnici.h"
#include "leshper/abi.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "leshtl/arena.h"
#include "lua/bindings.h"
#include "lua/check.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "temp_path.h"
#include "leshtl_print.h"
#include "ui/consoles.h"
#include "ui/lua_check.h"
#include "ui/lua_prompt_verbs.h"
#include "ui/lua_types.h"
#include "ui/prompt/prompt.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <sys/stat.h>

// `leshper lua types` (#287): the file it writes matches the live API in both
// directions, and the command writes only where and when it should.

namespace {

std::string slurp(const std::string& path) {
	std::ifstream in{path, std::ios::binary};
	return {std::istreambuf_iterator<char>{in}, {}};
}

std::int32_t nothing(lesh_editor*, const lesh_invocation*, void*) { return LESH_OK; }

class LuaTypes : public ::testing::Test {
protected:
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::leshper::state editor;
	lesh::ui::prompt::engine engine;
	lesh::testing::temp_path dir;
	lesh::lua::runtime lua{shell, executor, lesh::lua::locations{dir.file("config"), {}}};

	void SetUp() override {
		auto& actions = lesh::leshper::context_of(editor).actions();
		for (const char* const action : lesh::ui::session_action_names)
			ASSERT_EQ(lesh_action_register(&actions, action, &nothing, nullptr), LESH_OK);
		lesh::leshnici::install_prompt_modules(engine);
		actions.host_prompt = &engine;
		lua.set_reporting(false);
		lua.attach_editor(&actions, nullptr);
		lua.attach_prompt(&lesh::ui::kLuaPromptVerbs);
	}

	std::string value(std::string_view name) {
		std::string_view out;
		return shell.lookup(name, out) ? std::string{out} : std::string{};
	}
};

TEST_F(LuaTypes, MatchTheApi) {
	std::string roots;
	for (const std::string_view name : lesh::lua::kNativeNames)
		roots.append(name).append(" ");
	for (const std::string_view name : lesh::lua::kPreludeNames)
		roots.append(name).append(" ");
	const std::string types = dir.file("lesh.lua");
	std::ofstream{types} << std::string_view{lesh::ui::lua_types(&lesh::leshnici::install_prompt_modules)};

	const std::string script = std::string{LESH_FIXTURE_DIR} + "/lua_types/drift.lua";
	ASSERT_TRUE(lua.run_string("local _ = lesh.api\n"
	                           "TYPES = assert(io.open([[" + types + "]])):read('*a')\n"
	                           "SOURCES = [[" LESH_LUA_SOURCE_DIR "]]\n"
	                           "ROOT_NAMES = [[" + roots + "]]\n"
	                           "assert(loadfile([[" + script + "]]))()\n"
	                           "lesh.var.PROBLEMS, lesh.var.COUNTS = PROBLEMS, COUNTS\n",
	                           "t"))
		<< lua.last_error();
	EXPECT_EQ(value("PROBLEMS"), "");
	EXPECT_NE(value("COUNTS"), "");
	RecordProperty("coverage", value("COUNTS"));
	std::printf("%s\n", value("COUNTS").c_str());
}

// The example uses the API as the types describe it, and that is how it works.
TEST_F(LuaTypes, TheExampleRuns) {
	lesh::lua::check_counts counts;
	lua.set_check(&counts);
	ASSERT_TRUE(lua.run_file(std::string_view{LESH_FIXTURE_DIR "/lua_types/good.lua"}, "good.lua"))
		<< lua.last_error();
	for (const auto& warning : counts.warnings)
		ADD_FAILURE() << warning;
}

// What lua-language-server makes of the two examples: nothing to say about
// good.lua, and in bad.lua exactly the lines marked `--> CODE`. Where the server
// is not on PATH there is nothing to ask.
TEST_F(LuaTypes, TheLanguageServerAgrees) {
	if (std::system("command -v lua-language-server >/dev/null 2>&1") != 0)
		GTEST_SKIP() << "no lua-language-server on PATH";
	std::filesystem::create_directories(dir.file("types"));
	std::ofstream{dir.file("types/lesh.lua")}
		<< std::string_view{lesh::ui::lua_types(&lesh::leshnici::install_prompt_modules)};
	std::ofstream{dir.file("types/sound.lua")} << "---@meta lesh.sound\nreturn lesh.sound\n";
	using finding = std::pair<int, std::string>;
	for (const std::string name : {"good", "bad"}) {
		SCOPED_TRACE(name);
		const std::string root = dir.file(name);
		std::filesystem::create_directories(root);
		const std::string source = slurp(LESH_FIXTURE_DIR "/lua_types/" + name + ".lua");
		std::ofstream{root + "/init.lua"} << source;
		std::ofstream{root + "/.luarc.json"}
			<< R"({"runtime.version":"LuaJIT","runtime.builtin":{"io":"disable","os":"disable"},)"
			<< R"("workspace.library":[")" << dir.file("types") << R"("],"diagnostics.globals":["lesh"]})";
		// The status is 1 when it found something; the file says what.
		(void)std::system(("HOME=" + dir.file("") + " lua-language-server --check=" + root + " --logpath="
		                   + dir.file("log") + " --metapath=" + dir.file("meta")
		                   + " --checklevel=Hint --check_format=json --check_out_path=" + root
		                   + ".json </dev/null >/dev/null 2>&1").c_str());
		const std::string report = slurp(root + ".json");
		ASSERT_NE(report, "");

		std::set<finding> found;
		for (std::size_t at = 0; (at = report.find("\"code\": \"", at)) != std::string::npos;) {
			at += 9;
			const std::string code = report.substr(at, report.find('"', at) - at);
			const std::size_t line = report.find("\"line\": ", report.find("\"start\"", at));
			found.emplace(std::atoi(report.c_str() + line + 8) + 1, code);
		}
		std::set<finding> wanted;
		std::istringstream lines{source};
		int number = 0;
		for (std::string line; std::getline(lines, line);) {
			++number;
			if (const std::size_t mark = line.find("--> "); mark != std::string::npos && line[0] != '-')
				wanted.emplace(number, line.substr(mark + 4));
		}
		EXPECT_EQ(found, wanted);
		EXPECT_EQ(wanted.empty(), name == "good");
	}
}

// #449: reference.md names every function there is.
TEST_F(LuaTypes, TheReferenceNamesTheApi) {
	const std::string reference = slurp(LESH_LUA_SOURCE_DIR "/../../docs/lua/reference.md");
	ASSERT_NE(reference, "");
	ASSERT_TRUE(lua.run_string("local names = {}\n"
	                           "for name in pairs(lesh.api) do names[#names + 1] = name end\n"
	                           "lesh.var.NAMES = table.concat(names, ' ')", "t")) << lua.last_error();
	const std::string api = reference.substr(reference.find("## `lesh.api`"));
	std::istringstream names{value("NAMES")};
	int count = 0;
	for (std::string name; names >> name; ++count)
		EXPECT_NE(api.find("`" + name + "`"), std::string::npos) << "lesh.api." << name;
	EXPECT_GT(count, 50);
	for (const char* name : {"## `lesh.panels`", "`MAIN`, `CONTINUATION`"})
		EXPECT_NE(reference.find(name), std::string::npos) << name;
}

// The prompt modules a config names are the engine's.
TEST_F(LuaTypes, ListThePromptModules) {
	const lesh::tl::small_string text = lesh::ui::lua_types(&lesh::leshnici::install_prompt_modules);
	lesh::tl::vector<lesh::tl::small_string> names;
	engine.module_names(names);
	ASSERT_GT(names.size(), 5u);
	for (const auto& name : names) {
		const bool field = std::string_view{text}.contains("---@field " + std::string{name} + " lesh.PromptModule\n");
		const bool function = std::string_view{text}.contains("function lesh.prompt." + std::string{name} + "(");
		EXPECT_NE(field, function) << name;
	}
}

TEST_F(LuaTypes, NoMarkerIsLeftInTheFile) {
	const lesh::tl::small_string text = lesh::ui::lua_types(&lesh::leshnici::install_prompt_modules);
	EXPECT_TRUE(std::string_view{text}.starts_with("---@meta _\n"));
	EXPECT_EQ(std::string_view{text}.find("\n--@"), std::string_view::npos);
}

// --- the command ---------------------------------------------------------------------

class UiLuaTypes : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state live;
	lesh::runtime::tree_walking_executor executor{pool, live};
	lesh::ui::lua_check_console console{
		live, lesh::lua::locations{dir.file("config/lesh"), {}},
		&lesh::leshnici::install_prompt_modules};
	const std::string types = dir.file("data/lesh/types/lesh.lua");
	const std::string sound = dir.file("data/lesh/types/sound.lua");
	const std::string luarc = dir.file("config/lesh/.luarc.json");

	void SetUp() override {
		live.set_lua_console(&console);
		// Both, so no case can reach the real ones.
		ASSERT_EQ(executor.run_input("HOME=" + dir.file("home") + " XDG_DATA_HOME=" + dir.file("data")), 0);
	}

	lesh::tl::small_string out;
	lesh::tl::small_string error;
	int run(bool with_luarc = false) {
		out.clear();
		error.clear();
		return console.types(with_luarc, out, error);
	}
};

TEST_F(UiLuaTypes, WritesTheFilesAndLeavesThemWhenNothingChanged) {
	ASSERT_EQ(run(), 0) << error;
	EXPECT_EQ(slurp(types), std::string_view{lesh::ui::lua_types(&lesh::leshnici::install_prompt_modules)});
	EXPECT_TRUE(slurp(sound).starts_with("---@meta lesh.sound\n"));
	EXPECT_EQ(out, types + ": written\n" + sound + ": written\n");
	EXPECT_FALSE(std::filesystem::exists(luarc));

	struct stat before{};
	ASSERT_EQ(::stat(types.c_str(), &before), 0);
	ASSERT_EQ(run(), 0) << error;
	EXPECT_EQ(out, types + ": up to date\n" + sound + ": up to date\n");
	struct stat after{};
	ASSERT_EQ(::stat(types.c_str(), &after), 0);
	EXPECT_EQ(before.st_ino, after.st_ino);

	std::ofstream{types} << "stale";
	ASSERT_EQ(run(), 0) << error;
	EXPECT_EQ(out, types + ": written\n" + sound + ": up to date\n");
	EXPECT_TRUE(slurp(types).starts_with("---@meta"));
	// No temp file is left.
	EXPECT_EQ(std::distance(std::filesystem::directory_iterator{dir.file("data/lesh/types")}, {}), 2);
}

TEST_F(UiLuaTypes, FallsBackToTheHomeDirectory) {
	ASSERT_EQ(executor.run_input("XDG_DATA_HOME=relative"), 0);
	ASSERT_EQ(run(), 0) << error;
	EXPECT_TRUE(std::filesystem::exists(dir.file("home/.local/share/lesh/types/lesh.lua")));
	ASSERT_EQ(executor.run_input("unset HOME XDG_DATA_HOME"), 0);
	EXPECT_EQ(run(), 1);
	EXPECT_EQ(error, "no HOME and no XDG_DATA_HOME");
}

TEST_F(UiLuaTypes, SaysWhyAFileWasNotWritten) {
	std::ofstream{dir.file("data")} << "a file where the directory goes";
	EXPECT_EQ(run(), 1);
	EXPECT_EQ(error, types + ": Not a directory");
	EXPECT_EQ(out, "");
}

TEST_F(UiLuaTypes, LuarcIsWrittenOnlyWhereThereIsNone) {
	std::filesystem::create_directories(dir.file("config/lesh"));
	ASSERT_EQ(run(true), 0) << error;
	const std::string members = "  \"runtime.version\": \"LuaJIT\",\n"
	                            "  \"runtime.builtin\": { \"io\": \"disable\", \"os\": \"disable\" },\n"
	                            "  \"workspace.library\": [\"" + dir.file("data/lesh/types") + "\"],\n"
	                            "  \"diagnostics.globals\": [\"lesh\"]\n";
	EXPECT_EQ(slurp(luarc), "{\n" + members + "}\n");
	EXPECT_TRUE(std::string_view{out}.ends_with(luarc + ": written\n"));

	std::ofstream{luarc} << "{ \"mine\": true }";
	ASSERT_EQ(run(true), 0) << error;
	EXPECT_EQ(slurp(luarc), "{ \"mine\": true }");
	EXPECT_TRUE(std::string_view{out}.ends_with(luarc + ": exists, not changed. It needs:\n" + members)) << out;
}

// A link to a file that is not there is the user's too.
TEST_F(UiLuaTypes, LuarcKeepsADanglingLink) {
	std::filesystem::create_directories(dir.file("config/lesh"));
	std::filesystem::create_symlink(dir.file("elsewhere"), luarc);
	ASSERT_EQ(run(true), 0) << error;
	EXPECT_TRUE(std::filesystem::is_symlink(luarc));
	EXPECT_FALSE(std::filesystem::exists(dir.file("elsewhere")));
}

TEST_F(UiLuaTypes, TheCommandLine) {
	EXPECT_EQ(executor.run_input("leshper lua types >/dev/null"), 0);
	EXPECT_TRUE(std::filesystem::exists(types));
	// The config directory is not there, and --luarc does not make one.
	EXPECT_EQ(executor.run_input("leshper lua types --luarc >/dev/null 2>&1"), 1);
	std::filesystem::create_directories(dir.file("config/lesh"));
	EXPECT_EQ(executor.run_input("leshper lua types --luarc >/dev/null"), 0);
	EXPECT_TRUE(std::filesystem::exists(luarc));
	EXPECT_EQ(executor.run_input("leshper lua types --nope 2>/dev/null"), 2);
	EXPECT_EQ(executor.run_input("leshper lua types here 2>/dev/null"), 2);
	// `XDG_DATA_HOME=... leshper` is where it goes.
	EXPECT_EQ(executor.run_input("XDG_DATA_HOME=" + dir.file("other") + " leshper lua types >/dev/null"), 0);
	EXPECT_TRUE(std::filesystem::exists(dir.file("other/lesh/types/lesh.lua")));
	live.set_lua_console(nullptr);
	EXPECT_EQ(executor.run_input("leshper lua types 2>/dev/null"), 1);
}

} // namespace
