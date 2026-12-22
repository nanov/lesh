#include "leshper/state.h"
#include "lua/callbacks.h"
#include "lua/locations.h"
#include "lua/providers.h"
#include "lua/runtime.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "spec/check.h"
#include "ui/completion.h"
#include "ui/completion_provider.h"
#include "ui/lua_complete_verbs.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

// #422: a Lua builtin's spec - one table driving completion, `--help` and
// `help NAME`, the check before `run`, and the parsed view `run` gets.

namespace {

namespace lua = lesh::lua;
namespace spec = lesh::spec;
namespace ui = lesh::ui;
namespace tl = lesh::tl;

constexpr std::string_view kMusic = R"(
	lesh.builtin{
		name = "music", desc = "Play songs",
		options = {
			{ "-v", "--volume", "volume", arg = { placeholder = "LEVEL" }, persistent = true },
			{ "-q", "--quiet", "say nothing", excludes = { "--loud" } },
			{ "--loud", "say more", repeatable = true },
			{ "--color", "when to colour", arg = { "always", "never", "auto" } },
			{ "-t", "--tag", "a tag", arg = "file", repeatable = true },
		},
		commands = {
			start = { desc = "play the default song" },
			play = { desc = "play a song", positional = { { placeholder = "NAME", type = "file" } } },
			stop = { desc = "stop" },
			mode = { desc = "set the mode", positional = { { "shuffle", "loop" } } },
		},
		run = function(argv, opts)
			GOT = opts
			lesh.var.RAN = table.concat(argv, ",")
			return 7
		end,
	}
)";

class lua_builtin_spec : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lua::runtime lua{shell, executor, lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};

	void SetUp() override {
		lua.set_reporting(false);
		(void)executor.run_input("set -o leshnici");
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	[[nodiscard]] std::string var(std::string_view name) const {
		std::string_view value;
		return shell.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}

	// The status and what the command wrote to fd 1 and 2.
	int capture(const std::string& line, std::string& out) {
		(void)executor.run_input("unset RAN; OUT=$(" + line + " 2>&1; echo \"st=$?\")");
		out = var("OUT");
		const std::size_t at = out.rfind("st=");
		const int status = std::stoi(out.substr(at + 3));
		out.resize(at);
		return status;
	}
};

using LuaBuiltinSpec = lua_builtin_spec;

TEST_F(LuaBuiltinSpec, AValidLineRunsWithTheParsedView) {
	ASSERT_TRUE(run(kMusic)) << lua.last_error();
	EXPECT_EQ(executor.run_input("music -v 0.5 --loud --loud --color=never -t a -tb play song"), 7);
	EXPECT_EQ(var("RAN"), "music,-v,0.5,--loud,--loud,--color=never,-t,a,-tb,play,song");
	ASSERT_TRUE(run("assert(GOT.options.volume == '0.5', tostring(GOT.options.volume))\n"
	                "assert(GOT.options.loud == 2)\n"
	                "assert(GOT.options.color == 'never')\n"
	                "assert(#GOT.options.tag == 2 and GOT.options.tag[1] == 'a' and GOT.options.tag[2] == 'b')\n"
	                "assert(#GOT.path == 1 and GOT.path[1] == 'play')\n"
	                "assert(#GOT.operands == 1 and GOT.operands[1] == 'song')"))
		<< lua.last_error();
	// The view is reused: the next call sees only its own words.
	EXPECT_EQ(executor.run_input("music stop"), 7);
	ASSERT_TRUE(run("assert(next(GOT.options) == nil)\n"
	                "assert(#GOT.path == 1 and GOT.path[1] == 'stop')\n"
	                "assert(#GOT.operands == 0)"))
		<< lua.last_error();
	// A persistent option after the subcommand, and `--` ending options.
	EXPECT_EQ(executor.run_input("music play -v 1 -- -x"), 7);
	ASSERT_TRUE(run("assert(GOT.options.volume == '1' and GOT.operands[1] == '-x')")) << lua.last_error();
}

