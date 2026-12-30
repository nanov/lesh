#include "leshnici/leshnici.h"
#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/callbacks.h"
#include "lua/check.h"
#include "lua/lazy.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "ui/consoles.h"
#include "ui/lua_check.h"
#include "ui/prompt/abi.h"
#include "ui/prompt/prompt.h"

#include "interactive_signal_guard.h"
#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

// #277: the introspection lists, `lesh.lazy` and `leshper lua check` - in
// process, against a real shell state, executor, editor and prompt engine.

namespace {

using namespace lesh::leshper;

constexpr lesh::lua::prompt_abi kVerbs{
	&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg, &lesh_prompt_last_status,
	&lesh_prompt_set_surfaces, &lesh_prompt_save_surface, &lesh_prompt_save_module, &lesh_prompt_restore,
	&lesh_prompt_discard,
};

void press(state& s, char32_t codepoint) { (void)step(s, key_event::of(codepoint, {})); }
void type(state& s, std::string_view text) {
	for (const char byte : text)
		press(s, static_cast<char32_t>(static_cast<unsigned char>(byte)));
}
size_t cursor_of(const state& s) { return s.cursor.byte_offset(); }

constexpr char32_t ctrl_a = 0x01;
constexpr char32_t ctrl_e = 0x05;
constexpr char32_t ctrl_g = 0x07;

class lua_lazy : public ::testing::Test {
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
		context_of(s).actions().host_prompt = &engine;
		lua.attach_editor(&context_of(s).actions(), nullptr);
		lua.attach_prompt(&kVerbs);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	// `config/lesh/lua/<name>.lua`, where `require` looks.
	void module(std::string_view name, std::string_view code) {
		std::filesystem::create_directories(dir.file("config/lesh/lua"));
		std::ofstream{dir.file("config/lesh/lua/" + std::string{name} + ".lua")} << code;
	}

	template <typename F>
	std::string stderr_during(F&& f) {
		::testing::internal::CaptureStderr();
		f();
		return ::testing::internal::GetCapturedStderr();
	}

	[[nodiscard]] std::string var(std::string_view name) const {
		std::string_view value;
		return shell.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}

	void fire_preexec(std::string_view line) {
		lesh_hook_event ev{};
		ev.event = LESH_HOOK_PREEXEC;
		ev.line = line.data();
		ev.line_len = line.size();
		shell.run_hooks(ev);
	}

	[[nodiscard]] bool action_exists(std::string_view name) {
		std::uint32_t id = 0;
		return lesh_action_id(&context_of(s).actions(), name.data(), name.size(), &id) == LESH_OK;
	}
};

// --- the introspection lists ----------------------------------------------------------

using LuaIntrospection = lua_lazy;

TEST_F(LuaIntrospection, KeymapListCarriesTheFileAndLineThatBoundEachKey) {
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', 'end_of_line')\n"
	                "local mine, shipped\n"
	                "for _, e in ipairs(lesh.keymap.list('emacs')) do\n"
	                "  if e.action == 'end_of_line' and e.file == 't' then mine = e end\n"
	                "  if e.file == nil then shipped = e end\n"
	                "end\n"
	                "assert(mine and mine.line == 1 and type(mine.key) == 'string', 'mine')\n"
	                "assert(shipped and shipped.line == nil, 'a shipped binding has no origin')"))
		<< lua.last_error();
}

TEST_F(LuaIntrospection, KeymapListOfAnUnknownMapRaises) {
	EXPECT_FALSE(run("lesh.keymap.list('emcas')"));
	EXPECT_NE(lua.last_error().find("unknown keymap 'emcas'"), std::string::npos) << lua.last_error();
}

