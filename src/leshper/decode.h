#pragma once

#include "leshper/event.h"
#include "leshper/terminal_replies.h"
#include "leshper/theme_spec.h"
#include "leshtl/small_string.h"
#include "leshtl/function_ref.h"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string_view>
#include <utility>

namespace lesh::leshper {

// When the caller says it is. See input_decoder below: the decoder never asks.
//
// steady_clock rather than system_clock because the only arithmetic done on it
// is "has the escape timeout elapsed", and a wall clock stepping backwards over
// an NTP correction would answer that wrongly.
using input_instant = std::chrono::steady_clock::time_point;

// How long an ambiguous ESC prefix waits for the rest of its sequence (F-5).
//
// 25 ms, the value vim's `ttimeoutlen` and neovim's default settled on: long
// enough that a terminal's own escape sequence arrives whole even across a slow
// pty, short enough that pressing Escape does not feel stuck. Configurable
// because F-5 says configurable - a serial line or a laggy ssh session wants
// more - and the constructor takes it.
inline constexpr std::chrono::milliseconds default_escape_timeout{25};

// How much longer a TERMINAL REPORT split across reads waits for its end
// (#396). A held `ESC [` followed by a private marker (`<` `=` `>` `?`) is no
// key: no keyboard encoding puts one there, so it is an answer the terminal is
// still sending - `CSI ? 24 ; 1 R` cut after `CSI ? 2` by a slow link or a
// busy machine. Resolving it as Escape at 25 ms would type the rest of the
// answer into the line. It gets this long instead, and after it the ordinary
// rule, so a sequence that never ends still loses no keystroke.
inline constexpr std::chrono::milliseconds report_timeout{1000};

// How long after the first input that follows the probe (#410) an `ESC ]` or
// an `ESC P >` is still read as the terminal's answer rather than as Alt-] or
// Alt-P. DA1 ends the wait at once; this bounds it for a terminal that never
// sends DA1 at all.
inline constexpr std::chrono::milliseconds reply_timeout{2000};

// What the terminal said back to the host's query (#278), as bits of
// `input_decoder::take_reports`.
//
//   keyboard_flags      `CSI ? <flags> u`: the kitty keyboard protocol's answer
//                       to `CSI ? u`. Its presence is the support; the flags it
//                       names are whatever was pushed, and are not read.
//   primary_attributes  `CSI ? ... c`: the DA1 answer, which every terminal
//                       gives. Sent after the kitty query, so it arriving with
//                       no `keyboard_flags` before it is the terminal saying no.
namespace terminal_report {
inline constexpr unsigned keyboard_flags = 1u << 0;
inline constexpr unsigned primary_attributes = 1u << 1;
// `CSI ? row ; column R`, DECXCPR's answer to `CSI ? 6 n` (#381, B15), or the
// plain `CSI row ; column R` some terminals send instead, accepted only while
// a query is outstanding. `input_decoder::take_position` has the row.
inline constexpr unsigned cursor_position = 1u << 2;
// `OSC 10 ; rgb:... ST`, `OSC 11 ; ...` and `OSC 4 ; n ; ...` (#381 follow-up):
// the terminal's foreground, background and palette, asked for once beside
// the keyboard query and read only while that query is outstanding.
// `input_decoder::colors` has what arrived.
inline constexpr unsigned colors = 1u << 3;
// `CSI ? 2026 ; Ps $ y`, DECRPM's answer to the DECRQM `CSI ? 2026 $ p` for
// synchronized output (#411). `input_decoder::synchronized_output` says what
// it answered: Ps 1 or 2 is a terminal that takes the bracket, 0 or 4 (or
// anything else) one that does not.
inline constexpr unsigned synchronized_output = 1u << 4;
// The rest of the probe (#410): DECRPM for any probed mode, DA2, XTVERSION's
// `DCS > | text ST`. `input_decoder::replies` has them.
inline constexpr unsigned probe = 1u << 5;
// `CSI ? 997 ; 1|2 n`, DSR 997 (#410): the terminal's colour scheme is now
// dark (1) or light (2), sent unasked while mode 2031 is set.
// `terminal_replies::color_scheme` has it.
inline constexpr unsigned color_scheme = 1u << 6;
// `CSI I` / `CSI O` (#410): the terminal window gained or lost focus, sent
// unasked while mode 1004 is set. Consumed whenever it comes, never typed.
// `terminal_replies::focus` has it.
inline constexpr unsigned focus = 1u << 7;
} // namespace terminal_report

// Shared with #259's key codes (`key_codes.cpp`), which fold a Ctrl chord the
// way the decoder does, so a bound code and a decoded key are the same bytes.
// The legacy control spelling of a Ctrl chord: what xterm sends for it with
// modifyOtherKeys off, which is what every binding in the default tables was
// written against. Ctrl-A is U+0001; Ctrl-Space and Ctrl-2 are NUL; Ctrl-3..7
// are ESC..U+001F and Ctrl-8 is DEL, the VT220's digit row.
[[nodiscard]] constexpr std::optional<char32_t> control_spelling(char32_t key) noexcept {
	if (key >= U'a' && key <= U'z')
		return key - 0x60;
	switch (key) {
	case U' ':
	case U'@':
	case U'2':
		return char32_t{0x00};
	case U'[':
	case U'\\':
	case U']':
	case U'^':
	case U'_':
		return key & 0x1F;
	case U'3':
	case U'4':
	case U'5':
	case U'6':
	case U'7':
		return 0x1B + (key - U'3');
	case U'/':
		return char32_t{0x1F};
	case U'8':
	case U'?':
		return char32_t{0x7F};
	default:
		return std::nullopt;
	}
}

// The control codes a KEY also sends on its own: Tab, Enter, Escape, Backspace.
// A Ctrl chord that lands on one of them keeps its `ctrl`, so Ctrl-I is not Tab
// and Ctrl-M is not Enter - the distinction the protocol exists for - and the
// keymap's `legacy_spelling` folds it back to the key when nothing is bound to
// the chord.
[[nodiscard]] constexpr bool is_key_control(char32_t code) noexcept {
	return code == 0x09 || code == 0x0D || code == 0x1B || code == 0x7F;
}

// Bytes in, events out (F-5, F-6).
//
// The whole of input decoding, and deliberately the whole of it in one class:
// UTF-8 assembly, escape-sequence recognition and bracketed paste all consume
// from the same held prefix, because they are not separable. `ESC [ 2 0 0 ~`
// arriving split across two read()s is simultaneously an incomplete escape
// sequence and the start of a paste, and a pipeline of two objects would have
// to hand the ambiguity back and forth.
//
// THREE PROPERTIES, in the order they constrain the design.
//
// 1. No syscalls, and no terminal. #98 gives the event loop ownership of the
//    tty; this class has never heard of a file descriptor. It is handed the
//    bytes somebody else read. That is what lets the N-3 replay harness drive
//    it from a recorded byte log with no pty in the process.
//
// 2. No clock. Time is an ARGUMENT - `now` on the way in, a deadline on the way
//    out - never a call to a clock inside. A decoder that read the clock would
//    make replay a race: the same bytes would resolve an ESC prefix differently
//    depending on how fast the test machine ran. So the loop supplies the
//    instant, the decoder answers when to wake it, and a replay supplies the
//    instants the recording captured.
//
// 3. Pure in the sense that matters: the same bytes and the same instants yield
//    the same events, every time. There is exactly one piece of hidden state -
//    the prefix held back between feeds - and reset() clears it.
//
// USING IT, from the loop's side:
//
//	std::vector<event> events;
//	decoder.feed(just_read, now, events);
//	// ... poll(2) with a timeout derived from decoder.deadline() ...
//	decoder.expire(now_after_the_wait, events);
//
// deadline() answers nullopt when nothing is being held back, which is the
// ordinary case and means the loop may block indefinitely.
//
// WHAT IT KNOWS about terminals is the #97 floor, plus one thing above it: the
// ANSI CSI/SS3 repertoire, hardcoded, assumed present, and since #278 the kitty
// keyboard protocol's `CSI ... u` keys. Never terminfo - linking ncurses
// violates ADR-0005. An unrecognised sequence is consumed and dropped rather
// than guessed at, so a terminal that speaks more than the floor cannot inject
// garbage into the buffer.
//
// THE KITTY KEYS (#278) decode into the SAME codes a legacy terminal's bytes
// do: `CSI 97;5u` is Ctrl-A, and Ctrl-A is U+0001 as it always was; `CSI 27u`
// is U+001B; Alt-a is `a` with `alt`. A modifier survives into the event only
// where the legacy spelling had no room for it - Ctrl-Shift-G is U+0007 with
// `shift`, Ctrl-I is U+0009 with `ctrl` so it is not Tab - and the keymap's
// `legacy_spelling` folds those back when nothing is bound to them, which is
// what keeps every existing binding working byte for byte.
//
// TERMINAL REPORTS (#278). The host asks one question at the first prompt -
// `CSI ? u` followed by a DA1 `CSI c` as the sentinel - and the answers come
// back down the input stream like keys. They are consumed here like any other
// private-mode report, and the two the host asked for are also NOTED, for the
// loop to collect with `take_reports`. No event: a report is not input, and
// nothing downstream of the decoder should have to know it exists.
//
// ALLOCATION (ADR-0007): two std::strings, both members, both freed by the
// destructor. The paste buffer is moved out into the event rather than copied,
// so a 100 KiB paste is not retained after it is delivered.
// Where a decoded event goes (#350 stage 6b): a borrowed callable, so the
// decoder fills whatever list its caller keeps without naming its type.
using event_sink = tl::function_ref<void(event&&)>;

class input_decoder {
public:
	explicit input_decoder(
	    std::chrono::milliseconds escape_timeout = default_escape_timeout) noexcept
	    : _escape_timeout(escape_timeout) {}

