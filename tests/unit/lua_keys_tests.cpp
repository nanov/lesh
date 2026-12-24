#include "leshper/editor.h"
#include "leshper/event.h"
#include "leshper/keymap.h"
#include "leshper/panel.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/jobs.h"
#include "lua/key_bindings.h"
#include "lua/locations.h"
#include "lua/run.h"
#include "lua/runtime.h"
#include "lua/terminal.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"

#include "temp_path.h"
#include "leshtl_print.h"

#include <gtest/gtest.h>

#include <chrono>
#include <csignal>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>

// #259: keys, keymaps, actions, the theme, lesh.run and the blocking
// primitives - in process, against a real `leshper::state` whose context is the
// registry the runtime binds into. What the interactive loop does with a
// suspended binding is UiPty's; the suspension's own protocol is here, with a
// test host standing in for the loop.

namespace {

using namespace lesh::leshper;

std::string text_of(const state& s) { return std::string(s.buffer.text()); }
size_t cursor_of(const state& s) { return s.cursor.byte_offset(); }

void press(state& s, char32_t codepoint, key_modifiers modifiers = {}) {
	(void)step(s, key_event::of(codepoint, modifiers));
}
void type(state& s, std::string_view text) {
	for (const char byte : text)
		press(s, static_cast<char32_t>(static_cast<unsigned char>(byte)));
}

constexpr char32_t ctrl_g = 0x07;
constexpr char32_t ctrl_x = 0x18;
constexpr char32_t ctrl_underscore = 0x1F;   // undo

// A host that only records: the test plays the loop's part by hand.
class recording_host : public lesh::lua::binding_host {
public:
	bool kitty = false;
	bool answered = true;
	int suspended = 0;
	[[nodiscard]] bool kitty_keyboard() const noexcept override { return kitty; }
	[[nodiscard]] bool keyboard_answered() const noexcept override { return answered; }
	void binding_suspended() noexcept override { ++suspended; }
};

class lua_keys : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	state s;
	recording_host host;

	void SetUp() override {
		lua.set_reporting(false);
		lua.attach_editor(&context_of(s).actions(), nullptr);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	std::string stderr_of(std::string_view code, bool* ok = nullptr) {
		::testing::internal::CaptureStderr();
		const bool ran = run(code);
		std::string err = ::testing::internal::GetCapturedStderr();
		if (ok != nullptr)
			*ok = ran;
		return err;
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
};

// --- keys ---------------------------------------------------------------------

using LuaKeys = lua_keys;

TEST_F(LuaKeys, KComposesByOrAndIsOrderFree) {
	EXPECT_TRUE(run("local K = lesh.keys\n"
	                "assert(type(K.g) == 'number' and type(K.ctrl) == 'number')\n"
	                "assert(K(K.ctrl, K.g) == K(K.g, K.ctrl))\n"
	                "assert(K(K.ctrl, K.ctrl, K.g) == K(K.ctrl, K.g))\n"
	                "assert(K.G == K(K.shift, K.g))\n"
	                "assert(K.enter ~= K.tab and K.f12 ~= nil)\n"
	                "assert(K.any_digit ~= K.any_letter)"))
		<< lua.last_error();
}

TEST_F(LuaKeys, AnUnknownKeyWarnsWithTheNearestNameAndAnswersNil) {
	bool ok = false;
	const std::string err = stderr_of("assert(lesh.keys.entr == nil)", &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_EQ(err, "lesh: t:1: unknown key 'entr' (did you mean 'enter'?)\n");
}

TEST_F(LuaKeys, AModifierAddedTwiceRaisesAtBindTime) {
	EXPECT_FALSE(run("local K = lesh.keys\n"
	                 "lesh.keymap.set(lesh.keymaps.emacs, K.ctrl + K.ctrl + K.g, 'kill_line')"));
	EXPECT_NE(lua.last_error().find("modifier given twice"), std::string::npos) << lua.last_error();
}

// --- keymaps ------------------------------------------------------------------

using LuaKeymap = lua_keys;

TEST_F(LuaKeymap, SetBindsANamedActionByIdOrName) {
	ASSERT_TRUE(run("local K, M, A = lesh.keys, lesh.keymaps, lesh.actions\n"
	                "lesh.keymap.set(M.emacs, K(K.ctrl, K.g), A.beginning_of_line)\n"
	                "lesh.keymap.set('emacs', K(K.ctrl, K.x), 'end_of_line')"))
		<< lua.last_error();
	type(s, "echo hi");
	press(s, ctrl_g);
	EXPECT_EQ(cursor_of(s), 0u);
	press(s, ctrl_x);
	EXPECT_EQ(cursor_of(s), 7u);
}

TEST_F(LuaKeymap, ASequenceTakesTheActionFirstAndTheKeysAfter) {
	ASSERT_TRUE(run("local K = lesh.keys\n"
	                "lesh.keymap.set(lesh.keymaps.emacs, 'beginning_of_line', K(K.ctrl, K.x), K.b)"))
		<< lua.last_error();
	type(s, "echo");
	press(s, ctrl_x);
	press(s, U'b');
	EXPECT_EQ(cursor_of(s), 0u);
	EXPECT_EQ(text_of(s), "echo");
}

TEST_F(LuaKeymap, AStringIsSugarForTheSameCodes) {
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+x b', 'beginning_of_line')")) << lua.last_error();
	type(s, "echo");
	press(s, ctrl_x);
	press(s, U'b');
	EXPECT_EQ(cursor_of(s), 0u);
}

TEST_F(LuaKeymap, TheTableFormAppliesTheKnownAndWarnsPerUnknownAction) {
	bool ok = false;
	const std::string err = stderr_of("local K, M = lesh.keys, lesh.keymaps\n"
	                                  "lesh.keymap{ [M.emacs] = {\n"
	                                  "  [K(K.ctrl, K.g)] = 'beginning_of_line',\n"
	                                  "  [K(K.ctrl, K.x)] = 'begining_of_line' } }",
	                                  &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_EQ(err, "lesh: t:2: unknown action 'begining_of_line' (did you mean 'beginning_of_line'?)\n");
	type(s, "echo");
	press(s, ctrl_g);
	EXPECT_EQ(cursor_of(s), 0u);
}

TEST_F(LuaKeymap, TheTableFormRaisesOnATypeErrorBeforeApplyingAnything) {
	EXPECT_FALSE(run("local K, M = lesh.keys, lesh.keymaps\n"
	                 "lesh.keymap{ [M.emacs] = { [K(K.ctrl, K.g)] = 'beginning_of_line', [K.x] = 42.5 + {} } }"));
	EXPECT_FALSE(run("local K, M = lesh.keys, lesh.keymaps\n"
	                 "lesh.keymap{ [M.emacs] = { [K(K.ctrl, K.g)] = 'beginning_of_line', [{}] = 'kill_line' } }"));
	EXPECT_NE(lua.last_error().find("a key must be"), std::string::npos) << lua.last_error();
	type(s, "echo");
	press(s, ctrl_g);
	EXPECT_EQ(cursor_of(s), 4u) << "an entry before the bad one was applied";
}

TEST_F(LuaKeymap, FalseUnbinds) {
	ASSERT_TRUE(run("local K, M = lesh.keys, lesh.keymaps\n"
	                "lesh.keymap{ [M.emacs] = { [K(K.ctrl, K.a)] = false } }"))
		<< lua.last_error();
	type(s, "echo");
	press(s, static_cast<char32_t>(0x01));
	EXPECT_EQ(cursor_of(s), 4u) << "Ctrl-A still moved";
}

TEST_F(LuaKeymap, NewMakesAKeymapAndCanCopyOne) {
	EXPECT_TRUE(run("local id = lesh.keymap.new('mine', lesh.keymaps.emacs)\n"
	                "assert(type(id) == 'number')\n"
	                "assert(lesh.keymaps.mine == id)\n"
	                "assert(lesh.api.keymap_id('mine') == id)"))
		<< lua.last_error();
}

TEST_F(LuaKeymap, AnUnknownKeymapWarnsWithTheNearestName) {
	bool ok = false;
	const std::string err = stderr_of("lesh.keymap.set('emac', 'ctrl+g', 'kill_line')", &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_EQ(err, "lesh: t:1: unknown keymap 'emac' (did you mean 'emacs'?)\n");
}

TEST_F(LuaKeymap, CtrlShiftLetterWarnsWithoutTheKittyProtocol) {
	lua.attach_editor(&context_of(s).actions(), &host);
	const std::string legacy = stderr_of("local K = lesh.keys\n"
	                                     "lesh.keymap.set('emacs', K(K.ctrl, K.G), 'kill_line')");
	EXPECT_NE(legacy.find("needs the kitty keyboard protocol"), std::string::npos) << legacy;
	host.kitty = true;
	EXPECT_EQ(stderr_of("local K = lesh.keys\n"
	                    "lesh.keymap.set('emacs', K(K.ctrl, K.G), 'kill_line')"),
	          "");
}

// #281, BIND THEN ANSWER: before the terminal has answered, the warning waits,
// and is printed once on a legacy answer.
TEST_F(LuaKeymap, CtrlShiftLetterBoundBeforeTheAnswerWarnsOnceWhenItIsLegacy) {
	lua.attach_editor(&context_of(s).actions(), &host);
	host.answered = false;
	const char* const bind = "local K = lesh.keys\n"
	                         "lesh.keymap.set('emacs', K(K.ctrl, K.shift, K.x), 'kill_line')";
	EXPECT_EQ(stderr_of(bind), "");
	EXPECT_EQ(stderr_of(bind), "");   // the same binding again: held once
	lesh::lua::key_bindings& bindings = *lua.bindings();
	EXPECT_EQ(bindings.deferred_keyboard_warnings(), 1u);

	::testing::internal::CaptureStderr();
	EXPECT_EQ(bindings.keyboard_answered(false), 1u);
	const std::string warned = ::testing::internal::GetCapturedStderr();
	EXPECT_NE(warned.find("t:2: "), std::string::npos) << warned;
	EXPECT_NE(warned.find("ctrl+shift+x needs the kitty keyboard protocol"), std::string::npos)
		<< warned;
	::testing::internal::CaptureStderr();
	EXPECT_EQ(bindings.keyboard_answered(false), 0u);   // once
	EXPECT_EQ(::testing::internal::GetCapturedStderr(), "");
}

TEST_F(LuaKeymap, CtrlShiftLetterBoundBeforeAKittyAnswerNeverWarns) {
	lua.attach_editor(&context_of(s).actions(), &host);
	host.answered = false;
	EXPECT_EQ(stderr_of("local K = lesh.keys\n"
	                    "lesh.keymap.set('emacs', K(K.ctrl, K.shift, K.x), 'kill_line')"),
	          "");
	::testing::internal::CaptureStderr();
	EXPECT_EQ(lua.bindings()->keyboard_answered(true), 0u);
	EXPECT_EQ(::testing::internal::GetCapturedStderr(), "");
	EXPECT_EQ(lua.bindings()->deferred_keyboard_warnings(), 0u);
}

// #281, ANSWER THEN BIND: the answer is in, so the binding decides at once.
TEST_F(LuaKeymap, CtrlShiftLetterBoundAfterTheAnswerDecidesAtOnce) {
	lua.attach_editor(&context_of(s).actions(), &host);
	const char* const bind = "local K = lesh.keys\n"
	                         "lesh.keymap.set('emacs', K(K.ctrl, K.shift, K.x), 'kill_line')";
	host.answered = true;
	host.kitty = false;
	EXPECT_NE(stderr_of(bind).find("needs the kitty keyboard protocol"), std::string::npos);
	host.kitty = true;
	EXPECT_EQ(stderr_of(bind), "");
	EXPECT_EQ(lua.bindings()->deferred_keyboard_warnings(), 0u);
}

TEST_F(LuaKeymap, AClassBindingSeesItsKeyAndTheExactOnesComeFirst) {
	ASSERT_TRUE(run("local K = lesh.keys\n"
	                "lesh.keymap.set('emacs', function(buf, inv)\n"
	                "  buf:insert('<' .. string.char(inv.key) .. '>')\n"
	                "end, K(K.ctrl, K.x), K.any_digit)\n"
	                "lesh.keymap.set('emacs', 'beginning_of_line', K(K.ctrl, K.x), K['5'])"))
		<< lua.last_error();
	press(s, ctrl_x);
	press(s, U'7');
	EXPECT_EQ(text_of(s), "<7>");
	press(s, ctrl_x);
	press(s, U'5');
	EXPECT_EQ(text_of(s), "<7>") << "the exact Ctrl-X 5 lost to the class";
	EXPECT_EQ(cursor_of(s), 0u);
}

TEST_F(LuaKeymap, TheInvocationsKeyIsTheCodeKSpells) {
	ASSERT_TRUE(run("local K = lesh.keys\n"
	                "lesh.keymap.set('emacs', 'ctrl+g', function(buf, inv)\n"
	                "  buf:insert(inv.key == K(K.ctrl, K.g) and 'y' or 'n')\n"
	                "end)"))
		<< lua.last_error();
	press(s, ctrl_g);
	EXPECT_EQ(text_of(s), "y");
}

// --- actions ------------------------------------------------------------------

using LuaActions = lua_keys;

TEST_F(LuaActions, AFunctionBoundToAKeyRunsWithAView) {
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
	                "  assert(buf:len() == 4 and buf:cursor() == 5)\n"
	                "  assert(buf:byte(1) == string.byte('e') and buf:has_prefix('ec'))\n"
	                "  assert(buf:text() == 'echo' and buf:sub(2, 3) == 'ch')\n"
	                "  buf:insert(' hi')\n"
	                "end)"))
		<< lua.last_error();
	type(s, "echo");
	press(s, ctrl_g);
	EXPECT_EQ(text_of(s), "echo hi");
	EXPECT_EQ(cursor_of(s), 7u);
}

TEST_F(LuaActions, AnActionsEditsAreOneUndoStep) {
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
	                "  buf:insert('a'); buf:insert('b'); buf:replace(1, 1, 'E')\n"
	                "end)"))
		<< lua.last_error();
	type(s, "echo ");
	press(s, ctrl_g);
	ASSERT_EQ(text_of(s), "Echo ab");
	press(s, ctrl_underscore);
	EXPECT_EQ(text_of(s), "echo ");
}

TEST_F(LuaActions, AViewUsedAfterItsCallbackReturnedRaises) {
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function(buf) kept = buf end)")) << lua.last_error();
	press(s, ctrl_g);
	EXPECT_FALSE(run("return kept:len()"));
	EXPECT_NE(lua.last_error().find("after its callback returned"), std::string::npos) << lua.last_error();
}