TEST_F(LuaIntrospection, ActionListHasTheDescriptionAndOriginAndNoPlumbing) {
	ASSERT_TRUE(run("lesh.timer(1000, function() end)\n"
	                "lesh.action{ name = 'greet', desc = 'Say hi', run = function() end }\n"
	                "local greet, shipped\n"
	                "for _, a in ipairs(lesh.action.list()) do\n"
	                "  assert(not a.name:find('^lua_timer_') and a.name ~= 'lua_resume', a.name)\n"
	                "  assert(a.name:sub(1, 1) ~= '.', a.name)\n"
	                "  if a.name == 'greet' then greet = a end\n"
	                "  if a.name == 'beginning_of_line' then shipped = a end\n"
	                "end\n"
	                "assert(greet.desc == 'Say hi' and greet.file == 't' and greet.line == 2)\n"
	                "assert(shipped and shipped.file == nil)"))
		<< lua.last_error();
}

TEST_F(LuaIntrospection, HooksListHasTheEventOriginAndErrorCount) {
	ASSERT_TRUE(run("lesh.on('preexec', function() error('x') end)\n"
	                "local h = lesh.on('precmd', function() end)\n"
	                "h:close()"))
		<< lua.last_error();
	(void)stderr_during([&] { fire_preexec("a"); });
	ASSERT_TRUE(run("local l = lesh.hooks.list()\n"
	                "assert(#l == 1, #l)\n"
	                "assert(l[1].event == 'preexec' and l[1].file == 't' and l[1].line == 1)\n"
	                "assert(l[1].errors == 1, l[1].errors)"))
		<< lua.last_error();
}

// --- lesh.lazy ------------------------------------------------------------------------

using LuaLazy = lua_lazy;

TEST_F(LuaLazy, NothingLoadsUntilAKeyAndTheFirstPressRunsTheModulesBinding) {
	module("jump", "lesh.var.LOADS = (lesh.var.LOADS or '') .. 'x'\n"
	               "lesh.keymap.set('emacs', 'ctrl+g', 'beginning_of_line')");
	ASSERT_TRUE(run("lesh.lazy{ module = 'jump', keys = { 'ctrl+g' } }")) << lua.last_error();
	EXPECT_EQ(var("LOADS"), "<unset>");
	type(s, "echo hi");
	press(s, ctrl_g);
	EXPECT_EQ(var("LOADS"), "x");
	EXPECT_EQ(cursor_of(s), 0u) << "the press that loaded the module must also run its binding";
	press(s, ctrl_e);
	press(s, ctrl_g);
	EXPECT_EQ(var("LOADS"), "x");
	EXPECT_EQ(cursor_of(s), 0u);
	ASSERT_NE(lua.lazy_modules(), nullptr);
	EXPECT_EQ(lua.lazy_modules()->loaded(), 1u);
}

TEST_F(LuaLazy, AModuleThatDoesNotBindTheKeyGetsTheOldBindingBackAndAWarning) {
	module("idle", "lesh.var.IDLE = 'yes'");
	ASSERT_TRUE(run("lesh.lazy{ module = 'idle', keys = { 'ctrl+e' } }")) << lua.last_error();
	type(s, "echo");
	press(s, ctrl_a);
	const std::string err = stderr_during([&] { press(s, ctrl_e); });
	EXPECT_EQ(var("IDLE"), "yes");
	EXPECT_EQ(cursor_of(s), 4u) << "ctrl+e's old binding, end_of_line, runs";
	EXPECT_NE(err.find("did not bind"), std::string::npos) << err;
	press(s, ctrl_a);
	EXPECT_EQ(stderr_during([&] { press(s, ctrl_e); }), "");
	EXPECT_EQ(cursor_of(s), 4u);
}

TEST_F(LuaLazy, ACommandLoadsTheModuleAndRunsWithItsArguments) {
	module("hello", "lesh.builtin('hello', function(argv) lesh.var.HI = argv[2]; return 3 end)");
	ASSERT_TRUE(run("lesh.lazy{ module = 'hello', commands = { 'hello' } }")) << lua.last_error();
	(void)executor.run_input("set -o leshnici");
	EXPECT_EQ(executor.run_input("hello 'a b'"), 3);
	EXPECT_EQ(var("HI"), "a b");
	EXPECT_EQ(executor.run_input("hello c"), 3);
	EXPECT_EQ(var("HI"), "c");
}

