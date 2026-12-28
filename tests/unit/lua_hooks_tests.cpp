#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/callbacks.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "ui/prompt/abi.h"
#include "ui/prompt/prompt.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <unistd.h>

// #260: hooks, Lua builtins, prompt modules and typed prompts - in process,
// against a real shell state, executor and prompt engine. When the session
// fires each event, and that it does so in both execution modes, is UiPty's.

namespace {

namespace prompt = lesh::ui::prompt;

constexpr lesh::lua::prompt_abi kVerbs{
	&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg, &lesh_prompt_last_status,
	&lesh_prompt_set_surfaces, &lesh_prompt_save_surface, &lesh_prompt_save_module, &lesh_prompt_restore,
	&lesh_prompt_discard, &lesh_prompt_module_name,
};

prompt::state facts_at(std::string_view pwd) {
	prompt::state facts;
	facts.pwd = pwd;
	facts.home = "/home/u";
	return facts;
}

class lua_hooks : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	lesh::leshper::state s;
	prompt::engine engine;

	void SetUp() override {
		lua.set_reporting(false);
		lesh::leshper::context_of(s).actions().host_prompt = &engine;
		lua.attach_editor(&lesh::leshper::context_of(s).actions(), nullptr);
		lua.attach_prompt(&kVerbs);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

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

	std::string render(std::string_view pwd = "/home/u/src") {
		engine.render_full(facts_at(pwd));
		return std::string{engine.output(prompt::surface_id::left)};
	}
	std::string continuation() {
		return std::string{engine.output(prompt::surface_id::continuation)};
	}
};

// --- hooks -------------------------------------------------------------------------

using LuaHooks = lua_hooks;

TEST_F(LuaHooks, NothingSubscribedIsAFlagCheck) {
	for (uint32_t e = 0; e < lesh::runtime::shell_state::kHookEvents; ++e)
		EXPECT_FALSE(shell.hooked(e));
	ASSERT_TRUE(run("lesh.on('preexec', function() end)")) << lua.last_error();
	EXPECT_TRUE(shell.hooked(LESH_HOOK_PREEXEC));
	EXPECT_FALSE(shell.hooked(LESH_HOOK_PRECMD));
}

// THE STDIO CONTRACT (#316): what a handler writes with `io.write` or `print`
// is flushed when it returns to the shell, not when some later command happens
// to flush stdio. Read from a pipe standing in for fd 1, without a flush here.
TEST_F(LuaHooks, WhatAHandlerWritesIsOnItsWayWhenItReturns) {
	ASSERT_TRUE(run("lesh.on('preexec', function(ev) io.write('w:', ev.line); print('', 'p') end)"))
		<< lua.last_error();
	std::fflush(stdout);
	int fds[2] = {-1, -1};
	ASSERT_EQ(::pipe(fds), 0);
	const int saved = ::dup(STDOUT_FILENO);
	::dup2(fds[1], STDOUT_FILENO);
	fire_preexec("ls");
	::dup2(saved, STDOUT_FILENO);
	::close(saved);
	::close(fds[1]);
	(void)::fcntl(fds[0], F_SETFL, O_NONBLOCK);
	char got[64] = {};
	const ssize_t n = ::read(fds[0], got, sizeof got - 1);
	::close(fds[0]);
	EXPECT_EQ(std::string(got, n > 0 ? static_cast<size_t>(n) : 0), "w:ls\tp\n");
}

TEST_F(LuaHooks, EachEventCarriesItsFields) {
	ASSERT_TRUE(run("lesh.on('preexec', function(e) lesh.var.PRE = e.line end)\n"
	                "lesh.on('precmd', function(e) lesh.var.POST = e.status .. '/' .. e.duration_ms end)\n"
	                "lesh.on('chpwd', function(e) lesh.var.CD = e.old .. '>' .. e.new end)\n"
	                "lesh.on('exit', function(e) lesh.var.BYE = tostring(e.status) end)"))
		<< lua.last_error();
	fire_preexec("echo hi");
	lesh_hook_event post{};
	post.event = LESH_HOOK_PRECMD;
	post.status = 3;
	post.duration_ms = 42;
	shell.run_hooks(post);
	lesh_hook_event cd{};
	cd.event = LESH_HOOK_CHPWD;
	cd.old_dir = "/a";
	cd.old_dir_len = 2;
	cd.new_dir = "/b";
	cd.new_dir_len = 2;
	shell.run_hooks(cd);
	lesh_hook_event bye{};
	bye.event = LESH_HOOK_EXIT;
	bye.status = 7;
	shell.run_hooks(bye);
	EXPECT_EQ(var("PRE"), "echo hi");
	EXPECT_EQ(var("POST"), "3/42");
	EXPECT_EQ(var("CD"), "/a>/b");
	EXPECT_EQ(var("BYE"), "7");
}

TEST_F(LuaHooks, TheEventTableIsTheSameTableEveryTime) {
	ASSERT_TRUE(run("seen = {}\n"
	                "lesh.on('preexec', function(e) seen[#seen + 1] = e end)"))
		<< lua.last_error();
	fire_preexec("one");
	fire_preexec("two");
	EXPECT_TRUE(run("assert(#seen == 2 and seen[1] == seen[2] and seen[2].line == 'two')"))
		<< lua.last_error();
}

TEST_F(LuaHooks, OffUnsubscribesAndASecondOffIsANoOp) {
	ASSERT_TRUE(run("n = 0\n"
	                "h = lesh.on('preexec', function() n = n + 1 end)"))
		<< lua.last_error();
	fire_preexec("x");
	ASSERT_TRUE(run("h:close(); h:close()")) << lua.last_error();
	fire_preexec("y");
	EXPECT_FALSE(shell.hooked(LESH_HOOK_PREEXEC));
	EXPECT_TRUE(run("assert(n == 1)")) << lua.last_error();
}

TEST_F(LuaHooks, AHandlerTurningItselfOffMidDispatchLetsTheOthersRun) {
	ASSERT_TRUE(run("order = ''\n"
	                "local h\n"
	                "h = lesh.on('preexec', function() order = order .. 'a'; h:close() end)\n"
	                "lesh.on('preexec', function() order = order .. 'b' end)"))
		<< lua.last_error();
	fire_preexec("x");
	fire_preexec("y");
	EXPECT_TRUE(run("assert(order == 'abb', order)")) << lua.last_error();
}

TEST_F(LuaHooks, AnErrorIsReportedOnceThenCountedAndTheHandlerStays) {
	ASSERT_TRUE(run("n = 0\n"
	                "lesh.on('preexec', function() n = n + 1; error('boom') end)"))
		<< lua.last_error();
	const std::string first = stderr_during([&] { fire_preexec("x"); });
	const std::string second = stderr_during([&] { fire_preexec("y"); });
	EXPECT_NE(first.find("boom"), std::string::npos) << first;
	EXPECT_EQ(second, "");
	EXPECT_TRUE(shell.hooked(LESH_HOOK_PREEXEC));
	EXPECT_TRUE(run("assert(n == 2)")) << lua.last_error();
}

TEST_F(LuaHooks, AnUnknownEventRaisesWithTheNearestName) {
	EXPECT_FALSE(run("lesh.on('precdm', function() end)"));
	EXPECT_NE(lua.last_error().find("did you mean 'precmd'"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.on('precmd', 1)"));
	EXPECT_NE(lua.last_error().find("must be a function"), std::string::npos) << lua.last_error();
}

TEST_F(LuaHooks, ZshStyleFunctionsAreFlaggedByDefinition) {
	using hf = lesh::runtime::shell_state::hook_function;
	EXPECT_FALSE(shell.has_hook_function(hf::precmd));
	(void)executor.run_input("precmd() { :; }; preexec() { :; }");
	EXPECT_TRUE(shell.has_hook_function(hf::precmd));
	EXPECT_TRUE(shell.has_hook_function(hf::preexec));
	EXPECT_FALSE(shell.has_hook_function(hf::chpwd));
	(void)executor.run_input("unset -f precmd");
	EXPECT_FALSE(shell.has_hook_function(hf::precmd));
}

// --- builtins ----------------------------------------------------------------------

using LuaBuiltins = lua_hooks;

TEST_F(LuaBuiltins, RunsWithArgvAndAnswersItsStatus) {
	ASSERT_TRUE(run("lesh.builtin('greet', function(argv)\n"
	                "  lesh.var.GOT = table.concat(argv, ',')\n"
	                "  return #argv\n"
	                "end)"))
		<< lua.last_error();
	(void)executor.run_input("set -o leshnici");
	EXPECT_EQ(executor.run_input("greet a b"), 3);
	EXPECT_EQ(var("GOT"), "greet,a,b");
	// The argv table is reused: a shorter call sees no stale tail.
	EXPECT_EQ(executor.run_input("greet"), 1);
	EXPECT_EQ(var("GOT"), "greet");
}

// THE HANDLE (#316, ADR-0024): a builtin can be removed, and a handle names
// one registration - after the name is registered again, the old handle is
// dead and closing it removes nothing.
TEST_F(LuaBuiltins, AHandleClosesItsOwnRegistrationOnly) {
	(void)executor.run_input("set -o leshnici");
	ASSERT_TRUE(run("old = lesh.builtin('greet', function() return 3 end)\n"
	                "assert(old:alive() and old.name == 'greet')\n"
	                "new = lesh.builtin('greet', function() return 4 end)\n"
	                "assert(not old:alive() and new:alive())\n"
	                "old:close()"))
		<< lua.last_error();
	EXPECT_EQ(executor.run_input("greet"), 4);
	ASSERT_TRUE(run("new:close(); new:close(); assert(not new:alive())")) << lua.last_error();
	EXPECT_EQ(executor.run_input("greet 2>/dev/null"), 127);
}

TEST_F(LuaBuiltins, StatusConventions) {
	ASSERT_TRUE(run("lesh.builtin('yes_', function() return true end)\n"
	                "lesh.builtin('no_', function() return false end)\n"
	                "lesh.builtin('nil_', function() end)\n"
	                "lesh.builtin('bad_', function() error('nope') end)"))
		<< lua.last_error();
	(void)executor.run_input("set -o leshnici");
	EXPECT_EQ(executor.run_input("yes_"), 0);
	EXPECT_EQ(executor.run_input("no_"), 1);
	EXPECT_EQ(executor.run_input("nil_"), 0);
	int status = -1;
	const std::string err = stderr_during([&] { status = executor.run_input("bad_"); });
	EXPECT_EQ(status, 1);
	EXPECT_NE(err.find("nope"), std::string::npos) << err;
}

TEST_F(LuaBuiltins, OutputGoesThroughTheBuiltinsDescriptors) {
	ASSERT_TRUE(run("lesh.builtin('hello', function(argv) io.write('hi ', argv[2] or '', '\\n') end)"))
		<< lua.last_error();
	(void)executor.run_input("set -o leshnici");
	(void)executor.run_input("A=$(hello there)");
	EXPECT_EQ(var("A"), "hi there");
	(void)executor.run_input("B=$(hello piped | tr a-z A-Z)");
	EXPECT_EQ(var("B"), "HI PIPED");
	const std::string out = dir.file("out");
	(void)executor.run_input("hello file > '" + out + "'; C=$(cat '" + out + "')");
	EXPECT_EQ(var("C"), "hi file");
}

// #433: A LUA COMMAND IN `$( )` RUNS IN THE LAYER. `print`, `io.write` and
// `io.stdout:write` go to the capture through the builtin context, what it
// does to the SHELL the layer puts back, and its own Lua state stays (#331
// decision 2). The same answer as the forked lane, which still exists.
TEST_F(LuaBuiltins, InASubstitutionItRunsInTheLayerAndWritesTheCapture) {
	ASSERT_TRUE(run("lesh.builtin('two', function(argv)\n"
	                "  print('p', argv[2]); io.write('w\\n'); io.stdout:write('s\\n')\n"
	                "  lesh.var.LEAK = 'x'; lesh.cmd('echo cmd; cd /')\n"
	                "  bumps = (bumps or 0) + 1\n"
	                "  return 3\n"
	                "end)"))
		<< lua.last_error();
	(void)executor.run_input("set -o leshnici");
	const std::string here = var("PWD");
	const uint64_t layered = executor.captured_in_layer();
	const uint64_t forked = executor.forked_out_of_layer();
	EXPECT_EQ(executor.run_input("A=$(two a; echo st=$?)"), 0);
	EXPECT_EQ(var("A"), "p\ta\nw\ns\ncmd\nst=3");
	EXPECT_EQ(var("LEAK"), "<unset>");
	EXPECT_EQ(var("PWD"), here);
	EXPECT_EQ(executor.captured_in_layer(), layered + 1);
	EXPECT_EQ(executor.forked_out_of_layer(), forked);
	EXPECT_TRUE(run("assert(bumps == 1, tostring(bumps))")) << lua.last_error();
	// The forked lane: the same capture, the same nothing left behind.
	shell.set_subshells_in_layer(false);
	EXPECT_EQ(executor.run_input("B=$(two b; echo st=$?)"), 0);
	shell.set_subshells_in_layer(true);
	EXPECT_EQ(var("B"), "p\tb\nw\ns\ncmd\nst=3");
	EXPECT_EQ(var("LEAK"), "<unset>");
	EXPECT_EQ(var("PWD"), here);
}

TEST_F(LuaBuiltins, InSubshellReadsTheContext) {
	ASSERT_TRUE(run("lesh.builtin('spot', function() print(lesh.in_subshell()) end)")) << lua.last_error();
	(void)executor.run_input("set -o leshnici");
	const std::string out = dir.file("where");
	(void)executor.run_input("spot >'" + out + "'; (spot) >>'" + out + "'; W=$(spot)");
	std::FILE* f = std::fopen(out.c_str(), "r");
	ASSERT_NE(f, nullptr);
	char got[64] = {};
	const size_t n = std::fread(got, 1, sizeof got - 1, f);
	std::fclose(f);
	EXPECT_EQ(std::string(got, n), "false\ntrue\n");
	EXPECT_EQ(var("W"), "true");
	EXPECT_TRUE(run("assert(lesh.in_subshell() == false)")) << lua.last_error();
}

// #446: `os.getenv` reads the table of the shell it runs in - the layer a `$( )`
// opened, a forked child, a command's own assignment, a hook.
TEST_F(LuaBuiltins, GetenvSeesTheEnvironmentOfWhereItRuns) {
	ASSERT_TRUE(run("lesh.builtin('ge', function()\n"
	                "  print(tostring(os.getenv('GE')), tostring(lesh.env.GE))\n"
	                "end)\n"
	                "lesh.on('preexec', function() lesh.var.seen = tostring(os.getenv('GE')) end)"))
		<< lua.last_error();
	(void)executor.run_input("set -o leshnici; export GE=out");
	for (const bool layered : {true, false}) {
		shell.set_subshells_in_layer(layered);
		(void)executor.run_input("A=$(GE=in; ge) B=$(unset GE; ge) C=$(typeset +x GE; ge) D=$(ge)");
		(void)executor.run_input("E=$( (GE=sub; ge) ) F=$(GE=one ge; ge)");
		EXPECT_EQ(var("A"), "in\tin") << layered;
		EXPECT_EQ(var("B"), "nil\tnil") << layered;
		EXPECT_EQ(var("C"), "nil\tnil") << layered;
		EXPECT_EQ(var("D"), "out\tout") << layered;
		EXPECT_EQ(var("E"), "sub\tsub") << layered;
		EXPECT_EQ(var("F"), "one\tone\nout\tout") << layered;
	}
	shell.set_subshells_in_layer(true);
	(void)executor.run_input("GE=hook");
	fire_preexec("x");
	EXPECT_EQ(var("seen"), "hook");
}

TEST_F(LuaBuiltins, OffUnlessLeshniciIsOn) {
	ASSERT_TRUE(run("lesh.builtin('greet', function() return 0 end)")) << lua.last_error();
	(void)executor.run_input("set +o leshnici");
	int status = -1;
	(void)stderr_during([&] { status = executor.run_input("greet"); });
	EXPECT_EQ(status, 127);
}

TEST_F(LuaBuiltins, ACoreBuiltinsNameRaises) {
	EXPECT_FALSE(run("lesh.builtin('cd', function() end)"));
	EXPECT_NE(lua.last_error().find("cannot be replaced"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.builtin('a/b', function() end)"));
	EXPECT_NE(lua.last_error().find("not a command name"), std::string::npos) << lua.last_error();
}

// --- prompt modules ---------------------------------------------------------------

using LuaPrompt = lua_hooks;

TEST_F(LuaPrompt, AModuleRendersItsStringAndIsCachedPerRender) {
	ASSERT_TRUE(run("calls = 0\n"
	                "local P = lesh.prompt\n"
	                "local m = P.module('weather', function(ctx) calls = calls + 1; return 'sun' end)\n"
	                "P.set(P(m(), P.text(' '), m()))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "sun sun");
	EXPECT_TRUE(run("assert(calls == 1, calls)")) << lua.last_error();
	(void)render();
	EXPECT_TRUE(run("assert(calls == 2, calls)")) << lua.last_error();
}

TEST_F(LuaPrompt, AModuleSeesTheStatusAndItsType) {
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "local m = P.module('echo_ctx', function(ctx) return ctx.status .. ':' .. ctx.arg end)\n"
	                "P.set(P(m(nil, { type = 'x' })))"))
		<< lua.last_error();
	prompt::state facts = facts_at("/");
	facts.status = 4;
	engine.render_full(facts);
	EXPECT_EQ(engine.output(prompt::surface_id::left), "4:x");
}

TEST_F(LuaPrompt, AnErrorIsReportedOnceAndRendersEmpty) {
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "P.set(P(P.text('['), P.module('broken', function() error('bad') end)(), P.text(']')))"))
		<< lua.last_error();
	std::string out;
	const std::string first = stderr_during([&] { out = render(); });
	EXPECT_EQ(out, "[]");
	EXPECT_NE(first.find("bad"), std::string::npos) << first;
	EXPECT_EQ(stderr_during([&] { out = render(); }), "");
	EXPECT_EQ(lua.shell_callbacks()->module_errors("broken"), 2u);
}

TEST_F(LuaPrompt, RunAndCmdRaiseInsideAModule) {
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "P.set(P(P.module('forky', function() lesh.run{'true'}; return 'no' end)(),\n"
	                "        P.module('cmdy', function() lesh.cmd('true'); return 'no' end)()))"))
		<< lua.last_error();
	std::string out;
	const std::string err = stderr_during([&] { out = render(); });
	EXPECT_EQ(out, "");
	EXPECT_NE(err.find("lesh.run is not available in a prompt module"), std::string::npos) << err;
	EXPECT_NE(err.find("lesh.cmd is not available in a prompt module"), std::string::npos) << err;
}

// --- typed prompts ------------------------------------------------------------------

TEST_F(LuaPrompt, StylesComposeByOrAndIntern) {
	EXPECT_TRUE(run("local S = lesh.styles\n"
	                "assert(S(S.cyan, S.bold) == S(S.bold, S.cyan))\n"
	                "assert(S(S.cyan, S.bold) == S('cyan.bold'))\n"
	                "assert(S(S.red, S.cyan) == S.cyan)\n"
	                "assert(S.hex(0x89dceb) == S('#89dceb'))\n"
	                "assert(S(S.fg(1), S.bg(S.blue)) == S('1+blue'))\n"
	                "assert(S() == S.none)"))
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.styles.hex(-1)"));
	EXPECT_FALSE(run("lesh.styles('not a style')"));
}

TEST_F(LuaPrompt, ATypedPromptRendersAsItsTemplateDoes) {
	ASSERT_TRUE(run("local P, S = lesh.prompt, lesh.styles\n"
	                "P.set(P(P.path(S(S.cyan, S.bold)), ' ', P.char('>', '#', S.blue), ' '),\n"
	                "      P(P.literal('\\\\', S.red), ' '))"))
		<< lua.last_error();
	const std::string typed = render();
	const std::string typed_cont = continuation();

	ASSERT_TRUE(run("lesh.prompt.set('{path:cyan.bold} {char:blue:> #} ', '{literal:red::\\\\\\\\} ')"))
		<< lua.last_error();
	EXPECT_EQ(render(), typed);
	EXPECT_EQ(continuation(), typed_cont);
	EXPECT_NE(typed.find("~/src"), std::string::npos) << typed;
	EXPECT_NE(typed.find(">"), std::string::npos) << typed;
}

// #516: `P.right()` is `{right}`.
TEST_F(LuaPrompt, WhatFollowsRightStandsAtTheRightEdge) {
	ASSERT_TRUE(run("local P, S = lesh.prompt, lesh.styles\n"
	                "P.set(P(P.path(), '> ', P.right(), P.char('r', 'R', S.red), P.group(' (', P.path(), ')')),\n"
	                "      P('> ', P.right({ type = 'transient' }), 'more'))")) << lua.last_error();
	const std::string left = render();
	const std::string right{engine.right(prompt::surface_id::left)};
	EXPECT_EQ(left, "~/src> ");
	EXPECT_EQ(right, engine.right(prompt::surface_id::left));
	EXPECT_NE(right.find(" (~/src)"), std::string::npos) << right;
	EXPECT_FALSE(engine.right_transient(prompt::surface_id::left));
	EXPECT_TRUE(engine.right_transient(prompt::surface_id::continuation));
	EXPECT_EQ(engine.right(prompt::surface_id::continuation), "more");
	ASSERT_TRUE(run("lesh.prompt.set('{path}> {right}{char:red:r R}( \\\\({path}\\\\))', '> {right::transient}more')"))
		<< lua.last_error();
	EXPECT_EQ(render(), left);
	EXPECT_EQ(engine.right(prompt::surface_id::left), right);

	const struct {
		const char* code;
		const char* message;
	} wrong[] = {
		{"P.set(P('a', P.group(P.right())))", "right stands outside a group"},
		{"P.set(P(P.right(), P.right()))", "right stands once"},
		{"P.set(P(P.right({ prefix = 'x' })))", "right takes no style and no text"},
		{"P.set(P(P.right({ failed = 'red' })))", "right takes no style and no text"},
		{"P.set(P(P.right({ type = 'once' })))", "right has no type 'once'"},
		{"P.set('{path}{rigth}')", "unknown module 'rigth' at byte 7 (did you mean 'right'?)"},
		{"P.right('red')", "lesh.prompt.right: options must be a table, not string"},
		{"P.module('right', function() end)", "right is the name of the prompt's right side"},
	};
	for (const auto& one : wrong) {
		EXPECT_FALSE(run(std::string{"local P = lesh.prompt\n"} + one.code)) << one.code;
		EXPECT_NE(lua.last_error().find(one.message), std::string::npos) << one.code << ": " << lua.last_error();
	}
	EXPECT_EQ(render(), left) << "nothing applied";
}

// Each names the line that called `module`, and so does a module's own error.
TEST_F(LuaPrompt, AModulesMistakesNameTheUsersLine) {
	for (const auto& [code, message] : std::initializer_list<std::pair<const char*, const char*>>{
			{"\nlesh.prompt.module('right', function() end)", "t:2: lesh.prompt.module: right is the name"},
			{"\nlesh.prompt.module('Bad-Name', function() end)", "t:2: lesh.prompt.module: name must be snake_case"},
			{"\nlesh.prompt.module('weather')", "t:2: lesh.prompt.module: weather: must be a function"}}) {
		EXPECT_FALSE(run(code)) << code;
		EXPECT_NE(lua.last_error().find(message), std::string::npos) << lua.last_error();
	}
}

TEST_F(LuaPrompt, AGroupHidesWhenItsChildrenDo) {
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "P.set(P('a', P.group(' (', P.env('NOPE_UNSET'), ')'), 'b'))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "ab");
}

TEST_F(LuaPrompt, ABadSegmentRaisesAndNothingApplies) {
	ASSERT_TRUE(run("lesh.prompt.set(lesh.prompt('before'), lesh.prompt('cont'))")) << lua.last_error();
	EXPECT_FALSE(run("local P = lesh.prompt\n"
	                 "P.set(P('x'), P(P.gti()))"));
	EXPECT_NE(lua.last_error().find("continuation: unknown module 'gti'"), std::string::npos)
		<< lua.last_error();
	EXPECT_NE(lua.last_error().find("t:2"), std::string::npos) << lua.last_error();
	EXPECT_EQ(render(), "before");
	EXPECT_EQ(continuation(), "cont");
}

// #449: a wrong name says what was meant, where it is known to be wrong.
TEST_F(LuaPrompt, AWrongModuleNameSaysWhatWasMeant) {
	const struct {
		const char* code;
		const char* message;
	} cases[] = {
		{"local P = lesh.prompt\nP.set(P(P.word(), P.wrod()))",
		 "t:2: lesh.prompt.set: main: unknown module 'wrod' (did you mean 'word'?)"},
		{"\nlesh.prompt.set(nil, '{wrod}')", "unknown module 'wrod' at byte 1 (did you mean 'word'?)"},
		{"local P = lesh.prompt\nP.set(P(P.txt()))", "unknown module 'txt' (did you mean 'text'?)"},
		{"local P = lesh.prompt\nP.set(P(P.nothing_like_it()))", "unknown module 'nothing_like_it'"},
		// No module is ever called so.
		{"\nlocal x = lesh.prompt.Word", "t:2: lesh.prompt: unknown module 'Word' (did you mean 'word'?)"},
	};
	for (const auto& c : cases) {
		ASSERT_TRUE(run("lesh.prompt.module('word', function() return 'w' end)")) << lua.last_error();
		EXPECT_FALSE(run(c.code)) << c.code;
		EXPECT_NE(lua.last_error().find(c.message), std::string::npos) << c.code << ": " << lua.last_error();
	}
}

// The name is looked up by the `set` that shows it, so what registers it may
// stand below, in a file loaded later or in a callback.
TEST_F(LuaPrompt, AModuleMayBeNamedBeforeItIsRegistered) {
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "local make = P.later\n"
	                "local leaf = make()\n"
	                "local show = function() P.set(P(leaf, make(nil, { prefix = '<' }))) end\n"
	                "assert(not pcall(show))\n"
	                "P.module('later', function() return 'l' end)\n"
	                "P.set(P(leaf, make(nil, { prefix = '<' })))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "l<l");
}

TEST_F(LuaPrompt, AnOmittedContinuationIsLeftAlone) {
	ASSERT_TRUE(run("lesh.prompt.set(lesh.prompt('a'), lesh.prompt('b'))\n"
	                "lesh.prompt.set(lesh.prompt('c'))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "c");
	EXPECT_EQ(continuation(), "b");
}

// --- the scratch stack's contract (#284) ----------------------------------------------

TEST_F(LuaPrompt, AHandleUsedAfterSetRaisesAtTheUsersLine) {
	EXPECT_FALSE(run("local P = lesh.prompt\n"
	                 "local lit = P.literal('x')\n"
	                 "P.set(P(lit))\n"
	                 "P.set(P(lit))"));
	EXPECT_NE(lua.last_error().find("t:4: lesh.prompt: prompt value used after P.set; build it again"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_EQ(render(), "x");
	EXPECT_FALSE(run("local P = lesh.prompt\n"
	                 "local p = P('y')\n"
	                 "P.set(p)\n"
	                 "P.set(p)"));
	EXPECT_NE(lua.last_error().find("t:4: lesh.prompt.set: prompt value used after P.set"), std::string::npos)
		<< lua.last_error();
	EXPECT_EQ(render(), "y");
}

TEST_F(LuaPrompt, AConstructorsErrorNamesTheUsersLine) {
	const struct {
		const char* code;
		const char* message;
	} cases[] = {
		{"\nlesh.prompt.path('not a style')", "t:2: lesh.prompt.path: not a style"},
		{"\nlesh.prompt.path(nil, 5)", "t:2: lesh.prompt.path: options must be a table"},
		{"\nlesh.prompt.path(nil, { type = 1 })", "t:2: lesh.prompt.path: option type must be a string"},
		{"\nlesh.prompt.literal('x', {})", "t:2: lesh.prompt.literal: a style must be"},
		{"\nlesh.prompt.group()", "t:2: lesh.prompt.group: needs at least one segment"},
		{"\nlesh.prompt('a', lesh.styles.red)", "t:2: lesh.prompt: argument 2 is not a segment (a number)"},
		{"\nlesh.prompt.group(lesh.prompt('a'))", "t:2: lesh.prompt.group: argument 1 is not a segment (a prompt)"},
		{"\nlesh.prompt.set(lesh.prompt.git())", "t:2: lesh.prompt.set: expected lesh.prompt(...) or a template string, not a segment"},
	};
	for (const auto& c : cases) {
		EXPECT_FALSE(run(c.code)) << c.code;
		EXPECT_NE(lua.last_error().find(c.message), std::string::npos) << c.code << ": " << lua.last_error();
	}
}

TEST_F(LuaPrompt, LeavesNeverExpire) {
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "local m = P.module('word', function() return 'w' end)()\n"
	                "P.set(P(m))\n"
	                "P.set(P(m, P.space, m))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "w w");
}

TEST_F(LuaPrompt, ASetReleasesTheValuesItsCoroutineNeverSet) {
	// `kept` was built first and never set: the set below it reclaims it with
	// its own records, so using it afterwards raises rather than rendering
	// something else.
	EXPECT_FALSE(run("local P = lesh.prompt\n"
	                 "local kept = P('kept', P.literal('!'))\n"
	                 "P.set(P('a'), P('b'))\n"
	                 "P.set(kept)"));
	EXPECT_NE(lua.last_error().find("t:4: lesh.prompt.set: prompt value used after P.set"), std::string::npos)
		<< lua.last_error();
	EXPECT_EQ(render(), "a");
	EXPECT_EQ(continuation(), "b");
}

TEST_F(LuaPrompt, ALeftoverValueDoesNotPinTheStackToItsCoroutine) {
	// A value built in the main chunk and never set holds the stack for the
	// main chunk only until its next set, a template one included.
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "local leftover = P.literal('never set')\n"
	                "local ok, err = coroutine.resume(coroutine.create(function() return P('y') end))\n"
	                "assert(not ok and err:find('being built in another coroutine'), err)\n"
	                "P.set('{literal:::main}')\n"
	                "assert(coroutine.resume(coroutine.create(function() P.set(P('co')) end)))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "co");
	// The same from inside a coroutine: its leftover is gone with its set.
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "assert(coroutine.resume(coroutine.create(function()\n"
	                "  local leftover = P.literal('x')\n"
	                "  P.set(P('inner'))\n"
	                "end)))\n"
	                "P.set(P('outer'))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "outer");
}

TEST_F(LuaPrompt, StylesArePackedNumbersAndATruecolourBackgroundRenders) {
	ASSERT_TRUE(run("local S = lesh.styles\n"
	                "assert(S.none == 0 and S() == 0)\n"
	                "assert(S.bold == 1 and S(S.bold, S.italic) == 5)\n"
	                "assert(S(S.red, S.bold) == S.red + S.bold)\n"
	                "assert(S.bg(S.hex(0x123456)) >= 2^41)\n"
	                "assert(S.bg(S.hex(0x123456)) == S.bg(S.hex(0x123456)))"))
		<< lua.last_error();
	EXPECT_FALSE(run("\nlesh.prompt.path(300 * 2^32)"));
	EXPECT_NE(lua.last_error().find("t:2: lesh.prompt.path: not a style"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("\nlesh.styles(lesh.styles.red, 3.5)"));
	EXPECT_NE(lua.last_error().find("t:2: lesh.styles"), std::string::npos) << lua.last_error();
	ASSERT_TRUE(run("lesh.prompt.set('{literal:1+#123456.bold::x}{literal:#abcdef+2::y}')")) << lua.last_error();
	const std::string templated = render();
	ASSERT_TRUE(run("local P, S = lesh.prompt, lesh.styles\n"
	                "P.set(P(P.literal('x', S(S.fg(1), S.bold, S.bg(S.hex(0x123456)))),\n"
	                "        P.literal('y', S(S.hex(0xabcdef), S.bg(S.fg(2))))))"))
		<< lua.last_error();
	EXPECT_EQ(render(), templated);
}

TEST_F(LuaPrompt, ABuildBelongsToOneCoroutine) {
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "local open = P.literal('x')\n"
	                "local ok, err = coroutine.resume(coroutine.create(function() return P('y') end))\n"
	                "assert(not ok and err:find('being built in another coroutine'), err)\n"
	                "P.set(P(open))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "x");
	// Released, the stack belongs to whoever builds next.
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "local co = coroutine.create(function() P.set(P('z')) end)\n"
	                "assert(coroutine.resume(co))"))
		<< lua.last_error();
	EXPECT_EQ(render(), "z");
}

TEST_F(LuaPrompt, ModuleOptionsAndCharSlotsReachTheEngine) {
	// A module given options is a record rather than a leaf; its slots and a
	// char's two texts render as the template's do.
	ASSERT_TRUE(run("lesh.prompt.module('word', function(ctx) return ctx.arg end)\n"
	                "lesh.prompt.set('{word::T:<:>} {char::% #}')"))
		<< lua.last_error();
	const std::string templated = render();
	EXPECT_EQ(templated, "<T> %");
	ASSERT_TRUE(run("local P = lesh.prompt\n"
	                "P.set(P(P.word(nil, { type = 'T', prefix = '<', postfix = '>' }), ' ', P.char('%', '#')))"))
		<< lua.last_error();
	EXPECT_EQ(render(), templated);
}

TEST_F(LuaPrompt, ThemeSetTakesStyleValues) {
	ASSERT_TRUE(run("local S = lesh.styles\n"
	                "lesh.theme.set('command', S(S.cyan, S.bold))\n"
	                "lesh.theme.set{ error = S(S.hex(0xff0000), S.bg(S.fg(8))) }"))
		<< lua.last_error();
	EXPECT_EQ(var("LESH_COLOR_COMMAND"), "6.bold");
	EXPECT_EQ(var("LESH_COLOR_ERROR"), "#ff0000+8");
}

// --- the char module ------------------------------------------------------------------

TEST(UiPromptChar, RendersTheNormalTextUnlessPrivileged) {
	prompt::engine which;
	lesh::tl::small_string error;
	ASSERT_TRUE(which.set_template(prompt::surface_id::left, "{char::> #}", error)) << error;
	which.set_privileged(false);
	which.render_full(facts_at("/"));
	EXPECT_EQ(which.output(prompt::surface_id::left), ">");
	which.set_privileged(true);
	which.render_full(facts_at("/"));
	EXPECT_EQ(which.output(prompt::surface_id::left), "#");
}

TEST(UiPromptChar, DefaultsAndRefusals) {
	prompt::engine which;
	which.set_privileged(false);
	lesh::tl::small_string error;
	ASSERT_TRUE(which.set_template(prompt::surface_id::left, "{char}", error)) << error;
	which.render_full(facts_at("/"));
	EXPECT_EQ(which.output(prompt::surface_id::left), "\xC2\xBB");
	which.set_privileged(true);
	ASSERT_TRUE(which.set_template(prompt::surface_id::left, "{char::$}", error)) << error;
	which.render_full(facts_at("/"));
	EXPECT_EQ(which.output(prompt::surface_id::left), "#");
	EXPECT_FALSE(which.set_template(prompt::surface_id::left, "{char::a b c}", error));
	EXPECT_FALSE(which.set_template(prompt::surface_id::left, "{char::a }", error));
}

} // namespace