	// Decodes `bytes`, appending whatever they completed to `out`. Bytes that do
	// not yet complete anything are held for the next call - which is F-5's
	// incremental requirement, and applies equally to a codepoint split across
	// two reads and to an escape sequence split across two reads.
	//
	// `now` is when these bytes arrived, and is used for one thing: anchoring the
	// deadline of an ESC prefix that is left held.
	void feed_to(std::string_view bytes, input_instant now, event_sink out);

	// The same, appending to any list with `push_back(event&&)`: the loop's, or
	// a test's.
	template <typename Out>
	void feed(std::string_view bytes, input_instant now, Out& out) {
		feed_to(bytes, now, [&out](event&& one) { out.push_back(std::move(one)); });
	}

	// Nothing more arrived by `now`. If an ESC prefix has been waiting past its
	// deadline, this is where it resolves: the ESC was the Escape key, and what
	// followed it is ordinary input (F-5).
	//
	// Takes `now` and checks rather than trusting the caller, so an early wake -
	// poll(2) returning on a signal, a replay stepping time coarsely - does not
	// resolve a sequence that was still legitimately in flight.
	void expire_to(input_instant now, event_sink out);

	template <typename Out>
	void expire(input_instant now, Out& out) {
		expire_to(now, [&out](event&& one) { out.push_back(std::move(one)); });
	}

