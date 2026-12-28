// #410: `lesh.term` - the caps view, `lesh.term.osc`, and the `term_caps` and
// `color_scheme` events as the Lua side sees them. The loop's half (when the
// events fire, mode 2031, where osc's bytes go) is UiPty's, over a real pty.
//
// The reply bytes are Ghostty's format strings, as ui_terminal_probe_tests.cpp
// spells them; the caps are made from them the way the loop makes them, by
// feeding the decoder and absorbing its replies.

#include "leshper/decode.h"
#include "leshper/keymap.h"
#include "leshper/registry.h"
#include "leshper/state.h"
#include "lua/key_bindings.h"
#include "lua/locations.h"
#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/executor.h"
#include "runtime/shell_state.h"
#include "ui/terminal_caps.h"

#include "leshtl_print.h"
#include "temp_path.h"

#include <gtest/gtest.h>

extern "C" {
#include "lua.h"
}

#include <chrono>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using lesh::leshper::context_of;

constexpr std::string_view kGhosttyReplies =
	"\x1bP>|ghostty 1.2.0\x1b\\\x1b[>1;10;0c\x1b[?2027;2$y\x1b[?2031;2$y\x1b[?1004;2$y"
	"\x1b[?1006;2$y\x1b[?2026;2$y\x1b[?0u\x1b[?62;22;52c";

lesh::ui::terminal_caps caps_after(std::string_view replies) {
	lesh::leshper::input_decoder decoder;
	decoder.expect_replies();
	std::vector<lesh::leshper::event> events;
	decoder.feed(replies, std::chrono::steady_clock::now(), events);
	lesh::ui::terminal_caps caps;
	caps.absorb(decoder.replies());
	return caps;
}

// The loop's part, played by hand: the caps it holds, the oscs it was asked
// to write, the subscriptions it heard of.
class term_host : public lesh::lua::binding_host {
public:
	lesh::ui::terminal_caps caps;
	bool has_terminal = true;
	std::vector<std::pair<std::uint32_t, std::string>> oscs;
	std::vector<std::pair<std::uint32_t, std::size_t>> subscribed;

	[[nodiscard]] bool kitty_keyboard() const noexcept override { return false; }
	void binding_suspended() noexcept override {}
	[[nodiscard]] const lesh::ui::terminal_caps* terminal_caps() const noexcept override {
		return &caps;
	}
	bool write_osc(std::uint32_t n, std::string_view text) override {
		if (!has_terminal)
			return false;
		oscs.emplace_back(n, std::string{text});
		return true;
	}
	void hook_subscribed(std::uint32_t event, std::size_t seq) noexcept override {
		subscribed.emplace_back(event, seq);
	}
	std::vector<std::string> copied;
	// What the loop would answer short of writing, when not `written`.
	lesh::lua::clipboard_outcome refusal = lesh::lua::clipboard_outcome::written;
	lesh::lua::clipboard_outcome write_clipboard(std::string_view text) override {
		if (!has_terminal)
			return lesh::lua::clipboard_outcome::no_terminal;
		if (refusal != lesh::lua::clipboard_outcome::written)
			return refusal;
		copied.emplace_back(text);
		return lesh::lua::clipboard_outcome::written;
	}
};

class lua_term : public ::testing::Test {
protected:
	lesh::testing::temp_path dir;
	lesh::tl::buffer_pool pool{1024 * 64};
	lesh::runtime::shell_state shell;
	lesh::runtime::tree_walking_executor executor{pool, shell};
	lesh::lua::runtime lua{shell, executor,
	                       lesh::lua::locations{dir.file("config/lesh"), dir.file("cache/luac")}};
	lesh::leshper::state s;
	term_host host;

	void SetUp() override {
		lua.set_reporting(false);
		lua.attach_editor(&context_of(s).actions(), &host);
	}

	bool run(std::string_view code) { return lua.run_string(code, "t"); }

	// The error a chunk raised, or "" when it ran.
	std::string error_of(std::string_view code) {
		return run(code) ? std::string{} : std::string{lua.last_error()};
	}

