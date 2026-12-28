// Prompt themes by name (#514): `lesh.prompt.preset`, the files in
// `<config>/prompts` and `leshper prompt`. Each shipped theme's first prompt on a
// terminal is in ui_pty_tests.cpp, the names' completion in
// ui_completion_provider_tests.cpp.

#include "leshnici/leshnici.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/cache.h"
#include "lua/check.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "lua/themes.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "ui/lua_check.h"
#include "ui/lua_prompt_verbs.h"
#include "ui/prompt/themes.h"

#include "leshtl_print.h"
#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace {

using lesh::ui::prompt::engine;
using lesh::ui::prompt::kShippedThemes;
using lesh::ui::prompt::shipped_theme;
using lesh::ui::prompt::surface_id;

bool known_variable(const void*, std::string_view name, std::string_view& value) {
	value = name == "USER" ? "ann" : name == "HOST" ? "box" : "";
	return !value.empty();
}

// Both surfaces, for facts that never change.
std::string drawn(engine& which, int status = 0) {
	lesh::ui::prompt::state facts;
	facts.pwd = "/home/ann/src/lesh";
	facts.home = "/home/ann";
	facts.status = status;
	facts.hours = 9;
	facts.minutes = 5;
	facts.getvar = &known_variable;
	which.render_full(facts);
	return std::string{which.output(surface_id::left)} + std::string{which.right(surface_id::left)} + "|"
	     + std::string{which.output(surface_id::continuation)};
}

class LuaPromptPreset : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	lesh::leshper::state s;
	engine prompts;

	void SetUp() override {
		lua.set_reporting(false);
		lesh::leshnici::install_prompt_modules(prompts);
		registry().host_prompt = &prompts;
		lua.attach_editor(&registry(), nullptr);
		lua.attach_prompt(&lesh::ui::kLuaPromptVerbs);
	}
	lesh::leshper::registry& registry() { return lesh::leshper::context_of(s).actions(); }

	void theme(std::string_view name, std::string_view code) const {
		std::filesystem::create_directories(dir.file("config/lesh/prompts"));
		std::ofstream{dir.file("config/lesh/prompts/" + std::string{name} + ".lua")} << code;
	}
	bool run(std::string_view code) { return lua.run_string(code, "t"); }
	std::string error_of(std::string_view code) {
		return run(code) ? "<no error>" : std::string{lua.last_error()};
	}
};

TEST_F(LuaPromptPreset, EveryShippedThemeIsWhatSetMakesOfItsText) {
	for (const shipped_theme& one : kShippedThemes) {
		engine expected;
		lesh::leshnici::install_prompt_modules(expected);
		lesh::tl::small_string error;
		ASSERT_TRUE(expected.set_template(surface_id::left, one.main, error)) << one.name << ": " << error;
		ASSERT_TRUE(run("lesh.prompt.set('x', 'y')"));
		ASSERT_TRUE(run("assert(lesh.prompt.preset('" + std::string{one.name} + "') == true)"))
			<< lua.last_error();
		EXPECT_TRUE(prompts.configured());
		EXPECT_EQ(prompts.theme(), one.name);
		EXPECT_FALSE(prompts.own_theme());
		for (const int status : {0, 3})
			EXPECT_EQ(drawn(prompts, status), drawn(expected, status)) << one.name;
	}
	EXPECT_FALSE(std::filesystem::exists(dir.file("cache"))) << "a shipped theme is no file";
}