TEST_F(LuaActions, LeshActionSharesTheNamespaceAndKeepsTheOriginal) {
	ASSERT_TRUE(run("local id = lesh.action{ name = 'beginning_of_line', desc = 'mine',\n"
	                "  run = function(buf) buf:insert('!') end }\n"
	                "assert(lesh.actions.beginning_of_line == id)\n"
	                "lesh.keymap.set('emacs', 'ctrl+g', 'beginning_of_line')\n"
	                "lesh.keymap.set('emacs', 'ctrl+x', '.beginning_of_line')"))
		<< lua.last_error();
	type(s, "ab");
	press(s, ctrl_g);
	EXPECT_EQ(text_of(s), "ab!");
	press(s, ctrl_x);
	EXPECT_EQ(cursor_of(s), 0u) << "the original was not reachable as .name";
}

TEST_F(LuaActions, ABadActionSpecRaises) {
	EXPECT_FALSE(run("lesh.action{ name = 'Bad Name', run = function() end }"));
	EXPECT_FALSE(run("lesh.action{ name = 'ok_name', run = 3 }"));
	EXPECT_FALSE(run("lesh.action{ name = 'ok_name', run = function() end, desc = 5 }"));
}

TEST_F(LuaActions, AnErrorIsReportedOncePerAction) {
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function() error('boom') end)")) << lua.last_error();
	const std::string first = stderr_during([&] { press(s, ctrl_g); });
	EXPECT_NE(first.find("boom"), std::string::npos) << first;
	const std::string second = stderr_during([&] { press(s, ctrl_g); });
	EXPECT_EQ(second, "");
	// And the slot that errored got a fresh thread.
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+x', function(buf) buf:insert('y') end)")) << lua.last_error();
	press(s, ctrl_x);
	EXPECT_EQ(text_of(s), "y");
}

// --- the duration warning -------------------------------------------------------

using LuaBinding = lua_keys;

constexpr std::string_view kSlowBinding =
	"lesh.keymap.set('emacs', 'ctrl+g', function()\n"
	"  local t = os.clock() + 0.2\n"
	"  while os.clock() < t do end\n"
	"end)\n"
	"lesh.keymap.set('emacs', 'ctrl+x', function(buf) buf:insert('.') end)";

TEST_F(LuaBinding, ASlowBindingWarnsExactlyOnce) {
	ASSERT_TRUE(run(kSlowBinding)) << lua.last_error();
	const std::string err = stderr_during([&] {
		press(s, ctrl_g);
		press(s, ctrl_g);
	});
	EXPECT_NE(err.find("blocked the line for"), std::string::npos) << err;
	EXPECT_NE(err.find("(t:1)"), std::string::npos) << err;
	EXPECT_EQ(err.find("blocked the line", err.find("blocked the line") + 1), std::string::npos)
		<< "warned twice: " << err;
	EXPECT_EQ(lua.bindings()->warnings(), 1u);
}

TEST_F(LuaBinding, AFastBindingNeverWarns) {
	ASSERT_TRUE(run(kSlowBinding)) << lua.last_error();
	const std::string err = stderr_during([&] {
		for (int i = 0; i < 20; ++i)
			press(s, ctrl_x);
	});
	EXPECT_EQ(err, "");
	EXPECT_EQ(lua.bindings()->warnings(), 0u);
}

TEST_F(LuaBinding, ZeroTurnsTheWarningOff) {
	ASSERT_TRUE(run(kSlowBinding)) << lua.last_error();
	ASSERT_TRUE(run("lesh.var.LESH_KEY_BLOCK_WARN_MS = 0")) << lua.last_error();
	EXPECT_EQ(stderr_during([&] { press(s, ctrl_g); }), "");
}

TEST_F(LuaBinding, AThresholdAboveTheSliceDoesNotWarn) {
	ASSERT_TRUE(run(kSlowBinding)) << lua.last_error();
	ASSERT_TRUE(run("lesh.var.LESH_KEY_BLOCK_WARN_MS = 5000")) << lua.last_error();
	EXPECT_EQ(stderr_during([&] { press(s, ctrl_g); }), "");
}

// --- suspension: lesh.run from a binding, the host played by hand ---------------