	void fire(std::uint32_t event, std::int32_t status = 0) {
		lesh_hook_event ev{};
		ev.event = event;
		ev.status = status;
		shell.run_hooks(ev);
	}
};

using LuaTerm = lua_term;

// --- lesh.term.caps -------------------------------------------------------------

TEST_F(LuaTerm, BeforeTheProbeAnswersEveryFieldReadsItsCurrentValue) {
	ASSERT_TRUE(run(R"(
		local c = lesh.term.caps
		assert(c.host == 'unknown', c.host)
		assert(c.answered == false)
		assert(c.version == '')
		assert(c.color_scheme == 'unknown')
		assert(c.truecolor == false)
		for _, k in ipairs { 'kitty_keyboard', 'synchronized_output', 'grapheme_clusters',
		                     'color_scheme_reports', 'focus_reporting', 'sgr_mouse', 'clipboard' } do
			assert(c[k] == 'unknown', k .. '=' .. tostring(c[k]))
		end
	)")) << lua.last_error();
}

TEST_F(LuaTerm, TheEnvironmentsHostIsReadBeforeAnyAnswer) {
	host.caps.host = lesh::terminal_host::kitty;
	host.caps.truecolor = true;
	ASSERT_TRUE(run("assert(lesh.term.caps.host == 'kitty'); assert(lesh.term.caps.truecolor)"))
		<< lua.last_error();
}

TEST_F(LuaTerm, AfterGhosttysRealAnswerEveryFieldSaysWhatItSaid) {
	ASSERT_TRUE(run("caps = lesh.term.caps; assert(caps.answered == false)")) << lua.last_error();
	// THE VIEW IS LIVE: the same userdata, the struct changed under it.
	host.caps = caps_after(kGhosttyReplies);
	ASSERT_TRUE(run(R"(
		assert(caps == lesh.term.caps)
		assert(caps.host == 'ghostty', caps.host)
		assert(caps.answered == true)
		assert(caps.version == 'ghostty 1.2.0', caps.version)
		assert(caps.truecolor == true)
		assert(caps.kitty_keyboard == 'yes')
		assert(caps.synchronized_output == 'yes')
		assert(caps.grapheme_clusters == 'yes')
		assert(caps.color_scheme_reports == 'yes')
		assert(caps.focus_reporting == 'yes')
		assert(caps.sgr_mouse == 'yes')
		assert(caps.clipboard == 'yes')
		assert(caps.color_scheme == 'unknown')
	)")) << lua.last_error();
	host.caps.color_scheme = 2;
	ASSERT_TRUE(run("assert(caps.color_scheme == 'light')")) << lua.last_error();
	host.caps.color_scheme = 1;
	ASSERT_TRUE(run("assert(caps.color_scheme == 'dark')")) << lua.last_error();
}

TEST_F(LuaTerm, DaOneAloneIsNoToEverythingAndAnOtherHost) {
	host.caps = caps_after("\x1b[?62;22c");
	ASSERT_TRUE(run(R"(
		local c = lesh.term.caps
		assert(c.host == 'other', c.host)
		assert(c.answered)
		assert(c.kitty_keyboard == 'no' and c.clipboard == 'no' and c.sgr_mouse == 'no')
	)")) << lua.last_error();
}

TEST_F(LuaTerm, WithNoHostTheViewReadsTheDefaults) {
	lua.attach_editor(&context_of(s).actions(), nullptr);
	ASSERT_TRUE(run("assert(lesh.term.caps.host == 'unknown'); assert(not lesh.term.caps.answered)"))
		<< lua.last_error();
}

TEST_F(LuaTerm, AWriteRaisesAndSoDoesAFieldThatIsNotOne) {
	EXPECT_NE(error_of("lesh.term.caps.host = 'kitty'").find("read-only"), std::string::npos);
	EXPECT_NE(error_of("lesh.term.caps.answered = true").find("read-only"), std::string::npos);
	EXPECT_NE(error_of("rawset(lesh.term.caps, 'host', 1)").find("table expected"),
	          std::string::npos);
	EXPECT_NE(error_of("local _ = lesh.term.caps.hots").find("no field 'hots'"), std::string::npos);
	EXPECT_NE(error_of("local _ = lesh.term.caps[1]").find("a field name is a string"),
	          std::string::npos);
	// Its metatable is not the user's.
	ASSERT_TRUE(run("assert(getmetatable(lesh.term.caps) == 'lesh.term.caps')")) << lua.last_error();
	EXPECT_NE(error_of("setmetatable(lesh.term.caps, {})").find("table expected"),
	          std::string::npos);
	ASSERT_TRUE(run("assert(tostring(lesh.term.caps) == 'lesh.term.caps')")) << lua.last_error();
}

TEST_F(LuaTerm, PairsWalksEveryFieldInOrder) {
	host.caps = caps_after(kGhosttyReplies);
	ASSERT_TRUE(run(R"(
		local names = {}
		for k, v in pairs(lesh.term.caps) do
			names[#names + 1] = k .. '=' .. tostring(v)
		end
		got = table.concat(names, ' ')
	)")) << lua.last_error();
	ASSERT_TRUE(run(R"(assert(got == 'host=ghostty answered=true version=ghostty 1.2.0 )"
	                R"(color_scheme=unknown truecolor=true kitty_keyboard=yes )"
	                R"(synchronized_output=yes grapheme_clusters=yes color_scheme_reports=yes )"
	                R"(focus_reporting=yes sgr_mouse=yes clipboard=yes', got))"))
		<< lua.last_error();
}

// THE OWNER'S CONSTRAINT: a read allocates nothing. A million reads of every
// kind of field - an interned name, a boolean, the kept version, a capability
// word - and the heap is the same size after as before, with the collector
// stopped so nothing hides a growth. `pairs` is held to the same.
TEST_F(LuaTerm, AMillionReadsAllocateNothing) {
	host.caps = caps_after(kGhosttyReplies);
	ASSERT_TRUE(run(R"(
		local c = lesh.term.caps
		local _ = c.version   -- the one string made per change: made now
		collectgarbage('collect')
		collectgarbage('stop')
		local before = collectgarbage('count')
		local h, a, v, k
		for _ = 1, 1000000 do
			h = c.host
			a = c.answered
			v = c.version
			k = c.kitty_keyboard
		end
		for _ = 1, 10000 do
			for key, value in pairs(c) do h = value end
		end
		after = collectgarbage('count')
		grew = after - before
		collectgarbage('restart')
	)")) << lua.last_error();
	ASSERT_TRUE(run("assert(grew == 0, 'grew by ' .. grew .. ' KiB')")) << lua.last_error();
}

TEST_F(LuaTerm, ANewVersionIsMadeOnceAndKept) {
	host.caps = caps_after(kGhosttyReplies);
	ASSERT_TRUE(run("assert(lesh.term.caps.version == 'ghostty 1.2.0')")) << lua.last_error();
	host.caps = caps_after("\x1bP>|WezTerm 20240203-110809-5046fc22\x1b\\\x1b[?65c");
	ASSERT_TRUE(run(R"(
		local c = lesh.term.caps
		assert(c.host == 'wezterm', c.host)
		assert(c.version == 'WezTerm 20240203-110809-5046fc22', c.version)
	)")) << lua.last_error();
}

// --- lesh.term.osc --------------------------------------------------------------

TEST_F(LuaTerm, OscHandsTheHostTheNumberAndTheText) {
	ASSERT_TRUE(run(R"(assert(lesh.term.osc(9, 'done') == true))")) << lua.last_error();
	ASSERT_TRUE(run(R"(assert(lesh.term.osc(0, 'tïtle ✓ 😀') == true))")) << lua.last_error();
	ASSERT_TRUE(run(R"(assert(lesh.term.osc(52, '') == true))")) << lua.last_error();
	ASSERT_EQ(host.oscs.size(), 3u);
	EXPECT_EQ(host.oscs[0], (std::pair<std::uint32_t, std::string>{9, "done"}));
	EXPECT_EQ(host.oscs[1].second, "tïtle ✓ 😀");
	EXPECT_EQ(host.oscs[2].first, 52u);
}

TEST_F(LuaTerm, OscWithNoTerminalIsFalseAndWritesNothing) {
	host.has_terminal = false;
	ASSERT_TRUE(run("assert(lesh.term.osc(2, 'x') == false)")) << lua.last_error();
	lua.attach_editor(&context_of(s).actions(), nullptr);
	ASSERT_TRUE(run("assert(lesh.term.osc(2, 'x') == false)")) << lua.last_error();
	EXPECT_TRUE(host.oscs.empty());
}

TEST_F(LuaTerm, OscRefusesABadNumber) {
	for (const char* bad : {"-1", "1.5", "'2'", "nil", "1/0", "0/0", "4294967296"})
		EXPECT_NE(error_of(std::string{"lesh.term.osc("} + bad + ", 'x')")
		              .find("n must be a non-negative integer"),
		          std::string::npos)
			<< bad;
	EXPECT_TRUE(host.oscs.empty());
}

TEST_F(LuaTerm, OscRefusesTextThatCouldEndOrBreakTheSequence) {
	EXPECT_NE(error_of("lesh.term.osc(2, 42)").find("text must be a string"), std::string::npos);
	for (const char* bad : {
		     R"('a\27\\b')",   // ESC, the ST's first byte
		     R"('a\7')",       // BEL
		     R"('\24')",       // CAN aborts the sequence
		     R"('a\nb')",
		     R"('\127')",
		     R"('\194\156')",  // U+009C, ST as a C1 control
		     R"('\194\128')",  // U+0080
		     R"('\156')",      // a bare 0x9C: ST to an eight-bit terminal
		     R"('\195')",      // a lead byte cut off
		     R"('\192\128')",  // an overlong NUL
	     })
		EXPECT_NE(error_of(std::string{"lesh.term.osc(2, "} + bad + ")").find("control byte"),
		          std::string::npos)
			<< bad;
	EXPECT_TRUE(host.oscs.empty());
	// U+00A0 is the first code point past the C1 range, and fine.
	ASSERT_TRUE(run(R"(assert(lesh.term.osc(2, '\194\160')))")) << lua.last_error();
}

// --- the events ---------------------------------------------------------------

TEST_F(LuaTerm, TheTwoEventsAreNamedAndHookedLikeTheOthers) {
	EXPECT_FALSE(shell.hooked(LESH_HOOK_TERM_CAPS));
	EXPECT_FALSE(shell.hooked(LESH_HOOK_COLOR_SCHEME));
	ASSERT_TRUE(run("h1 = lesh.on('term_caps', function() end)")) << lua.last_error();
	ASSERT_TRUE(run("h2 = lesh.on('color_scheme', function() end)")) << lua.last_error();
	EXPECT_TRUE(shell.hooked(LESH_HOOK_TERM_CAPS));
	EXPECT_TRUE(shell.hooked(LESH_HOOK_COLOR_SCHEME));
	// The host heard of each, with its place in the order.
	ASSERT_EQ(host.subscribed.size(), 2u);
	EXPECT_EQ(host.subscribed[0].first, LESH_HOOK_TERM_CAPS);
	EXPECT_EQ(host.subscribed[1].first, LESH_HOOK_COLOR_SCHEME);
	EXPECT_LT(host.subscribed[0].second, host.subscribed[1].second);
	ASSERT_TRUE(run("h1:close(); h2:close()")) << lua.last_error();
	EXPECT_FALSE(shell.hooked(LESH_HOOK_TERM_CAPS));
	EXPECT_FALSE(shell.hooked(LESH_HOOK_COLOR_SCHEME));
	EXPECT_NE(error_of("lesh.on('term_cap', function() end)").find("term_caps"),
	          std::string::npos);
}

TEST_F(LuaTerm, ATermCapsHandlerIsHandedTheView) {
	ASSERT_TRUE(run(R"(
		seen = {}
		lesh.on('term_caps', function(caps)
			seen[#seen + 1] = caps.host
			same = rawequal(caps, lesh.term.caps)
		end)
	)")) << lua.last_error();
	host.caps = caps_after(kGhosttyReplies);
	fire(LESH_HOOK_TERM_CAPS);
	ASSERT_TRUE(run("assert(#seen == 1 and seen[1] == 'ghostty' and same)")) << lua.last_error();
}

TEST_F(LuaTerm, AColorSchemeHandlerIsHandedDarkOrLightWithoutAllocating) {
	ASSERT_TRUE(run(R"(
		seen = {}
		h = lesh.on('color_scheme', function(ev) seen[#seen + 1] = ev.scheme end)
	)")) << lua.last_error();
	fire(LESH_HOOK_COLOR_SCHEME, 2);
	fire(LESH_HOOK_COLOR_SCHEME, 1);
	ASSERT_TRUE(run("assert(table.concat(seen, ',') == 'light,dark', table.concat(seen, ','))"))
		<< lua.last_error();
	// The dispatch itself: the event table is refreshed with the kept strings.
	// Counted from here, not from a chunk, whose own compile would count.
	ASSERT_TRUE(run(R"(
		h:close()
		lesh.on('color_scheme', function(ev) last = ev.scheme end)
	)")) << lua.last_error();
	// The one-time costs: the first call's, and compiling the handler (#423).
	for (int i = 0; i < 1000; ++i)
		fire(LESH_HOOK_COLOR_SCHEME, 1 + i % 2);
	lua_State* const L = lua.lua();
	lua_gc(L, LUA_GCCOLLECT, 0);
	lua_gc(L, LUA_GCSTOP, 0);
	const auto bytes = [L] { return lua_gc(L, LUA_GCCOUNT, 0) * 1024 + lua_gc(L, LUA_GCCOUNTB, 0); };
	const int before = bytes();
	for (int i = 0; i < 1000; ++i)
		fire(LESH_HOOK_COLOR_SCHEME, 1 + i % 2);
	const int after = bytes();
	lua_gc(L, LUA_GCRESTART, 0);
	EXPECT_EQ(after - before, 0) << "bytes the dispatch allocated";
	ASSERT_TRUE(run("assert(last == 'light', last)")) << lua.last_error();
}

// --- lesh.term.clipboard ------------------------------------------------------

TEST_F(LuaTerm, ClipboardHandsTheHostAnyBytes) {
	ASSERT_TRUE(run(R"(assert(lesh.term.clipboard('hello') == true))")) << lua.last_error();
	// Base64 carries what osc refuses: controls, ESC, a bare 0x9C, NUL.
	ASSERT_TRUE(run(R"(assert(lesh.term.clipboard('a\27\\b\n\156\0z') == true))"))
		<< lua.last_error();
	ASSERT_TRUE(run(R"(assert(lesh.term.clipboard('') == true))")) << lua.last_error();
	ASSERT_EQ(host.copied.size(), 3u);
	EXPECT_EQ(host.copied[0], "hello");
	EXPECT_EQ(host.copied[1], (std::string{"a\x1b\\b\n\x9c", 6} + std::string{"\0z", 2}));
	EXPECT_EQ(host.copied[2], "");
}

TEST_F(LuaTerm, ClipboardRefusesAnythingButAString) {
	for (const char* bad : {"42", "nil", "{}", "true"})
		EXPECT_NE(error_of(std::string{"lesh.term.clipboard("} + bad + ")")
		              .find("text must be a string"),
		          std::string::npos)
			<< bad;
	EXPECT_TRUE(host.copied.empty());
}

TEST_F(LuaTerm, ClipboardWithNoTerminalIsFalseAndSaysSo) {
	host.has_terminal = false;
	const char* const check = R"(
		local ok, why = lesh.term.clipboard('x')
		assert(ok == false and why == 'no terminal', tostring(why))
	)";
	ASSERT_TRUE(run(check)) << lua.last_error();
	lua.attach_editor(&context_of(s).actions(), nullptr);
	ASSERT_TRUE(run(check)) << lua.last_error();
	EXPECT_TRUE(host.copied.empty());
}

// The owner's decision on #410: a reason as the second value, one per refusal.
TEST_F(LuaTerm, ClipboardRefusedSaysWhyAndWrittenSaysNothingMore) {
	ASSERT_TRUE(run(R"(assert(select('#', lesh.term.clipboard('x')) == 1))")) << lua.last_error();
	host.refusal = lesh::lua::clipboard_outcome::too_large;
	ASSERT_TRUE(run(R"(
		local ok, why = lesh.term.clipboard('x')
		assert(ok == false and why == 'too large', tostring(why))
	)")) << lua.last_error();
	host.refusal = lesh::lua::clipboard_outcome::not_supported;
	ASSERT_TRUE(run(R"(
		local ok, why = lesh.term.clipboard('x')
		assert(ok == false and why == 'not supported', tostring(why))
	)")) << lua.last_error();
	ASSERT_EQ(host.copied.size(), 1u);
}

TEST_F(LuaTerm, AClipboardRefusalAllocatesNothing) {
	host.refusal = lesh::lua::clipboard_outcome::too_large;
	ASSERT_TRUE(run(R"(
		local copy = lesh.term.clipboard
		copy('x')
		collectgarbage('collect')
		collectgarbage('stop')
		local before = collectgarbage('count')
		local last
		for i = 1, 1000 do local _, why = copy('x'); last = why end
		local grew = collectgarbage('count') - before
		collectgarbage('restart')
		assert(last == 'too large', tostring(last))
		assert(grew == 0, 'grew by ' .. grew .. ' KB')
	)")) << lua.last_error();
}

// --- focus ----------------------------------------------------------------------

TEST_F(LuaTerm, FocusIsNamedAndHookedLikeTheOthers) {
	EXPECT_FALSE(shell.hooked(LESH_HOOK_FOCUS));
	ASSERT_TRUE(run("h = lesh.on('focus', function() end)")) << lua.last_error();
	EXPECT_TRUE(shell.hooked(LESH_HOOK_FOCUS));
	ASSERT_EQ(host.subscribed.size(), 1u);
	EXPECT_EQ(host.subscribed[0].first, LESH_HOOK_FOCUS);
	ASSERT_TRUE(run("h:close()")) << lua.last_error();
	EXPECT_FALSE(shell.hooked(LESH_HOOK_FOCUS));
}

TEST_F(LuaTerm, AFocusHandlerIsHandedABooleanWithoutAllocating) {
	ASSERT_TRUE(run(R"(
		seen = {}
		h = lesh.on('focus', function(ev) seen[#seen + 1] = tostring(ev.focused) end)
	)")) << lua.last_error();
	fire(LESH_HOOK_FOCUS, 2);
	fire(LESH_HOOK_FOCUS, 1);
	ASSERT_TRUE(run("assert(table.concat(seen, ',') == 'false,true', table.concat(seen, ','))"))
		<< lua.last_error();
	ASSERT_TRUE(run(R"(
		h:close()
		lesh.on('focus', function(ev) last = ev.focused end)
	)")) << lua.last_error();
	for (int i = 0; i < 1000; ++i)
		fire(LESH_HOOK_FOCUS, 1 + i % 2);
	lua_State* const L = lua.lua();
	lua_gc(L, LUA_GCCOLLECT, 0);
	lua_gc(L, LUA_GCSTOP, 0);
	const auto bytes = [L] { return lua_gc(L, LUA_GCCOUNT, 0) * 1024 + lua_gc(L, LUA_GCCOUNTB, 0); };
	const int before = bytes();
	for (int i = 0; i < 1000; ++i)
		fire(LESH_HOOK_FOCUS, 1 + i % 2);
	const int after = bytes();
	lua_gc(L, LUA_GCRESTART, 0);
	EXPECT_EQ(after - before, 0) << "bytes the dispatch allocated";
	ASSERT_TRUE(run("assert(last == false)")) << lua.last_error();
}

} // namespace
