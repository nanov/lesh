// #410: the capability probe and the mode stack.
//
// THE REPLY BYTES ARE REAL. tmux's are captured: tmux 3.8a, the probe written
// from a pane by a raw-mode script, every byte it sent back kept. The others
// are the terminals' own format strings, filled in the way the source fills
// them - Ghostty `src/termio/stream_handler.zig` (DA1 `\x1B[?62;22;52c`, DA2
// `\x1B[>1;10;0c`, XTVERSION `\x1BP>|{s} {s}\x1B\\` with "ghostty" and the
// version), foot `csi.c` (DA1 `\033[?62%s;22;28%sc`, XTVERSION
// `\033P>|foot(%u.%u.%u%s%s)\033\\`, DECRPM `\033[?%u;%u$y`), WezTerm
// `term/src/terminalstate/mod.rs` (XTVERSION `>|{term_program} {version}`,
// DA2 `\x1b[>1;277;0c`).
//
// THE MODE BYTES ARE SPELLED OUT, never taken from the headers: the stack does
// not get to agree with itself.

#include "leshper/decode.h"
#include "leshper/terminal_replies.h"
#include "substrate/terminal_host.h"
#include "ui/clipboard.h"
#include "ui/terminal_caps.h"
#include "ui/terminal_modes.h"
#include "ui/tty.h"

#include "interactive_signal_guard.h"

#include <gtest/gtest.h>

#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

using lesh::terminal_host;
using lesh::leshper::input_decoder;
using lesh::leshper::probed_mode;
using lesh::leshper::terminal_replies;
using lesh::ui::capability;
using lesh::ui::mode_stack;
using lesh::ui::terminal_caps;
using lesh::ui::terminal_mode;

namespace {

namespace report = lesh::leshper::terminal_report;

constexpr std::string_view kTmuxReplies =
	"\x1bP>|tmux 3.8a\x1b\\\x1b[>84;0;0c\x1b[?2027;0$y\x1b[?2031;2$y\x1b[?1004;2$y"
	"\x1b[?1006;2$y\x1b[?2026;2$y\x1b[?1;2;4c";

constexpr std::string_view kGhosttyReplies =
	"\x1b]10;rgb:ffff/ffff/ffff\x1b\\\x1b]11;rgb:2828/2c2c/3434\x1b\\"
	"\x1bP>|ghostty 1.2.0\x1b\\\x1b[>1;10;0c\x1b[?2027;2$y\x1b[?2031;2$y\x1b[?1004;2$y"
	"\x1b[?1006;2$y\x1b[?2026;2$y\x1b[?0u\x1b[?62;22;52c";

constexpr std::string_view kFootReplies =
	"\x1bP>|foot(1.21.0)\x1b\\\x1b[>1;012100;0c\x1b[?2027;4$y\x1b[?2031;2$y\x1b[?1004;2$y"
	"\x1b[?1006;2$y\x1b[?2026;2$y\x1b[?0u\x1b[?62;4;22;28;52c";

constexpr std::string_view kWeztermReplies =
	"\x1bP>|WezTerm 20240203-110809-5046fc22\x1b\\\x1b[>1;277;0c\x1b[?2027;3$y"
	"\x1b[?2031;0$y\x1b[?1004;2$y\x1b[?1006;2$y\x1b[?2026;2$y\x1b[?0u"
	"\x1b[?65;4;6;18;22;52c";

struct fed {
	input_decoder decoder;
	std::vector<lesh::leshper::event> events;
	unsigned reports = 0;

	explicit fed(bool asked = true) {
		if (asked)
			decoder.expect_replies();
	}
	void feed(std::string_view bytes) {
		decoder.feed(bytes, std::chrono::steady_clock::now(), events);
		reports |= decoder.take_reports();
	}
};

terminal_caps caps_of(std::string_view replies, terminal_host from_environment = terminal_host::unknown) {
	fed f;
	f.feed(replies);
	terminal_caps caps;
	caps.host = from_environment;
	caps.absorb(f.decoder.replies());
	return caps;
}

} // namespace

// ===========================================================================
// The decoder's half: replies are read, never typed
// ===========================================================================