	// When expire() must be called if no more bytes arrive; nullopt when nothing
	// is waiting on time.
	//
	// A partial UTF-8 sequence deliberately does NOT arm this. F-5 scopes the
	// timeout to ambiguous key-sequence prefixes, and a lead byte is not
	// ambiguous - it is a promise of a fixed number of continuation bytes that a
	// terminal always keeps. Neither does an in-flight paste: F-6's payload can
	// take many reads to arrive, and timing one out would split it in two.
	[[nodiscard]] std::optional<input_instant> deadline() const noexcept { return _deadline; }

	// True while any input is held back undelivered.
	[[nodiscard]] bool holding() const noexcept { return !_held.empty() || _pasting; }

	// True between a paste's opening marker and its closing one (#264).
	[[nodiscard]] bool pasting() const noexcept { return _pasting; }
	// The most bytes a paste's next read may take without passing its end mark,
	// `ESC [ 201 ~` (#500): what is held of a paste is the mark's beginning.
	static constexpr std::size_t most_paste_bytes = 6;
	[[nodiscard]] std::size_t paste_bytes_wanted() const noexcept {
		return most_paste_bytes - _held.size();
	}

	// The reports seen since the last call, as `terminal_report` bits, and
	// cleared by it. Zero is the ordinary answer and costs one load.
	[[nodiscard]] unsigned take_reports() noexcept { return std::exchange(_reports, 0u); }

	// THE CURSOR POSITION REPORT (#381, ADR-0023 B15). The loop calls
	// `expect_position` when it sends `CSI ? 6 n`; the answer's row (1-based)
	// is then `take_position`'s, once. A plain `CSI row ; column R` - what a
	// terminal that drops the `?` sends - is read as the answer only while one
	// is expected and only with a row above 1: `CSI 1 ; m R` is also a modified
	// F3, and a key is never swallowed for a position. Row 1 is where the
	// popup goes below anyway, so reading it as F3 loses nothing.
	void expect_position() noexcept { _awaiting_position = true; }
	[[nodiscard]] bool awaiting_position() const noexcept { return _awaiting_position; }
	[[nodiscard]] unsigned take_position() noexcept { return std::exchange(_position_row, 0u); }

