#include "leshnici/leshnici.h"
#include "leshper/abi.h"
#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/callbacks.h"
#include "lua/jobs.h"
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

#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <unistd.h>

// #313: the Lua layer's memory-safety defects, each one an input the prelude
// never sends or an order of events the happy path never takes. Every test
// here failed under ASan before its fix - an overflow, a use after free, or a
// loop that did not end.

namespace {

using namespace lesh::leshper;
namespace prompt = lesh::ui::prompt;

constexpr lesh::lua::prompt_abi kVerbs{
	&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg, &lesh_prompt_last_status,
	&lesh_prompt_set_surfaces, &lesh_prompt_save_surface, &lesh_prompt_save_module, &lesh_prompt_restore,
	&lesh_prompt_discard,
};

constexpr char32_t ctrl_g = 0x07;

class lua_safety : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	state s;
	prompt::engine engine;

	void SetUp() override {
		lua.set_reporting(false);
		context_of(s).actions().host_prompt = &engine;
		lua.attach_editor(&context_of(s).actions(), nullptr);
		lua.attach_prompt(&kVerbs);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	void module(std::string_view name, std::string_view code) {
		std::filesystem::create_directories(dir.file("config/lesh/lua"));
		std::ofstream{dir.file("config/lesh/lua/" + std::string{name} + ".lua")} << code;
	}

	[[nodiscard]] std::string var(std::string_view name) const {
		std::string_view value;
		return shell.lookup(name, value) ? std::string{value} : std::string{"<unset>"};
	}

	[[nodiscard]] lesh_registry* registry() { return &context_of(s).actions(); }

	[[nodiscard]] bool action_exists(std::string_view name) {
		std::uint32_t id = 0;
		return lesh_action_id(registry(), name.data(), name.size(), &id) == LESH_OK;
	}

	std::string render() {
		prompt::state facts;
		facts.pwd = "/";
		facts.home = "/home/u";
		engine.render_full(facts);
		return std::string{engine.output(prompt::surface_id::left)};
	}

	void expect_error(std::string_view code, std::string_view words) {
		EXPECT_FALSE(run(code)) << code;
		EXPECT_NE(lua.last_error().find(words), std::string::npos) << lua.last_error();
	}
};

using LuaSafety = lua_safety;

// --- 1. lesh.prompt.set from inside a render ------------------------------------------

TEST_F(LuaSafety, PromptSetInsideAPromptModuleRaisesAndTheRenderSurvives) {
	// Before: the set replaced the program `render_surface` was walking, and the
	// rest of the walk read freed steps.
	ASSERT_TRUE(run("lesh.prompt.module('evil', function()\n"
	                "  local ok, err = pcall(lesh.prompt.set, 'gone')\n"
	                "  lesh.var.WHY = ok and 'applied' or err\n"
	                "  return 'e'\n"
	                "end)\n"
	                "lesh.prompt.set('{evil}-{evil::x}-tail')"))
		<< lua.last_error();
	EXPECT_EQ(render(), "e-e-tail");
	EXPECT_NE(var("WHY").find("not available in a prompt module"), std::string::npos) << var("WHY");
	EXPECT_EQ(render(), "e-e-tail") << "the prompt is still the one that was set";
}

struct reentry {
	lesh_registry* registry = nullptr;
	int32_t set = LESH_OK;
	int32_t clear = LESH_OK;
};

int32_t reentering_module(lesh_prompt_context* context, void* userdata) {
	auto& r = *static_cast<reentry*>(userdata);
	size_t length = 0;
	r.set = lesh_prompt_set(r.registry, 0, "gone", 4, nullptr, 0, &length);
	r.clear = lesh_prompt_clear(r.registry, 0);
	(void)lesh_prompt_write(context, "c", 1);
	return LESH_PROMPT_READY;
}

TEST_F(LuaSafety, ACModuleSettingThePromptMidRenderIsRefused) {
	reentry r{registry()};
	ASSERT_EQ(lesh_prompt_module_register(registry(), "reenter", &reentering_module, &r), LESH_OK);
	size_t length = 0;
	ASSERT_EQ(lesh_prompt_set(registry(), 0, "{reenter}-tail", 14, nullptr, 0, &length), LESH_OK);
	EXPECT_EQ(render(), "c-tail");
	EXPECT_EQ(r.set, LESH_ERR_REFUSED);
	EXPECT_EQ(r.clear, LESH_ERR_REFUSED);
	EXPECT_FALSE(engine.rendering());
	// Outside a render the same verbs work.
	EXPECT_EQ(lesh_prompt_set(registry(), 0, "plain", 5, nullptr, 0, &length), LESH_OK);
	EXPECT_EQ(render(), "plain");
}

// --- 2. lesh.api trusting the prelude's shapes ----------------------------------------

TEST_F(LuaSafety, KeymapBindRefusesANegativeOrFractionalCount) {
	// Before: -1 as size_t wrapped the shape check and pass two wrote keys
	// past the block.
	expect_error("lesh.api.keymap_bind({1, 1, -1, 1, 1, 0})", "short of keys");
	expect_error("lesh.api.keymap_bind({1, 1, 0.5, 1})", "integers expected");
	expect_error("lesh.api.keymap_bind({1, 1, 2, 1})", "short of keys");
}

// The prelude's handle for stack position `p` (generation 0).
std::string handle(int p) { return "(2^51 + " + std::to_string(p) + ")"; }

TEST_F(LuaSafety, PromptSetRefusesASelfReferencingGroup) {
	// A prompt whose one child is a group whose one child is that group: before,
	// each level claimed another slot past the block until the walk overflowed it.
	expect_error("local h = " + handle(5) + "\n"
	             "lesh.api.prompt_set({-5, 0, 1, h, -4, 0, 1, h}, {}, {}, {}, {}, " + handle(1)
	                 + ", nil, 4, 0)",
	             "malformed prompt record");
}

TEST_F(LuaSafety, PromptSetRefusesCountsTheBlockDoesNotHold) {
	expect_error("lesh.api.prompt_set({-5, 0, -1}, {}, {}, {}, {}, " + handle(1) + ", nil, 0, 0)",
	             "malformed prompt record");
	expect_error("lesh.api.prompt_set({-5, 0, 1e6}, {}, {}, {}, {}, " + handle(1) + ", nil, 0, 0)",
	             "malformed prompt record");
	expect_error("lesh.api.prompt_set({-5, 0, 0.5}, {}, {}, {}, {}, " + handle(1) + ", nil, 4, 0)",
	             "malformed prompt record");
}

TEST_F(LuaSafety, PromptSetRefusesCharTextBeyondCharBytes) {
	// Before: the two texts were copied into a buffer sized by `char_bytes`, 0.
	expect_error("local s = string.rep('n', 4096)\n"
	             "lesh.api.prompt_set({-5, 0, 1, " + handle(5) + ", -2, 0, 0, s, s}, {}, {}, {}, {}, "
	                 + handle(1) + ", nil, 4, 0)",
	             "malformed prompt record");
}

TEST_F(LuaSafety, LazyRegisterRefusesAKeyCountThatDoesNotAdvance) {
	// Before: `at += 2 + n` with n = -2 never moved, and add looped forever.
	expect_error("lesh.api.lazy_register('m', {1, -2, 7}, {}, {}, 't', 1)", "malformed key list");
	expect_error("lesh.api.lazy_register('m', {1, 3, 7}, {}, {}, 't', 1)", "malformed key list");
	EXPECT_FALSE(action_exists("lazy_key_1"));
}

// --- 3. run_extension reading its row after the call ----------------------------------

TEST_F(LuaSafety, ALazyCommandThatUnregistersItselfReadsNoFreedRowOnABrokenPipe) {
	// The module registers another builtin, which grows the merged table into
	// new storage, and makes `hello` a function, so the placeholder's row goes:
	// the row `run_extension` was handed is freed while it runs. Its `cat` then
	// finds the reader gone, and the seam's failure path read the freed row.
	lesh::leshnici::install_builtins(shell);
	const std::string file = dir.file("data");
	std::ofstream{file} << std::string(64 * 1024, 'x');
	module("fnp", "lesh.builtin('other', function() return 0 end)\n"
	              "lesh.cmd([[hello() { cat \"$1\"; }]])");
	ASSERT_TRUE(run("lesh.lazy{ module = 'fnp', commands = { 'hello' } }")) << lua.last_error();
	(void)executor.run_input("set -o leshnici");

	struct sigaction before {};
	ASSERT_EQ(::sigaction(SIGPIPE, nullptr, &before), 0);
	int fds[2];
	ASSERT_EQ(::pipe(fds), 0);
	::close(fds[0]);
	std::fflush(stdout);
	const int saved = ::dup(STDOUT_FILENO);
	::dup2(fds[1], STDOUT_FILENO);
	::close(fds[1]);
	::testing::internal::CaptureStderr();
	const int status = executor.run_input("trap '' PIPE; hello '" + file + "'");
	const std::string err = ::testing::internal::GetCapturedStderr();
	std::fflush(stdout);
	std::clearerr(stdout);
	::dup2(saved, STDOUT_FILENO);
	::close(saved);
	(void)executor.run_input("trap - PIPE");
	::sigaction(SIGPIPE, &before, nullptr);

	EXPECT_NE(status, 0);
	// `cat` says it once. The second line, if any, names `hello` - the word the
	// row was found by - never a row that happens to sit where it was.
	const std::string_view words = "cat: write error: Broken pipe";
	const std::size_t first = err.find(words);
	EXPECT_NE(first, std::string::npos) << err;
	EXPECT_EQ(err.find(words, first + 1), std::string::npos) << err;
}

TEST_F(LuaSafety, ANestedBuiltinOnADeadPipeIsReportedOnceByTheInnermostWriter) {
	// #318: `hello` is the lazy placeholder, an extension builtin, and the `cat`
	// its function runs is another. cat noted the broken pipe, and the note was
	// still up when the placeholder's own call returned, so the outer seam
	// reported `hello: write error` after cat's line. An external script that
	// runs cat prints cat's line only.
	lesh::leshnici::install_builtins(shell);
	const std::string file = dir.file("data");
	std::ofstream{file} << std::string(64 * 1024, 'x');
	module("nested", "lesh.cmd([[hello() { cat \"$1\"; }]])");
	ASSERT_TRUE(run("lesh.lazy{ module = 'nested', commands = { 'hello' } }")) << lua.last_error();
	(void)executor.run_input("set -o leshnici");

	struct sigaction before {};
	ASSERT_EQ(::sigaction(SIGPIPE, nullptr, &before), 0);
	int fds[2];
	ASSERT_EQ(::pipe(fds), 0);
	::close(fds[0]);
	std::fflush(stdout);
	const int saved = ::dup(STDOUT_FILENO);
	::dup2(fds[1], STDOUT_FILENO);
	::close(fds[1]);
	::testing::internal::CaptureStderr();
	const int status = executor.run_input("trap '' PIPE; hello '" + file + "'");
	const std::string err = ::testing::internal::GetCapturedStderr();
	std::fflush(stdout);
	std::clearerr(stdout);
	::dup2(saved, STDOUT_FILENO);
	::close(saved);
	(void)executor.run_input("trap - PIPE");
	::sigaction(SIGPIPE, &before, nullptr);

	EXPECT_NE(status, 0);
	EXPECT_NE(err.find("cat: write error: Broken pipe"), std::string::npos) << err;
	EXPECT_EQ(err.find("hello:"), std::string::npos) << err;
	EXPECT_EQ(err.find("write error"), err.rfind("write error")) << err;
}

// --- 4. lesh.lazy owning a name it does not hold --------------------------------------

TEST_F(LuaSafety, ALazyCommandOverALuaBuiltinPutsTheBuiltinBack) {
	// Before: the Lua builtin's name made the placeholder look replaced, so it
	// stayed, and ran itself through eval until the nesting limit.
	module("plain", "lesh.var.LOADED = 'yes'");
	ASSERT_TRUE(run("lesh.builtin('hello', function() lesh.var.RAN = 'old'; return 5 end)\n"
	                "lesh.lazy{ module = 'plain', commands = { 'hello' } }"))
		<< lua.last_error();
	(void)executor.run_input("set -o leshnici");
	EXPECT_EQ(executor.run_input("hello"), 5);
	EXPECT_EQ(var("LOADED"), "yes");
	EXPECT_EQ(var("RAN"), "old");
	EXPECT_EQ(executor.run_input("hello"), 5);
}

TEST_F(LuaSafety, OneSpecLoadingLeavesAnotherSpecsPlaceholderForTheSameCommand) {
	// Before: `first` loading by its event took the `dup` row, which was
	// `second`'s placeholder, and `second` never loaded.
	module("first", "lesh.var.FIRST = 'yes'");
	module("second", "lesh.builtin('dup', function() lesh.var.SECOND = 'ran'; return 4 end)");
	ASSERT_TRUE(run("lesh.lazy{ module = 'first', commands = { 'dup' }, events = { 'preexec' } }\n"
	                "lesh.lazy{ module = 'second', commands = { 'dup' } }"))
		<< lua.last_error();
	lesh_hook_event ev{};
	ev.event = LESH_HOOK_PREEXEC;
	shell.run_hooks(ev);
	EXPECT_EQ(var("FIRST"), "yes");
	(void)executor.run_input("set -o leshnici");
	EXPECT_EQ(executor.run_input("dup"), 4);
	EXPECT_EQ(var("SECOND"), "ran");
}

TEST_F(LuaSafety, ALazyKeyThatCannotBeBoundLeavesNoActionBehind) {
	// Keymap 999 does not exist, so the bind fails after the placeholder action
	// was registered; before, the action stayed with its freed trigger.
	ASSERT_TRUE(run("lesh.api.lazy_register('never', {999, 1, 7}, {}, {}, 't', 1)")) << lua.last_error();
	EXPECT_FALSE(action_exists("lazy_key_1"));
	ASSERT_TRUE(run("pcall(lesh.keymap.set, 'emacs', 'ctrl+g', 'lazy_key_1')")) << lua.last_error();
	(void)step(s, key_event::of(ctrl_g, {}));
}

// --- 5. a lazy module's jobs and the call that needed it ------------------------------

TEST_F(LuaSafety, ALazyModulesJobIsNotTheTriggeringCallsJob) {
	// `outer`, a Lua builtin, is a job scope; `inner` is lazy, and the job its
	// module starts at load is config time's. Before, it took `outer`'s scope
	// and was terminated when `outer` returned.
	module("bg", "JOB = lesh.job({ 'sleep', '30' })\nlesh.cmd('inner() { :; }')");
	ASSERT_TRUE(run("lesh.builtin('outer', function() lesh.cmd('inner'); return 0 end)\n"
	                "lesh.lazy{ module = 'bg', commands = { 'inner' } }"))
		<< lua.last_error();
	(void)executor.run_input("set -o leshnici");
	(void)executor.run_input("outer");
	ASSERT_NE(lua.shell_jobs(), nullptr);
	std::size_t live = 0;
	for (const lesh::lua::job_record& one : lua.shell_jobs()->records())
		if (one.in_use) {
			++live;
			EXPECT_EQ(one.owner, 0u) << "the module's job belongs to the session";
		}
	EXPECT_EQ(live, 1u);
	EXPECT_TRUE(run("assert(JOB:running(), 'the job was stopped with outer')\nJOB:kill()"))
		<< lua.last_error();
}

} // namespace