TEST_F(LuaLazy, ACommandTheModuleMadeAFunctionRunsThatFunction) {
	module("fn", "lesh.cmd([[hello() { R=\"$1\"; }]])");
	ASSERT_TRUE(run("lesh.lazy{ module = 'fn', commands = { 'hello' } }")) << lua.last_error();
	(void)executor.run_input("set -o leshnici");
	EXPECT_EQ(executor.run_input("hello \"it's\""), 0);
	EXPECT_EQ(var("R"), "it's");
}

TEST_F(LuaLazy, AnEventLoadsTheModuleAndReachesTheHandlersItSubscribed) {
	module("watch", "lesh.on('preexec', function(e) lesh.var.SEEN = (lesh.var.SEEN or '') .. e.line end)");
	ASSERT_TRUE(run("lesh.lazy{ module = 'watch', events = { 'preexec' } }")) << lua.last_error();
	EXPECT_TRUE(shell.hooked(LESH_HOOK_PREEXEC));
	fire_preexec("a");
	EXPECT_EQ(var("SEEN"), "a");
	fire_preexec("b");
	EXPECT_EQ(var("SEEN"), "ab");
}

TEST_F(LuaLazy, OneSpecLoadsOnceAndEveryOtherTriggerIsSettled) {
	module("both", "lesh.var.N = (lesh.var.N or '') .. 'x'");
	ASSERT_TRUE(run("lesh.lazy{ module = 'both', keys = { 'ctrl+e' }, commands = { 'both_' },\n"
	                "           events = { 'preexec' } }"))
		<< lua.last_error();
	fire_preexec("a");
	EXPECT_EQ(var("N"), "x");
	EXPECT_FALSE(shell.hooked(LESH_HOOK_PREEXEC));
	type(s, "ab");
	press(s, ctrl_a);
	press(s, ctrl_e);
	EXPECT_EQ(cursor_of(s), 2u);
	(void)executor.run_input("set -o leshnici");
	EXPECT_EQ(executor.run_input("both_ 2>/dev/null"), 127);
	EXPECT_EQ(var("N"), "x");
}

// #540: the key does nothing while the file is broken, says so each time, and the first
// press after it is corrected loads it. LuaPlugins has the rest of the rule.
TEST_F(LuaLazy, AModuleThatRaisesIsReportedAtEachPressAndItsKeyWaits) {
	module("broken", "error('kaput')");
	ASSERT_TRUE(run("lesh.lazy{ module = 'broken', keys = { 'ctrl+e' } }")) << lua.last_error();
	type(s, "ab");
	press(s, ctrl_a);
	for (int press_no = 0; press_no < 2; ++press_no) {
		const std::string err = stderr_during([&] { press(s, ctrl_e); });
		EXPECT_EQ(err, "lesh: lazy module 'broken': lua/broken.lua:1: kaput\n");
		EXPECT_EQ(cursor_of(s), 0u);
	}
	module("broken", "lesh.keymap.set('emacs', 'ctrl+e', 'end_of_line')");
	press(s, ctrl_e);
	EXPECT_EQ(cursor_of(s), 2u);
}

TEST_F(LuaLazy, IsConfigOnly) {
	ASSERT_TRUE(run("lesh.on('preexec', function()\n"
	                "  ok, err = pcall(lesh.lazy, { module = 'm', commands = { 'm' } })\n"
	                "end)"))
		<< lua.last_error();
	fire_preexec("x");
	EXPECT_TRUE(run("assert(ok == false and err:find('only while a config loads'), err)"))
		<< lua.last_error();
}