TEST(LeshperDecodeProbe, TmuxsRealAnswersAreReadWholeAndNothingIsTyped) {
	fed f;
	f.feed(kTmuxReplies);
	EXPECT_TRUE(f.events.empty());
	const terminal_replies& r = f.decoder.replies();
	EXPECT_EQ(r.version_text(), "tmux 3.8a");
	EXPECT_TRUE(r.secondary);
	EXPECT_EQ(r.secondary_type, 84u);
	EXPECT_EQ(r.mode(probed_mode::grapheme_clusters), 0u);
	EXPECT_EQ(r.mode(probed_mode::color_scheme_reports), 2u);
	EXPECT_EQ(r.mode(probed_mode::focus_reporting), 2u);
	EXPECT_EQ(r.mode(probed_mode::sgr_mouse), 2u);
	EXPECT_EQ(r.mode(probed_mode::synchronized_output), 2u);
	EXPECT_FALSE(r.kitty_keyboard);
	EXPECT_TRUE(r.primary);
	EXPECT_EQ(r.primary_attributes, (1ull << 1) | (1ull << 2) | (1ull << 4));
	EXPECT_EQ(f.reports, report::probe | report::synchronized_output | report::primary_attributes);
	EXPECT_FALSE(f.decoder.awaiting_replies()) << "DA1 closes the batch";
}

TEST(LeshperDecodeProbe, AnAnswerSplitAtAnyByteIsTheSameAnswer) {
	for (const std::string_view replies : {kTmuxReplies, kGhosttyReplies, kFootReplies}) {
		for (std::size_t at = 1; at < replies.size(); ++at) {
			fed f;
			f.feed(replies.substr(0, at));
			f.feed(replies.substr(at));
			ASSERT_TRUE(f.events.empty()) << "split after " << at << " of " << replies;
			const terminal_replies& r = f.decoder.replies();
			ASSERT_TRUE(r.primary) << "split after " << at;
			ASSERT_FALSE(r.version_text().empty()) << "split after " << at;
		}
	}
}

TEST(LeshperDecodeProbe, EscPIsAltPWhenNothingWasAskedOrOnceDa1IsIn) {
	fed unasked{false};
	unasked.feed("\x1bP>|x\x1b\\");
	EXPECT_FALSE(unasked.events.empty()) << "typed, not read as an answer";
	EXPECT_TRUE(unasked.decoder.replies().version_text().empty());

	fed after;
	after.feed("\x1b[?62c");
	after.feed("\x1bPq");
	ASSERT_FALSE(after.events.empty());
	EXPECT_TRUE(after.decoder.replies().version_text().empty());
}

TEST(LeshperDecodeProbe, ARunawayDcsIsDroppedNotHeldForEver) {
	fed f;
	f.feed("\x1bP>|" + std::string(600, 'x'));
	EXPECT_TRUE(f.events.empty());
	f.feed("a");
	ASSERT_EQ(f.events.size(), 1u) << "the next key is a key again";
}

// DSR 997 (mode 2031): Ghostty's `\x1b[?997;{d}n`, 1 dark and 2 light
// (`src/termio/stream_handler.zig`). Unasked - the terminal sends it on a
// switch - and never typed.
TEST(LeshperDecodeProbe, AColorSchemeReportIsReadAskedOrNot) {
	for (const bool asked : {true, false}) {
		fed f{asked};
		f.feed("\x1b[?997;2n");
		EXPECT_TRUE(f.events.empty()) << asked;
		EXPECT_EQ(f.decoder.replies().color_scheme, 2u) << asked;
		EXPECT_EQ(f.reports, report::color_scheme) << asked;
		f.reports = 0;
		f.feed("\x1b[?997;");
		f.feed("1n");
		EXPECT_TRUE(f.events.empty()) << asked;
		EXPECT_EQ(f.decoder.replies().color_scheme, 1u) << asked;
		EXPECT_EQ(f.reports, report::color_scheme) << asked;
	}
}

TEST(LeshperDecodeProbe, AColorSchemeReportOfNeitherIsNoise) {
	fed f;
	f.feed("\x1b[?997;3n\x1b[?997n\x1b[?996;1n");
	EXPECT_TRUE(f.events.empty());
	EXPECT_EQ(f.decoder.replies().color_scheme, 0u);
	EXPECT_EQ(f.reports, 0u);
}

