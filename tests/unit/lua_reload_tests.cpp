#include "leshper/abi.h"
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

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

// #277: config reload - `lesh.reload()` and `leshper lua reload`. The new file
// runs in the same Lua state, every write journalled; it commits only when the
// file runs to its end (reload.h). In process, against a real shell state,
// executor, editor registry and prompt engine.

namespace {

using namespace lesh::leshper;

constexpr lesh::lua::prompt_abi kVerbs{
	&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg, &lesh_prompt_last_status,
	&lesh_prompt_set_surfaces, &lesh_prompt_save_surface, &lesh_prompt_save_module, &lesh_prompt_restore,
	&lesh_prompt_discard,
};

class lua_reload : public ::testing::Test {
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
};

constexpr std::uint32_t kCtrlG = 0x07;

// --- what a successful reload does -------------------------------------------------------

using LuaReload = lua_reload;

TEST_F(LuaReload, ASuccessfulReloadAppliesTheNewWritesAndDroppedSettingsStay) {
	start("lesh.opt.noclobber = true\n"
	      "lesh.alias{ ll = 'ls -l' }\n"
	      "lesh.var.FOO = '1'\n");
	EXPECT_EQ(reload("lesh.alias{ gs = 'git status' }\n"
	                 "lesh.var.FOO = '2'\n"),
	          0)
		<< error;
	EXPECT_EQ(var("FOO"), "2");
	EXPECT_EQ(alias("gs"), "git status");
	// OVERLAY: what the new file no longer sets stays until a restart.
	EXPECT_EQ(alias("ll"), "ls -l");
	EXPECT_TRUE(shell.opts().no_clobber);
	EXPECT_EQ(lua.config_generation(), 2u);
}

TEST_F(LuaReload, AWarningIsStatusOneAndStillCommits) {
	start("lesh.var.FOO = '1'");
	EXPECT_EQ(reload("lesh.opt.noclober = true\nlesh.var.FOO = 'two'"), 1);
	EXPECT_EQ(var("FOO"), "two");
}

TEST_F(LuaReload, TheSameStateRequireIsCached) {
	std::filesystem::create_directories(dir.file("config/lesh/lua"));
	std::ofstream{dir.file("config/lesh/lua/mod.lua")} << "lesh.var.MOD = 'one'";
	start("require('mod')");
	EXPECT_EQ(var("MOD"), "one");
	std::ofstream{dir.file("config/lesh/lua/mod.lua")} << "lesh.var.MOD = 'second'";
	ASSERT_EQ(reload("require('mod') "), 0) << error;
	EXPECT_EQ(var("MOD"), "one") << "package.loaded keeps the first load";
	ASSERT_EQ(reload("package.loaded.mod = nil\nrequire('mod')"), 0) << error;
	EXPECT_EQ(var("MOD"), "second");
}

TEST_F(LuaReload, ARaisedReloadPutsTheStylingBack) {
	start("lesh.theme.set{ ['ui.float'] = { bg = { from = 'bg', darken = 0.06 } } }\n"
	      "lesh.ui{ border = 'single' }\n"
	      "lesh.complete{ popup = { chrome = { border = 'heavy' } } }\n");
	EXPECT_NE(reload("lesh.theme.set{ ['ui.float'] = '+#000000', ['ui.hint'] = 'red' }\n"
	                 "lesh.ui{ border = 'double' }\n"
	                 "lesh.complete{ popup = { chrome = { border = 'none' } } }\n"
	                 "error('late')\n"),
	          0);
	EXPECT_EQ(var("LESH_COLOR_UI_FLOAT"), "+darken(bg,0.06)");
	EXPECT_EQ(var("LESH_COLOR_UI_HINT"), "<unset>");
	EXPECT_EQ(var("LESH_UI_CHROME"), "border=single");
	EXPECT_EQ(var("LESH_POPUP_CHROME"), "border=heavy");
}

// --- a reload that raises -------------------------------------------------------------

// #415: a setopt name, written in any of zsh's spellings, is undone too.
TEST_F(LuaReload, ARaiseUndoesAZshOptionWrittenInZshsSpelling) {
	using lesh::runtime::zsh_opt::opt;
	start("lesh.opt.auto_cd = true\n");
	ASSERT_TRUE(shell.opts().on(opt::autocd));
	EXPECT_EQ(reload("lesh.opt.NO_AUTO_CD = true\n"
	                 "lesh.opt{ extended_glob = true, nonomatch = true }\n"
	                 "error('boom')\n"),
	          2);
	EXPECT_TRUE(shell.opts().on(opt::autocd));
	EXPECT_FALSE(shell.opts().on(opt::extendedglob));
	EXPECT_TRUE(shell.opts().on(opt::nomatch));
}

TEST_F(LuaReload, ARaiseReportsFileAndLineAndKeepsTheShellTables) {
	(void)executor.run_input("export EXPORTED=before");
	start("lesh.opt.noclobber = true\n"
	      "lesh.var.FOO = 'old'\n"
	      "lesh.env.PLAIN_ENV = 'old'\n"
	      "lesh.alias{ ll = 'ls -l' }\n"
	      "lesh.theme.set{ suggestion = '240' }\n");
	(void)executor.run_input("UNEXPORTED=plain");
	EXPECT_EQ(reload("lesh.opt.noclobber = false\n"
	                 "lesh.opt.pipefail = true\n"
	                 "lesh.var.FOO = 'new'\n"
	                 "lesh.var.FRESH = 'x'\n"
	                 "lesh.env{ PLAIN_ENV = 'new', UNEXPORTED = 'now', EXPORTED = 'after' }\n"
	                 "lesh.alias{ ll = 'ls -la', gs = 'git status' }\n"
	                 "lesh.theme.set{ suggestion = '245' }\n"
	                 "error('boom')\n"),
	          2);
	EXPECT_EQ(error, "init.lua:8: boom");
	EXPECT_TRUE(shell.opts().no_clobber);
	EXPECT_FALSE(shell.opts().pipefail);
	EXPECT_EQ(var("FOO"), "old");
	EXPECT_EQ(var("FRESH"), "<unset>");
	EXPECT_EQ(var("PLAIN_ENV"), "old");
	EXPECT_TRUE(exported("PLAIN_ENV"));
	EXPECT_EQ(var("UNEXPORTED"), "plain");
	EXPECT_FALSE(exported("UNEXPORTED")) << "the export the reload made is undone";
	EXPECT_EQ(var("EXPORTED"), "before");
	EXPECT_TRUE(exported("EXPORTED"));
	EXPECT_EQ(alias("ll"), "ls -l");
	EXPECT_EQ(alias("gs"), "<none>");
	EXPECT_EQ(var("LESH_COLOR_SUGGESTION"), "240");
	EXPECT_EQ(lua.config_generation(), 1u);
}

TEST_F(LuaReload, ARaiseKeepsThePanelsOptionSets) {
	// ADR-0024 section 6: `lesh.panels.history` saves a token before it writes,
	// so a reload that raises puts the user's layers and pens back.
	start("lesh.panels.history{ height = 15, actions = { history_up = { height = 25 } } }\n");
	const lesh::leshper::panel_definition& def =
		*registry().panels.find(LESH_PANEL_HISTORY);
	EXPECT_EQ(reload("lesh.panels.history{ height = 40, actions = { history_up = { tabs = false } },"
	                 " styles = { ['panel.scale.1'] = 'green' } }\n"
	                 "error('late')\n"),
	          2);
	EXPECT_EQ(def.options_for("history_search").height, 15u);
	EXPECT_EQ(def.options_for("history_up").height, 25u);
	EXPECT_TRUE(def.options_for("history_up").tabs);
	EXPECT_EQ(def.config.styles[static_cast<std::size_t>(lesh::leshper::panel_role::scale_1)], 0u);
	EXPECT_TRUE(registry().panel_saves.empty()) << "the token is spent";
	EXPECT_EQ(reload("lesh.panels.history{ height = 40 }\n"), 0);
	EXPECT_EQ(def.options_for("history_search").height, 40u);
	EXPECT_TRUE(registry().panel_saves.empty()) << "a commit discards it";
}

TEST_F(LuaReload, ARaiseKeepsKeymapsAndActions) {
	start("lesh.keymap.set('emacs', 'ctrl+g', 'end_of_line')\n"
	      "lesh.action{ name = 'greet', desc = 'hi', run = function() end }\n"
	      "lesh.keymap.new('mine', 'emacs')\n"
	      "lesh.keymap.set('mine', 'ctrl+g', 'greet')\n");
	const auto greet_before = *registry().actions.find("greet");
	const std::string ctrl_t = key("emacs", 0x14);
	EXPECT_EQ(reload("lesh.action{ name = 'greet', desc = 'changed', run = function() end }\n"
	                 "lesh.action{ name = 'fresh_one', run = function() end }\n"
	                 "lesh.keymap.set('emacs', 'ctrl+g', 'fresh_one')\n"
	                 "lesh.keymap.new('mine')\n"
	                 "lesh.keymap.new('brand_new')\n"
	                 "lesh.keymap.set('emacs', 'ctrl+t', function() end)\n"
	                 "error('late')\n"),
	          2);
	EXPECT_EQ(error, "init.lua:7: late");
	EXPECT_EQ(key("emacs", kCtrlG), "end_of_line");
	EXPECT_EQ(key("emacs", 0x14), ctrl_t) << "ctrl+t is what it was again";
	EXPECT_EQ(key("mine", kCtrlG), "greet") << "the emptied keymap is put back";
	EXPECT_EQ(key("mine", 0x01), "beginning_of_line") << "with its copied bindings";
	EXPECT_FALSE(keymap_exists("brand_new"));
	EXPECT_FALSE(keymap_exists(".reload.1"));
	EXPECT_FALSE(action_exists("fresh_one"));
	EXPECT_FALSE(action_exists(".fresh_one"));
	EXPECT_EQ(lua_key_actions(), 0u);
	EXPECT_EQ(registry().actions.find("greet")->userdata, greet_before.userdata);
	EXPECT_EQ(eval("(function() for _, a in ipairs(lesh.action.list()) do"
	               " if a.name == 'greet' then return a.desc .. '@' .. a.line end end end)()"),
	          "hi@2")
		<< "the description and the origin are the old ones";
}

TEST_F(LuaReload, ARaiseKeepsHooksBuiltinsAndThePrompt) {
	start("COUNT = 0\n"
	      "lesh.on('precmd', function() COUNT = COUNT + 1 end)\n"
	      "lesh.builtin('hi', function() OUT = 'old' end)\n"
	      "lesh.prompt.module('mod', function() return 'm' end)\n"
	      "lesh.prompt.set('{path} > ')\n");
	EXPECT_EQ(reload("lesh.on('precmd', function() COUNT = COUNT + 100 end)\n"
	                 "lesh.on('chpwd', function() end)\n"
	                 "lesh.builtin('hi', function() OUT = 'new' end)\n"
	                 "lesh.builtin('fresh', function() end)\n"
	                 "lesh.prompt.module('mod', function() return 'changed' end)\n"
	                 "lesh.prompt.module('other', function() return 'o' end)\n"
	                 "lesh.prompt.set(lesh.prompt(lesh.prompt.other(), ' $ '))\n"
	                 "error('late')\n"),
	          2);
	fire_precmd();
	EXPECT_EQ(eval("COUNT"), "1") << "one handler, the old one";
	EXPECT_EQ(eval("#lesh.hooks.list()"), "1");
	(void)executor.run_input("hi");
	EXPECT_EQ(eval("OUT"), "old");
	EXPECT_NE(executor.run_input("fresh 2>/dev/null"), 0) << "the new builtin is gone";
	EXPECT_EQ(engine.template_text(lesh::ui::prompt::surface_id::left), "{path} > ");
	EXPECT_TRUE(engine.module_exists("mod"));
	EXPECT_FALSE(engine.module_exists("other"));
}

TEST_F(LuaReload, ARaiseKeepsAHookTheFileTookOff) {
	start("COUNT = 0\nH = lesh.on('precmd', function() COUNT = COUNT + 1 end)");
	EXPECT_EQ(reload("H:close()\nerror('no')"), 2);
	fire_precmd();
	EXPECT_EQ(eval("COUNT"), "1") << "parked, then put back";
	EXPECT_EQ(reload("H:close() "), 0) << error;
	fire_precmd();
	EXPECT_EQ(eval("COUNT"), "1") << "a commit removes it";
}

TEST_F(LuaReload, ARaiseKeepsReactorsAndLazySpecs) {
	start("lesh.reactor{ name = 'mine', events = { 'buffer_changed' }, run = function() end }\n"
	      "lesh.lazy{ module = 'later', commands = { 'later_cmd' } }\n");
	const auto before = *registry().reactors.find("mine");
	EXPECT_EQ(reload("lesh.reactor{ name = 'mine', events = { 'cursor_moved' }, run = function() end }\n"
	                 "lesh.reactor{ name = 'other', events = { 'buffer_changed' }, run = function() end }\n"
	                 "lesh.lazy{ module = 'elsewhere', keys = { 'ctrl+g' }, commands = { 'elsewhere' } }\n"
	                 "error('late')\n"),
	          2);
	EXPECT_EQ(registry().reactors.find("mine")->event_mask, before.event_mask);
	EXPECT_EQ(registry().reactors.find("mine")->userdata, before.userdata);
	EXPECT_EQ(registry().reactors.contains("other"), false);
	EXPECT_EQ(lua.lazy_modules()->specs(), 1u);
	EXPECT_NE(key("emacs", kCtrlG).rfind("lazy_key_", 0), 0u) << key("emacs", kCtrlG);
	EXPECT_NE(executor.run_input("elsewhere 2>/dev/null"), 0);
}

// --- matching across loads -----------------------------------------------------------

TEST_F(LuaReload, AHookFromTheSameLineReplacesTheOldOne) {
	const std::string config = "COUNT = 0\nlesh.on('precmd', function() COUNT = COUNT + 1 end)\n";
	start(config);
	ASSERT_EQ(reload(config + " "), 0) << error;
	ASSERT_EQ(reload(config + "  "), 0) << error;
	fire_precmd();
	EXPECT_EQ(eval("COUNT"), "1");
	EXPECT_EQ(eval("#lesh.hooks.list()"), "1");
}

TEST_F(LuaReload, HooksFromOneLineInALoopAllStay) {
	const std::string config =
		"COUNT = 0\nfor i = 1, 3 do lesh.on('precmd', function() COUNT = COUNT + 1 end) end\n";
	start(config);
	ASSERT_EQ(reload(config + " "), 0) << error;
	fire_precmd();
	EXPECT_EQ(eval("COUNT"), "3");
}

TEST_F(LuaReload, AReactorIsReplacedByName) {
	start("lesh.reactor{ name = 'mine', events = { 'buffer_changed' }, run = function() end }");
	const std::size_t reactors = registry().reactors.size();
	ASSERT_EQ(reload("lesh.reactor{ name = 'mine', events = { 'cursor_moved' }, run = function() end }"), 0)
		<< error;
	EXPECT_EQ(registry().reactors.size(), reactors);
	EXPECT_EQ(registry().reactors.find("mine")->event_mask, static_cast<std::uint32_t>(LESH_EVENT_CURSOR_MOVED));
}

TEST_F(LuaReload, AFunctionBoundToAKeyKeepsOneAction) {
	const std::string config = "lesh.keymap.set('emacs', 'ctrl+g', function() end)\n";
	start(config);
	ASSERT_EQ(reload(config + " "), 0) << error;
	ASSERT_EQ(reload(config + "  "), 0) << error;
	EXPECT_EQ(lua_key_actions(), 1u);
	EXPECT_EQ(key("emacs", kCtrlG).rfind("lua_key_", 0), 0u);
}

TEST_F(LuaReload, ALazySpecForAModuleAlreadyDeclaredIsKept) {
	const std::string config = "lesh.lazy{ module = 'later', commands = { 'later_cmd' } }\n";
	start(config);
	ASSERT_EQ(reload(config + " "), 0) << error;
	EXPECT_EQ(lua.lazy_modules()->specs(), 1u);
}

// --- timers -----------------------------------------------------------------------

TEST_F(LuaReload, TheOldLoadsTimersStayWhenAReloadFails) {
	start("T = lesh.timer(1000, function() end)");
	ASSERT_EQ(lua.shell_timers()->live(), 1u);
	EXPECT_EQ(reload("lesh.timer(500, function() end)\nerror('no')"), 2);
	EXPECT_EQ(lua.shell_timers()->live(), 1u);
	EXPECT_EQ(registry().armed_timers.size(), 1u);
	EXPECT_EQ(eval("lesh.api.timer_stop(T.id) and 'live'"), "live") << "the old one, still armed";
	EXPECT_EQ(lua.shell_timers()->live(), 0u);
}

TEST_F(LuaReload, TheOldLoadsTimersStopWhenAReloadCommits) {
	start("T = lesh.timer(1000, function() end)");
	// Not the config load's: a timer started outside it is left alone.
	ASSERT_TRUE(run("KEPT = lesh.timer(1000, function() end)"));
	ASSERT_EQ(lua.shell_timers()->live(), 2u);
	EXPECT_EQ(reload("U = lesh.timer(500, function() end)"), 0) << error;
	EXPECT_EQ(lua.shell_timers()->live(), 2u) << "the old load's timer stopped, the new one runs";
	EXPECT_EQ(registry().armed_timers.size(), 2u);
	EXPECT_EQ(eval("lesh.api.timer_stop(U.id) and 'live'"), "live");
	EXPECT_EQ(eval("lesh.api.timer_stop(KEPT.id) and 'live'"), "live");
	EXPECT_EQ(lua.shell_timers()->live(), 0u);
	// And the next reload stops the timers this one started.
	EXPECT_EQ(reload("V = lesh.timer(500, function() end) "), 0) << error;
	EXPECT_EQ(lua.shell_timers()->live(), 1u);
}

TEST_F(LuaReload, ATimerStoppedByAFailedReloadIsArmedAgain) {
	start("T = lesh.timer(1000, function() end)");
	EXPECT_EQ(reload("T:close()\nerror('no')"), 2);
	EXPECT_EQ(lua.shell_timers()->live(), 1u);
	EXPECT_EQ(registry().armed_timers.size(), 1u);
}

// --- lesh.cmd, the one exception ------------------------------------------------------

TEST_F(LuaReload, LeshCmdRunsLiveAndIsNotRolledBack) {
	start("lesh.var.LUA_SIDE = 'old'");
	EXPECT_EQ(reload("lesh.var.LUA_SIDE = 'new'\n"
	                 "lesh.cmd('CMD_SIDE=set; alias cc=\"echo c\"')\n"
	                 "assert(lesh.var.LUA_SIDE == 'new', 'a reload sees its own writes')\n"
	                 "error('late')"),
	          2);
	EXPECT_EQ(var("LUA_SIDE"), "old");
	EXPECT_EQ(var("CMD_SIDE"), "set");
	EXPECT_EQ(alias("cc"), "echo c");
}

// --- lesh.reload and leshper lua reload ----------------------------------------------------

TEST_F(LuaReload, LeshReloadAnswersTrueOrNilAndTheError) {
	start("lesh.var.N = '1'\n"
	      "lesh.builtin('rl', function() OK, ERR = lesh.reload() end)\n");
	init("lesh.var.N = '22'\nlesh.builtin('rl', function() OK, ERR = lesh.reload() end)\n");
	(void)executor.run_input("rl");
	EXPECT_EQ(eval("OK"), "true");
	EXPECT_EQ(var("N"), "22");
	init("lesh.var.N = '333'\nerror('boom')\n");
	(void)executor.run_input("rl");
	EXPECT_EQ(eval("OK"), "nil");
	EXPECT_EQ(eval("ERR"), "init.lua:2: boom");
	EXPECT_EQ(var("N"), "22");
}

TEST_F(LuaReload, LeshReloadRaisesWhileAConfigLoads) {
	init("lesh.reload()");
	ASSERT_TRUE(lua.run_init());
	EXPECT_NE(lua.last_error().find("init.lua:1: lesh.reload is not available while a config is loading"),
	          std::string::npos)
		<< lua.last_error();
}

TEST_F(LuaReload, AMissingFileIsNotReloaded) {
	EXPECT_EQ(lua.reload(error, false), 2);
	EXPECT_NE(error.find("no such file"), std::string::npos) << error;
}

TEST_F(LuaReload, TheBuiltinsExitStatuses) {
	lesh::ui::lua_reload_console console{shell, lua};
	start("lesh.var.N = '1'");
	init("lesh.var.N = '2'");
	EXPECT_EQ(executor.run_input("leshper lua reload"), 0);
	EXPECT_EQ(var("N"), "2");
	init("lesh.opt.noclober = true");
	EXPECT_EQ(executor.run_input("leshper lua reload 2>/dev/null"), 1);
	init("lesh.var.N = '3'\nerror('boom')");
	::testing::internal::CaptureStderr();
	EXPECT_EQ(executor.run_input("leshper lua reload"), 2);
	EXPECT_NE(::testing::internal::GetCapturedStderr().find("lesh: init.lua:2: boom"), std::string::npos);
	EXPECT_EQ(var("N"), "2");
	EXPECT_EQ(executor.run_input("leshper lua reload extra 2>/dev/null"), 2);
	// From inside a config load: refused.
	init("lesh.cmd('leshper lua reload 2>/dev/null; RELOAD_STATUS=$?')");
	EXPECT_EQ(executor.run_input("leshper lua reload"), 0);
	EXPECT_EQ(var("RELOAD_STATUS"), "2");
}

TEST_F(LuaReload, TheBuiltinWithNoSessionConfigIsTwo) {
	EXPECT_EQ(executor.run_input("leshper lua reload 2>/dev/null"), 2);
}

// --- #315: timers across reloads -----------------------------------------------------

TEST_F(LuaReload, ARequiredModulesTimerSurvivesAReload) {
	module("clock", "CLOCK = lesh.timer(1000, function() end)");
	start("require('clock')");
	ASSERT_EQ(lua.shell_timers()->live(), 1u);
	ASSERT_EQ(reload("require('clock') "), 0) << error;
	EXPECT_EQ(lua.shell_timers()->live(), 1u) << "require is cached: nothing would start it again";
	EXPECT_EQ(eval("lesh.api.timer_stop(CLOCK.id) and 'live'"), "live");
}

TEST_F(LuaReload, AModuleRunAgainReplacesItsTimerRatherThanDoublingIt) {
	module("clock", "CLOCK = lesh.timer(1000, function() end)");
	start("require('clock')");
	ASSERT_EQ(reload("package.loaded.clock = nil\nrequire('clock')"), 0) << error;
	EXPECT_EQ(lua.shell_timers()->live(), 1u);
	// And a timer a module's function starts each time init.lua calls it.
	module("ticker", "return { start = function() return lesh.timer(1000, function() end) end }");
	ASSERT_EQ(reload("require('ticker').start()"), 0) << error;
	ASSERT_EQ(reload("require('ticker').start() "), 0) << error;
	EXPECT_EQ(lua.shell_timers()->live(), 2u) << "clock's, and one ticker";
}

TEST_F(LuaReload, AnInitTimerWhoseLineMovedIsStillReplaced) {
	start("T = lesh.timer(1000, function() end)");
	ASSERT_EQ(reload("-- a comment above it now\nT = lesh.timer(1000, function() end)"), 0) << error;
	EXPECT_EQ(lua.shell_timers()->live(), 1u);
	ASSERT_EQ(reload("-- and no timer at all"), 0) << error;
	EXPECT_EQ(lua.shell_timers()->live(), 0u) << "init.lua ran again and started none";
}

TEST_F(LuaReload, AStaleTimerIdStopsNothing) {
	start("T = lesh.timer(1000, function() end)");
	ASSERT_EQ(reload("U = lesh.timer(500, function() end)"), 0) << error;
	// U took the next slot while T still ran; V takes T's, freed by the commit.
	ASSERT_EQ(reload("V = lesh.timer(500, function() end) "), 0) << error;
	ASSERT_EQ(lua.shell_timers()->live(), 1u);
	EXPECT_NE(eval("T.id"), eval("V.id")) << "the slot is reused, the id is not";
	EXPECT_EQ(eval("lesh.api.timer_stop(T.id) and 'stopped'"), "nil");
	EXPECT_TRUE(run("T:close(); T:close()")) << lua.last_error();
	EXPECT_EQ(lua.shell_timers()->live(), 1u) << "V is still armed";
	EXPECT_TRUE(run("V:close(); V:close()")) << lua.last_error();
	EXPECT_EQ(lua.shell_timers()->live(), 0u);
}

TEST_F(LuaReload, ATimerStoppedByAFailedReloadKeepsItsId) {
	start("T = lesh.timer(1000, function() end)");
	EXPECT_EQ(reload("T:close()\nlesh.timer(10, function() end)\nerror('no')"), 2);
	EXPECT_EQ(lua.shell_timers()->live(), 1u);
	EXPECT_EQ(eval("lesh.api.timer_stop(T.id) and 'live'"), "live");
}

// --- #315: tasks -------------------------------------------------------------------

TEST_F(LuaReload, ATaskThatRaisesMidPromptBuildDoesNotPinTheScratchStack) {
	start("lesh.prompt.set('{path} > ')");
	::testing::internal::CaptureStderr();
	ASSERT_TRUE(run("lesh.async(function() local x = lesh.prompt.literal('x'); error('mid build') end)"))
		<< lua.last_error();
	(void)::testing::internal::GetCapturedStderr();
	EXPECT_EQ(reload("lesh.prompt.set(lesh.prompt(lesh.prompt.literal('y'), ' $ '))"), 0) << error;
}

TEST_F(LuaReload, AWaitThatCannotYieldLeavesTheTaskRunning) {
	ASSERT_TRUE(run("lesh.async(function()\n"
	                "  local ok = pcall(table.sort, { 3, 1, 2 }, function(a, b)\n"
	                "    lesh.sleep(0); return a < b end)\n"
	                "  SORT_OK = tostring(ok)\n"
	                "  lesh.sleep(0)\n"
	                "  AFTER = 'slept'\n"
	                "end)"))
		<< lua.last_error();
	EXPECT_EQ(eval("SORT_OK"), "false");
	EXPECT_EQ(settle(), 1u);
	EXPECT_EQ(eval("AFTER"), "slept");
}

// --- #315: bounded growth -------------------------------------------------------------

TEST_F(LuaReload, NReloadsKeepOneRecordPerActionAndLetTheOldFunctionsGo) {
	const std::string config = "WEAK = WEAK or setmetatable({}, { __mode = 'k' })\n"
	                           "local f = function() end\n"
	                           "WEAK[f] = true\n"
	                           "lesh.action{ name = 'greet', run = f }\n"
	                           "local g = function() end\n"
	                           "WEAK[g] = true\n"
	                           "lesh.keymap.set('emacs', 'ctrl+g', g)\n"
	                           "lesh.on('precmd', function() end)\n";
	start(config);
	std::string entries;
	for (int i = 1; i < 30; ++i) {
		ASSERT_EQ(reload(config + std::string(static_cast<std::size_t>(i), ' ')), 0) << error;
		// What a reload makes once is made by the first few.
		if (i == 3)
			entries = registry_entries();
	}
	EXPECT_EQ(eval("(function() collectgarbage('collect'); collectgarbage('collect')\n"
	               " local n = 0 for _ in pairs(WEAK) do n = n + 1 end return n end)()"),
	          "4")
		<< "the last load's two functions, and the first load's two, which the "
		   "registry's `.greet` and `.lua_key_1` originals run";
	// Per name: the original, the registered one, and one retired for the
	// next reload to reuse.
	EXPECT_LE(lua.bindings()->action_records(), 6u);
	EXPECT_EQ(lua_key_actions(), 1u);
	EXPECT_LE(lua.shell_callbacks()->hook_records(), 2u);
	EXPECT_EQ(registry_entries(), entries);
}

TEST_F(LuaReload, NFailedReloadsLeaveNoRecordsBehind) {
	start("lesh.action{ name = 'greet', run = function() end }");
	std::string entries;
	for (int i = 0; i < 20; ++i) {
		ASSERT_EQ(reload("lesh.action{ name = 'greet', run = function() end }\n"
		                 "lesh.action{ name = 'fresh_one', run = function() end }\n"
		                 "lesh.on('precmd', function() end)\n"
		                 "error('no')" + std::string(static_cast<std::size_t>(i), ' ')),
		          2);
		if (i == 2)
			entries = registry_entries();
	}
	EXPECT_LE(lua.bindings()->action_records(), 3u) << "greet's, and two retired ones reused";
	EXPECT_EQ(lua.shell_callbacks()->hook_records(), 0u);
	EXPECT_EQ(registry_entries(), entries);
}

TEST_F(LuaReload, NOneShotHooksKeepTheHookTableBounded) {
	start("COUNT = 0");
	for (int i = 0; i < 200; ++i) {
		ASSERT_TRUE(run("local h; h = lesh.on('precmd', function() COUNT = COUNT + 1; h:close() end)"))
			<< lua.last_error();
		fire_precmd();
	}
	EXPECT_EQ(eval("COUNT"), "200");
	EXPECT_EQ(eval("#lesh.hooks.list()"), "0");
	EXPECT_LE(lua.shell_callbacks()->hook_records(), 1u);
}

TEST_F(LuaReload, AHookThatTakesItselfOffAndAddsAnotherStaysBounded) {
	// Every add happens inside a dispatch: the table is compacted when the
	// dispatch is over, not only on an add outside one.
	start("COUNT = 0\n"
	      "local function again() local h; h = lesh.on('precmd', function()\n"
	      "  COUNT = COUNT + 1; h:close(); again() end) end\n"
	      "again()\n");
	for (int i = 0; i < 200; ++i)
		fire_precmd();
	EXPECT_EQ(eval("COUNT"), "200");
	EXPECT_LE(lua.shell_callbacks()->hook_records(), 2u);
}

// --- #315 / #312: a lazy load inside a reload that fails ---------------------------------

TEST_F(LuaReload, ALazyLoadInAFailedReloadIsRolledBackToWaiting) {
	module("later", "LATER_LOADS = (LATER_LOADS or 0) + 1\n"
	                "lesh.var.LATER = 'yes'\n"
	                "lesh.builtin('later_cmd', function() LATER_RAN = (LATER_RAN or 0) + 1 end)\n");
	const std::string config = "lesh.lazy{ module = 'later', commands = { 'later_cmd', 'later_too' },"
	                           " keys = { 'ctrl+g' }, events = { 'precmd' } }\n";
	start(config);
	ASSERT_EQ(lua.lazy_modules()->loaded(), 0u);
	EXPECT_EQ(reload(config + "lesh.cmd('later_cmd')\nerror('late')"), 2);
	EXPECT_EQ(var("LATER"), "<unset>") << "the module's writes are undone";
	EXPECT_EQ(lua.lazy_modules()->loaded(), 0u) << "and so is its load";
	EXPECT_EQ(eval("package.loaded.later"), "nil");
	EXPECT_EQ(key("emacs", kCtrlG).rfind("lazy_key_", 0), 0u) << key("emacs", kCtrlG);
	// Every trigger waits again: a command loads it, for real this time.
	EXPECT_EQ(executor.run_input("later_too 2>/dev/null; later_cmd"), 0);
	EXPECT_EQ(var("LATER"), "yes");
	EXPECT_EQ(eval("LATER_LOADS"), "2");
	EXPECT_EQ(lua.lazy_modules()->loaded(), 1u);
}

TEST_F(LuaReload, ALazyEventTriggerWaitsAgainAfterAFailedReload) {
	module("later", "lesh.var.LATER = 'yes'");
	const std::string config =
		"lesh.lazy{ module = 'later', commands = { 'later_cmd' }, events = { 'precmd' } }\n";
	start(config);
	EXPECT_EQ(reload(config + "lesh.cmd('later_cmd 2>/dev/null')\nerror('late')"), 2);
	EXPECT_EQ(var("LATER"), "<unset>");
	fire_precmd();
	EXPECT_EQ(var("LATER"), "yes") << "the event subscription is back";
}

// --- #312: what a rollback puts back -----------------------------------------------------

TEST_F(LuaReload, ARolledBackArrayComesBackAsAnArray) {
	ASSERT_EQ(executor.run_input("arr=(a 'b c' d)"), 0);
	start("lesh.var.N = '1'");
	EXPECT_EQ(reload("lesh.var.arr = 'scalar'\nlesh.env{ arr = 'exported' }\nerror('no')"), 2);
	EXPECT_TRUE(shell.is_array("arr"));
	EXPECT_EQ(shell.array_length("arr"), 3u);
	EXPECT_EQ(executor.run_input("[ \"${arr[2]}\" = 'b c' ]"), 0);
	EXPECT_FALSE(exported("arr"));
}

TEST_F(LuaReload, ARolledBackArrayKeepsItsGaps) {
	ASSERT_EQ(executor.run_input("emulate bash; arr=([2]=a [5]=b); emulate lesh"), 0);
	start("lesh.var.N = '1'");
	EXPECT_EQ(reload("assert(lesh.var.arr == 'a b')\nlesh.var.arr = 'scalar'\nerror('no')"), 2);
	EXPECT_EQ(shell.array_length("arr"), 2u);
	EXPECT_EQ(executor.run_input("[ \"${arr[3]}${arr[6]}\" = ab ]"), 0);
}

TEST_F(LuaReload, ARolledBackReactorKeepsItsPriority) {
	start("lesh.reactor{ name = 'mine', events = { 'buffer_changed' }, run = function() end }\n"
	      "lesh.reactor{ name = 'other', events = { 'buffer_changed' }, run = function() end }\n");
	const auto mine = registry().reactors.find("mine")->priority;
	const auto other = registry().reactors.find("other")->priority;
	ASSERT_LT(mine, other);
	EXPECT_EQ(reload("lesh.reactor{ name = 'mine', events = { 'cursor_moved' }, run = function() end }\n"
	                 "error('late')\n"),
	          2);
	EXPECT_EQ(registry().reactors.find("mine")->priority, mine);
	EXPECT_EQ(registry().reactors.find("other")->priority, other);
}

} // namespace