	// THE TERMINAL'S COLOURS (#381 follow-up). `expect_replies` when the OSC
	// queries go out; an `ESC ]` is then a reply rather than Alt-], until the
	// DA1 answer that follows them. `colors` is everything answered so far.
	//
	// THE WHOLE PROBE (#410) shares the window: while it is open an `ESC P >`
	// is XTVERSION's answer rather than Alt-P. It closes at DA1, or
	// `reply_timeout` after the first input that follows the asking.
	void expect_replies() noexcept {
		_awaiting_replies = true;
		_replies_until.reset();
	}
	[[nodiscard]] bool awaiting_replies() const noexcept { return _awaiting_replies; }
	[[nodiscard]] const terminal_colors& colors() const noexcept { return _colors; }
	// Everything else the probe was answered (#410).
	[[nodiscard]] const terminal_replies& replies() const noexcept { return _replies; }
	// The last DECRPM for mode 2026 (#411): true when it said set or reset.
	[[nodiscard]] bool synchronized_output() const noexcept {
		const std::uint8_t value = _replies.mode(probed_mode::synchronized_output);
		return value == 1 || value == 2;
	}

	// OPTION-LEFT AS `ESC b`, AND OPTION-RIGHT AS `ESC f` (#539): Terminal.app, iTerm2
	// and Ghostty can send these, the bytes of Alt-b and Alt-f. With one set, the two
	// bytes are the arrow. Alt-b as the kitty protocol spells it stays Alt-b.
	void read_as_arrows(bool escape_b, bool escape_f) noexcept {
		_escape_b_is_left = escape_b;
		_escape_f_is_right = escape_f;
	}

	// Drops everything held. For the loop's use when the terminal is handed to a
	// child and taken back (#98), where the bytes in flight belonged to the child.
	void reset() noexcept;

private:
	void drain(event_sink out);
	void arm(input_instant now) noexcept;

	// Each answers how many bytes of `rest` it consumed, and zero for "I need
	// more" - which is the one signal the whole incremental design rests on.
	size_t consume_one(std::string_view rest, event_sink out);
	size_t consume_escape(std::string_view rest, event_sink out);
	size_t consume_csi(std::string_view rest, event_sink out);
	size_t consume_ss3(std::string_view rest, event_sink out);
	size_t consume_paste(std::string_view rest, event_sink out);
	size_t consume_osc(std::string_view rest);
	size_t consume_dcs(std::string_view rest);
	void note_report(std::string_view rest, unsigned char intermediate, unsigned char final_byte,
	                 unsigned first, unsigned second) noexcept;

	std::chrono::milliseconds _escape_timeout;
	std::optional<input_instant> _deadline;
	// The held prefix is a report in flight and already had its longer wait
	// (`report_timeout`): the next expiry resolves it the ordinary way.
	bool _report_waited = false;

	// The prefix that did not complete an event. Short by construction: at most
	// one partial UTF-8 scalar or one partial escape sequence.
	tl::small_string _held;

	// The paste being accumulated (F-6). Grows to the size of the paste and is
	// moved out when the closing marker arrives.
	tl::small_string _paste;
	bool _pasting = false;

	// `terminal_report` bits not yet collected. Not cleared by `reset`: a report
	// is a fact about the terminal, not input that belonged to a child.
	unsigned _reports = 0;
	bool _awaiting_position = false;
	unsigned _position_row = 0;   // 1-based; 0 is none
	bool _awaiting_replies = false;
	bool _escape_b_is_left = false;
	bool _escape_f_is_right = false;
	std::optional<input_instant> _replies_until;
	terminal_colors _colors{};
	terminal_replies _replies{};
};

// Replaces malformed UTF-8 with U+FFFD, taking ownership (N-4).
//
// Exposed because the paste path and the typed path must degrade IDENTICALLY -
// a byte that becomes U+FFFD when typed cannot survive into the buffer intact
// because it arrived in a paste - and because it is the one piece of this file
// worth testing on its own.
//
// The substitution is per MAXIMAL SUBPART (Unicode 5.2's recommended practice):
// a truncated three-byte sequence followed by an ASCII letter yields one U+FFFD
// and then the letter, not three replacement characters and then the letter.
//
// Substitution rather than pass-through, and the tension is real: text.h says
// the buffer carries malformed input as bytes without validating. It still
// does - the buffer validates nothing, and this is not the buffer. The decoder
// is the boundary where bytes become text, and it is the last place that can
// keep the invariant everything downstream assumes. #88's grapheme segmenter
// and #108's width tables are written against well-formed UTF-8; feeding them a
// stray 0x80 does not degrade gracefully, it puts the cursor in the wrong
// column and leaves it there. Two bytes on screen instead of one is a
// degradation the user can see and undo, which is what N-4 asks for.
[[nodiscard]] tl::small_string well_formed(tl::small_string text);

} // namespace lesh::leshper