TEST_F(LuaBuiltinSpec, EachRefusalIsReportedWithStatusTwoAndRunIsNotCalled) {
	ASSERT_TRUE(run(kMusic)) << lua.last_error();
	struct row {
		const char* line;
		const char* message;
	};
	for (const row& one : {
		     row{"music --volme 1", "music: unknown option '--volme' (did you mean '--volume'?)\n"},
		     row{"music -x", "music: unknown option '-x'\n"},
		     row{"music -v", "music: option '-v' needs a value\n"},
		     row{"music --color=sometimes",
		         "music: invalid value 'sometimes' for '--color' (expected always, never, auto)\n"},
		     row{"music --color bad", "music: invalid value 'bad' for '--color' (expected always, never, auto)\n"},
		     row{"music stpo", "music: unknown command 'stpo' (did you mean 'stop'?)\n"},
		     row{"music --loud -q", "music: '-q' cannot be used with '--loud'\n"},
		     row{"music mode random", "music mode: invalid value 'random' (expected shuffle, loop)\n"},
		     row{"music play --quiet", "music play: unknown option '--quiet'\n"},
	     }) {
		std::string out;
		EXPECT_EQ(capture(one.line, out), 2) << one.line;
		EXPECT_EQ(out, one.message) << one.line;
		EXPECT_EQ(var("RAN"), "<unset>") << one.line << ": run was called";
	}
	// A short cluster of flags and a negative number are words it accepts.
	EXPECT_EQ(executor.run_input("music -qv 2 start"), 7);
}

TEST_F(LuaBuiltinSpec, HelpIsGeneratedFromTheSpec) {
	ASSERT_TRUE(run(kMusic)) << lua.last_error();
	std::string out;
	EXPECT_EQ(capture("music --help", out), 0);
	EXPECT_EQ(out,
	          "Usage: music [OPTIONS] COMMAND\n"
	          "\n"
	          "Play songs\n"
	          "\n"
	          "Commands:\n"
	          "  mode   set the mode\n"
	          "  play   play a song\n"
	          "  start  play the default song\n"
	          "  stop   stop\n"
	          "\n"
	          "Options:\n"
	          "  -v, --volume LEVEL            volume\n"
	          "  -q, --quiet                   say nothing\n"
	          "      --loud                    say more\n"
	          "      --color {always|never|auto}\n"
	          "                                when to colour\n"
	          "  -t, --tag VALUE               a tag\n"
	          "      --help                    show this help\n");
	EXPECT_EQ(var("RAN"), "<unset>");
	// A subcommand's help, with the persistent option it inherits.
	EXPECT_EQ(capture("music play --help", out), 0);
	EXPECT_EQ(out,
	          "Usage: music play [OPTIONS] NAME\n"
	          "\n"
	          "play a song\n"
	          "\n"
	          "Options:\n"
	          "  -v, --volume LEVEL  volume\n"
	          "      --help          show this help\n");
	// `help NAME` writes the command's.
	EXPECT_EQ(capture("help music", out), 0);
	EXPECT_EQ(out.rfind("Usage: music [OPTIONS] COMMAND\n", 0), 0u) << out;
}

TEST_F(LuaBuiltinSpec, UsageReplacesTheLineAndHelpFalseLeavesTheWordToRun) {
	ASSERT_TRUE(run("lesh.builtin{ name = 'u', usage = 'u [x]', desc = 'd', options = { '-a' },\n"
	                "  run = function(argv) lesh.var.RAN = table.concat(argv, ',') end }\n"
	                "lesh.builtin{ name = 'h', help = false, options = { '-a' },\n"
	                "  run = function(argv) lesh.var.RAN = table.concat(argv, ',') end }"))
		<< lua.last_error();
	std::string out;
	EXPECT_EQ(capture("u --help", out), 0);
	EXPECT_EQ(out.substr(0, out.find('\n')), "Usage: u [x]");
	EXPECT_EQ(capture("h --help", out), 2);
	EXPECT_EQ(out, "h: unknown option '--help'\n");
	// No option declared anywhere: option words are the builtin's own.
	ASSERT_TRUE(run("lesh.builtin{ name = 'free', desc = 'd', run = function(argv) lesh.var.RAN = argv[2] end }"))
		<< lua.last_error();
	EXPECT_EQ(executor.run_input("free --anything"), 0);
	EXPECT_EQ(var("RAN"), "--anything");
	// The two-argument form keeps working, with no view and no check.
	ASSERT_TRUE(run("lesh.builtin('plain', function(argv, opts) lesh.var.RAN = tostring(opts) end)"))
		<< lua.last_error();
	EXPECT_EQ(executor.run_input("plain --help"), 0);
	EXPECT_EQ(var("RAN"), "nil");
}