// Each theme in a repository, as text: clean, then changed and after a failure.
TEST_F(LuaPromptPreset, TheThemesShowTheMarkAndTheFailure) {
	struct look { const char* name; const char* clean; const char* changed; };
	for (const look& one : {look{"robbyrussell", "<1;32>➜  <1;36>lesh <1;34>git:(<1;31>topic<1;34>) ",
	                             "<1;31>➜  <1;36>lesh <1;34>git:(<1;31>topic<1;34>)<1;33> ✗ "},
	                        look{"ys", "\n<1;34># <36>ann @ <32>box in <1;33>~/src/lesh on git:<36>topic<32> o [09:05]\n<1;31>$ ",
	                             "\n<1;34># <36>ann @ <32>box in <1;33>~/src/lesh on git:<36>topic<31> x [09:05] C:<31>3\n<1;31>$ "},
	                        look{"bira", "╭─<1;32>ann@<1;32>box <1;34>~/src/lesh <33>‹<33>topic<33>›\n╰─<1>$ ",
	                             "╭─<1;32>ann@<1;32>box <1;34>~/src/lesh <33>‹<33>topic<31>●<33>›\n╰─<1>$ | <31>3 ↵"},
	                        look{"avit", "\n<1;34>~/src/lesh<32> topic<32> ✔\n▶ ",
	                             "\n<1;34>~/src/lesh<32> topic<31> ✗\n<31>▶ "},
	                        look{"candy", "<1;32>ann@<1;32>box <34>[09:05] [~/src/lesh] <32>[<32>topic<32>]\n<34>-> <1;34>% ",
	                             "<1;32>ann@<1;32>box <34>[09:05] [~/src/lesh] <32>[<32>topic<31> *<32>]\n<34>-> <1;34>% "}}) {
		ASSERT_TRUE(run("lesh.prompt.module('git', function() return 'topic' end) lesh.prompt.preset('"
		                + std::string{one.name} + "')")) << lua.last_error();
		lesh::ui::prompt::state facts;
		facts.pwd = "/home/ann/src/lesh";
		facts.home = "/home/ann";
		facts.host = "box";
		facts.hours = 9;
		facts.minutes = 5;
		facts.getvar = &known_variable;
		facts.git.known = true;
		const auto look_of = [&] {
			prompts.render_full(facts);
			std::string text{std::string_view{prompts.output(surface_id::left)}};
			if (const std::string_view right{prompts.right(surface_id::left)}; !right.empty())
				text.append("| ").append(right);
			for (std::size_t at; (at = text.find("\x1b[0m")) != std::string::npos;)
				text.erase(at, 4);
			for (std::size_t at; (at = text.find("\x1b[")) != std::string::npos;) {
				text[text.find('m', at)] = '>';
				text.replace(at, 2, "<");
			}
			return text;
		};
		EXPECT_EQ(look_of(), one.clean) << one.name;
		facts.git.changed = true;
		facts.status = 3;
		EXPECT_EQ(look_of(), one.changed) << one.name;
	}
}