// FOCUS (mode 1004): xterm's `CSI I` and `CSI O`, exactly. Unasked - the
// terminal sends them on a switch - and never typed, whether 1004 was asked
// for or not.
TEST(LeshperDecodeProbe, AFocusReportIsReadAskedOrNotAndNeverTyped) {
	for (const bool asked : {true, false}) {
		fed f{asked};
		f.feed("\x1b[O");
		EXPECT_TRUE(f.events.empty()) << asked;
		EXPECT_EQ(f.decoder.replies().focus, 2u) << asked;
		EXPECT_EQ(f.reports, report::focus) << asked;
		f.reports = 0;
		f.feed("\x1b[");
		f.feed("I");
		EXPECT_TRUE(f.events.empty()) << asked;
		EXPECT_EQ(f.decoder.replies().focus, 1u) << asked;
		EXPECT_EQ(f.reports, report::focus) << asked;
	}
}

TEST(LeshperDecodeProbe, OnlyTheBareFormsAreFocusAndTheNextKeyIsAKey) {
	fed f{false};
	f.feed("\x1b[1I\x1b[2O");
	EXPECT_TRUE(f.events.empty()) << "consumed, never typed";
	EXPECT_EQ(f.decoder.replies().focus, 0u);
	EXPECT_EQ(f.reports & report::focus, 0u);
	f.feed("\x1b[Ix");
	ASSERT_EQ(f.events.size(), 1u) << "the x";
	EXPECT_EQ(f.decoder.replies().focus, 1u);
}

// ===========================================================================
// OSC 52: the bytes, the cap, the gate
// ===========================================================================

std::string osc52_of(std::string_view text) {
	std::string out(lesh::ui::osc52_size(text.size()), '?');
	lesh::ui::encode_osc52(text, out.data());
	return out;
}

std::string base64_of(std::string_view bytes) {
	std::string out(lesh::ui::base64_size(bytes.size()), '?');
	lesh::ui::encode_base64(bytes, out.data());
	return out;
}

TEST(UiClipboard, Base64IsRfc4648sTestVectors) {
	// RFC 4648 section 10.
	EXPECT_EQ(base64_of(""), "");
	EXPECT_EQ(base64_of("f"), "Zg==");
	EXPECT_EQ(base64_of("fo"), "Zm8=");
	EXPECT_EQ(base64_of("foo"), "Zm9v");
	EXPECT_EQ(base64_of("foob"), "Zm9vYg==");
	EXPECT_EQ(base64_of("fooba"), "Zm9vYmE=");
	EXPECT_EQ(base64_of("foobar"), "Zm9vYmFy");
	// NUL, the high bytes, and both 62 and 63 (`+`, `/`).
	EXPECT_EQ(base64_of(std::string_view{"\x00\xff\xfe\xfb\xef\xbe", 6}), "AP/+++++");
}

TEST(UiClipboard, TheSequenceIsOsc52OnTheClipboardSelectionEndedBySt) {
	EXPECT_EQ(osc52_of("hello"), "\x1b]52;c;aGVsbG8=\x1b\\");
	EXPECT_EQ(osc52_of(""), "\x1b]52;c;\x1b\\");
	EXPECT_EQ(osc52_of("t\xc3\xaftle \xe2\x9c\x93\n"), "\x1b]52;c;dMOvdGxlIOKckwo=\x1b\\");
	EXPECT_EQ(lesh::ui::osc52_size(3), 7u + 4u + 2u);
}

