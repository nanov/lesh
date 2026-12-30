#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/panel.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/callbacks.h"
#include "lua/key_bindings.h"
#include "lua/lazy.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "lua/timers.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "ui/lua_check.h"
#include "ui/prompt/abi.h"
#include "ui/prompt/prompt.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>

// #540: the user's own plugins in `lesh.plugins`, and the rule for a load that raises,
// which `lesh.lazy` shares: it leaves nothing, and the next use tries again.

namespace {

using namespace lesh::leshper;

constexpr lesh::lua::prompt_abi kVerbs{
	&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg, &lesh_prompt_last_status,
	&lesh_prompt_set_surfaces, &lesh_prompt_save_surface, &lesh_prompt_save_module, &lesh_prompt_restore,
	&lesh_prompt_discard,
};

class lua_plugins : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	state s;
	lesh::ui::prompt::engine engine;

	void SetUp() override {
		lua.set_reporting(false);
		shell.mutable_opts().leshnici = true;
		context_of(s).actions().host_prompt = &engine;
		lua.attach_editor(&context_of(s).actions(), nullptr);
		lua.attach_prompt(&kVerbs);
	}

	lesh_registry& registry() { return context_of(s).actions(); }

	// Writes init.lua. Each version a test writes differs in length from the
	// last, so the bytecode cache cannot mistake one for the other.
	void init(std::string_view code) {
		std::filesystem::create_directories(dir.file("config/lesh"));
		std::ofstream{dir.file("config/lesh/init.lua")} << code;
	}

	void start(std::string_view code) {
		init(code);
		ASSERT_TRUE(lua.run_init());
		ASSERT_TRUE(lua.last_error().empty()) << lua.last_error();
	}