TEST_F(LuaBinding, LeshRunSuspendsAndTheResumeSeesTheResultAndChanges) {
	lua.attach_editor(&context_of(s).actions(), &host);
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
	                "  buf:insert('[')\n"
	                "  local r = lesh.run{ 'sh', '-c', 'echo out' }\n"
	                "  buf:insert(r.stdout:sub(1, -2) .. (buf:changed() and ' changed' or ' same') .. ']')\n"
	                "end)"))
		<< lua.last_error();
	press(s, ctrl_g);
	EXPECT_EQ(host.suspended, 1);
	EXPECT_EQ(text_of(s), "[") << "the half before the yield is committed";

	const std::uint64_t generation = s.gen.value();
	std::uint32_t slot = 0;
	const lesh::lua::run_spec* spec = nullptr;
	ASSERT_TRUE(lua.bindings()->take_request(slot, spec, generation));
	ASSERT_EQ(spec->argv.size(), 3u);

	// Typing goes on while the program runs.
	type(s, "x");

	lesh::lua::run_outcome& outcome = lua.bindings()->outcome_of(slot);
	lesh::lua::run_blocking(*spec, shell, outcome);
	lua.bindings()->complete(slot, outcome);
	EXPECT_EQ(lua.bindings()->waiting(), 0u);
	(void)context_of(s).loop().invoke(s, lesh::lua::kResumeAction, {});
	EXPECT_EQ(text_of(s), "[xout changed]");
}

TEST_F(LuaBinding, AResumeWithNothingTypedReportsUnchanged) {
	lua.attach_editor(&context_of(s).actions(), &host);
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
	                "  local r = lesh.run{ 'true' }\n"
	                "  buf:insert(buf:changed() and 'changed' or 'same')\n"
	                "end)"))
		<< lua.last_error();
	press(s, ctrl_g);
	std::uint32_t slot = 0;
	const lesh::lua::run_spec* spec = nullptr;
	ASSERT_TRUE(lua.bindings()->take_request(slot, spec, s.gen.value()));
	lesh::lua::run_outcome& outcome = lua.bindings()->outcome_of(slot);
	lesh::lua::run_blocking(*spec, shell, outcome);
	lua.bindings()->complete(slot, outcome);
	(void)context_of(s).loop().invoke(s, lesh::lua::kResumeAction, {});
	EXPECT_EQ(text_of(s), "same");
}

// ONE CHILD-PROCESS PATH (#316): what the loop does with a request is start
// it as a job its task waits on; the jobs' own service, dispatch and wake
// bring the answer back, and the run counts against the job limit meanwhile.
TEST_F(LuaBinding, ARunIsAJobItsTaskWaitsOn) {
	lua.attach_editor(&context_of(s).actions(), &host);
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
	                "  local r = lesh.run{ 'sh', '-c', 'printf out' }\n"
	                "  buf:insert(r.stdout)\n"
	                "end)"))
		<< lua.last_error();
	press(s, ctrl_g);
	std::uint32_t slot = 0;
	const lesh::lua::run_spec* spec = nullptr;
	ASSERT_TRUE(lua.bindings()->take_request(slot, spec, s.gen.value()));
	ASSERT_TRUE(lua.bindings()->run_as_job(slot, *spec));
	lesh::lua::jobs& jobs = *lua.shell_jobs();
	EXPECT_EQ(jobs.active(), 1u);
	EXPECT_EQ(lua.bindings()->waiting(), 0u);
	std::size_t woken = 0;
	for (int i = 0; i < 500 && woken == 0; ++i) {
		jobs.service();
		if (jobs.owed())
			jobs.dispatch();
		woken = lua.bindings()->wake(lesh::tl::steady_clock::now());
		if (woken == 0)
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
	}
	ASSERT_EQ(woken, 1u);
	EXPECT_EQ(jobs.active(), 0u);
	(void)context_of(s).loop().invoke(s, lesh::lua::kResumeAction, {});
	EXPECT_EQ(text_of(s), "out");
}

TEST_F(LuaBinding, WithNoHostLeshRunInABindingBlocksAndAnswers) {
	ASSERT_TRUE(run("lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
	                "  buf:insert(lesh.run{ 'sh', '-c', 'printf ok' }.stdout)\n"
	                "end)"))
		<< lua.last_error();
	press(s, ctrl_g);
	EXPECT_EQ(text_of(s), "ok");
}

// --- the theme ----------------------------------------------------------------

using LuaTheme = lua_keys;

TEST_F(LuaTheme, SetWritesTheSlotsVariable) {
	ASSERT_TRUE(run("lesh.theme.set('command.unknown', 'red.bold')")) << lua.last_error();
	EXPECT_EQ(var("LESH_COLOR_COMMAND_UNKNOWN"), "red.bold");
}

TEST_F(LuaTheme, TheTableFormSetsEverySlot) {
	ASSERT_TRUE(run("lesh.theme.set{ suggestion = 'bright-black', ['command.unknown'] = 'red' }"))
		<< lua.last_error();
	EXPECT_EQ(var("LESH_COLOR_SUGGESTION"), "bright-black");
	EXPECT_EQ(var("LESH_COLOR_COMMAND_UNKNOWN"), "red");
}

TEST_F(LuaTheme, ABadStyleRaisesAndSetsNothing) {
	EXPECT_FALSE(run("lesh.theme.set{ suggestion = 'red', ['command.unknown'] = 'not-a-colour' }"));
	EXPECT_NE(lua.last_error().find("not a style"), std::string::npos) << lua.last_error();
	EXPECT_EQ(var("LESH_COLOR_SUGGESTION"), "<unset>");
	// A number is a `lesh.styles` value (#260, packed since #284); one outside
	// every style's range raises.
	EXPECT_FALSE(run("lesh.theme.set('suggestion', 300 * 2^32)"));
	EXPECT_FALSE(run("lesh.theme.set('suggestion', true)"));
}

// --- UI styling (#381 follow-up): one grammar, two doors --------------------------

TEST_F(LuaTheme, ATableSpecCompilesToTheVariablesGrammar) {
	ASSERT_TRUE(run("lesh.theme.set{ ['ui.float'] = { bg = { from = 'bg', darken = 0.06 } },\n"
	                "  ['ui.menu.selection'] = { fg = '#ffffff', bg = { from = 'ui.float.bg', lighten = 0.12 }, bold = true },\n"
	                "  ['ui.hint'] = { fg = { from = 'fg', mix = '#808080', amount = 0.5 } },\n"
	                "  ['ui.ghost'] = { fg = { from = 'fg', over = 'bg', alpha = 0.4 }, italic = true } }"))
		<< lua.last_error();
	EXPECT_EQ(var("LESH_COLOR_UI_FLOAT"), "+darken(bg,0.06)");
	EXPECT_EQ(var("LESH_COLOR_UI_MENU_SELECTION"), "#ffffff+lighten(ui.float.bg,0.12).bold");
	EXPECT_EQ(var("LESH_COLOR_UI_HINT"), "mix(fg,#808080,0.5)");
	EXPECT_EQ(var("LESH_COLOR_UI_GHOST"), "alpha(fg,bg,0.4).italic");
	// The string form is the same grammar, so it says the same thing.
	ASSERT_TRUE(run("lesh.theme.set('ui.float', '+darken(bg,6%)')")) << lua.last_error();
	EXPECT_EQ(var("LESH_COLOR_UI_FLOAT"), "+darken(bg,6%)");
}