TEST_F(LuaLazy, ASpecMistakeRaisesWithNothingRegistered) {
	EXPECT_FALSE(run("lesh.lazy{ module = 'm' }"));
	EXPECT_NE(lua.last_error().find("at least one"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.lazy{ module = 'm', keys = { 'ctrl+e' }, events = { 'preexek' } }"));
	EXPECT_NE(lua.last_error().find("did you mean 'preexec'"), std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.lazy{ module = 'm', commands = { 'cd' } }"));
	EXPECT_NE(lua.last_error().find("cd: is a shell builtin"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(action_exists("lazy_key_1"));
	EXPECT_FALSE(shell.hooked(LESH_HOOK_PREEXEC));
}

// --- check mode -----------------------------------------------------------------------

using LuaCheck = lua_lazy;

TEST_F(LuaCheck, CountsAndStubsWhatReachesOutsideTheProcess) {
	lesh::lua::check_counts counts;
	lua.set_check(&counts);
	const std::string marker = dir.file("ran");
	ASSERT_TRUE(run("lesh.opt.noclobber = true\n"
	                "lesh.alias{ ll = 'ls -l' }\n"
	                "assert(lesh.cmd('touch " + marker + "') == 0)\n"
	                "assert(lesh.source('/no/such/file') == true)\n"
	                "local job, why = lesh.job{ 'touch', '" + marker + "' }\n"
	                "assert(job == nil and why:find('not started'))\n"
	                "local t = lesh.timer(5, function() end)\n"
	                "t:close()\n"
	                "lesh.timer(5, function() end)\n"
	                "lesh.keymap.set('emacs', 'ctrl+g', 'end_of_line')"))
		<< lua.last_error();
	EXPECT_FALSE(std::filesystem::exists(marker));
	EXPECT_FALSE(action_exists("lua_timer_0")) << "a check registers no timer action";
	EXPECT_EQ(counts.options, 1u);
	EXPECT_EQ(counts.aliases, 1u);
	EXPECT_EQ(counts.commands, 1u);
	EXPECT_EQ(counts.sources, 1u);
	EXPECT_EQ(counts.jobs, 1u);
	EXPECT_EQ(counts.timers, 2u);
	EXPECT_EQ(counts.keys, 1u);
	EXPECT_EQ(counts.summary(), "1 option, 1 alias, 1 key, 2 timers (not started), "
	                            "1 job (not started), 1 lesh.cmd (not run), 1 lesh.source (not run)");
}

TEST_F(LuaCheck, LeshRunAnswersWithoutRunning) {
	lesh::lua::check_counts counts;
	lua.set_check(&counts);
	const std::string marker = dir.file("ran");
	ASSERT_TRUE(run("lesh.async(function()\n"
	                "  local r = lesh.run{ 'touch', '" + marker + "' }\n"
	                "  lesh.var.OK = tostring(r.ok)\n"
	                "end)"))
		<< lua.last_error();
	EXPECT_FALSE(std::filesystem::exists(marker));
	EXPECT_EQ(counts.programs, 1u);
	EXPECT_EQ(var("OK"), "true");
}

TEST_F(LuaCheck, WarningsAreCollectedNotPrinted) {
	lesh::lua::check_counts counts;
	lua.set_check(&counts);
	const std::string err = stderr_during([&] { ASSERT_TRUE(run("lesh.opt.noclober = true")); });
	EXPECT_EQ(err, "");
	ASSERT_EQ(counts.warnings.size(), 1u);
	EXPECT_EQ(counts.warnings[0], "t:1: unknown option 'noclober' (did you mean 'noclobber'?)");
	EXPECT_EQ(counts.options, 0u);
	EXPECT_EQ(counts.summary(), "nothing");
}

// --- the console: `leshper lua check` -------------------------------------------------

class UiLuaCheck : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state live;
	lesh::runtime::tree_walking_executor executor{pool, live};
	lesh::ui::lua_check_console console{
		live, lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")},
		&lesh::leshnici::install_prompt_modules};

	void SetUp() override { live.set_lua_console(&console); }

	void init(std::string_view code) {
		std::filesystem::create_directories(dir.file("config/lesh"));
		std::ofstream{dir.file("config/lesh/init.lua")} << code;
	}

	lesh::tl::small_string out;
	int check(std::string_view file = {}) {
		out.clear();
		return console.check(file, out);
	}
};

TEST_F(UiLuaCheck, ACleanConfigExitsZeroAndAppliesNothing) {
	init("lesh.alias{ zz = 'echo z' }\n"
	     "lesh.var.CHECKED = 'yes'\n"
	     "lesh.theme.set{ suggestion = '240' }\n"
	     "lesh.prompt.set('> ')\n"
	     "lesh.keymap.set('emacs', 'shift+right', 'forward_word')\n"
	     "lesh.keymap.set('emacs', 'ctrl+g', 'accept_line')");
	EXPECT_EQ(check(), 0) << out;
	EXPECT_EQ(out, "init.lua: 1 variable, 1 theme slot, 1 alias, 2 keys, 1 prompt\n");
	std::string_view value;
	EXPECT_FALSE(live.lookup("CHECKED", value));
	EXPECT_FALSE(live.lookup_alias("zz", value));
	EXPECT_FALSE(std::filesystem::exists(dir.file("cache/luac"))) << "a check writes no cache";
}

TEST_F(UiLuaCheck, WarningsExitOneAndAnErrorTwo) {
	init("lesh.opt.noclober = true");
	EXPECT_EQ(check(), 1);
	EXPECT_EQ(out, "init.lua: nothing\ninit.lua:1: unknown option 'noclober' (did you mean 'noclobber'?)\n");
	init("lesh.opt.noclobber = true\nerror('boom')");
	EXPECT_EQ(check(), 2);
	EXPECT_NE(out.find("init.lua: 1 option\n"), std::string::npos) << out;
	EXPECT_NE(out.find("init.lua:2: boom"), std::string::npos) << out;
	EXPECT_FALSE(live.opts().no_clobber);
}

TEST_F(UiLuaCheck, AMissingFileIsAnError) {
	EXPECT_EQ(check(), 2);
	EXPECT_NE(out.find("init.lua: no such file\n"), std::string::npos) << out;
	EXPECT_EQ(check(dir.file("nope.lua")), 2);
}

TEST_F(UiLuaCheck, ALazyModuleIsLoadedSoItsErrorsShow) {
	init("lesh.lazy{ module = 'later', keys = { 'ctrl+g' } }");
	std::filesystem::create_directories(dir.file("config/lesh/lua"));
	std::ofstream{dir.file("config/lesh/lua/later.lua")} << "lesh.opt.noclober = true";
	EXPECT_EQ(check(), 1) << out;
	EXPECT_NE(out.find("1 lazy module"), std::string::npos) << out;
	EXPECT_NE(out.find("later.lua:1: unknown option 'noclober'"), std::string::npos) << out;
}

// #540: what is wrong with the user's own plugins, each with init.lua's line. An own
// plugin with a pack's name does not end the config, but is an error.
TEST_F(UiLuaCheck, ThePluginsOfTheUsersOwnAreLoadedAndTheirMistakesShow) {
	std::filesystem::create_directories(dir.file("config/lesh/lua/plugins"));
	const auto plugin = [&](const char* name, std::string_view code) {
		std::ofstream{dir.file("config/lesh/lua/plugins/" + std::string{name} + ".lua")} << code;
	};
	plugin("good", "lesh.keymap.set('emacs', 'ctrl+g', 'end_of_line') lesh.builtin('good', function() end)");
	init("lesh.plugins{ 'npm', good = { keys = { 'ctrl+g' }, commands = { 'good' } } }");
	EXPECT_EQ(check(), 0) << out;
	EXPECT_NE(out.find("2 plugins"), std::string::npos) << out;

	plugin("idle", "-- does nothing yet");
	plugin("shell", "lesh.cmd('shell() { :; }')");
	plugin("bad", "error('kaput')");
	init("lesh.plugins{ idle = { keys = { 'ctrl+t' }, commands = { 'idle' } }, shell = { commands = { 'shell' } } }\n"
	     "lesh.plugins{ bad = { start = true }, gone = { events = { 'chpwd' } } }");
	EXPECT_EQ(check(), 1) << out;
	EXPECT_NE(out.find("\nplugin 'idle' (init.lua:1): did not bind the key ctrl+t that it waits for\n"
	                   "plugin 'idle' (init.lua:1): did not make the command idle that it waits for\n"),
	          std::string::npos)
		<< out;
	EXPECT_EQ(out.find("'shell'"), std::string::npos) << out;
	EXPECT_NE(out.find("\nplugin 'bad' (init.lua:2): lua/plugins/bad.lua:1: kaput\n"), std::string::npos) << out;
	EXPECT_EQ(out.find("kaput"), out.rfind("kaput")) << "once: " << out;
	EXPECT_NE(out.find("\nplugin 'gone' (init.lua:2): there is no file "), std::string::npos) << out;

	init("lesh.plugins{ git = { start = true } }\nlesh.alias.after = 'x'");
	EXPECT_EQ(check(), 2) << out;
	EXPECT_NE(out.find("1 alias"), std::string::npos) << out;
	EXPECT_NE(out.find("\ninit.lua:1: lesh.plugins: git is a pack of lesh; give your plugin another name than"
	                   " lua/plugins/git.lua\n"),
	          std::string::npos)
		<< out;
	init("\nlesh.plugins{ mine = {} }");
	EXPECT_EQ(check(), 2) << out;
	EXPECT_NE(out.find("init.lua:2: lesh.plugins: mine: say when to load it: keys, commands, events or start = true"),
	          std::string::npos)
		<< out;
}

// #449: a prompt module nothing registers, named and never shown. One that a
// plugin registers, or that stands below its first use, is none.
TEST_F(UiLuaCheck, APromptModuleNobodyRegistersIsNamed) {
	std::filesystem::create_directories(dir.file("config/lesh/lua"));
	std::ofstream{dir.file("config/lesh/lua/plugin.lua")}
		<< "lesh.prompt.module('from_plugin', function() end)";
	init("local P = lesh.prompt\n"
	     "local a, b, c = P.from_plugin(), P.below(), P.path()\n"
	     "P.module('below', function() end)\n"
	     "lesh.lazy{ module = 'plugin', keys = { 'ctrl+g' } }");
	EXPECT_EQ(check(), 0) << out;
	init("local P = lesh.prompt\n"
	     "local later = function() P.set(P(P.never_run())) end\n"
	     "local seg = P.gti()");
	EXPECT_EQ(check(), 1) << out;
	EXPECT_NE(out.find("\ninit.lua:3: unknown prompt module 'gti' (did you mean 'git'?)\n"),
	          std::string::npos) << out;
}

// #316: what the rc file added to the live editor - a `bind -x` action, a
// `bind -N` keymap - is there when init.lua runs, so a check sees it too.
TEST_F(UiLuaCheck, TheLiveEditorsActionsAndKeymapsAreInTheScratchWorld) {
	lesh::ui::leshper_binding_console bindings;
	live.set_binding_console(&bindings);
	ASSERT_EQ(bindings.create_keymap("mine", ""), lesh::runtime::binding_console::outcome::ok);
	ASSERT_EQ(bindings.bind_function("emacs", "ctrl+t", "pick"), lesh::runtime::binding_console::outcome::ok);
	init("lesh.keymap.set('mine', 'ctrl+g', 'function_pick')");
	EXPECT_EQ(check(), 0) << out;
	live.set_binding_console(nullptr);
	EXPECT_EQ(check(), 1) << out;
}

// The scratch shell is interactive, and the signals are the live one's.
TEST_F(UiLuaCheck, TheProcessKeepsItsSignals) {
	const lesh::testing::interactive_disposition_guard guard;
	init("lesh.alias{ zz = 'echo z' }");
	EXPECT_EQ(check(), 0) << out;
	EXPECT_EQ(guard.interrupt().installed(), reinterpret_cast<void*>(SIG_DFL));
	EXPECT_EQ(guard.quit().installed(), reinterpret_cast<void*>(SIG_DFL));
	EXPECT_EQ(guard.terminate().installed(), reinterpret_cast<void*>(SIG_DFL));
}

TEST_F(UiLuaCheck, TheBuiltinReachesTheConsole) {
	init("lesh.alias{ zz = 'echo z' }");
	EXPECT_EQ(executor.run_input("leshper lua check >/dev/null"), 0);
	EXPECT_EQ(executor.run_input("leshper lua nope 2>/dev/null"), 2);
	live.set_lua_console(nullptr);
	EXPECT_EQ(executor.run_input("leshper lua check 2>/dev/null"), 1);
}

} // namespace