	lesh::tl::small_string error;
	int reload(std::string_view code) {
		init(code);
		return lua.reload(error, false);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	[[nodiscard]] std::string var(std::string_view name) const {
		std::string_view value;
		return shell.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}
	[[nodiscard]] std::string alias(std::string_view name) const {
		std::string_view value;
		return shell.lookup_alias(name, value) ? std::string{value} : std::string{"<none>"};
	}
	[[nodiscard]] bool exported(std::string_view name) {
		char out[256];
		size_t length = 0;
		return lesh_env_get(lesh::runtime::abi_handle(shell), name.data(), name.size(), out, sizeof out,
		                    &length)
		       == LESH_OK;
	}
	[[nodiscard]] std::string key(std::string_view map, std::uint32_t code) {
		std::uint32_t id = 0;
		if (lesh_keymap_id(&registry(), map.data(), map.size(), &id) != LESH_OK)
			return "<no keymap>";
		char out[128];
		size_t length = 0;
		if (lesh_keymap_lookup(&registry(), id, &code, 1, out, sizeof out, &length) != LESH_OK)
			return "<unbound>";
		return std::string{out, length};
	}
	[[nodiscard]] bool action_exists(std::string_view name) {
		std::uint32_t id = 0;
		return lesh_action_id(&registry(), name.data(), name.size(), &id) == LESH_OK;
	}
	[[nodiscard]] bool keymap_exists(std::string_view name) {
		std::uint32_t id = 0;
		return lesh_keymap_id(&registry(), name.data(), name.size(), &id) == LESH_OK;
	}
	void fire_precmd() {
		lesh_hook_event ev{};
		ev.event = LESH_HOOK_PRECMD;
		shell.run_hooks(ev);
	}
	// A Lua expression's value, as a string.
	std::string eval(std::string_view expression) {
		const std::string code = "lesh.var.EVAL_RESULT = tostring(" + std::string{expression} + ")";
		if (!run(code))
			return "<error: " + lua.last_error() + ">";
		return var("EVAL_RESULT");
	}
	// What the loop does at the prompt: wake the waits that are over, then
	// one resume per woken task.
	std::size_t settle() {
		const std::size_t woken = lua.bindings()->wake(std::chrono::steady_clock::now());
		for (std::size_t i = 0; i < woken; ++i)
			(void)context_of(s).loop().invoke(s, lesh::lua::kResumeAction, {});
		return woken;
	}
	// The Lua registry's entries: every reference lesh holds.
	[[nodiscard]] std::string registry_entries() {
		return eval("(function() local n = 0 for _ in pairs(debug.getregistry()) do n = n + 1 end"
		            " return n end)()");
	}
	void module(std::string_view name, std::string_view code) {
		std::filesystem::create_directories(dir.file("config/lesh/lua"));
		std::ofstream{dir.file("config/lesh/lua/" + std::string{name} + ".lua")} << code;
	}
	[[nodiscard]] std::size_t lua_key_actions() {
		std::size_t n = 0;
		char out[128];
		size_t length = 0;
		for (size_t i = 0; lesh_action_name(&registry(), i, out, sizeof out, &length) == LESH_OK; ++i)
			if (std::string_view{out, length}.starts_with("lua_key_"))
				++n;
		return n;
	}

	// `lua/plugins/<name>.lua`.
	void plugin(std::string_view name, std::string_view code) {
		std::filesystem::create_directories(dir.file("config/lesh/lua/plugins"));
		std::ofstream{dir.file("config/lesh/lua/plugins/" + std::string{name} + ".lua")} << code;
	}
	void press(char32_t codepoint) { (void)step(s, key_event::of(codepoint, {})); }
	std::string stderr_of(const std::function<void()>& f) {
		::testing::internal::CaptureStderr();
		f();
		return ::testing::internal::GetCapturedStderr();
	}
	// A line typed at the prompt: what it wrote to stderr, and its status in `status`.
	int status = 0;
	std::string line(std::string_view text) {
		return stderr_of([&] { status = executor.run_eval(text); });
	}
	[[nodiscard]] std::string text() const { return std::string{s.buffer.text()}; }
	std::string error_of(std::string_view code) {
		return run(code) ? "<no error>" : std::string{lua.last_error()};
	}
	std::string listed() {
		lesh::tl::small_string out;
		lua.lazy_modules()->list_plugins(out);
		return std::string{out};
	}
};

using LuaPlugins = lua_plugins;

constexpr char32_t ctrl_g = 0x07;
constexpr char32_t enter = 0x0d;
constexpr std::uint32_t kCtrlG = 'g' | LESH_KEY_CTRL;

// --- the four ways to load ------------------------------------------------------------

TEST_F(LuaPlugins, AKeyACommandAndAnEventLoadTheFileAndReachIt) {
	plugin("mything", "lesh.keymap.set('emacs', 'ctrl+g', function(buf) buf:insert('thing') end)");
	plugin("jump", "lesh.builtin('j', function(argv) lesh.var.JUMPED = argv[2] return 3 end)");
	plugin("tidy", "lesh.on('precmd', function() lesh.var.TIDY = (lesh.var.TIDY or '') .. 'x' end)");
	ASSERT_TRUE(run("lesh.plugins{ 'npm',\n"
	                "  mything = { keys = { 'ctrl+g' } },\n"
	                "  jump = { commands = { 'j' } },\n"
	                "  tidy = { events = { 'precmd' } } }"))
		<< lua.last_error();
	EXPECT_EQ(alias("npmg"), "npm install --global");
	EXPECT_EQ(lua.lazy_modules()->loaded(), 0u);
	EXPECT_EQ(listed(), "  jump     waits   command j\n"
	                    "  mything  waits   key ctrl+g\n"
	                    "  tidy     waits   event precmd\n");
	press(ctrl_g);
	EXPECT_EQ(text(), "thing");
	EXPECT_EQ(line("j here"), "");
	EXPECT_EQ(status, 3);
	EXPECT_EQ(var("JUMPED"), "here");
	fire_precmd();
	fire_precmd();
	EXPECT_EQ(var("TIDY"), "xx");
	EXPECT_EQ(listed(), "  jump     loaded  command j\n"
	                    "  mything  loaded  key ctrl+g\n"
	                    "  tidy     loaded  event precmd\n");
}

TEST_F(LuaPlugins, StartLoadsAtTheCallInTheOrderOfTheNames) {
	plugin("b", "lesh.var.ORDER = lesh.var.ORDER .. 'b'");
	plugin("a", "lesh.var.ORDER = 'a'");
	plugin("c", "error('no')");
	plugin("d", "lesh.var.ORDER = lesh.var.ORDER .. 'd'");
	const std::string err = stderr_of([&] {
		start("lesh.plugins{ d = { start = true }, b = { start = true }, c = { start = true },\n"
		      "  a = { start = true } }\n"
		      "lesh.var.ORDER = lesh.var.ORDER .. ' then init'");
	});
	EXPECT_EQ(var("ORDER"), "abd then init");
	EXPECT_TRUE(err.starts_with("lesh: plugin 'c' (init.lua:")) << err;
	EXPECT_TRUE(err.ends_with("): lua/plugins/c.lua:1: no\n")) << err;
	EXPECT_EQ(listed(), "  a  loaded  at startup\n  b  loaded  at startup\n"
	                    "  c  failed  at startup\n  d  loaded  at startup\n");
}

TEST_F(LuaPlugins, AFolderWithInitLuaIsAPluginToo) {
	std::filesystem::create_directories(dir.file("config/lesh/lua/plugins/big"));
	std::ofstream{dir.file("config/lesh/lua/plugins/big/init.lua")}
		<< "lesh.var.BIG = require('plugins.big.part')";
	std::ofstream{dir.file("config/lesh/lua/plugins/big/part.lua")} << "return 'part'";
	ASSERT_TRUE(run("lesh.plugins{ big = { start = true } }")) << lua.last_error();
	EXPECT_EQ(var("BIG"), "part");
	// An error names that file, or the one beside it that raised.
	std::ofstream{dir.file("config/lesh/lua/plugins/big/init.lua")} << "\nerror('init')";
	std::filesystem::copy(dir.file("config/lesh/lua/plugins/big"), dir.file("config/lesh/lua/plugins/other"));
	EXPECT_EQ(stderr_of([&] { (void)run("lesh.plugins{ other = { start = true } }"); }),
	          "lesh: plugin 'other' (t:1): lua/plugins/other/init.lua:2: init\n");
	std::filesystem::create_directories(dir.file("config/lesh/lua/plugins/third"));
	std::ofstream{dir.file("config/lesh/lua/plugins/third/init.lua")} << "require('plugins.third.part')";
	std::ofstream{dir.file("config/lesh/lua/plugins/third/part.lua")} << "\n\nerror('part')";
	EXPECT_EQ(stderr_of([&] { (void)run("lesh.plugins{ third = { start = true } }"); }),
	          "lesh: plugin 'third' (t:1): lua/plugins/third/part.lua:3: part\n");
}

// --- opts and setup -------------------------------------------------------------------

TEST_F(LuaPlugins, SetupGetsTheVeryTableAndAnEmptyOneWithoutOpts) {
	plugin("one", "return { setup = function(opts) seen = opts end }");
	plugin("two", "return { setup = function(opts) empty = type(opts) == 'table' and next(opts) == nil end }");
	plugin("three", "lesh.var.THREE = 'no table'");
	module("lib", "return { setup = function(opts) lib = opts end }");
	ASSERT_TRUE(run("given = { width = 40 }\n"
	                "lesh.plugins{ one = { start = true, opts = given }, two = { start = true },\n"
	                "  three = { start = true } }\n"
	                "lesh.lazy{ module = 'lib', commands = { 'lib' }, opts = given }"))
		<< lua.last_error();
	(void)line("lib");
	EXPECT_EQ(eval("rawequal(seen, given)"), "true");
	EXPECT_EQ(eval("empty"), "true");
	EXPECT_EQ(eval("rawequal(lib, given)"), "true");
	EXPECT_EQ(var("THREE"), "no table");
}

TEST_F(LuaPlugins, OptsWithNobodyToTakeThemIsAnErrorOfTheLoad) {
	plugin("deaf", "lesh.alias.deaf = 'x'");
	const std::string err = stderr_of([&] {
		ASSERT_TRUE(run("lesh.plugins{ deaf = { start = true, opts = {} } }")) << lua.last_error();
	});
	EXPECT_NE(err.find("returns no table with a setup function"), std::string::npos) << err;
	EXPECT_EQ(alias("deaf"), "<none>");
}

TEST_F(LuaPlugins, AfterAReloadSetupGetsTheNewTable) {
	plugin("one", "return { setup = function(opts) lesh.var.WIDTH = opts.width end }");
	start("lesh.plugins{ one = { start = true, opts = { width = '40' } } }");
	EXPECT_EQ(var("WIDTH"), "40");
	EXPECT_EQ(reload("lesh.plugins{ one = { start = true, opts = { width = '100' } } }"), 0) << error;
	EXPECT_EQ(var("WIDTH"), "100");
}

// --- wrong entries --------------------------------------------------------------------

TEST_F(LuaPlugins, AWrongEntryRaisesAndNothingOfTheCallApplies) {
	EXPECT_EQ(error_of("lesh.plugins{ 'git',\n mything = {} }").substr(3),
	          ": lesh.plugins: mything: say when to load it: keys, commands, events or start = true");
	EXPECT_NE(error_of("lesh.plugins{ m = { start = true, keys = { 'ctrl+g' } } }").find("so it takes no keys"),
	          std::string::npos);
	EXPECT_NE(error_of("lesh.plugins{ m = { key = { 'ctrl+g' }, start = true } }")
	              .find("t:1: lesh.plugins: m: unknown field 'key' (did you mean 'keys'?)"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_EQ(error_of("lesh.plugins{ m = { events = { 'chpdw' } } }"),
	          "t:1: lesh.plugins: m: unknown event 'chpdw' (did you mean 'chpwd'?)");
	EXPECT_EQ(error_of("lesh.plugins{ 'git', a = { commands = { 'zaa' } }, m = { commands = { 'cd' } } }"),
	          "t:1: lesh.plugins: m: cd: is a shell builtin and cannot be replaced");
	for (const char* const wrong :
	     {"lesh.plugins{ m = true }", "lesh.plugins{ ['../m'] = { start = true } }",
	      "lesh.plugins{ m = { start = 'yes' } }", "lesh.plugins{ m = { start = true, opts = 1 } }",
	      "lesh.plugins{ m = { keys = 'ctrl+g' } }", "lesh.plugins{ m = { keys = { true } } }",
	      "lesh.plugins{ m = { commands = { 'a b' } } }", "lesh.plugins{ m = { commands = { { 'a', runs = 1 } } } }"})
		EXPECT_TRUE(error_of(wrong).starts_with("t:1: lesh.plugins: ")) << wrong << ": " << error_of(wrong);
	EXPECT_EQ(alias("gst"), "<none>");
	EXPECT_EQ(line("zaa 2>/dev/null"), "");
	EXPECT_EQ(status, 127);
	EXPECT_EQ(lua.lazy_modules()->specs(), 0u);
	EXPECT_EQ(lua.bindings()->attached_journal(), nullptr);
}

TEST_F(LuaPlugins, TwoForOneKeyOrCommandIsAnErrorThatNamesBothAndTwoForOneEventIsNone) {
	plugin("a", "lesh.on('precmd', function() lesh.var.A = 'a' end)");
	plugin("b", "lesh.on('precmd', function() lesh.var.B = 'b' end)");
	EXPECT_EQ(error_of("lesh.plugins{ b = { keys = { 'ctrl+g' } }, a = { keys = { 'ctrl+t', 'ctrl+g' } } }"),
	          "t:1: lesh.plugins: the key 'ctrl+g' is given to both 'a' and 'b'");
	EXPECT_EQ(error_of("lesh.plugins{ b = { commands = { 'j' } }, a = { commands = { 'j' } } }"),
	          "t:1: lesh.plugins: the command 'j' is given to both 'a' and 'b'");
	// In two calls as well; and one name twice.
	EXPECT_EQ(error_of("lesh.plugins{ b = { commands = { 'j' } } }\nlesh.plugins{ a = { commands = { 'j' } } }"),
	          "t:2: lesh.plugins: the command 'j' is given to both 'a' and 'b'");
	EXPECT_EQ(error_of("lesh.plugins{ b = { start = true } }"),
	          "t:1: lesh.plugins: b: is already a plugin (t:1)");
	EXPECT_EQ(lua.lazy_modules()->specs(), 1u);
	ASSERT_TRUE(run("lesh.plugins{ c = { events = { 'precmd' } }, a = { events = { 'precmd' } } }")) << lua.last_error();
	plugin("c", "lesh.on('precmd', function() lesh.var.C = 'c' end)");
	fire_precmd();
	EXPECT_EQ(var("A") + var("C"), "ac");
}

// A new lesh may bring a pack of a name that the user's file has had for years.
TEST_F(LuaPlugins, APacksNameIsReportedAndTheRestOfTheConfigGoesOn) {
	plugin("git", "lesh.var.MINE = 'loaded'");
	plugin("other", "lesh.var.OTHER = 'loaded'");
	const std::string err = stderr_of([&] {
		start("lesh.plugins{ 'npm', git = { start = true }, other = { start = true } }\nlesh.var.REST = 'ran'");
	});
	EXPECT_EQ(err, "lesh: init.lua:1: lesh.plugins: git is a pack of lesh; give your plugin another name "
	               "than lua/plugins/git.lua\n");
	EXPECT_EQ(var("REST"), "ran");
	EXPECT_EQ(var("OTHER"), "loaded");
	EXPECT_EQ(var("MINE"), "<unset>");
	EXPECT_EQ(alias("gst"), "<none>");
	EXPECT_EQ(alias("npmg"), "npm install --global");
	ASSERT_TRUE(run("lesh.plugins{ git = {} }"));
	EXPECT_EQ(alias("gst"), "git status");
	EXPECT_NE(error_of("lesh.plugins{ gti = {} }").find("no pack 'gti' (did you mean 'git'?)"), std::string::npos);
}

TEST_F(LuaPlugins, IsConfigOnlyAndAPackIsNot) {
	ASSERT_TRUE(run("lesh.on('precmd', function()\n"
	                "  ok, err = pcall(lesh.plugins, { mine = { start = true } })\n"
	                "  lesh.plugins{ 'npm' }\n"
	                "end)"));
	fire_precmd();
	EXPECT_EQ(eval("ok"), "false");
	EXPECT_NE(eval("err").find("only while a config loads"), std::string::npos) << eval("err");
	EXPECT_EQ(alias("npmg"), "npm install --global");
}

// --- a load that raises ---------------------------------------------------------------

// Everything a file can write, then an error: nothing of it is left. Twice in a row, and
// then with the file corrected.
TEST_F(LuaPlugins, AFailedLoadLeavesNothingAndTheNextOneIsWhole) {
	ASSERT_TRUE(run("lesh.alias.held = 'before'\nlesh.var.KEPT = 'before'\nlesh.env.SHOWN = 'before'\n"
	                "lesh.opt.noclobber = false\nlesh.abbr.gs = 'before'\n"
	                "lesh.keymap.set('emacs', 'ctrl+t', 'end_of_line')\n"
	                "lesh.action{ name = 'mine', run = function() lesh.var.MINE = 'before' end }\n"
	                "lesh.builtin('kept', function() return 7 end)\n"
	                "hook = lesh.on('precmd', function() lesh.var.HOOKS = (lesh.var.HOOKS or '') .. 'h' end)\n"
	                "tick = lesh.timer(100000, function() end)\n"
	                "lesh.complete{ menu = 'list' }\n"
	                "lesh.plugins{ m = { keys = { 'ctrl+g' }, commands = { 'm' } } }"))
		<< lua.last_error();
	const std::string writes =
		"lesh.alias{ held = 'after', new = 'after' }\nlesh.alias.new = 'again'\nlesh.var.KEPT = 'after'\n"
		"lesh.env.SHOWN = 'after'\nlesh.env.NEW = 'after'\nlesh.opt.noclobber = true\n"
		"lesh.abbr.gs = 'after'\nlesh.abbr.gc = 'after'\n"
		"lesh.keymap.set('emacs', 'ctrl+t', 'beginning_of_line')\n"
		"lesh.keymap.set('emacs', 'ctrl+g', function(buf) buf:insert('m') end)\n"
		"local map = lesh.keymap.new('mmap')\nlesh.keymap.set('mmap', 'x', 'end_of_line')\n"
		"lesh.action{ name = 'mine', run = function() lesh.var.MINE = 'after' end }\n"
		"lesh.action{ name = 'fresh', run = function() end }\n"
		"lesh.builtin('kept', function() return 8 end)\nlesh.builtin('m', function() return 9 end)\n"
		"hook:close()\nlesh.on('precmd', function() lesh.var.HOOKS = (lesh.var.HOOKS or '') .. 'n' end)\n"
		"tick:close()\nmade = lesh.timer(100000, function() end)\n"
		"lesh.complete{ menu = 'popup' }\nlesh.reactor{ name = 'mreactor', events = { 'buffer_changed' }, run = function() end }\n"
		"lesh.complete.provider('mtool', function() end)\n"
		"lesh.prompt.module('mmodule', function() end)\n"
		"require('mlib')\n";
	module("mlib", "lesh.alias.fromlib = 'lib'");
	const auto expect_before = [&] {
		EXPECT_EQ(alias("held"), "before");
		EXPECT_EQ(alias("new"), "<none>");
		EXPECT_EQ(alias("fromlib"), "<none>");
		EXPECT_EQ(var("KEPT"), "before");
		EXPECT_EQ(var("SHOWN"), "before");
		EXPECT_EQ(var("NEW"), "<unset>");
		EXPECT_FALSE(shell.opts().no_clobber);
		EXPECT_EQ(eval("lesh.abbr.gs"), "before");
		EXPECT_EQ(eval("lesh.abbr.gc"), "nil");
		EXPECT_EQ(key("emacs", 't' | LESH_KEY_CTRL), "end_of_line");
		EXPECT_TRUE(key("emacs", kCtrlG).starts_with("lazy_key_"));
		EXPECT_FALSE(keymap_exists("mmap"));
		EXPECT_FALSE(action_exists("fresh"));
		(void)context_of(s).loop().invoke(s, "mine", {});
		EXPECT_EQ(var("MINE"), "before");
		(void)line("kept");
		EXPECT_EQ(status, 7);
		ASSERT_TRUE(run("lesh.var.HOOKS = ''"));
		fire_precmd();
		EXPECT_EQ(var("HOOKS"), "h");
		EXPECT_EQ(eval("tick:alive()"), "true");
		EXPECT_EQ(eval("made:alive()"), "false");
		EXPECT_EQ(eval("lesh.complete.menu"), "list");
		std::int32_t there = 0;
		lesh_reactor_fn fn = nullptr;
		void* userdata = nullptr;
		std::uint32_t mask = 0;
		there = lesh_reactor_lookup(&registry(), "mreactor", &fn, &userdata, &mask);
		EXPECT_EQ(there, LESH_ERR_NOTFOUND);
		EXPECT_EQ(lua.bindings()->attached_journal(), nullptr);
	};
	for (int turn = 0; turn < 2; ++turn) {
		SCOPED_TRACE(turn);
		plugin("m", writes + std::string(static_cast<std::size_t>(turn), ' ') + "error('kaput')");
		const std::string err = turn == 0 ? line("m") : stderr_of([&] { press(ctrl_g); });
		EXPECT_NE(err.find("lesh: plugin 'm' (t:12): lua/plugins/m.lua:"), std::string::npos) << err;
		EXPECT_NE(err.find(": kaput\n"), std::string::npos) << err;
		EXPECT_EQ(std::ranges::count(err, '\n'), 1) << err;
		if (turn == 0)
			EXPECT_EQ(status, 1);
		EXPECT_EQ(text(), "");
		expect_before();
	}
	EXPECT_EQ(listed(), "  m  failed  key ctrl+g, command m\n");
	plugin("m", writes + "lesh.var.WHOLE = 'yes'");
	EXPECT_EQ(line("m"), "");
	EXPECT_EQ(status, 9);
	press(ctrl_g);
	EXPECT_EQ(text(), "m");
	EXPECT_EQ(var("WHOLE"), "yes");
	EXPECT_EQ(alias("fromlib"), "lib");
	EXPECT_EQ(alias("held"), "after");
	EXPECT_EQ(alias("new"), "again");
	EXPECT_EQ(eval("lesh.complete.menu"), "popup");
	EXPECT_EQ(eval("tick:alive()"), "false");
	EXPECT_EQ(listed(), "  m  loaded  key ctrl+g, command m\n");
}

TEST_F(LuaPlugins, FailedLoadsKeepNothingOfTheirOwn) {
	ASSERT_TRUE(run("lesh.plugins{ m = { commands = { 'm' } } }"));
	plugin("m", "lesh.alias.x = 'y'\nlesh.keymap.set('emacs', 'ctrl+t', function() end)\n"
	            "lesh.on('precmd', function() end)\nlesh.builtin('m', function() end)\n"
	            "lesh.timer(1000, function() end)\nerror('no')");
	(void)line("m");
	(void)line("m");
	ASSERT_TRUE(run("collectgarbage()"));
	const std::string before = registry_entries();
	const std::size_t actions = lua_key_actions();
	for (int i = 0; i < 20; ++i)
		(void)line("m");
	EXPECT_EQ(registry_entries(), before);
	EXPECT_EQ(lua_key_actions(), actions);
}

TEST_F(LuaPlugins, AMissingFileIsSaidInOneLineAtEachUse) {
	ASSERT_TRUE(run("lesh.plugins{ gone = { commands = { 'gone' } } }"));
	for (int turn = 0; turn < 2; ++turn) {
		const std::string err = line("gone");
		EXPECT_EQ(err, "lesh: plugin 'gone' (t:1): there is no file " + dir.file("config/lesh/lua/plugins/gone.lua")
		                   + "\n");
		EXPECT_EQ(status, 1);
	}
	plugin("gone", "lesh.builtin('gone', function() return 0 end)");
	EXPECT_EQ(line("gone"), "");
	EXPECT_EQ(status, 0);
}

TEST_F(LuaPlugins, AnErrorsTextIsOneCleanLine) {
	plugin("m", "error('\\27[2Jone\\n\\ttwo\\r\\0three\\127\\194\\155 ' .. ('\\195\\188'):rep(4000), 0)");
	ASSERT_TRUE(run("lesh.plugins{ m = { commands = { 'm' } } }"));
	const std::string err = line("m");
	EXPECT_TRUE(err.starts_with("lesh: plugin 'm' (t:1): [2Jone two three \xC3\xBC")) << err.substr(0, 80);
	EXPECT_TRUE(err.ends_with("\xC3\xBC...\n")) << err;
	EXPECT_LT(err.size(), 460u);
	EXPECT_EQ(std::ranges::count(err, '\n'), 1);
	for (const char c : err)
		EXPECT_TRUE(c == '\n' || static_cast<unsigned char>(c) >= ' ') << static_cast<int>(c);
	EXPECT_EQ(err.find("\xC2\x9B"), std::string::npos);
}

TEST_F(LuaPlugins, AnEventThatFailsWaitsNoMoreUntilAReload) {
	plugin("m", "error('no')");
	const std::string config = "lesh.plugins{ m = { events = { 'precmd' }, commands = { 'm' } } }";
	start(config);
	EXPECT_NE(stderr_of([&] { fire_precmd(); }).find(": no\n"), std::string::npos);
	EXPECT_EQ(stderr_of([&] { fire_precmd(); }), "");
	// Its command still tries.
	EXPECT_NE(line("m").find(": no\n"), std::string::npos);
	EXPECT_EQ(reload(config + " "), 0) << error;
	EXPECT_NE(stderr_of([&] { fire_precmd(); }).find(": no\n"), std::string::npos);
	EXPECT_EQ(stderr_of([&] { fire_precmd(); }), "");
	plugin("m", "lesh.on('precmd', function() lesh.var.ON = 'on' end)");
	EXPECT_EQ(reload(config + "  "), 0) << error;
	fire_precmd();
	EXPECT_EQ(var("ON"), "on");
}

// THE USER MUST GET HIS PROMPT BACK: a plugin on Enter, Ctrl-J, Ctrl-C, Ctrl-D,
// Backspace or on a character runs what the key ran before; any other key does nothing.
TEST_F(LuaPlugins, AKeyThatThePromptNeedsRunsWhatItRanBefore) {
	plugin("m", "error('no')");
	ASSERT_TRUE(run("lesh.action{ name = 'before', run = function() n = (n or 0) + 1 end }\n"
	                "for _, k in ipairs{ 'enter', 'ctrl+j', 'ctrl+c', 'ctrl+d', 'ctrl+h', 'backspace', 'ctrl+g', 'alt+x' } do\n"
	                "  lesh.keymap.set('emacs', k, 'before')\nend\n"
	                "lesh.plugins{ m = { keys = { 'enter', 'ctrl+j', 'ctrl+c', 'ctrl+d', 'ctrl+h', 'backspace', 'a', 'space',\n"
	                "  'ctrl+g', 'alt+x' } } }"))
		<< lua.last_error();
	int said = 0;
	const auto hit = [&](const key_event& one) {
		const std::string err = stderr_of([&] { (void)step(s, one); });
		said += err.find(": no\n") != std::string::npos;
		return eval("n or 0");
	};
	EXPECT_EQ(hit(key_event::of(enter, {})), "1");
	EXPECT_EQ(hit(key_event::of(U'\n', {})), "2");
	EXPECT_EQ(hit(key_event::of(char32_t{3}, {})), "3");
	EXPECT_EQ(hit(key_event::of(char32_t{4}, {})), "4");
	EXPECT_EQ(hit(key_event::of(char32_t{8}, {})), "5");
	EXPECT_EQ(hit(key_event::of(U'\x7f', {})), "6");
	EXPECT_EQ(hit(key_event::of(U'a', {})), "6");
	EXPECT_EQ(hit(key_event::of(U' ', {})), "6");
	EXPECT_EQ(text(), "a ");
	EXPECT_EQ(hit(key_event::of(ctrl_g, {})), "6");
	EXPECT_EQ(hit(key_event::of(U'x', {.alt = true})), "6");
	EXPECT_EQ(text(), "a ");
	EXPECT_EQ(said, 10);
}

// The first of several keys is not locked out: it only waits for the next one.
TEST_F(LuaPlugins, TheFirstKeyOfASequenceGoesOnWorkingWhileTheFileIsBroken) {
	plugin("m", "error('no')");
	ASSERT_TRUE(run("lesh.action{ name = 'one', run = function() lesh.var.RAN = (lesh.var.RAN or '') .. '1' end }\n"
	                "lesh.action{ name = 'two', run = function() lesh.var.RAN = (lesh.var.RAN or '') .. '2' end }\n"
	                "lesh.keymap.set('vi_command', 'g', 'one')\nlesh.keymap.set('vi_command', 'g g', 'two')\n"
	                "lesh.plugins{ m = { keys = { { 'vi_command', 'g t' } } } }"))
		<< lua.last_error();
	s.keymaps.set_mode("vi_command");
	for (int turn = 0; turn < 2; ++turn) {
		ASSERT_TRUE(run("lesh.var.RAN = ''"));
		EXPECT_EQ(stderr_of([&] { press(U'g'); press(U'g'); press(U'g'); press(U'l'); }), "");
		EXPECT_EQ(var("RAN"), "21");
		EXPECT_NE(stderr_of([&] { press(U'g'); press(U't'); }).find(": no\n"), std::string::npos);
		EXPECT_EQ(var("RAN"), "21");
	}
}

// `lesh.lazy` has the same rule: the next press loads the corrected file.
TEST_F(LuaPlugins, ALazyModuleThatRaisedIsTriedAgain) {
	module("late", "lesh.alias.late = 'x'\nerror('no')");
	ASSERT_TRUE(run("lesh.lazy{ module = 'late', keys = { 'ctrl+g' }, commands = { 'late' } }"));
	EXPECT_NE(stderr_of([&] { press(ctrl_g); }).find("lazy module 'late': lua/late.lua:2: no"), std::string::npos);
	EXPECT_NE(line("late").find("lua/late.lua:2: no"), std::string::npos);
	EXPECT_EQ(status, 1);
	EXPECT_EQ(alias("late"), "<none>");
	module("late", "lesh.keymap.set('emacs', 'ctrl+g', function(buf) buf:insert('late') end)");
	press(ctrl_g);
	EXPECT_EQ(text(), "late");
}

// --- what a failed load must leave to others ------------------------------------------

// A load cannot wait, and no timer runs while it does: what writes beside it is what it
// starts itself. Shell code, a Lua builtin of the user's that it calls, and another
// plugin's load keep what they wrote over it.
TEST_F(LuaPlugins, ALoadCannotWait) {
	plugin("m", "local ok, why = pcall(lesh.sleep, 1)\nlesh.var.SLEEP = tostring(ok) .. ': ' .. why\n"
	            "local ran, what = pcall(coroutine.yield)\nlesh.var.YIELD = tostring(ran)");
	ASSERT_TRUE(run("lesh.plugins{ m = { commands = { 'm' } } }"));
	(void)line("m 2>/dev/null");
	EXPECT_TRUE(var("SLEEP").starts_with("false: ")) << var("SLEEP");
	EXPECT_EQ(var("YIELD"), "false");
}

TEST_F(LuaPlugins, WhatSomebodyElseWroteOverAFailedLoadStays) {
	plugin("other", "lesh.alias{ x = 'other', y = 'other' }\nlesh.keymap.set('emacs', 'ctrl+t', 'accept_other')\n"
	                "lesh.builtin('shared', function() return 5 end)\nlesh.builtin('other', function() end)\n"
	                "lesh.action{ name = 'act', run = function() lesh.var.ACT = 'other' end }\n"
	                "lesh.keymap.set('madeby', 'x', 'act')\nlesh.abbr.ab = 'other'\nrequire('shared_lib')");
	module("shared_lib", "libs = (libs or 0) + 1");
	plugin("m", "lesh.alias{ x = 'm', y = 'm', z = 'm', h = 'm', s = 'm' }\nlesh.var.V = 'm'\n"
	            "lesh.opt.noclobber = true\nlesh.keymap.set('emacs', 'ctrl+t', 'end_of_line')\n"
	            "lesh.builtin('shared', function() return 4 end)\nlesh.abbr.ab = 'm'\nlesh.abbr.ac = 'm'\n"
	            "lesh.action{ name = 'act', run = function() lesh.var.ACT = 'm' end }\n"
	            "lesh.keymap.new('madeby')\nlesh.keymap.new('alone')\n"
	            "lesh.cmd('other')\nlesh.cmd('alias s=shell; V=shell')\nlesh.cmd('mine')\n"
	            "error('no')");
	ASSERT_TRUE(run("lesh.action{ name = 'accept_other', run = function() end }\n"
	                "lesh.on('precmd', function() end)\n"
	                "lesh.builtin('mine', function() lesh.alias.h = 'mine' lesh.opt.noclobber = false end)\n"
	                "lesh.plugins{ m = { commands = { 'm' } }, other = { commands = { 'other' } } }"))
		<< lua.last_error();
	EXPECT_NE(line("m").find(": no\n"), std::string::npos);
	EXPECT_EQ(alias("x"), "other");
	EXPECT_EQ(alias("y"), "other");
	EXPECT_EQ(alias("z"), "<none>");
	EXPECT_EQ(alias("h"), "mine");
	EXPECT_EQ(alias("s"), "shell");
	EXPECT_EQ(var("V"), "shell");
	EXPECT_EQ(key("emacs", 't' | LESH_KEY_CTRL), "accept_other");
	(void)line("shared");
	EXPECT_EQ(status, 5);
	(void)context_of(s).loop().invoke(s, "act", {});
	EXPECT_EQ(var("ACT"), "other");
	EXPECT_TRUE(keymap_exists("madeby"));
	EXPECT_FALSE(keymap_exists("alone"));
	EXPECT_EQ(eval("lesh.abbr.ab"), "other");
	EXPECT_EQ(eval("lesh.abbr.ac"), "nil");
	EXPECT_EQ(listed(), "  m      failed  command m\n  other  loaded  command other\n");
	// The library that `other` required is still required.
	EXPECT_EQ(eval("(require('shared_lib') and libs)"), "1");
}

// --- a reload -------------------------------------------------------------------------

TEST_F(LuaPlugins, AReloadTakesBackWhatItsFileMadeAndReadsItAgain) {
	const std::string first = "lesh.plugins{ m = { keys = { 'ctrl+g' }, commands = { 'm' } }, w = { keys = { 'ctrl+x' } } }";
	const std::string made =
		"lesh.keymap.set('emacs', 'ctrl+g', function(buf) buf:insert('1') end)\n"
		"lesh.keymap.set('emacs', 'ctrl+t', function(buf) buf:insert('t') end)\n"
		"lesh.builtin('m', function() return 4 end)\nlesh.builtin('extra', function() return 5 end)\n"
		"lesh.on('precmd', function() lesh.var.HOOKS = (lesh.var.HOOKS or '') .. 'h' end)\n"
		"timers = timers or {}; timers[#timers + 1] = lesh.timer(100000, function() end)\n"
		"lesh.action{ name = 'made', run = function() end }\n"
		"lesh.alias.stays = 'yes'\n";
	plugin("m", made);
	const std::string ctrl_t = key("emacs", 't' | LESH_KEY_CTRL);
	const std::string ctrl_x = key("emacs", 'x' | LESH_KEY_CTRL);
	start(first);
	(void)line("m");
	EXPECT_EQ(status, 4);
	fire_precmd();
	EXPECT_EQ(var("HOOKS"), "h");

	// A config that raises changes nothing, twice.
	for (int turn = 0; turn < 2; ++turn) {
		EXPECT_EQ(reload("lesh.plugins{ m = { start = true } }\nerror('no" + std::string(static_cast<std::size_t>(turn), 'o') + "')"), 2);
		(void)line("m");
		EXPECT_EQ(status, 4);
		(void)line("extra");
		EXPECT_EQ(status, 5);
		ASSERT_TRUE(run("lesh.var.HOOKS = ''"));
		fire_precmd();
		EXPECT_EQ(var("HOOKS"), "h");
		EXPECT_EQ(eval("timers[1]:alive()"), "true");
		EXPECT_TRUE(action_exists("made"));
		EXPECT_TRUE(key("emacs", 't' | LESH_KEY_CTRL).starts_with("lua_key_"));
		EXPECT_TRUE(key("emacs", 'x' | LESH_KEY_CTRL).starts_with("lazy_key_"));
		EXPECT_EQ(listed(), "  m  loaded  key ctrl+g, command m\n  w  waits   key ctrl+x\n");
	}

	// The same again, and it waits: with the new file, once.
	plugin("m", made + "lesh.var.AGAIN = 'yes'");
	EXPECT_EQ(reload(first + "\n"), 0) << error;
	EXPECT_EQ(key("emacs", 't' | LESH_KEY_CTRL), ctrl_t);
	EXPECT_FALSE(action_exists("made"));
	EXPECT_EQ(eval("timers[1]:alive()"), "false");
	EXPECT_EQ(alias("stays"), "yes");
	(void)line("extra 2>/dev/null");
	EXPECT_EQ(status, 127);
	ASSERT_TRUE(run("lesh.var.HOOKS = ''"));
	fire_precmd();
	EXPECT_EQ(var("HOOKS"), "");
	EXPECT_EQ(listed(), "  m  waits   key ctrl+g, command m\n  w  waits   key ctrl+x\n");
	(void)line("m");
	EXPECT_EQ(status, 4);
	EXPECT_EQ(var("AGAIN"), "yes");
	fire_precmd();
	EXPECT_EQ(var("HOOKS"), "h");

	// Not named any more: all of it is gone, the waiting one's key too.
	EXPECT_EQ(reload("lesh.var.NONE = '1'"), 0) << error;
	EXPECT_EQ(listed(), "");
	EXPECT_EQ(key("emacs", 't' | LESH_KEY_CTRL), ctrl_t);
	EXPECT_EQ(key("emacs", 'x' | LESH_KEY_CTRL), ctrl_x);
	(void)line("m 2>/dev/null");
	EXPECT_EQ(status, 127);
	EXPECT_EQ(lua.lazy_modules()->specs(), 0u);
}

// A PLUGIN THAT RELOADS THE CONFIG at its first use: the reload takes the plugin back while
// its trigger, and what ran it, are still on the stack. Twice, and the new one answers.
TEST_F(LuaPlugins, AReloadFromThePluginsOwnFirstUseLeavesTheNewOneWaiting) {
	const std::string config =
		"lesh.plugins{ c = { commands = { 'c' } }, k = { keys = { 'ctrl+g' } }, e = { events = { 'precmd' } } }";
	const auto file = [&](std::string_view name, std::string_view generation) {
		const std::string body = "lesh.var.RAN = '" + std::string{name} + std::string{generation} + "'\n"
		                         "  assert(lesh.reload())\n  collectgarbage()\n"
		                         "  lesh.var.AFTER = '" + std::string{generation} + "'\n";
		plugin(name, name == "c"   ? "lesh.builtin('c', function()\n" + body + "return 6 end)"
		             : name == "k" ? "lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n" + body + "end)"
		                           : "lesh.on('precmd', function()\n" + body + "end)");
	};
	for (const char* const name : {"c", "k", "e"})
		file(name, "1");
	start(config);
	const auto use = [&](std::string_view name) {
		return stderr_of([&] {
			if (name == "c")
				status = executor.run_eval("c");
			else if (name == "k")
				press(ctrl_g);
			else
				fire_precmd();
		});
	};
	for (const char* const name : {"c", "k", "e"}) {
		SCOPED_TRACE(name);
		for (const char* const generation : {"1", "2", "3"}) {
			file(name, generation);
			EXPECT_EQ(use(name), "");
			EXPECT_EQ(var("RAN"), std::string{name} + generation);
			EXPECT_EQ(var("AFTER"), generation);
			EXPECT_EQ(lua.lazy_modules()->specs(), 3u);
			EXPECT_EQ(lua.lazy_modules()->loaded(), 0u);
		}
		if (name == std::string_view{"c"})
			EXPECT_EQ(status, 6);
	}
	// And one whose reload names no plugin any more.
	plugin("c", "lesh.builtin('c', function() assert(lesh.reload()) return 5 end)");
	init("lesh.var.NONE = '1'");
	EXPECT_EQ(use("c"), "");
	EXPECT_EQ(status, 5);
	EXPECT_EQ(lua.lazy_modules()->specs(), 0u);
	(void)line("c 2>/dev/null");
	EXPECT_EQ(status, 127);
}

// `lesh.reload()` in the file itself is refused, and that is an error of the load.
TEST_F(LuaPlugins, AReloadFromTheFileItselfIsRefused) {
	plugin("m", "assert(lesh.reload())");
	start("lesh.plugins{ m = { commands = { 'm' } } }");
	EXPECT_NE(line("m").find("lesh.reload"), std::string::npos);
	EXPECT_EQ(status, 1);
	EXPECT_EQ(lua.lazy_modules()->specs(), 1u);
}

TEST_F(LuaPlugins, AKeyThatSomebodyBoundSinceIsNotTakenBack) {
	plugin("m", "lesh.keymap.set('emacs', 'ctrl+t', 'end_of_line')\nlesh.builtin('m', function() end)");
	start("lesh.plugins{ m = { commands = { 'm' } } }");
	(void)line("m");
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+t', 'beginning_of_line')"));
	EXPECT_EQ(reload("lesh.plugins{ 'npm' }"), 0) << error;
	EXPECT_EQ(key("emacs", 't' | LESH_KEY_CTRL), "beginning_of_line");
}

TEST_F(LuaPlugins, ReloadsKeepNothingOfTheOldOnes) {
	plugin("m", "lesh.keymap.set('emacs', 'ctrl+t', function() end)\nlesh.on('precmd', function() end)\n"
	            "lesh.builtin('m', function() end)\nreturn { setup = function() end }");
	start("lesh.plugins{ m = { start = true, opts = {} } }");
	const auto again = [&](std::size_t n) {
		EXPECT_EQ(reload("lesh.plugins{ m = { start = true, opts = {} } }" + std::string(n, ' ')), 0) << error;
		EXPECT_EQ(reload("lesh.plugins{ m = { start = true, opts = {} } }error('x')" + std::string(n, ' ')), 2);
	};
	for (std::size_t i = 1; i < 4; ++i)
		again(i);
	ASSERT_TRUE(run("collectgarbage()"));
	const std::string before = registry_entries();
	const std::size_t actions = lua_key_actions();
	for (std::size_t i = 4; i < 14; ++i)
		again(i);
	EXPECT_EQ(registry_entries(), before);
	EXPECT_EQ(lua_key_actions(), actions);
	EXPECT_EQ(lua.lazy_modules()->specs(), 1u);
}

// A start plugin that raises inside a reload: its part is undone, the reload stands.
TEST_F(LuaPlugins, AFailedStartInsideAReloadUndoesOnlyItsOwnPart) {
	plugin("m", "lesh.alias{ a = 'm', b = 'm' }\nerror('no')");
	start("lesh.alias.a = 'one'");
	const std::string err = stderr_of([&] {
		EXPECT_EQ(reload("lesh.alias{ a = 'two' }\nlesh.plugins{ m = { start = true } }\nlesh.alias.c = 'c'"), 1);
	});
	EXPECT_NE(err.find("plugin 'm' (init.lua:2): lua/plugins/m.lua:2: no"), std::string::npos) << err;
	EXPECT_EQ(alias("a"), "two");
	EXPECT_EQ(alias("b"), "<none>");
	EXPECT_EQ(alias("c"), "c");
	// And one that loads well inside a reload that raises goes with it.
	plugin("m", "lesh.alias{ a = 'm', b = 'm' }\nlesh.alias.a = 'm2'");
	EXPECT_EQ(reload("lesh.alias.a = 'three'\nlesh.plugins{ m = { start = true } }\nlesh.alias.a = 'four'\nerror('x')"), 2);
	EXPECT_EQ(alias("a"), "two");
	EXPECT_EQ(alias("b"), "<none>");
}

// Three plugins that are never used cost no access to a file: that there are none is
// noticed by nobody.
TEST_F(LuaPlugins, AnUnusedPluginsFileIsNotLookedFor) {
	EXPECT_EQ(stderr_of([&] {
		start("lesh.plugins{ a = { keys = { 'ctrl+g' } }, b = { commands = { 'b' } }, c = { events = { 'chpwd' } } }");
	}), "");
	press(U'x');
	fire_precmd();
	EXPECT_EQ(lua.lazy_modules()->loaded(), 0u);
}

TEST_F(LuaPlugins, WhatLeshperSaysOfOne) {
	plugin("m", "");
	start("lesh.plugins{\n  m = { keys = { 'ctrl+g', { 'vi_command', 'g t' } } }, n = { start = true } }");
	lesh::tl::small_string out;
	EXPECT_TRUE(lua.lazy_modules()->describe_plugin("m", out));
	EXPECT_TRUE(out.starts_with("waits: key ctrl+g, key vi_command g t\nnamed at init.lua:")) << out;
	EXPECT_TRUE(out.ends_with(("\nfile     " + dir.file("config/lesh/lua/plugins/m.lua") + "\n").c_str())) << out;
	out.clear();
	EXPECT_TRUE(lua.lazy_modules()->describe_plugin("n", out));
	EXPECT_NE(out.find("(it is not there)"), std::string::npos) << out;
	EXPECT_FALSE(lua.lazy_modules()->describe_plugin("git", out));
}

} // namespace