TEST_F(LuaTheme, ACycleIsRefusedBeforeAnythingIsSet) {
	EXPECT_FALSE(run("lesh.theme.set{ ['ui.hint'] = 'red',\n"
	                 "  ['ui.float'] = { bg = { from = 'ui.menu.bg', darken = 0.1 } },\n"
	                 "  ['ui.menu'] = { bg = { from = 'ui.float.bg', lighten = 0.1 } } }"));
	EXPECT_NE(lua.last_error().find("derives from itself"), std::string::npos) << lua.last_error();
	EXPECT_EQ(var("LESH_COLOR_UI_HINT"), "<unset>") << "validated before anything applied";
	EXPECT_EQ(var("LESH_COLOR_UI_FLOAT"), "<unset>");
	// A role naming itself, and a cycle closed through a variable already set.
	EXPECT_FALSE(run("lesh.theme.set('ui.hint', '+lighten(ui.hint.bg,0.1)')"));
	ASSERT_TRUE(run("lesh.theme.set('ui.header', 'darken(ui.number.fg,0.1)')")) << lua.last_error();
	EXPECT_FALSE(run("lesh.theme.set('ui.number', 'lighten(ui.header.fg,0.1)')"));
	EXPECT_NE(lua.last_error().find("derives from itself"), std::string::npos) << lua.last_error();
	// A bad amount, a bad call and an unknown key are refused with the offset.
	EXPECT_FALSE(run("lesh.theme.set('ui.hint', 'darken(bg,2)')"));
	EXPECT_NE(lua.last_error().find("not a style"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.theme.set('ui.hint', { fg = { from = 'bg', darken = 1.5 } })"));
	EXPECT_FALSE(run("lesh.theme.set('ui.hint', { colour = 'red' })"));
	EXPECT_NE(lua.last_error().find("unknown key 'colour'"), std::string::npos) << lua.last_error();
}

TEST_F(LuaTheme, TheColorHelpersArePureOklabMaths) {
	ASSERT_TRUE(run("assert(lesh.color.darken('#1e1e2e', 0.06) == '#11101f', lesh.color.darken('#1e1e2e', 0.06))\n"
	                "assert(lesh.color.lighten('#1e1e2e', 0.12) == '#3c3c4e')\n"
	                "assert(lesh.color.saturate('#89b4fa', 0.2) == '#80b3ff')\n"
	                "assert(lesh.color.desaturate('#89b4fa', 0.5) == '#9fb4d7')\n"
	                "assert(lesh.color.mix('#000000', '#ffffff', 0.5) == '#636363')\n"
	                "assert(lesh.color.alpha_over('#ffffff', '#000000', 0.25) == '#404040')"))
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.color.darken('red', 0.1)"));
	EXPECT_NE(lua.last_error().find("argument 1"), std::string::npos) << lua.last_error();
	EXPECT_NE(lua.last_error().find("t:1: lesh.color.darken: argument 1"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.color.mix('#000000', '#ffffff')"));
	EXPECT_NE(lua.last_error().find("t:1: lesh.color.mix: argument 3"), std::string::npos) << lua.last_error();
}

TEST_F(LuaTheme, ElevateRaisesAndANegativeAmountSinksInBothDoors) {
	ASSERT_TRUE(run("assert(lesh.color.elevate('#1e1e2e', 0.06) == '#2c2c3d', lesh.color.elevate('#1e1e2e', 0.06))\n"
	                "assert(lesh.color.elevate('#fafafa', 0.06) == '#e9e9e9')\n"
	                "assert(lesh.color.elevate('#1e1e2e', -0.06) < '#1e1e2e')"))
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.color.elevate('#1e1e2e', -1.5)"));
	EXPECT_NE(lua.last_error().find("a number from -1 to 1"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.color.darken('#1e1e2e', -0.1)"));
	EXPECT_NE(lua.last_error().find("a number from 0 to 1"), std::string::npos) << lua.last_error();
	// The one-line flip of the default look, in the table form and the string
	// form: the same grammar.
	ASSERT_TRUE(run("lesh.theme.set{ ['ui.float'] = { bg = { from = 'bg', elevate = -0.06 } } }")) << lua.last_error();
	EXPECT_EQ(var("LESH_COLOR_UI_FLOAT"), "+elevate(bg,-0.06)");
	ASSERT_TRUE(run("lesh.theme.set{ ['ui.float'] = { bg = 'elevate(bg,-0.06)' } }")) << lua.last_error();
	EXPECT_EQ(var("LESH_COLOR_UI_FLOAT"), "+elevate(bg,-0.06)");
	EXPECT_FALSE(run("lesh.theme.set('ui.hint', { fg = { from = 'bg', elevate = -1.5 } })"));
	EXPECT_FALSE(run("lesh.theme.set('ui.hint', { fg = { from = 'bg', lighten = -0.5 } })"));
	EXPECT_FALSE(run("lesh.theme.set('ui.hint', 'darken(bg,-0.1)')"));
}

TEST_F(LuaTheme, GetAnswersARoleAsTheThemeResolvesIt) {
	// A literal and a derivation from it, through a link: `panel.selection`
	// wears `ui.menu.selection`.
	ASSERT_TRUE(run("lesh.theme.set{ ['ui.float'] = '+#1e1e2e',\n"
	                "  ['ui.menu.selection'] = { bg = { from = 'ui.float.bg', lighten = 0.12 } } }"))
		<< lua.last_error();
	EXPECT_TRUE(run("local c = lesh.color.get('ui.float')\n"
	                "assert(c.bg == '#1e1e2e', tostring(c.bg))\n"
	                "assert(lesh.color.get('panel.selection').bg == '#3c3c4e', tostring(lesh.color.get('panel.selection').bg))\n"
	                "assert(lesh.color.get('popup.selection').bg == '#3c3c4e')\n"
	                "assert(lesh.color.get('ui.float').fg == nil)\n"
	                "assert(lesh.color.get('suggestion').fg == 8)"))
		<< lua.last_error();
}

TEST_F(LuaTheme, UiSetsTheGlobalChromeAndReadsItBack) {
	ASSERT_TRUE(run("lesh.ui{ border = 'single', padding = { 0, 2, 0, 2 }, shadow = true,\n"
	                "  scrollbar = { thumb = '#' }, title_align = 'center' }"))
		<< lua.last_error();
	EXPECT_EQ(var("LESH_UI_CHROME").find("border=single"), 0u) << var("LESH_UI_CHROME");
	EXPECT_NE(var("LESH_UI_CHROME").find("padding=0,2,0,2"), std::string::npos);
	EXPECT_NE(var("LESH_UI_CHROME").find("shadow=on"), std::string::npos);
	EXPECT_NE(var("LESH_UI_CHROME").find("thumb=#"), std::string::npos);
	EXPECT_TRUE(run("local c = lesh.ui()\n"
	                "assert(c.border == 'single' and c.shadow and c.padding[2] == 2)\n"
	                "assert(c.scrollbar.thumb == '#' and c.title_align == 'center')\n"
	                // The popup: the global setting over its default.
	                "local p = lesh.complete.popup.chrome\n"
	                "assert(p.border == 'single' and p.shadow, p.border)"))
		<< lua.last_error();
	// A merge: a later call changes the keys it names; false drops one.
	ASSERT_TRUE(run("lesh.ui{ border = 'double', shadow = false, padding = false }")) << lua.last_error();
	EXPECT_TRUE(run("local c = lesh.ui()\n"
	                "assert(c.border == 'double' and not c.shadow and c.padding[2] == 0)\n"
	                "assert(c.title_align == 'center')"))
		<< lua.last_error();
	// Refused before anything is written.
	const std::string before = var("LESH_UI_CHROME");
	EXPECT_FALSE(run("lesh.ui{ border = 'dotted' }"));
	EXPECT_FALSE(run("lesh.ui{ colour = 'red' }"));
	EXPECT_NE(lua.last_error().find("unknown key 'colour'"), std::string::npos) << lua.last_error();
	EXPECT_EQ(var("LESH_UI_CHROME"), before);
	ASSERT_TRUE(run("lesh.ui.reset()")) << lua.last_error();
	EXPECT_EQ(var("LESH_UI_CHROME"), "<unset>");
}

TEST_F(LuaTheme, EachComponentsChromeIsItsVariable) {
	ASSERT_TRUE(run("lesh.complete{ popup = { chrome = { border = 'none', marker = '>' } } }\n"
	                "lesh.panels.history{ chrome = { border = 'rounded' } }\n"
	                "lesh.panels.directories{ chrome = { padding = 1 } }"))
		<< lua.last_error();
	EXPECT_EQ(var("LESH_POPUP_CHROME"), "border=none marker=>");
	EXPECT_EQ(var("LESH_HISTORY_CHROME"), "border=rounded");
	EXPECT_EQ(var("LESH_DIRS_CHROME"), "padding=1");
	EXPECT_TRUE(run("assert(lesh.complete.popup.chrome.border == 'none')")) << lua.last_error();
	// The popup's other settings still go where they did.
	EXPECT_FALSE(run("lesh.complete{ popup = { chrome = { border = 'dotted' }, max_height = 4 } }"));
	EXPECT_EQ(var("LESH_POPUP_CHROME"), "border=none marker=>");
}

// --- the completion settings (#371) ----------------------------------------------

using LuaComplete = lua_keys;

TEST_F(LuaComplete, TheDefaultsAreFishsAndReadBack) {
	const completion_settings& set = context_of(s).actions().completion;
	EXPECT_EQ(set, completion_settings{});
	EXPECT_EQ(set.match_case, complete_case::smart);
	EXPECT_TRUE(set.fuzzy);
	EXPECT_EQ(set.menu, complete_menu::select);
	EXPECT_EQ(set.colors, complete_colors::ls);
	EXPECT_FALSE(set.groups);
	EXPECT_FALSE(set.dirs_first);
	EXPECT_TRUE(run("assert(lesh.complete.case == 'smart')\n"
	                "assert(lesh.complete.fuzzy == true)\n"
	                "assert(lesh.complete.menu == 'select')\n"
	                "assert(lesh.complete.colors == 'ls')\n"
	                "assert(lesh.complete.auto == false)\n"
	                "assert(lesh.complete.groups == false)\n"
	                "assert(lesh.complete.dirs_first == false)"))
		<< lua.last_error();
}

TEST_F(LuaComplete, TheTableFormCopiesEveryFieldIntoTheStruct) {
	ASSERT_TRUE(run("lesh.complete{ case = 'insensitive', fuzzy = false, menu = 'cycle',\n"
	                "  colors = 'none', groups = true, dirs_first = true }"))
		<< lua.last_error();
	const completion_settings& set = context_of(s).actions().completion;
	EXPECT_EQ(set.match_case, complete_case::insensitive);
	EXPECT_FALSE(set.fuzzy);
	EXPECT_EQ(set.menu, complete_menu::cycle);
	EXPECT_EQ(set.colors, complete_colors::none);
	EXPECT_TRUE(set.groups);
	EXPECT_TRUE(set.dirs_first);
}

TEST_F(LuaComplete, ALaterCallMergesOverWhatIsSet) {
	ASSERT_TRUE(run("lesh.complete{ menu = 'list', groups = true }")) << lua.last_error();
	ASSERT_TRUE(run("lesh.complete{ case = 'sensitive' }")) << lua.last_error();
	const completion_settings& set = context_of(s).actions().completion;
	EXPECT_EQ(set.menu, complete_menu::list);
	EXPECT_TRUE(set.groups);
	EXPECT_EQ(set.match_case, complete_case::sensitive);
}

TEST_F(LuaComplete, TheSingleFormWritesAndReadsOneField) {
	ASSERT_TRUE(run("lesh.complete.case = 'sensitive'\n"
	                "lesh.complete.groups = true\n"
	                "assert(lesh.complete.case == 'sensitive')\n"
	                "assert(lesh.complete.groups == true)"))
		<< lua.last_error();
	EXPECT_EQ(context_of(s).actions().completion.match_case, complete_case::sensitive);
	EXPECT_TRUE(context_of(s).actions().completion.groups);
	// No field became a raw one: the next write still reaches the struct.
	ASSERT_TRUE(run("lesh.complete.case = 'smart'\nassert(rawget(lesh.complete, 'case') == nil)"))
		<< lua.last_error();
	EXPECT_EQ(context_of(s).actions().completion.match_case, complete_case::smart);
}

TEST_F(LuaComplete, AnUnknownSettingRaisesNamingItAndAppliesNothing) {
	EXPECT_FALSE(run("lesh.complete{ menu = 'list', cse = 'smart' }"));
	EXPECT_NE(lua.last_error().find("t:1: lesh.complete: unknown setting 'cse' (did you mean 'case'?)"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_EQ(context_of(s).actions().completion.menu, complete_menu::select);
	EXPECT_FALSE(run("lesh.complete.colours = 'ls'"));
	EXPECT_NE(lua.last_error().find("unknown setting 'colours' (did you mean 'colors'?)"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("local _ = lesh.complete.nope"));
	EXPECT_NE(lua.last_error().find("unknown setting 'nope'"), std::string::npos)
		<< lua.last_error();
}

TEST_F(LuaComplete, ABadValueRaisesNamingTheKeyAndTheValuesItTakes) {
	EXPECT_FALSE(run("lesh.complete{ groups = true, case = 'smrt' }"));
	EXPECT_NE(lua.last_error().find(
		          "lesh.complete: case: expected 'sensitive', 'insensitive' or 'smart', not 'smrt'"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(context_of(s).actions().completion.groups);
	EXPECT_FALSE(run("lesh.complete.groups = 'yes'"));
	EXPECT_NE(lua.last_error().find("lesh.complete: groups: expected true or false, not 'yes'"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.complete.menu = 3"));
	EXPECT_NE(lua.last_error().find("lesh.complete: menu: expected 'select', 'cycle', 'list', 'below' or 'popup', "
	                                "not number"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.complete.menu = nil"));
	EXPECT_FALSE(run("lesh.complete('menu')"));
	EXPECT_NE(lua.last_error().find("lesh.complete: expected a table, not string"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_EQ(context_of(s).actions().completion, completion_settings{});
}

TEST_F(LuaComplete, TheTableIsNotKept) {
	ASSERT_TRUE(run("local t = { menu = 'list' }\nlesh.complete(t)\nt.menu = 'cycle'")) << lua.last_error();
	EXPECT_EQ(context_of(s).actions().completion.menu, complete_menu::list);
}

// --- the popup's look (#381, owner 2026-12-21) ---------------------------------------

TEST_F(LuaComplete, ThePopupTableCrossesAsDottedSettingsAndReadsBack) {
	ASSERT_TRUE(run("lesh.complete{ menu = 'popup', popup = {\n"
	                "  columns = { {'label', 'description', gap = 2}, {'kind'} },\n"
	                "  max_width = 0.5, max_height = 8, placement = 'above', scrollbar = false,\n"
	                "  doc = { enabled = true, max_width = 40, max_height = 6 } } }"))
		<< lua.last_error();
	const popup_settings& look = context_of(s).actions().completion.popup;
	EXPECT_EQ(look.column_count, 3u);
	EXPECT_EQ(look.columns[0], (popup_column{popup_field::label, 0, 2}));
	EXPECT_EQ(look.columns[1], (popup_column{popup_field::description, 0, 2}));
	EXPECT_EQ(look.columns[2], (popup_column{popup_field::kind, 1, 1}));
	EXPECT_EQ(look.max_width_permille, 500u);
	EXPECT_EQ(look.max_height, 8u);
	EXPECT_EQ(look.placement, popup_side::above);
	EXPECT_FALSE(look.scrollbar);
	EXPECT_TRUE(look.doc);
	EXPECT_EQ(look.doc_max_width, 40u);
	EXPECT_EQ(look.doc_max_height, 6u);
	EXPECT_TRUE(run("local p = lesh.complete.popup\n"
	                "assert(p.columns[1][1] == 'label' and p.columns[1][2] == 'description')\n"
	                "assert(p.columns[1].gap == 2 and p.columns[2][1] == 'kind')\n"
	                "assert(p.max_width == 0.5 and p.max_height == 8 and p.placement == 'above')\n"
	                "assert(p.scrollbar == false and p.doc.enabled == true and p.doc.max_width == 40)"))
		<< lua.last_error();
	// A later call merges: the cells form of the width, and `doc = false`.
	ASSERT_TRUE(run("lesh.complete{ popup = { max_width = 50, doc = false } }")) << lua.last_error();
	EXPECT_EQ(look.max_width_cells, 50u);
	EXPECT_FALSE(look.doc);
	EXPECT_EQ(look.max_height, 8u);
	ASSERT_TRUE(run("lesh.complete.popup = { columns = { 'kind', 'label' } }")) << lua.last_error();
	EXPECT_EQ(look.column_count, 2u);
}

// #414: `row` is the popup's row template, a preset or a template string; it
// reads back as written, and `columns` reads back as its fields.
TEST_F(LuaComplete, ThePopupRowIsATemplateAndReadsBack) {
	const popup_settings& look = context_of(s).actions().completion.popup;
	ASSERT_TRUE(run("assert(lesh.complete.popup.row == '{kind} {label:match} {description:extra}')"))
		<< lua.last_error();
	ASSERT_TRUE(run("lesh.complete{ popup = { row = '{kind:kind} {label:match::‹:›} {source:cyan}' } }"))
		<< lua.last_error();
	EXPECT_EQ(look.row.count, 3u);
	EXPECT_TRUE(run("local p = lesh.complete.popup\n"
	                "assert(p.row == '{kind:kind} {label:match::‹:›} {source:cyan}', p.row)\n"
	                "assert(p.columns[1][1] == 'kind' and p.columns[2][1] == 'label')"))
		<< lua.last_error();
	ASSERT_TRUE(run("lesh.complete{ popup = { row = 'short' } }")) << lua.last_error();
	EXPECT_TRUE(run("assert(lesh.complete.popup.row == '{kind} {label:match}')")) << lua.last_error();
	// `columns` takes the row back.
	ASSERT_TRUE(run("lesh.complete.popup = { columns = { 'kind', 'label' } }")) << lua.last_error();
	EXPECT_TRUE(look.row.empty());
	// Both in one table: which one wins cannot depend on a table's order.
	EXPECT_FALSE(run("lesh.complete{ popup = { row = 'short', columns = { 'label' } } }"));
	EXPECT_NE(lua.last_error().find("give 'row' or 'columns', not both"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.complete{ popup = { row = '{label} {lable}' } }"));
	EXPECT_NE(lua.last_error().find("lesh.complete: popup.row: expected a preset"), std::string::npos)
		<< lua.last_error();
}

// #431: `lesh.complete.row(...)` spells a template from typed parts - a string
// is literal text, `R.<field>(style, opts)` a placement, `R.group(...)` a
// group - and the result is the template string `row` takes.
TEST_F(LuaComplete, TypedRowPartsSpellTheTemplate) {
	const popup_settings& look = context_of(s).actions().completion.popup;
	ASSERT_TRUE(run("local R = lesh.complete.row\n"
	                "local t = R(R.kind(), ' ', R.label('match', { type = 'max=30 shrink=2', prefix = '‹' }),\n"
	                "            R.group(' · ', R.origin('extra')), ' ', R.literal('(x)', 'red'),\n"
	                "            R.field('source', nil, { postfix = ':' }))\n"
	                "assert(t == '{kind} {label:match:max=30 shrink=2:‹}( · {origin:extra}) "
	                "{literal:red::\\\\(x\\\\)}{source::::\\\\:}', t)\n"
	                "lesh.complete{ popup = { row = t } }\n"
	                "assert(lesh.complete.popup.row == '{kind} {label:match:max=30 shrink=2:‹} (· {origin:extra}) "
	                "{literal:red::(x)}{source::::\\\\:}', lesh.complete.popup.row)"))
		<< lua.last_error();
	EXPECT_EQ(look.row.count, 6u);
	EXPECT_EQ(look.row.groups, 1u);
	// The same parts make a panel's row.
	EXPECT_TRUE(run("local R = lesh.complete.row\n"
	                "lesh.panels.history{ row = R(R.command('match'), R.group(' · ', R.duration())) }\n"
	                "assert(lesh.panels.get('history', '', 'row') == '{command:match} (· {duration})')"))
		<< lua.last_error();
	// Mistakes: a part that is no part at the constructor, a bad field at the set.
	EXPECT_FALSE(run("local R = lesh.complete.row; R(R.label(), 5)"));
	EXPECT_NE(lua.last_error().find("lesh.complete.row: argument 2: expected a string or a row part, not number"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("local R = lesh.complete.row; R.label('a:b')"));
	EXPECT_NE(lua.last_error().find("cannot be in it"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("local R = lesh.complete.row; R.label(nil, { width = 3 })"));
	EXPECT_NE(lua.last_error().find("unknown key 'width'"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.complete.row.group()"));
	EXPECT_FALSE(run("local R = lesh.complete.row; lesh.complete{ popup = { row = R(R.lable()) } }"));
	EXPECT_NE(lua.last_error().find("lesh.complete: popup.row: expected a preset"), std::string::npos)
		<< lua.last_error();
}

TEST_F(LuaComplete, ABadPopupFieldRaisesNamingItAndAppliesNothing) {
	const std::pair<std::string_view, std::string_view> cases[] = {
		{"lesh.complete{ popup = { max_heigth = 3 } }",
		 "lesh.complete: unknown setting 'popup.max_heigth' (did you mean 'popup.max_height'?)"},
		{"lesh.complete{ popup = { columns = { {'kind'} } } }",
		 "lesh.complete: popup.columns: expected a list of column groups"},
		{"lesh.complete{ popup = { columns = { {'label', 'nope'} } } }",
		 "lesh.complete: popup.columns: expected a list of column groups"},
		{"lesh.complete{ popup = { max_width = 2.5 } }",
		 "lesh.complete: popup.max_width: expected a fraction of the screen in (0, 1] or a number of "
		 "cells from 2 to 1000, not number"},
		{"lesh.complete{ popup = { placement = 'left' } }",
		 "lesh.complete: popup.placement: expected 'below' or 'above', not 'left'"},
		{"lesh.complete{ popup = { doc = { enabled = 'yes' } } }",
		 "lesh.complete: popup.doc.enabled: expected true or false, not 'yes'"},
	};
	for (const auto& [code, want] : cases) {
		EXPECT_FALSE(run(std::string{code})) << code;
		EXPECT_NE(lua.last_error().find(want), std::string::npos) << code << "\n" << lua.last_error();
	}
	EXPECT_EQ(context_of(s).actions().completion, completion_settings{});
}

// --- the theme's kind glyphs (#381, owner 2026-12-21) ---------------------------------

using LuaThemeKinds = lua_keys;

TEST_F(LuaThemeKinds, APresetAndOverridesWriteTheThemesTable) {
	const kind_glyphs& kinds = context_of(s).actions().kinds;
	EXPECT_EQ(kinds.preset, kind_preset::letters);
	ASSERT_TRUE(run("lesh.theme.kinds('nerd')")) << lua.last_error();
	EXPECT_EQ(kinds.preset, kind_preset::nerd);
	ASSERT_TRUE(run("lesh.theme.kinds{ preset = 'letters', dir = 'D', branch = '\\u{e0a0}' }"))
		<< lua.last_error();
	EXPECT_EQ(kinds.preset, kind_preset::letters);
	EXPECT_EQ(kinds.glyph(item_kind::directory).unicode, "D");
	EXPECT_EQ(kinds.glyph(item_kind::branch).unicode, "\xee\x82\xa0");
	EXPECT_EQ(kinds.glyph(item_kind::branch).ascii, "b");
	EXPECT_EQ(kinds.glyph(item_kind::file).unicode, "f");
	EXPECT_TRUE(run("local k = lesh.theme.kinds()\n"
	                "assert(k.preset == 'letters' and k.directory == 'D' and k.file == 'f')"))
		<< lua.last_error();
	// An empty glyph goes back to the preset's.
	ASSERT_TRUE(run("lesh.theme.kinds{ directory = '' }")) << lua.last_error();
	EXPECT_EQ(kinds.glyph(item_kind::directory).unicode, "d");
}

TEST_F(LuaThemeKinds, AnythingWrongRaisesAndAppliesNothing) {
	const std::pair<std::string_view, std::string_view> cases[] = {
		{"lesh.theme.kinds{ dir = 'D', folder = 'x' }", "lesh.theme.kinds: unknown kind 'folder'"},
		{"lesh.theme.kinds('emoji')", "lesh.theme.kinds: preset: expected 'letters' or 'nerd', not 'emoji'"},
		{"lesh.theme.kinds{ dir = 'D', file = 'a\\tb' }", "lesh.theme.kinds: file: expected a glyph"},
		{"lesh.theme.kinds{ dir = 3 }", "lesh.theme.kinds: dir: expected a glyph"},
		{"lesh.theme.kinds(true)", "lesh.theme.kinds: expected a preset name or a table, not boolean"},
	};
	for (const auto& [code, want] : cases) {
		EXPECT_FALSE(run(std::string{code})) << code;
		EXPECT_NE(lua.last_error().find(want), std::string::npos) << code << "\n" << lua.last_error();
	}
	EXPECT_EQ(context_of(s).actions().kinds.glyph(item_kind::directory).unicode, "d");
}

// --- the history panel's option sets (ADR-0023 step 5) ----------------------------

using LuaPanels = lua_keys;

TEST_F(LuaPanels, TheTableFormSetsTheDefaultsAndEachActionsOwn) {
	ASSERT_TRUE(run("lesh.panels.history{ height = 20, numbers = true,\n"
	                "  actions = {\n"
	                "    history_search = { columns = { 'age', 'command' }, query = 'empty' },\n"
	                "    history_up = { height = 30, max_height = 0.75, placement = 'above' },\n"
	                "  } }"))
		<< lua.last_error();
	const panel_definition& def = *context_of(s).actions().panels.find(LESH_PANEL_HISTORY);
	const panel_options& search = def.options_for("history_search");
	EXPECT_EQ(search.height, 20u) << "the defaults reach Ctrl-R";
	EXPECT_TRUE(search.numbers);
	EXPECT_EQ(search.column_count, 2u);
	EXPECT_EQ(search.columns[0], panel_field::age);
	EXPECT_EQ(search.query, panel_query::empty);
	const panel_options& up = def.options_for("history_up");
	EXPECT_EQ(up.height, 30u) << "its own over the defaults";
	EXPECT_EQ(up.max_permille, 750u);
	EXPECT_TRUE(up.above);
	EXPECT_TRUE(up.reverse) << "the built-in set (B9) under both";
	EXPECT_TRUE(run("assert(lesh.panels.get('history', 'history_up', 'height') == '30')\n"
	                "assert(lesh.panels.get('history', 'history_search', 'columns') == 'age,command')\n"
	                "assert(lesh.panels.get('history', '', 'height') == '20')"))
		<< lua.last_error();
}

// #414: a panel's `row` is a template of its own fields, one option with
// `columns`.
TEST_F(LuaPanels, ARowTemplateIsAnOptionLikeTheColumns) {
	ASSERT_TRUE(run("lesh.panels.history{ actions = {\n"
	                "  history_up = { row = '{duration} {age:extra::(:)} {command:match}' },\n"
	                "  history_search = { row = 'long' } } }\n"
	                "lesh.panels.directories{ row = '{literal:extra::cd} {path:match}' }"))
		<< lua.last_error();
	EXPECT_TRUE(run("assert(lesh.panels.get('history', 'history_up', 'row')"
	                " == '{duration} {age:extra::(:)} {command:match}')\n"
	                "assert(lesh.panels.get('history', 'history_up', 'columns') == 'duration,age,command')\n"
	                "assert(lesh.panels.get('history', 'history_search', 'row')"
	                " == '{command:match} {duration} {exit:extra} {age:extra} {cwd:extra}')\n"
	                "assert(lesh.panels.get('directories', '', 'row') == '{literal:extra::cd} {path:match}')"))
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.panels.history{ actions = { history_up = { row = 'short', columns = { 'command' } } } }"));
	EXPECT_NE(lua.last_error().find("lesh.panels.history: actions.history_up: give 'row' or 'columns', not both"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.panels.directories{ row = '{cwd}' }"));
	EXPECT_NE(lua.last_error().find("lesh.panels.directories: row: not a value it takes: '{cwd}'"),
	          std::string::npos)
		<< lua.last_error();
}

TEST_F(LuaPanels, AnythingWrongRaisesNamingItAndAppliesNothing) {
	const panel_definition& def = *context_of(s).actions().panels.find(LESH_PANEL_HISTORY);
	const std::pair<std::string_view, std::string_view> cases[] = {
		{"lesh.panels.history{ height = 12, heigth = 3 }",
		 "t:1: lesh.panels.history: unknown option 'heigth'"},
		{"lesh.panels.history{ height = 12, actions = { history_up = { reverse = 'yes' } } }",
		 "t:1: lesh.panels.history: actions.history_up.reverse: not a value it takes: 'yes'"},
		{"lesh.panels.history{ height = 12, actions = { history_down = { height = 3 } } }",
		 "t:1: lesh.panels.history: actions: no action 'history_down' opens this panel"},
		{"lesh.panels.history{ height = 12, columns = { 'age', 'age' } }",
		 "t:1: lesh.panels.history: columns: not a value it takes: 'age,age'"},
		{"lesh.panels.history{ height = 12, filter = {} }",
		 "t:1: lesh.panels.history: filter: not a value it takes: table"},
		{"lesh.panels.history{ height = 12, styles = { ['panel.nope'] = 'red' } }",
		 "t:1: lesh.panels.history: unknown role 'styles.panel.nope'"},
		{"lesh.panels.histroy{ height = 12 }",
		 "t:1: lesh.panels: unknown panel 'histroy' (did you mean 'history'?)"},
		{"local p = lesh.panels.nope", "t:1: lesh.panels: unknown panel 'nope'"},
		{"lesh.panels.history('x')", "t:1: lesh.panels.history: expected a table, not string"},
	};
	for (const auto& [code, message] : cases) {
		EXPECT_FALSE(run(code)) << code;
		EXPECT_NE(lua.last_error().find(message), std::string::npos) << lua.last_error();
		EXPECT_EQ(def.options_for("history_search").height, 10u) << code;
	}
}

TEST_F(LuaPanels, StylesAreLeshStylesValuesOnTheRolesThePanelWears) {
	ASSERT_TRUE(run("local S = lesh.styles\n"
	                "lesh.panels.history{ styles = { ['panel.scale.5'] = S.red,"
	                " ['panel.marker'] = 'cyan.bold' } }"))
		<< lua.last_error();
	const panel_definition& def = *context_of(s).actions().panels.find(LESH_PANEL_HISTORY);
	EXPECT_NE(def.config.styles[static_cast<std::size_t>(panel_role::scale_5)], 0u);
	EXPECT_NE(def.config.styles[static_cast<std::size_t>(panel_role::marker)], 0u);
	EXPECT_EQ(def.config.styles[static_cast<std::size_t>(panel_role::scale_1)], 0u);
}

// --- the word characters (#375) --------------------------------------------------

using LuaWordchars = lua_keys;

TEST_F(LuaWordchars, TheDefaultIsZshsAndReadsBackInByteOrder) {
	EXPECT_EQ(context_of(s).actions().word_chars, word_chars_table(kDefaultWordChars));
	EXPECT_TRUE(run("assert(lesh.opt.wordchars == '!#$%&()*-./;<=>?[]^_{}~', lesh.opt.wordchars)"))
		<< lua.last_error();
}

TEST_F(LuaWordchars, TheSingleFormWritesTheEditorsTableAndReadsTheSetBack) {
	ASSERT_TRUE(run("lesh.opt.wordchars = '*?_-.'")) << lua.last_error();
	EXPECT_EQ(context_of(s).actions().word_chars, word_chars_table("*?_-."));
	// A set: byte order, and the letters and digits it always holds are not
	// spelled. What reads back writes the same table.
	EXPECT_TRUE(run("assert(lesh.opt.wordchars == '*-.?_', lesh.opt.wordchars)\n"
	                "lesh.opt.wordchars = 'ab/9'\n"
	                "assert(lesh.opt.wordchars == '/', lesh.opt.wordchars)\n"
	                "lesh.opt.wordchars = ''\n"
	                "assert(lesh.opt.wordchars == '')\n"
	                "assert(rawget(lesh.opt, 'wordchars') == nil)"))
		<< lua.last_error();
	EXPECT_EQ(context_of(s).actions().word_chars, word_chars_table(""));
	// The shell variable is the other door, and this one does not write it.
	EXPECT_EQ(var("WORDCHARS"), "<unset>");
}

TEST_F(LuaWordchars, TheTableFormSetsItBesideTheOptions) {
	ASSERT_TRUE(run("lesh.opt{ wordchars = '/', pipefail = true }")) << lua.last_error();
	EXPECT_EQ(context_of(s).actions().word_chars, word_chars_table("/"));
	EXPECT_TRUE(run("assert(lesh.opt.pipefail == true)")) << lua.last_error();
	ASSERT_TRUE(run("lesh.opt{ wordchars = '-' }")) << lua.last_error();
	EXPECT_EQ(context_of(s).actions().word_chars, word_chars_table("-"));
}

TEST_F(LuaWordchars, ABadValueRaisesAtConfigTimeAndAppliesNothing) {
	EXPECT_FALSE(run("lesh.opt{ pipefail = true, wordchars = 3 }"));
	EXPECT_NE(lua.last_error().find("t:1: lesh.opt: wordchars: value must be a string, not number"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_TRUE(run("assert(lesh.opt.pipefail == false)")) << lua.last_error();
	EXPECT_FALSE(run("lesh.opt.wordchars = true"));
	EXPECT_NE(lua.last_error().find("lesh.opt: wordchars: value must be a string, not boolean"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.opt.wordchars = 'a\\0b'"));
	EXPECT_NE(lua.last_error().find("lesh.opt: wordchars: a NUL byte cannot be a word character"),
	          std::string::npos)
		<< lua.last_error();
	// The C side checks again: phase 1 refuses before anything is written.
	EXPECT_TRUE(run("assert(lesh.api.wordchars_set(3) == 'type')\n"
	                "assert(lesh.api.wordchars_set('\\0') == 'value')"))
		<< lua.last_error();
	EXPECT_EQ(context_of(s).actions().word_chars, word_chars_table(kDefaultWordChars));
}

// THE LATER WRITE WINS between the two doors (#375). A `$WORDCHARS` write
// moves the shell's editor-settings generation, and the session pushes the
// variable at the next boundary when that generation is past the one the table
// is settled at. The Lua door writes the table and settles it at the present
// generation, so a variable write before it is not pushed over it, and one
// after it is.
TEST_F(LuaWordchars, TheLuaDoorSettlesWhatAnEarlierVariableWriteOwed) {
	ASSERT_TRUE(run("lesh.var.WORDCHARS = '%'")) << lua.last_error();
	EXPECT_NE(shell.editor_settings_generation(), shell.word_chars_settled())
		<< "a variable write is owed to the editor";
	ASSERT_TRUE(run("lesh.opt.wordchars = '/'")) << lua.last_error();
	EXPECT_EQ(shell.editor_settings_generation(), shell.word_chars_settled())
		<< "the Lua write is later: the boundary pushes nothing over it";
	EXPECT_EQ(context_of(s).actions().word_chars, word_chars_table("/"));

	ASSERT_TRUE(run("lesh.var.WORDCHARS = '%'")) << lua.last_error();
	EXPECT_NE(shell.editor_settings_generation(), shell.word_chars_settled())
		<< "the variable write is later: the boundary pushes it";
	ASSERT_TRUE(shell.unset("WORDCHARS"));
	EXPECT_NE(shell.editor_settings_generation(), shell.word_chars_settled())
		<< "an unset is a write too";
}

// --- no blocking primitives -----------------------------------------------------

using LuaBlocking = lua_keys;

TEST_F(LuaBlocking, EachRaisesNamingItsReplacement) {
	const struct {
		const char* code;
		const char* names;
	} cases[] = {
		{"os.execute('true')", "lesh.run"},
		{"io.popen('true')", "lesh.run"},
		{"os.exit(0)", "lesh.cmd('exit')"},
		{"io.read()", "reading stdin"},
		{"io.stdin:read()", "reading stdin"},
		{"io.lines()", "reading stdin"},
	};
	for (const auto& c : cases) {
		EXPECT_FALSE(run(c.code)) << c.code;
		EXPECT_NE(lua.last_error().find(c.names), std::string::npos) << c.code << ": " << lua.last_error();
		EXPECT_NE(lua.last_error().find("t:1:"), std::string::npos) << c.code << ": " << lua.last_error();
	}
}

TEST_F(LuaBlocking, TheNamesStayFunctions) {
	EXPECT_TRUE(run("assert(type(os.execute) == 'function')\n"
	                "assert(type(io.popen) == 'function')\n"
	                "assert(type(os.exit) == 'function')\n"
	                "assert(type(io.read) == 'function')"))
		<< lua.last_error();
}

TEST_F(LuaBlocking, FilesStillOpenAndLinesOfAPathStillRead) {
	const std::string path = dir.file("f.txt");
	ASSERT_TRUE(run("local f = assert(io.open('" + path + "', 'w'))\n"
	                "f:write('a\\nb\\n'); f:close()\n"
	                "local n = 0\n"
	                "for l in io.lines('" + path + "') do n = n + 1 end\n"
	                "assert(n == 2)"))
		<< lua.last_error();
}

// --- lesh.run -------------------------------------------------------------------

using LuaRun = lua_keys;

TEST_F(LuaRun, ANonZeroExitIsAResultNotAnError) {
	EXPECT_TRUE(run("local r = lesh.run{ 'sh', '-c', 'echo out; echo err >&2; exit 3' }\n"
	                "assert(r.code == 3 and r.ok == false, r.code)\n"
	                "assert(r.stdout == 'out\\n' and r.stderr == 'err\\n')\n"
	                "assert(r.signal == nil and r.timed_out == false and r.truncated == false)"))
		<< lua.last_error();
}

TEST_F(LuaRun, ASuccessIsOk) {
	EXPECT_TRUE(run("local r = lesh.run{ 'true' }\n"
	                "assert(r.ok and r.code == 0 and r.stdout == '' and r.stderr == '')"))
		<< lua.last_error();
}

TEST_F(LuaRun, AProgramThatCannotStartIsNilAndWhy) {
	EXPECT_TRUE(run("local r, err = lesh.run{ 'lesh-no-such-program-anywhere' }\n"
	                "assert(r == nil and type(err) == 'string' and #err > 0)"))
		<< lua.last_error();
}

TEST_F(LuaRun, ATimeoutTerminatesTheProgram) {
	EXPECT_TRUE(run("local r = lesh.run({ 'sleep', '5' }, { timeout = 0.1 })\n"
	                "assert(r.timed_out and not r.ok, 'not timed out')\n"
	                "assert(r.code == -1 and r.signal == 'SIGTERM', tostring(r.signal))"))
		<< lua.last_error();
}

TEST_F(LuaRun, ATimeoutEndsARunWhoseGrandchildLeftTheGroupHoldingThePipe) {
	// #314: the child exits at once and is reaped; what it started moved to a
	// session of its own, out of reach of the group kill, and holds stdout. The
	// timeout still ends the run, at its kill deadline. The timeout is a second
	// so the child's wait for the grandchild's setsid fits inside it under load.
	const std::string pidfile = dir.file("grandchild.pid");
	const std::string script =
		"if command -v setsid >/dev/null; then setsid sh -c 'echo $$ > " + pidfile
		+ "; exec sleep 30' & else perl -MPOSIX -e 'POSIX::setsid() or die; open(F, \">" + pidfile
		+ "\"); print F $$; close F; exec \"sleep\", 30' & fi; "
		// Exit only once the grandchild has its own session: before that it is
		// still in the group the reap-time kill reaches, and on a loaded machine
		// perl takes long enough to start that the kill got it first.
		"while [ ! -s " + pidfile + " ]; do sleep 0.01; done";
	const auto started = std::chrono::steady_clock::now();
	EXPECT_TRUE(run("local r = lesh.run({ 'sh', '-c', [[" + script + "]] }, { timeout = 1 })\n"
	                "assert(r.timed_out and not r.ok, 'not timed out')\n"
	                "assert(r.code == 0, r.code)"))
		<< lua.last_error();
	EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds{10});
	pid_t grandchild = 0;
	std::ifstream{pidfile} >> grandchild;
	EXPECT_GT(grandchild, 0) << "the grandchild never started";
	if (grandchild > 0)
		(void)::kill(grandchild, SIGKILL);
}

TEST_F(LuaRun, MaxBytesTruncates) {
	EXPECT_TRUE(run("local r = lesh.run({ 'sh', '-c', 'printf 0123456789' }, { max_bytes = 4 })\n"
	                "assert(r.stdout == '0123' and r.truncated, r.stdout)"))
		<< lua.last_error();
}

TEST_F(LuaRun, CwdEnvStdinAndDiscardedStreams) {
	ASSERT_TRUE(run("lesh.env.LESH_RUN_KEEP = 'kept'")) << lua.last_error();
	ASSERT_TRUE(run("lesh.env.LESH_RUN_DROP = 'dropped'")) << lua.last_error();
	EXPECT_TRUE(run("local r = lesh.run({ 'sh', '-c', 'pwd; echo $LESH_RUN_KEEP-$LESH_RUN_DROP-$X; cat; echo e >&2' },\n"
	                "  { cwd = '/', env = { X = 'x', LESH_RUN_DROP = false }, stdin = 'in', stderr = false })\n"
	                "assert(r.stdout == '/\\nkept--x\\nin', r.stdout)\n"
	                "assert(r.stderr == '')\n"
	                "local c = lesh.run({ 'sh', '-c', 'echo ${LESH_RUN_KEEP:-none}' }, { clear_env = true })\n"
	                "assert(c.stdout == 'none\\n', c.stdout)"))
		<< lua.last_error();
}

TEST_F(LuaRun, AnUnknownOptionWarnsAndAWrongTypeRaises) {
	bool ok = false;
	const std::string err = stderr_of("lesh.run({ 'true' }, { timout = 1 })", &ok);
	EXPECT_TRUE(ok) << lua.last_error();
	EXPECT_EQ(err, "lesh: t:1: unknown lesh.run option 'timout' (did you mean 'timeout'?)\n");
	EXPECT_FALSE(run("lesh.run({ 'true' }, { timeout = '1' })"));
	EXPECT_FALSE(run("lesh.run('true')"));
	EXPECT_FALSE(run("lesh.run{}"));
}

// --- lesh.terminal (#405) -------------------------------------------------------

using LuaTerminal = lua_keys;

TEST_F(LuaTerminal, TheDefaultsReadBackWithNoHost) {
	ASSERT_TRUE(run("assert(lesh.terminal.marks == true and lesh.terminal.cwd == true)\n"
	                "assert(lesh.terminal.title == true and lesh.terminal.cursor == false)\n"
	                "assert(lesh.terminal.steady == false)\n"
	                "lesh.terminal{ cursor = true }\n"
	                "assert(lesh.terminal.cursor == false, 'no host: nothing applies')"))
		<< lua.last_error();
}

TEST_F(LuaTerminal, TheTableAndSingleFormsWriteTheHostsSettings) {
	lesh::lua::terminal_settings settings;
	lua.attach_terminal(&settings);
	ASSERT_TRUE(run("lesh.terminal{ cursor = true, title = false }\n"
	                "lesh.terminal.steady = true\n"
	                "assert(lesh.terminal.cursor and lesh.terminal.steady and not lesh.terminal.title)"))
		<< lua.last_error();
	EXPECT_TRUE(settings.cursor);
	EXPECT_TRUE(settings.steady);
	EXPECT_FALSE(settings.title);
	EXPECT_TRUE(settings.marks);
	EXPECT_TRUE(settings.cwd);
	lua.attach_terminal(nullptr);
}

TEST_F(LuaTerminal, TheSignalSettingsDefaultAndWrite) {
	lesh::lua::terminal_settings settings;
	lua.attach_terminal(&settings);
	ASSERT_TRUE(run("assert(lesh.terminal.status and lesh.terminal.resume)\n"
	                "assert(lesh.terminal.progress == false)\n"
	                "lesh.terminal{ status = false, progress = true }\n"
	                "lesh.terminal.resume = false\n"
	                "assert(lesh.term.notify('t') == false, 'no host: nothing written')\n"
	                "assert(lesh.term.progress(50) == false)\n"
	                "assert(not pcall(lesh.term.progress, 'later'))\n"
	                "assert(not pcall(lesh.term.notify, 1))"))
		<< lua.last_error();
	EXPECT_FALSE(settings.status);
	EXPECT_FALSE(settings.resume);
	EXPECT_TRUE(settings.progress);
	lua.attach_terminal(nullptr);
}

// #410's off switch: on by default, a boolean like the others.
TEST_F(LuaTerminal, TheProtocolsSwitchIsOnByDefaultAndABoolean) {
	EXPECT_TRUE(lesh::lua::terminal_settings{}.protocols);
	lesh::lua::terminal_settings settings;
	lua.attach_terminal(&settings);
	ASSERT_TRUE(run("assert(lesh.terminal.protocols == true)\n"
	                "lesh.terminal{ protocols = false }\n"
	                "assert(lesh.terminal.protocols == false)"))
		<< lua.last_error();
	EXPECT_FALSE(settings.protocols);
	EXPECT_TRUE(settings.marks) << "the integration's own settings are not the layer's";
	EXPECT_FALSE(run("lesh.terminal{ protocols = 'off' }"));
	EXPECT_FALSE(run("lesh.terminal{ protocol = false }"));
	EXPECT_NE(lua.last_error().find("protocols"), std::string::npos) << "did you mean: " << lua.last_error();
	ASSERT_TRUE(run("lesh.terminal.protocols = true")) << lua.last_error();
	EXPECT_TRUE(settings.protocols);
	lua.attach_terminal(nullptr);
}

TEST_F(LuaTerminal, NotifyIsSecondsTrueTenAndOffByDefault) {
	EXPECT_EQ(lesh::lua::terminal_settings{}.notify_ms, 0u);
	lesh::lua::terminal_settings settings;
	lua.attach_terminal(&settings);
	ASSERT_TRUE(run("assert(lesh.terminal.notify == false)\n"
	                "lesh.terminal{ notify = 10 }\n"
	                "assert(lesh.terminal.notify == 10)"))
		<< lua.last_error();
	EXPECT_EQ(settings.notify_ms, 10'000u);
	ASSERT_TRUE(run("lesh.terminal.notify = 2.5")) << lua.last_error();
	EXPECT_EQ(settings.notify_ms, 2'500u);
	ASSERT_TRUE(run("lesh.terminal.notify = false")) << lua.last_error();
	EXPECT_EQ(settings.notify_ms, 0u);
	ASSERT_TRUE(run("lesh.terminal{ notify = true }\nassert(lesh.terminal.notify == 10)"))
		<< lua.last_error();
	EXPECT_EQ(settings.notify_ms, lesh::lua::kNotifyDefaultMs);
	ASSERT_TRUE(run("lesh.terminal.notify = nil\nassert(lesh.terminal.notify == false)"))
		<< lua.last_error();
	ASSERT_TRUE(run("lesh.terminal.notify = 0")) << lua.last_error();
	EXPECT_EQ(settings.notify_ms, 0u);

	settings.notify_ms = 7'000;
	EXPECT_FALSE(run("lesh.terminal{ notify = -1, cursor = true }"));
	EXPECT_NE(lua.last_error().find(
				  "lesh.terminal: notify: expected a number of seconds from 0 to 4294967, true or "
				  "false, not -1"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(settings.cursor);
	EXPECT_FALSE(run("lesh.terminal.notify = '10'"));
	EXPECT_NE(lua.last_error().find("notify: expected a number of seconds"), std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(run("lesh.terminal.notify = 1/0"));
	EXPECT_FALSE(run("lesh.terminal.notify = 0/0"));
	EXPECT_EQ(settings.notify_ms, 7'000u);
	EXPECT_FALSE(run("lesh.terminal{ notfy = 1 }"));
	EXPECT_NE(lua.last_error().find("(did you mean 'notify'?)"), std::string::npos)
		<< lua.last_error();
	lua.attach_terminal(nullptr);
}

TEST_F(LuaTerminal, ABadNameOrValueRaisesAndAppliesNothing) {
	lesh::lua::terminal_settings settings;
	lua.attach_terminal(&settings);
	EXPECT_FALSE(run("lesh.terminal{ cursor = true, mark = false }"));
	EXPECT_NE(lua.last_error().find("t:1: lesh.terminal: unknown setting 'mark' (did you mean 'marks'?)"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_FALSE(settings.cursor);
	EXPECT_FALSE(run("lesh.terminal.title = 'no'"));
	EXPECT_NE(lua.last_error().find("lesh.terminal: title: expected true or false, not 'no'"),
	          std::string::npos)
		<< lua.last_error();
	EXPECT_TRUE(settings.title);
	EXPECT_FALSE(run("lesh.terminal.cwd = nil"));
	EXPECT_FALSE(run("local _ = lesh.terminal.colour"));
	EXPECT_NE(lua.last_error().find("unknown setting 'colour'"), std::string::npos) << lua.last_error();
	EXPECT_FALSE(run("lesh.terminal(true)"));
	lua.attach_terminal(nullptr);
}


} // namespace