TEST_F(LuaBuiltinSpec, RegistrationMistakesRaiseAndDeepOnesAreReportedAtFirstUse) {
	EXPECT_FALSE(run("lesh.builtin{ name = 'x', run = function() end, optoins = {} }"));
	EXPECT_NE(lua.last_error().find("unknown field 'optoins' (did you mean 'options'?)"), std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.builtin{ name = 'x', run = function() end, options = 3 }"));
	EXPECT_NE(lua.last_error().find("options must be a table"), std::string::npos) << lua.last_error();
	// A deep mistake: the builtin still runs, unchecked, and it is said once.
	ASSERT_TRUE(run("lesh.builtin{ name = 'deep', commands = { a = { optoins = {} } },\n"
	                "  run = function() return 5 end }"))
		<< lua.last_error();
	::testing::internal::CaptureStderr();
	const int status = executor.run_input("deep a");
	const std::string err = ::testing::internal::GetCapturedStderr();
	EXPECT_EQ(status, 5);
	EXPECT_NE(err.find("builtin spec deep"), std::string::npos) << err;
	EXPECT_NE(err.find("commands.a: unknown field 'optoins'"), std::string::npos) << err;
}

TEST_F(LuaBuiltinSpec, AHandleCloseTakesTheSpecAndARegistrationWithoutOneDropsIt) {
	ASSERT_TRUE(run("h = lesh.builtin{ name = 'g', options = { '-a' }, run = function() return 3 end }"))
		<< lua.last_error();
	EXPECT_EQ(executor.run_input("g -b 2>/dev/null"), 2);
	ASSERT_TRUE(run("lesh.builtin('g', function() return 4 end)")) << lua.last_error();
	EXPECT_EQ(executor.run_input("g -b"), 4);
	ASSERT_TRUE(run("h = lesh.builtin{ name = 'g', options = { '-a' }, run = function() return 3 end }\n"
	                "h:close()"))
		<< lua.last_error();
	ASSERT_NE(lua.shell_callbacks(), nullptr);
	EXPECT_FALSE(lua.shell_callbacks()->providers()->has_builtin_specs());
}

// A LAZY COMMAND'S SPEC (#422, owner 2026-12-22): declared on the lazy line,
// it completes, answers `--help` and refuses a bad word with the module still
// unloaded; a good word loads it and runs the module's builtin.
TEST_F(LuaBuiltinSpec, ALazyLineSpecWorksWithoutLoadingTheModule) {
	std::filesystem::create_directories(dir.file("config/lesh/lua"));
	std::ofstream{dir.file("config/lesh/lua/tunes.lua")}
		<< "LOADED = true\n"
		   "lesh.builtin('tune', function(argv, opts) lesh.var.RAN = opts.options.speed end)\n";
	ASSERT_TRUE(run(
		"lesh.lazy{ module = 'tunes', commands = { { 'tune', desc = 'tune it',\n"
		"  options = { { '--speed', 'how fast', arg = { 'slow', 'fast' } } } } } }"))
		<< lua.last_error();
	ui::provider_registry providers;
	const lua::complete_abi abi = ui::make_complete_abi(providers);
	lua.attach_completion(&abi);
	// The registry goes before the runtime: detached first, whatever fails.
	struct detach {
		lua::runtime& from;
		~detach() { from.attach_completion(nullptr); }
	} const detached{lua};
	ui::shell_completer completer{nullptr, ui::posix_directory_reader()};
	completer.set_providers(&providers);
	ui::completion_result result;
	const std::string_view line = "tune --speed ";
	completer.complete(ui::completion_query{line, line.size()}, result);
	std::vector<std::string> labels;
	for (const auto& c : result.candidates)
		labels.emplace_back(std::string_view{c.text});
	EXPECT_EQ(labels, (std::vector<std::string>{"fast", "slow"}));
	std::string out;
	EXPECT_EQ(capture("tune --help", out), 0);
	EXPECT_EQ(out.rfind("Usage: tune [OPTIONS]\n\ntune it\n", 0), 0u) << out;
	EXPECT_EQ(capture("tune --speed warp", out), 2);
	EXPECT_EQ(out, "tune: invalid value 'warp' for '--speed' (expected slow, fast)\n");
	ASSERT_TRUE(run("assert(LOADED == nil)")) << lua.last_error();
	// The good line loads the module; its bare builtin keeps the lazy spec.
	EXPECT_EQ(executor.run_input("tune --speed fast"), 0);
	EXPECT_EQ(var("RAN"), "fast");
	ASSERT_TRUE(run("assert(LOADED == true)")) << lua.last_error();
	EXPECT_EQ(capture("tune --speed warp", out), 2);
}

} // namespace