TEST_F(LuaPromptPreset, FailedIsTheStyleAfterAFailure) {
	ASSERT_TRUE(run(R"(local P, S = lesh.prompt, lesh.styles
		P.set(P(P.literal('x', S.green, { failed = S.red }), P.path(S.cyan, { failed = 'red.bold' }),
		        P.group(P.env('USER', nil, { failed = S.red, prefix = '@' })),
		        P.char('>', '#', S.blue, { failed = S.red }), P.char('>', nil, nil, { failed = S.red })))
	)")) << lua.last_error();
	const std::string mark = ::geteuid() == 0 ? "#" : ">";
	EXPECT_EQ(drawn(prompts), "\x1b[32mx\x1b[0m\x1b[36m~/src/lesh\x1b[0m@ann\x1b[34m" + mark + "\x1b[0m>|> ");
	EXPECT_EQ(drawn(prompts, 1), "\x1b[31mx\x1b[0m\x1b[1;31m~/src/lesh\x1b[0m\x1b[31m@ann\x1b[0m\x1b[31m" + mark
	                                 + "\x1b[0m\x1b[31m>\x1b[0m|> ");
	// A record written before has none left in its slots.
	ASSERT_TRUE(run("local P = lesh.prompt P.set(P(P.literal('x'), P.char('>'), P.path(nil, { type = 'short' })))"))
		<< lua.last_error();
	EXPECT_EQ(drawn(prompts, 1), "x>lesh|> ");
	EXPECT_NE(error_of("lesh.prompt.path(nil, { failed = 'rde' })"), "<no error>");
	EXPECT_NE(error_of("lesh.prompt.char('>', '#', nil, 'red')").find("options must be a table"), std::string::npos);
}

TEST_F(LuaPromptPreset, LeshIsThePromptWithoutAConfiguration) {
	engine untouched;
	const std::string before = drawn(untouched);
	EXPECT_EQ(before, "~/src/lesh> |> ");
	ASSERT_TRUE(run("lesh.prompt.preset('bira') lesh.prompt.preset('lesh')")) << lua.last_error();
	EXPECT_EQ(drawn(prompts), before);
}

TEST_F(LuaPromptPreset, AFileOfTheUsersIsSetAsItReturns) {
	theme("mine", "return '{path::short}? ', '... '");
	ASSERT_TRUE(run("assert(lesh.prompt.preset('mine') == true)")) << lua.last_error();
	EXPECT_EQ(drawn(prompts), "lesh? |... ");
	EXPECT_EQ(prompts.theme(), "mine");
	EXPECT_TRUE(prompts.own_theme());
	// Typed values, and a surface left out stays as it was.
	theme("typed", "local P = lesh.prompt\nreturn P(P.literal('at', 'red'), ' ', P.path(), ' ')");
	ASSERT_TRUE(run("lesh.prompt.preset('typed')")) << lua.last_error();
	EXPECT_EQ(drawn(prompts), "\x1b[31mat\x1b[0m ~/src/lesh |... ");
	// A module of its own.
	theme("module", "local P = lesh.prompt\nP.module('hi', function() return 'hi' end)\nreturn '{hi}> '");
	ASSERT_TRUE(run("lesh.prompt.preset('module')")) << lua.last_error();
	EXPECT_EQ(drawn(prompts), "hi> |... ");
}

TEST_F(LuaPromptPreset, AFileOfTheUsersWinsOverAShippedTheme) {
	theme("lesh", "return 'mine> '");
	ASSERT_TRUE(run("lesh.prompt.preset('lesh')")) << lua.last_error();
	EXPECT_EQ(drawn(prompts), "mine> |> ");
	EXPECT_TRUE(prompts.own_theme());
}

TEST_F(LuaPromptPreset, AFileIsParsedOnceAndReadFromTheCacheAfterThat) {
	theme("mine", "return 'one> '");
	const lesh::lua::cache::counters before = lesh::lua::cache::stats();
	ASSERT_TRUE(run("lesh.prompt.preset('mine')")) << lua.last_error();
	EXPECT_EQ(lesh::lua::cache::stats().parses, before.parses + 1);
	ASSERT_TRUE(run("lesh.prompt.preset('mine')")) << lua.last_error();
	EXPECT_EQ(lesh::lua::cache::stats().parses, before.parses + 1);
	EXPECT_EQ(lesh::lua::cache::stats().hits, before.hits + 1);
	// Changed, and then gone while its bytecode is still there.
	theme("mine", "return 'another> '");
	ASSERT_TRUE(run("lesh.prompt.preset('mine')")) << lua.last_error();
	EXPECT_EQ(drawn(prompts), "another> |> ");
	std::filesystem::remove(dir.file("config/lesh/prompts/mine.lua"));
	EXPECT_NE(error_of("lesh.prompt.preset('mine')").find("no theme 'mine'"), std::string::npos);
}

TEST_F(LuaPromptPreset, AnUnknownNameListsTheThemesThereAre) {
	EXPECT_EQ(error_of("lesh.prompt.preset('robyrussell')"),
	          "t:1: lesh.prompt.preset: no theme 'robyrussell' (there are: lesh, robbyrussell, ys, bira, "
	          "avit, candy)");
	theme("zed", "return ''");
	theme("alpha", "return ''");
	theme("ys", "return ''");
	theme(".hidden", "return ''");
	std::ofstream{dir.file("config/lesh/prompts/notes.txt")} << "no theme";
	EXPECT_EQ(error_of("\nlesh.prompt.preset('nope')"),
	          "t:2: lesh.prompt.preset: no theme 'nope' (there are: lesh, robbyrussell, ys, bira, avit, "
	          "candy, alpha, zed)");
	EXPECT_FALSE(prompts.configured());
}

TEST_F(LuaPromptPreset, ANameIsAPlainName) {
	std::filesystem::create_directories(dir.file("config/lesh/prompts/sub"));
	std::ofstream{dir.file("config/lesh/outside.lua")} << "return 'outside> '";
	std::ofstream{dir.file("config/lesh/prompts/sub/in.lua")} << "return 'in> '";
	for (const char* bad : {"''", "'../outside'", "'sub/in'", "'..'", "'.'", "'.hidden'", "'a..b'", "'/etc/x'",
	                        "'a\\nb'", "'lesh\\0'"})
		EXPECT_NE(error_of("lesh.prompt.preset(" + std::string{bad} + ")").find("cannot name a theme"),
		          std::string::npos) << bad << ": " << lua.last_error();
	EXPECT_EQ(error_of("lesh.prompt.preset()"),
	          "t:1: lesh.prompt.preset: the name must be a string, not nil");
	EXPECT_EQ(error_of("lesh.prompt.preset({})"),
	          "t:1: lesh.prompt.preset: the name must be a string, not table");
	EXPECT_FALSE(prompts.configured());
}

TEST_F(LuaPromptPreset, AMistakeInAFileNamesItAndLeavesThePrompt) {
	ASSERT_TRUE(run("lesh.prompt.preset('candy')"));
	const std::string before = drawn(prompts);
	const struct {
		const char* name;
		const char* code;
		const char* says;
	} files[] = {
		{"syntax", "return (", "prompts/syntax.lua:1: unexpected symbol near '<eof>'"},
		{"raises", "\nlocal x = nil + 1", "prompts/raises.lua:2: attempt to perform arithmetic on a nil value"},
		{"bare", "error('no place', 0)", "prompts/bare.lua: no place"},
		{"object", "error({})", "prompts/object.lua: it raised an error that is no string"},
		{"nothing", "local x = 1",
		 "prompts/nothing.lua: it returns nothing; it must return a template string or lesh.prompt(...)"},
		{"module", "return '{gti}> '", "prompts/module.lua: main: unknown module 'gti' at byte 1 (did you mean 'git'?)"},
		{"template", "return '{path', '> '", "prompts/template.lua: main: "},
		{"second", "return '> ', '{gti}'", "prompts/second.lua: continuation: unknown module 'gti'"},
		{"segment", "return lesh.prompt.path()",
		 "prompts/segment.lua: expected lesh.prompt(...) or a template string, not a segment"},
		{"number", "return true",
		 "prompts/number.lua: expected lesh.prompt(...) or a template string, not boolean"},
	};
	for (const auto& one : files) {
		theme(one.name, one.code);
		const std::string got = error_of("lesh.prompt.preset('" + std::string{one.name} + "')");
		EXPECT_TRUE(got.starts_with("t:1: lesh.prompt.preset: " + std::string{one.says})) << got;
		EXPECT_EQ(drawn(prompts), before) << one.name;
		EXPECT_EQ(prompts.theme(), "candy") << one.name;
	}
	std::filesystem::create_directories(dir.file("config/lesh/prompts/folder.lua"));
	EXPECT_EQ(error_of("lesh.prompt.preset('folder')"),
	          "t:1: lesh.prompt.preset: prompts/folder.lua: cannot read");
	// What was built and never set does not stand in the way of the next one.
	theme("half", "local P = lesh.prompt\nlocal a = P.literal('a')\nerror('late')");
	EXPECT_NE(error_of("lesh.prompt.preset('half')").find("prompts/half.lua:3: late"), std::string::npos);
	ASSERT_TRUE(run("local P = lesh.prompt P.set(P(P.path(), '% '))")) << lua.last_error();
	EXPECT_EQ(drawn(prompts), "~/src/lesh% |> ");
}

TEST_F(LuaPromptPreset, WhatIsSetAfterwardsWins) {
	ASSERT_TRUE(run("lesh.prompt.preset('candy') lesh.prompt.set('mine> ')")) << lua.last_error();
	EXPECT_EQ(drawn(prompts), "mine> |> ");
	EXPECT_EQ(prompts.theme(), "");
	ASSERT_TRUE(run("lesh.prompt.preset('candy') lesh.prompt.set(nil, '.. ')")) << lua.last_error();
	EXPECT_EQ(prompts.theme(), "candy") << "the left prompt is still the theme's";
	prompts.use_default(surface_id::left);
	EXPECT_EQ(prompts.theme(), "");
}

TEST_F(LuaPromptPreset, AModuleMayNotReplaceThePromptItIsDrawnIn) {
	ASSERT_TRUE(run("lesh.prompt.module('swap', function()\n"
	                "  WHY = select(2, pcall(lesh.prompt.preset, 'candy')) return 'x' end)\n"
	                "lesh.prompt.set('{swap}> ')")) << lua.last_error();
	EXPECT_EQ(drawn(prompts), "x> |> ");
	ASSERT_TRUE(run("assert(WHY:find('lesh.prompt.preset is not available in a prompt module', 1, true), WHY)"))
		<< lua.last_error();
}

TEST_F(LuaPromptPreset, WithoutALineEditorItSaysSo) {
	lua.attach_editor(nullptr, nullptr);
	ASSERT_TRUE(run("local ok, why = lesh.prompt.preset('candy')\n"
	                "assert(ok == nil and why == 'no prompt engine (no line editor)', why)"))
		<< lua.last_error();
}

// A right side is a part of the prompt (#516): a theme brings its own or takes it off.
TEST_F(LuaPromptPreset, AThemeWithoutARightSideTakesItOff) {
	const auto right = [&] {
		(void)drawn(prompts);
		return std::string{prompts.right(surface_id::left)};
	};
	ASSERT_TRUE(run("lesh.prompt.set('> {right}old')")) << lua.last_error();
	EXPECT_EQ(right(), "old");
	ASSERT_TRUE(run("lesh.prompt.preset('candy')")) << lua.last_error();
	EXPECT_EQ(right(), "");
	theme("text", "return '> {right::transient}new'");
	theme("typed", "local P = lesh.prompt\nreturn P('> ', P.right({ type = 'transient' }), P.text('built'))");
	ASSERT_TRUE(run("lesh.prompt.preset('text')")) << lua.last_error();
	EXPECT_EQ(right(), "new");
	EXPECT_TRUE(prompts.right_transient(surface_id::left));
	ASSERT_TRUE(run("lesh.prompt.preset('typed')")) << lua.last_error();
	EXPECT_EQ(right(), "built");
	EXPECT_TRUE(prompts.right_transient(surface_id::left));
	ASSERT_TRUE(run("lesh.prompt.set('> ')")) << lua.last_error();
	EXPECT_EQ(right(), "");
	EXPECT_FALSE(prompts.right_transient(surface_id::left));
}

TEST_F(LuaPromptPreset, AReloadThatFailsPutsTheThemeBack) {
	const auto init = [&](std::string_view code) {
		std::filesystem::create_directories(dir.file("config/lesh"));
		std::ofstream{dir.file("config/lesh/init.lua")} << code;
	};
	theme("mine", "return 'mine> '");
	init("lesh.prompt.preset('mine')");
	ASSERT_TRUE(lua.run_init());
	ASSERT_TRUE(lua.last_error().empty()) << lua.last_error();
	lesh::tl::small_string error;
	init("lesh.prompt.preset('bira')\nerror('stop')");
	EXPECT_EQ(lua.reload(error, false), 2);
	EXPECT_EQ(drawn(prompts), "mine> |> ");
	EXPECT_EQ(prompts.theme(), "mine");
	EXPECT_TRUE(prompts.own_theme());
	init("lesh.prompt.preset('bira') -- and no error");
	EXPECT_EQ(lua.reload(error, false), 0) << error;
	EXPECT_EQ(prompts.theme(), "bira");
	EXPECT_FALSE(prompts.own_theme());
}

// --- `leshper prompt` ---------------------------------------------------------------

class UiPromptThemes : public ::testing::Test {
protected:
	lesh::testing::working_directory_guard back;
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state live;
	lesh::runtime::tree_walking_executor executor{pool, live};
	lesh::ui::lua_check_console console{
		live, lesh::lua::locations{dir.file(".config/lesh"), dir.file("cache/luac")},
		&lesh::leshnici::install_prompt_modules};

	void SetUp() override {
		live.set_lua_console(&console);
		std::filesystem::create_directories(dir.file("work/site/.git"));
		std::ofstream{dir.file("work/site/.git/HEAD")} << "ref: refs/heads/topic\n";
		ASSERT_EQ(executor.run_input("HOME=" + dir.dir() + " USER=ann HOST=box; cd " + dir.file("work/site")), 0);
	}
	void config(std::string_view name, std::string_view code) const {
		std::filesystem::create_directories(dir.file(".config/lesh/prompts"));
		std::ofstream{dir.file(".config/lesh/" + std::string{name})} << code;
	}
	std::string shown(std::string_view name) {
		lesh::tl::small_string out;
		lesh::tl::small_string error;
		return console.show_theme(name, out, error) == 0 ? std::string{out} : "error: " + std::string{error};
	}
	std::string command(const std::string& line, int status = 0) {
		::testing::internal::CaptureStdout();
		::testing::internal::CaptureStderr();
		EXPECT_EQ(executor.run_input(line), status) << line;
		std::fflush(stdout);
		return ::testing::internal::GetCapturedStdout() + ::testing::internal::GetCapturedStderr();
	}
};

TEST_F(UiPromptThemes, TheListHasTheShippedOnesAndTheUsers) {
	EXPECT_EQ(command("leshper prompt"),
	          "  lesh          the default: the folder and >\n"
	          "  robbyrussell  an arrow, red after a failure, the folder's name and the git branch\n"
	          "  ys            who, where, branch, time and exit status, then $ on a line of its own\n"
	          "  bira          two lines in a frame: who, where, branch; a failure on the right\n"
	          "  avit          the folder and the branch, then an arrow on a line of its own\n"
	          "  candy         who, the time, where and the branch, then -> %\n");
	config("prompts/zed.lua", "return '> '");
	config("prompts/bira.lua", "return '> '");
	const std::string list = command("leshper prompt");
	EXPECT_NE(list.find("  bira          two lines in a frame: who, where, branch; a failure on the right"
	                    " (your file of this name wins)\n"), std::string::npos) << list;
	EXPECT_TRUE(list.ends_with("  bira          ~/.config/lesh/prompts/bira.lua\n"
	                           "  zed           ~/.config/lesh/prompts/zed.lua\n")) << list;
}

TEST_F(UiPromptThemes, AThemeIsDrawnForTheCurrentFolder) {
	EXPECT_EQ(shown("lesh"), "~/work/site> \n");
	EXPECT_EQ(shown("robbyrussell"),
	          "\x1b[1;32m➜\x1b[0m  \x1b[1;36msite\x1b[0m \x1b[1;34mgit:(\x1b[0m\x1b[1;31mtopic\x1b[0m"
	          "\x1b[1;34m)\x1b[0m \n");
	char host[256] = {};
	ASSERT_EQ(::gethostname(host, sizeof host - 1), 0);
	const std::string box = std::string{host}.substr(0, std::string{host}.find('.'));
	EXPECT_EQ(shown("bira"), "╭─\x1b[1;32mann@\x1b[0m\x1b[1;32m" + box + "\x1b[0m \x1b[1;34m~/work/site\x1b[0m"
	                         " \x1b[33m‹\x1b[0m\x1b[33mtopic\x1b[0m\x1b[33m›\x1b[0m\n╰─\x1b[1m$\x1b[0m \n");
	EXPECT_EQ(shown("avit"), "\n\x1b[1;34m~/work/site\x1b[0m\x1b[32m topic\x1b[0m\n▶ \n");
	EXPECT_EQ(command("(exit 4); leshper prompt ys").find(" C:\x1b[31m4\x1b[0m\n") == std::string::npos, false);
	config("prompts/bira.lua", "return 'mine {path::short}> '");
	EXPECT_EQ(shown("bira"), "mine site> \n");
	EXPECT_FALSE(std::filesystem::exists(dir.file("cache"))) << "it writes no bytecode";
}

TEST_F(UiPromptThemes, TheRightSideStandsAtTheEdge) {
	config("prompts/right.lua", "return 'top\\n> {right}[r]'");
	ASSERT_EQ(executor.run_input("COLUMNS=20"), 0);
	EXPECT_EQ(shown("right"), "top\n>               [r]\n");
	ASSERT_EQ(executor.run_input("COLUMNS=6"), 0);
	EXPECT_EQ(shown("right"), "top\n> \n") << "no room";
}

TEST_F(UiPromptThemes, ShowingOneChangesNothing) {
	config("prompts/mine.lua",
	       "lesh.var.LEAKED = 'yes'\nlesh.cmd('LEAKED=yes; echo ran')\nlesh.alias.zz = 'echo z'\nreturn 'm> '");
	EXPECT_EQ(command("leshper prompt mine"), "m> \n");
	std::string_view value;
	EXPECT_FALSE(live.lookup("LEAKED", value));
	EXPECT_FALSE(live.lookup_alias("zz", value));
}

TEST_F(UiPromptThemes, AThemeMayUseAModuleThatInitLuaMakes) {
	config("prompts/mine.lua", "return '{path::short} {weather}> '");
	EXPECT_EQ(shown("mine"), "error: prompts/mine.lua: main: unknown module 'weather' at byte 15");
	config("init.lua", "lesh.prompt.module('weather', function() return 'sun' end)\nlesh.prompt.preset('mine')");
	EXPECT_EQ(shown("mine"), "site sun> \n");
}

TEST_F(UiPromptThemes, WhatIsWrongIsSaid) {
	EXPECT_EQ(shown("nope"),
	          "error: no theme 'nope' (there are: lesh, robbyrussell, ys, bira, avit, candy)");
	EXPECT_EQ(shown("../init"), "error: '../init' cannot name a theme");
	config("prompts/bad.lua", "return (");
	EXPECT_EQ(shown("bad"), "error: prompts/bad.lua:1: unexpected symbol near '<eof>'");
	EXPECT_NE(command("leshper prompt nope", 1).find("leshper: prompt: no theme 'nope'"), std::string::npos);
	EXPECT_NE(command("leshper prompt a b", 2).find("too many operands"), std::string::npos);
	EXPECT_NE(command("leshper prompt ''", 1).find("cannot name a theme"), std::string::npos);
	live.set_lua_console(nullptr);
	EXPECT_NE(command("leshper prompt", 1).find("no Lua in this shell"), std::string::npos);
}

TEST_F(UiPromptThemes, ACheckReadsTheThemeAndSaysWhatIsWrongInIt) {
	config("prompts/bad.lua", "return '{gti}'");
	config("init.lua", "lesh.prompt.preset('candy')");
	lesh::tl::small_string out;
	EXPECT_EQ(console.check({}, out), 0) << out;
	EXPECT_EQ(out, "init.lua: 1 prompt\n");
	config("init.lua", "lesh.prompt.preset('bad')");
	out.clear();
	EXPECT_EQ(console.check({}, out), 2);
	EXPECT_NE(out.find("init.lua:1: lesh.prompt.preset: prompts/bad.lua: main: unknown module 'gti' at byte 1"
	                   " (did you mean 'git'?)"), std::string::npos) << out;
}

} // namespace