TEST(UiClipboard, TheCapIsAHundredThousandEncodedBytes) {
	EXPECT_EQ(lesh::ui::base64_size(lesh::ui::kClipboardLimit), 100'000u);
	EXPECT_GT(lesh::ui::base64_size(lesh::ui::kClipboardLimit + 1), 100'000u);
}

TEST(UiClipboard, RefusedOnlyByATerminalThatSaidNoAndIsNotKnownToTakeIt) {
	using lesh::ui::clipboard_refused;
	EXPECT_FALSE(clipboard_refused(terminal_caps{})) << "unknown: try";
	EXPECT_FALSE(clipboard_refused(caps_of(kGhosttyReplies))) << "DA1 52";
	EXPECT_FALSE(clipboard_refused(caps_of(kFootReplies)));
	EXPECT_TRUE(clipboard_refused(caps_of(kTmuxReplies))) << "tmux: DA1 without 52";
	EXPECT_TRUE(clipboard_refused(caps_of("\x1b[?62;22c")));
	// kitty, iTerm2 and WezTerm take OSC 52 and leave 52 out of DA1.
	for (const terminal_host host : {terminal_host::kitty, terminal_host::iterm,
	                                 terminal_host::wezterm, terminal_host::rex}) {
		terminal_caps caps = caps_of("\x1b[?62;22c");
		caps.host = host;
		EXPECT_EQ(caps.clipboard, capability::no);
		EXPECT_FALSE(clipboard_refused(caps)) << static_cast<int>(host);
	}
}

// ===========================================================================
// terminal_caps: the host and the features
// ===========================================================================

TEST(UiTerminalCaps, NothingIsKnownBeforeTheAnswerAndNothingWaitsForIt) {
	terminal_caps caps;
	caps.absorb(terminal_replies{});
	EXPECT_FALSE(caps.answered);
	EXPECT_EQ(caps.host, terminal_host::unknown);
	EXPECT_EQ(caps.kitty_keyboard, capability::unknown);
	EXPECT_EQ(caps.synchronized_output, capability::unknown);
	EXPECT_EQ(caps.focus_reporting, capability::unknown);
}

TEST(UiTerminalCaps, TmuxIsAnotherTerminalThatSyncsButHasNoKittyKeys) {
	// Under tmux the terminal lesh talks to IS tmux, whatever the environment
	// inherited from the one outside says.
	const terminal_caps caps = caps_of(kTmuxReplies, terminal_host::kitty);
	EXPECT_TRUE(caps.answered);
	EXPECT_EQ(caps.host, terminal_host::other);
	EXPECT_EQ(caps.version_text(), "tmux 3.8a");
	EXPECT_FALSE(caps.truecolor);
	EXPECT_EQ(caps.kitty_keyboard, capability::no);
	EXPECT_EQ(caps.synchronized_output, capability::yes);
	EXPECT_EQ(caps.grapheme_clusters, capability::no) << "DECRPM 0: not recognised";
	EXPECT_EQ(caps.color_scheme_reports, capability::yes);
	EXPECT_EQ(caps.focus_reporting, capability::yes);
	EXPECT_EQ(caps.sgr_mouse, capability::yes);
	EXPECT_EQ(caps.clipboard, capability::no);
}

TEST(UiTerminalCaps, GhosttyNamesItselfAndTakesEverything) {
	const terminal_caps caps = caps_of(kGhosttyReplies);
	EXPECT_EQ(caps.host, terminal_host::ghostty);
	EXPECT_EQ(caps.version_text(), "ghostty 1.2.0");
	EXPECT_TRUE(caps.truecolor);
	EXPECT_EQ(caps.kitty_keyboard, capability::yes);
	EXPECT_EQ(caps.synchronized_output, capability::yes);
	EXPECT_EQ(caps.grapheme_clusters, capability::yes);
	EXPECT_EQ(caps.clipboard, capability::yes) << "DA1 attribute 52";
}

TEST(UiTerminalCaps, RexStaysRexThoughItAnswersAsGhostty) {
	// libghostty inside: the XTVERSION is Ghostty's, REX_SERVER is Rex's alone.
	const terminal_caps caps = caps_of(kGhosttyReplies, terminal_host::rex);
	EXPECT_EQ(caps.host, terminal_host::rex);
	EXPECT_TRUE(caps.truecolor);
}

TEST(UiTerminalCaps, FootAndWeztermByTheirOwnFormats) {
	const terminal_caps foot = caps_of(kFootReplies);
	EXPECT_EQ(foot.host, terminal_host::other);
	EXPECT_EQ(foot.version_text(), "foot(1.21.0)");
	EXPECT_EQ(foot.grapheme_clusters, capability::no) << "4: permanently reset";
	EXPECT_EQ(foot.clipboard, capability::yes);

	const terminal_caps wez = caps_of(kWeztermReplies);
	EXPECT_EQ(wez.host, terminal_host::wezterm);
	EXPECT_TRUE(wez.truecolor);
	EXPECT_EQ(wez.grapheme_clusters, capability::yes) << "3: permanently set";
	EXPECT_EQ(wez.color_scheme_reports, capability::no);
}

TEST(UiTerminalCaps, DaOneAloneIsATerminalThatSaidNoToEverything) {
	const terminal_caps caps = caps_of("\x1b[?62;22c");
	EXPECT_TRUE(caps.answered);
	EXPECT_EQ(caps.host, terminal_host::other);
	EXPECT_EQ(caps.kitty_keyboard, capability::no);
	EXPECT_EQ(caps.synchronized_output, capability::no);
	EXPECT_EQ(caps.grapheme_clusters, capability::no);
}

TEST(UiTerminalCaps, TheEnvironmentNamesTheHostBeforeAnyAnswer) {
	const auto env = [](std::initializer_list<std::pair<const char*, const char*>> vars) {
		return [vars](const char* name) -> const char* {
			for (const auto& [key, value] : vars)
				if (std::string_view{key} == name)
					return value;
			return nullptr;
		};
	};
	EXPECT_EQ(terminal_caps::from_environment(env({{"REX_SERVER", "unix:///x"}, {"TERM_PROGRAM", "ghostty"}})).host,
	          terminal_host::rex);
	EXPECT_EQ(terminal_caps::from_environment(env({{"TERM_PROGRAM", "ghostty"}})).host, terminal_host::ghostty);
	EXPECT_EQ(terminal_caps::from_environment(env({{"TERM", "xterm-kitty"}})).host, terminal_host::kitty);
	EXPECT_EQ(terminal_caps::from_environment(env({{"TERM_PROGRAM", "iTerm.app"}})).host, terminal_host::iterm);
	EXPECT_EQ(terminal_caps::from_environment(env({{"TERM_PROGRAM", "WezTerm"}})).host, terminal_host::wezterm);
	EXPECT_EQ(terminal_caps::from_environment(env({{"TERM", "xterm-256color"}})).host, terminal_host::other);
	EXPECT_EQ(terminal_caps::from_environment(env({})).host, terminal_host::unknown);
	EXPECT_TRUE(terminal_caps::from_environment(env({{"TERM", "xterm-kitty"}})).truecolor);
	EXPECT_EQ(lesh::terminal_host_from_version("iTerm2 3.5.10"), terminal_host::iterm);
	EXPECT_EQ(lesh::terminal_host_from_version("kitty(0.39.1)"), terminal_host::kitty);
	EXPECT_EQ(lesh::terminal_host_from_version("kittyish 1"), terminal_host::other);
}

// ===========================================================================
// The mode stack: push, pop and restore, byte for byte
// ===========================================================================

TEST(UiTerminalModes, NothingWantedWritesNothing) {
	mode_stack modes;
	EXPECT_EQ(modes.enter().view(), "");
	EXPECT_TRUE(modes.engaged());
	EXPECT_EQ(modes.leave().view(), "");
	EXPECT_FALSE(modes.engaged());
}

TEST(UiTerminalModes, EnterIsEntryOrderAndLeaveIsTheRestoreOrder) {
	mode_stack modes;
	for (const terminal_mode m : {terminal_mode::bracketed_paste, terminal_mode::kitty_keyboard,
	                              terminal_mode::focus_reporting, terminal_mode::mouse,
	                              terminal_mode::grapheme_clusters, terminal_mode::application_cursor,
	                              terminal_mode::application_keypad, terminal_mode::alternate_screen})
		EXPECT_EQ(modes.set(m, true).view(), "") << "wanting writes nothing";
	EXPECT_EQ(modes.enter().view(),
	          "\x1b[>5u\x1b[?1h\x1b=\x1b[?1004h\x1b[?1000h\x1b[?1006h\x1b[?2027h\x1b[?1049h\x1b[?2004h");
	modes.set_synchronized(true);
	modes.cursor_shape_written(6);
	EXPECT_EQ(modes.restore().view(),
	          "\x1b[0 q\x1b[<u\x1b[?1049l\x1b[?2027l\x1b[?1006l\x1b[?1000l\x1b[?1004l\x1b>\x1b[?1l"
	          "\x1b[?2026l\x1b[?2004l");
	EXPECT_EQ(modes.leave().view(),
	          "\x1b[0 q\x1b[<u\x1b[?1049l\x1b[?2027l\x1b[?1006l\x1b[?1000l\x1b[?1004l\x1b>\x1b[?1l"
	          "\x1b[?2026l\x1b[?2004l")
		<< "leave writes what restore said";
	EXPECT_EQ(modes.restore().view(), "") << "nothing on, nothing to restore";
	EXPECT_EQ(modes.cursor_shape(), 0u);
	EXPECT_TRUE(modes.wanted(terminal_mode::kitty_keyboard)) << "wanted for the next prompt";
}

// MODE 2027 (#410): DECRPM's answer decides whether the editor sets the mode
// and which width model it measures with. Only 2 is set (1 and 3 are on
// already, and a reset of them would switch a command to legacy widths); only
// 4 takes per-codepoint widths.
TEST(UiTerminalProbe, Mode2027AnswersDecideTheModeAndTheWidthModel) {
	using lesh::ui::grapheme_mode_for;
	EXPECT_TRUE(grapheme_mode_for(2).set);
	EXPECT_TRUE(grapheme_mode_for(2).clusters);
	for (const std::uint8_t on : {1, 3}) {
		EXPECT_FALSE(grapheme_mode_for(on).set) << int{on};
		EXPECT_TRUE(grapheme_mode_for(on).clusters) << int{on};
	}
	EXPECT_FALSE(grapheme_mode_for(4).set);
	EXPECT_FALSE(grapheme_mode_for(4).clusters);
	for (const std::uint8_t unknown : {std::uint8_t{0}, lesh::leshper::no_mode_reply}) {
		EXPECT_FALSE(grapheme_mode_for(unknown).set) << int{unknown};
		EXPECT_TRUE(grapheme_mode_for(unknown).clusters) << int{unknown};
	}
}

TEST(UiTerminalProbe, Mode2027FromRealAnswers) {
	const auto mode_of = [](std::string_view replies) {
		fed f;
		f.feed(replies);
		return lesh::ui::grapheme_mode_for(f.decoder.replies().mode(probed_mode::grapheme_clusters));
	};
	EXPECT_TRUE(mode_of(kGhosttyReplies).set) << "2: settable, so set";
	EXPECT_FALSE(mode_of(kFootReplies).clusters) << "4: never clusters";
	EXPECT_FALSE(mode_of(kWeztermReplies).set) << "3: on for good";
	EXPECT_TRUE(mode_of(kWeztermReplies).clusters);
	EXPECT_FALSE(mode_of(kTmuxReplies).set) << "0: not known";
	EXPECT_TRUE(mode_of(kTmuxReplies).clusters);
}

// The answer lands with the prompt up: 2027 goes on at once, and from then on
// it is reset before every command, behind kitty's pop and before paste's end,
// and back on at every prompt.
TEST(UiTerminalModes, GraphemeClustersSetWithThePromptUpRideEveryRestore) {
	mode_stack modes;
	(void)modes.set(terminal_mode::kitty_keyboard, true);
	(void)modes.set(terminal_mode::bracketed_paste, true);
	EXPECT_EQ(modes.enter().view(), "\x1b[>5u\x1b[?2004h");
	EXPECT_EQ(modes.set(terminal_mode::grapheme_clusters, true).view(), "\x1b[?2027h");
	EXPECT_EQ(modes.set(terminal_mode::grapheme_clusters, true).view(), "")
		<< "a second answer writes nothing";
	EXPECT_EQ(modes.restore().view(), "\x1b[<u\x1b[?2027l\x1b[?2004l");
	EXPECT_EQ(modes.leave().view(), "\x1b[<u\x1b[?2027l\x1b[?2004l");
	EXPECT_EQ(modes.enter().view(), "\x1b[>5u\x1b[?2027h\x1b[?2004h");
}

// Mode 2031 (#410) sits after 2027 on the way in and before it on the way
// out, and costs nothing until wanted.
TEST(UiTerminalModes, ColorSchemeReportsAreAModeLikeTheOthers) {
	mode_stack modes;
	(void)modes.set(terminal_mode::bracketed_paste, true);
	(void)modes.set(terminal_mode::grapheme_clusters, true);
	EXPECT_EQ(modes.enter().view(), "\x1b[?2027h\x1b[?2004h");
	EXPECT_EQ(modes.set(terminal_mode::color_scheme_reports, true).view(), "\x1b[?2031h")
		<< "wanted with the prompt up: on at once";
	EXPECT_EQ(modes.leave().view(), "\x1b[?2031l\x1b[?2027l\x1b[?2004l");
	EXPECT_EQ(modes.enter().view(), "\x1b[?2027h\x1b[?2031h\x1b[?2004h");
	EXPECT_EQ(modes.set(terminal_mode::color_scheme_reports, false).view(), "\x1b[?2031l");
	EXPECT_EQ(modes.restore().view(), "\x1b[?2027l\x1b[?2004l");
}

// Mode 1004 (#410) enters after the keypad and before 2027, leaves in the
// reverse order, and costs nothing until wanted.
TEST(UiTerminalModes, FocusReportingIsAModeInItsPlace) {
	mode_stack modes;
	(void)modes.set(terminal_mode::bracketed_paste, true);
	(void)modes.set(terminal_mode::grapheme_clusters, true);
	(void)modes.set(terminal_mode::application_keypad, true);
	EXPECT_EQ(modes.enter().view(), "\x1b=\x1b[?2027h\x1b[?2004h");
	EXPECT_EQ(modes.set(terminal_mode::focus_reporting, true).view(), "\x1b[?1004h")
		<< "wanted with the prompt up: on at once";
	EXPECT_EQ(modes.set(terminal_mode::focus_reporting, true).view(), "") << "once";
	EXPECT_EQ(modes.leave().view(), "\x1b[?2027l\x1b[?1004l\x1b>\x1b[?2004l");
	EXPECT_EQ(modes.enter().view(), "\x1b=\x1b[?1004h\x1b[?2027h\x1b[?2004h");
	EXPECT_EQ(modes.set(terminal_mode::focus_reporting, false).view(), "\x1b[?1004l");
	EXPECT_EQ(modes.restore().view(), "\x1b[?2027l\x1b>\x1b[?2004l");
}

TEST(UiTerminalModes, ThePromptGetsItsModesBackAndTheKittyPushIsNeverDoubled) {
	mode_stack modes;
	(void)modes.set(terminal_mode::bracketed_paste, true);
	EXPECT_EQ(modes.enter().view(), "\x1b[?2004h");
	// The kitty answer lands with the prompt up: pushed at once.
	EXPECT_EQ(modes.set(terminal_mode::kitty_keyboard, true).view(), "\x1b[>5u");
	// A read entry again, with no command between: paste re-asserted, no push.
	EXPECT_EQ(modes.enter().view(), "\x1b[?2004h");
	EXPECT_EQ(modes.leave().view(), "\x1b[<u\x1b[?2004l");
	// The command ran; the next prompt gets both back.
	EXPECT_EQ(modes.enter().view(), "\x1b[>5u\x1b[?2004h");
	// Turned off while engaged: the reset at once, and no restore owed for it.
	EXPECT_EQ(modes.set(terminal_mode::kitty_keyboard, false).view(), "\x1b[<u");
	EXPECT_EQ(modes.restore().view(), "\x1b[?2004l");
}

TEST(UiTerminalModes, SynchronizedOutputEndsBeforePasteOffOnlyWhenTaken) {
	mode_stack modes;
	(void)modes.set(terminal_mode::bracketed_paste, true);
	(void)modes.enter();
	EXPECT_EQ(modes.restore().view(), "\x1b[?2004l");
	modes.set_synchronized(true);
	EXPECT_EQ(modes.restore().view(), "\x1b[?2026l\x1b[?2004l");
}

// ===========================================================================
// ui::terminal over a pty: the bytes on the wire
// ===========================================================================

namespace {

struct pty {
	int master = -1;
	int slave = -1;
	// `enter_raw` ignores both, as a shell with a terminal does.
	lesh::testing::saved_disposition _ttin{SIGTTIN};
	lesh::testing::saved_disposition _ttou{SIGTTOU};
	pty() {
		if (::openpty(&master, &slave, nullptr, nullptr, nullptr) != 0) {
			master = slave = -1;
			return;
		}
		::fcntl(master, F_SETFL, O_NONBLOCK);
		::fcntl(master, F_SETFD, FD_CLOEXEC); // no child keeps the pty open (#443)
	}
	~pty() {
		(void)drain();
		if (slave >= 0)
			::close(slave);
		if (master >= 0)
			::close(master);
	}
	std::string drain() const {
		std::string all;
		char chunk[512];
		for (;;) {
			const ssize_t n = ::read(master, chunk, sizeof chunk);
			if (n <= 0)
				break;
			all.append(chunk, static_cast<std::size_t>(n));
		}
		return all;
	}
};

} // namespace

TEST(UiTerminalModes, ATerminalWritesTheStacksBytesAndNothingElse) {
	pty p;
	ASSERT_GE(p.master, 0);
	lesh::ui::disarm_exit_restore();
	{
		lesh::ui::terminal tty{p.slave};
		ASSERT_TRUE(tty.enter_raw());
		EXPECT_EQ(p.drain(), "\x1b[?2004h");
		tty.keyboard_flags_reported();
		EXPECT_EQ(p.drain(), "\x1b[>5u") << "pushed while the prompt is up";
		tty.assume_synchronized_output(true);
		tty.cursor_shape_written(6);
		ASSERT_TRUE(tty.leave_raw());
		EXPECT_EQ(p.drain(), "\x1b[0 q\x1b[<u\x1b[?2026l\x1b[?2004l") << "one write, the restore order";
		ASSERT_TRUE(tty.enter_raw());
		EXPECT_EQ(p.drain(), "\x1b[>5u\x1b[?2004h");
		ASSERT_TRUE(tty.set_mode(terminal_mode::focus_reporting, true));
		EXPECT_EQ(p.drain(), "\x1b[?1004h");
		ASSERT_TRUE(tty.leave_raw());
		EXPECT_EQ(p.drain(), "\x1b[<u\x1b[?1004l\x1b[?2026l\x1b[?2004l");
	}
	lesh::ui::disarm_exit_restore();
}

TEST(UiTerminalModes, TheProbeIsOneWriteAheadOfTheModes) {
	pty p;
	ASSERT_GE(p.master, 0);
	lesh::ui::disarm_exit_restore();
	{
		lesh::ui::terminal tty{p.slave};
		ASSERT_TRUE(tty.request_keyboard_query());
		ASSERT_TRUE(tty.enter_raw());
		EXPECT_EQ(p.drain(),
		          "\x1b]10;?\a\x1b]11;?\a\x1b[>0q\x1b[>c\x1b[?2027$p\x1b[?2031$p\x1b[?1004$p\x1b[?1006$p"
		          "\x1b[?2026$p\x1b[?u\x1b[c\x1b[?2004h");
		EXPECT_EQ(tty.query_writes(), 1u);
		ASSERT_TRUE(tty.leave_raw());
		ASSERT_TRUE(tty.enter_raw());
		EXPECT_EQ(p.drain(), "\x1b[?2004l\x1b[?2004h") << "asked once a session";
	}
	lesh::ui::disarm_exit_restore();
}

// THE CRASH PATH. A child takes the pty as its controlling terminal, enters the
// editor's modes and aborts - `LESH_ASSERT`'s way out - with the fatal-signal
// restore installed. The terminal must get exactly the stack's restore. A
// grandchild forked while the modes are on and exiting through the same path
// must write nothing: the modes are its parent's.
TEST(UiTerminalModes, AnAbortWritesTheRestoreAndAForkedChildDoesNot) {
	pty p;
	ASSERT_GE(p.master, 0);
	const pid_t child = ::fork();
	ASSERT_GE(child, 0);
	if (child == 0) {
		::setsid();
		if (::ioctl(p.slave, TIOCSCTTY, 0) != 0)
			::_exit(3);
		struct sigaction dfl{};
		dfl.sa_handler = SIG_DFL;
		sigemptyset(&dfl.sa_mask);
		::sigaction(SIGABRT, &dfl, nullptr);
		lesh::ui::terminal tty{p.slave};
		if (!tty.enter_raw())
			::_exit(4);
		tty.keyboard_flags_reported();
		tty.assume_synchronized_output(true);
		tty.cursor_shape_written(2);
		const pid_t grandchild = ::fork();
		if (grandchild == 0) {
			lesh::ui::restore_terminal_for_exit();
			::_exit(0);
		}
		int ignored = 0;
		::waitpid(grandchild, &ignored, 0);
		(void)lesh::ui::install_fatal_restore_handlers();
		std::abort();
	}
	// DRAINED WHILE WAITED FOR: the child's exit closes its controlling
	// terminal, and that close waits for queued output to be read.
	int status = 0;
	std::string wire;
	pid_t reaped = 0;
	for (int i = 0; i < 1000 && reaped == 0; ++i) {
		wire += p.drain();
		reaped = ::waitpid(child, &status, WNOHANG);
		if (reaped == 0)
			::usleep(5000);
	}
	if (reaped == 0)
		::kill(child, SIGKILL);
	ASSERT_EQ(reaped, child);
	ASSERT_TRUE(WIFSIGNALED(status)) << "exit status " << WEXITSTATUS(status);
	EXPECT_EQ(WTERMSIG(status), SIGABRT);
	wire += p.drain();
	EXPECT_EQ(wire, "\x1b[?2004h\x1b[>5u\x1b[0 q\x1b[<u\x1b[?2026l\x1b[?2004l");
}
