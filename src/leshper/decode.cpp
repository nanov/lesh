#include "leshper/decode.h"

#include "substrate/numeric.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <algorithm>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <optional>
#include <string_view>
#include <utility>

namespace lesh::leshper {
namespace {

constexpr char escape_byte = '\x1B';
constexpr char32_t escape_codepoint = 0x1B;
constexpr char32_t replacement_character = 0xFFFD;
constexpr std::string_view replacement_bytes = "\xEF\xBF\xBD";

// The bracketed paste markers (F-6, #97's floor). The opening one is recognised
// through the ordinary CSI parser - it IS a CSI sequence - but the closing one
// has to be found by byte search, because everything between the two is opaque
// payload rather than input to decode.
constexpr std::string_view paste_end_marker = "\x1B[201~";
constexpr unsigned paste_start_parameter = 200;
constexpr unsigned paste_end_parameter = 201;

constexpr unsigned char byte_at(std::string_view text, size_t index) noexcept {
	return static_cast<unsigned char>(text[index]);
}

constexpr bool is_continuation(unsigned char value) noexcept {
	return (value & 0xC0) == 0x80;
}

// ---------------------------------------------------------------------------
// UTF-8 (F-5's incremental half, N-4's malformed half).
// ---------------------------------------------------------------------------

// What one scan of the front of the input found.
//
// `incomplete` and `malformed` are different answers and the difference is the
// whole ticket: incomplete means "these bytes could still become a character,
// wait for the rest", malformed means "these bytes never can, they are already
// wrong". Confusing the two is how a decoder either stalls on a bad byte or
// mangles a codepoint that arrived split across two read()s.
struct scalar_scan {
	char32_t codepoint = 0;
	size_t length = 0; // the bytes accounted for; meaningless when incomplete
	bool incomplete = false;
	bool malformed = false;
};

// How many bytes the lead byte promises, or zero for a byte that cannot lead.
//
// 0xC0 and 0xC1 are excluded from the two-byte range because the only things
// they can encode are overlong forms of ASCII, and 0xF5..0xFF because they
// encode past U+10FFFF. Rejecting them at the lead byte means the caller never
// has to decode-then-validate.
constexpr size_t sequence_length(unsigned char lead) noexcept {
	if (lead < 0x80)
		return 1;
	if (lead < 0xC2)
		return 0;
	if (lead < 0xE0)
		return 2;
	if (lead < 0xF0)
		return 3;
	if (lead < 0xF5)
		return 4;
	return 0;
}

// The Unicode table's legal range for the SECOND byte, which is where the
// remaining ill-formed sequences die: 0xE0 0x80 is an overlong form, 0xED 0xA0
// is a surrogate, 0xF4 0x90 is past U+10FFFF. Three comparisons instead of a
// decode followed by three range checks on the result.
constexpr std::pair<unsigned char, unsigned char> second_byte_range(unsigned char lead) noexcept {
	if (lead == 0xE0)
		return {0xA0, 0xBF};
	if (lead == 0xED)
		return {0x80, 0x9F};
	if (lead == 0xF0)
		return {0x90, 0xBF};
	if (lead == 0xF4)
		return {0x80, 0x8F};
	return {0x80, 0xBF};
}

// Reads one scalar value off the front, and on failure reports the MAXIMAL
// SUBPART - the longest prefix that was still a plausible beginning (Unicode
// 5.2's recommended practice). That is what makes `\xE4\xB8` followed by `a`
// come out as one U+FFFD and then `a`, rather than as two replacement
// characters, or as one that swallowed the letter.
scalar_scan scan_scalar(std::string_view rest) noexcept {
	const unsigned char lead = byte_at(rest, 0);
	const size_t want = sequence_length(lead);
	if (want == 0)
		return {.length = 1, .malformed = true};
	if (want == 1)
		return {.codepoint = lead, .length = 1};

	if (rest.size() < 2)
		return {.incomplete = true};
	const unsigned char second = byte_at(rest, 1);
	const auto [low, high] = second_byte_range(lead);
	if (second < low || second > high)
		return {.length = 1, .malformed = true};
	if (want == 2)
		return {.codepoint = static_cast<char32_t>(((lead & 0x1F) << 6) | (second & 0x3F)),
		        .length = 2};

	if (rest.size() < 3)
		return {.incomplete = true};
	const unsigned char third = byte_at(rest, 2);
	if (!is_continuation(third))
		return {.length = 2, .malformed = true};
	if (want == 3)
		return {.codepoint = static_cast<char32_t>(((lead & 0x0F) << 12) | ((second & 0x3F) << 6)
		                                           | (third & 0x3F)),
		        .length = 3};

	if (rest.size() < 4)
		return {.incomplete = true};
	const unsigned char fourth = byte_at(rest, 3);
	if (!is_continuation(fourth))
		return {.length = 3, .malformed = true};
	return {.codepoint = static_cast<char32_t>(((lead & 0x07) << 18) | ((second & 0x3F) << 12)
	                                           | ((third & 0x3F) << 6) | (fourth & 0x3F)),
	        .length = 4};
}

// Emits one key from the front of `rest`, or answers zero for "still arriving".
size_t emit_text(std::string_view rest, key_modifiers modifiers, event_sink out) {
	const scalar_scan scan = scan_scalar(rest);
	if (scan.incomplete)
		return 0;
	const char32_t codepoint = scan.malformed ? replacement_character : scan.codepoint;
	out(key_event::of(codepoint, modifiers));
	return scan.length;
}

// ---------------------------------------------------------------------------
// Escape sequences, at the #97 floor and no further.
// ---------------------------------------------------------------------------

// The parameters of a CSI sequence, reduced to the two the floor reads.
//
// Two, because that is all the floor's sequences carry: `ESC [ 1 ; 5 C` is
// Ctrl-Right, `ESC [ 3 ; 2 ~` is Shift-Delete, and no key at this level has a
// third. A general parameter vector would be an allocation per keystroke buying
// nothing that is read.
struct csi_parameters {
	unsigned first = 0;
	unsigned second = 0;
	bool has_first = false;
	// A `<`, `=`, `>` or `?` marker: a private-mode string or a device report.
	// A report is consumed and dropped rather than typed into the line; the two
	// answers to #278's keyboard query are also noted (`note_report`).
	bool private_use = false;
};

csi_parameters parse_parameters(std::string_view text) noexcept {
	csi_parameters parsed;
	unsigned value = 0;
	bool seen = false;
	bool in_sub_parameter = false;
	size_t field = 0;

	const auto store = [&] {
		if (field == 0) {
			parsed.first = value;
			parsed.has_first = seen;
		} else if (field == 1) {
			parsed.second = value;
		}
	};

	// The digits are the one numeric parser's (substrate/numeric.h), like every
	// other site that reads a number from input: `scan_digits` takes the whole
	// run, saturating at the policy's limit rather than wrapping.
	const uint64_t limit =
	    static_cast<uint64_t>(policy_for(numeric_site::csi_parameter).high);

	for (size_t i = 0; i < text.size();) {
		const char raw = text[i];
		const unsigned char value_byte = static_cast<unsigned char>(raw);
		if (value_byte >= '<' && value_byte <= '?') {
			parsed.private_use = true;
			++i;
		} else if (raw == ';') {
			store();
			++field;
			value = 0;
			seen = false;
			in_sub_parameter = false;
			++i;
		} else if (raw == ':') {
			// Sub-parameters (ECMA-48's colon form) carry nothing the floor
			// reads; skip the digits after one rather than folding them into the
			// parameter they qualify.
			in_sub_parameter = true;
			++i;
		} else if (raw >= '0' && raw <= '9') {
			const digit_run run = scan_digits(text.substr(i), 10, limit);
			// A second digit run in one field (`1?2`) is not a form any terminal
			// sends; the first run is the parameter and the rest is ignored.
			if (!in_sub_parameter && !seen) {
				value = static_cast<unsigned>(run.value);
				seen = true;
			}
			i += run.consumed;
		} else {
			++i;
		}
	}
	store();
	return parsed;
}

// xterm's modifier encoding, shared by the CSI and the `~` forms: the parameter
// is one more than a bit-set. Anything below 2 means no modifiers, which covers
// both an absent parameter and the literal 1.
constexpr key_modifiers modifiers_from(unsigned parameter) noexcept {
	if (parameter < 2)
		return {};
	const unsigned mask = parameter - 1;
	return key_modifiers{
	    .shift = (mask & 1) != 0, .alt = (mask & 2) != 0, .ctrl = (mask & 4) != 0};
}

// The letter-final forms, which CSI and SS3 spell identically: `ESC [ A` and
// `ESC O A` are both Up, and which one a terminal sends depends on its keypad
// mode. Both are in the floor, so both are here.
constexpr std::optional<named_key> key_for_final(unsigned char final_byte) noexcept {
	switch (final_byte) {
	case 'A':
		return named_key::up;
	case 'B':
		return named_key::down;
	case 'C':
		return named_key::right;
	case 'D':
		return named_key::left;
	case 'H':
		return named_key::home;
	case 'F':
		return named_key::end;
	case 'P':
		return named_key::f1;
	case 'Q':
		return named_key::f2;
	case 'R':
		return named_key::f3;
	case 'S':
		return named_key::f4;
	default:
		return std::nullopt;
	}
}

// The `ESC [ n ~` forms. The gaps are real - there is no 9, 10, 16 or 22 - and
// 1/7 and 4/8 are both spellings of Home and End that different terminals
// disagree about.
constexpr std::optional<named_key> key_for_tilde(unsigned parameter) noexcept {
	switch (parameter) {
	case 1:
	case 7:
		return named_key::home;
	case 2:
		return named_key::insert;
	case 3:
		return named_key::delete_forward;
	case 4:
	case 8:
		return named_key::end;
	case 5:
		return named_key::page_up;
	case 6:
		return named_key::page_down;
	case 11:
		return named_key::f1;
	case 12:
		return named_key::f2;
	case 13:
		return named_key::f3;
	case 14:
		return named_key::f4;
	case 15:
		return named_key::f5;
	case 17:
		return named_key::f6;
	case 18:
		return named_key::f7;
	case 19:
		return named_key::f8;
	case 20:
		return named_key::f9;
	case 21:
		return named_key::f10;
	case 23:
		return named_key::f11;
	case 24:
		return named_key::f12;
	default:
		return std::nullopt;
	}
}

// ---------------------------------------------------------------------------
// The kitty keyboard protocol (#278), above the floor and only when pushed.
// ---------------------------------------------------------------------------

// `CSI code[:shifted[:base]] [; modifiers[:event] [; text]] u`, reduced to the
// fields read. Fixed-size: a key has at most three sub-parameters in each of the
// two fields that matter, and the third field - the text, which only flag 16
// asks for and the host never pushes - is not read at all.
struct kitty_key {
	char32_t code = 0;
	char32_t shifted = 0;   // zero: not reported
	char32_t base = 0;      // zero: not reported
	unsigned modifiers = 0; // the bit-set, already one less than the wire's
	unsigned event = 1;     // 1 press, 2 repeat, 3 release
};

// The kitty modifier bits. Shift, Alt and Ctrl are key_modifiers' three; Super,
// Hyper and Meta have no field there, and a key carrying one is dropped rather
// than typed as though it were plain; Caps Lock and Num Lock (64, 128) are
// state, not modifiers, and are ignored.
constexpr unsigned kitty_shift = 1;
constexpr unsigned kitty_alt = 2;
constexpr unsigned kitty_ctrl = 4;
constexpr unsigned kitty_unrepresentable = 8 | 16 | 32;
constexpr unsigned kitty_release = 3;

kitty_key parse_kitty_key(std::string_view text) noexcept {
	uint64_t values[2][3] = {};
	const uint64_t limit = static_cast<uint64_t>(policy_for(numeric_site::csi_parameter).high);
	size_t field = 0;
	size_t sub = 0;
	for (size_t i = 0; i < text.size() && field < 2;) {
		const char raw = text[i];
		if (raw == ';') {
			++field;
			sub = 0;
			++i;
		} else if (raw == ':') {
			++sub;
			++i;
		} else if (raw >= '0' && raw <= '9') {
			const digit_run run = scan_digits(text.substr(i), 10, limit);
			if (sub < 3)
				values[field][sub] = run.value;
			i += run.consumed;
		} else {
			++i;
		}
	}
	// Past U+10FFFF is not a codepoint; zero is what `kitty_key_event` drops.
	const auto scalar = [](uint64_t value) noexcept {
		return value > 0x10FFFF ? char32_t{0} : static_cast<char32_t>(value);
	};
	const auto small = [](uint64_t value) noexcept {
		return static_cast<unsigned>(std::min<uint64_t>(value, 0xFFFF));
	};
	return kitty_key{
	    .code = scalar(values[0][0]),
	    .shifted = scalar(values[0][1]),
	    .base = scalar(values[0][2]),
	    .modifiers = values[1][0] > 1 ? small(values[1][0] - 1) : 0,
	    .event = values[1][1] == 0 ? 1 : small(values[1][1]),
	};
}

// The keypad's private-use codes. Flag 1 reports every non-text keypad key in
// this range; the navigation ones become the named keys the floor already has,
// the text ones the characters they type, and the rest (KP_BEGIN) nothing.
constexpr char32_t kitty_keypad_first = 57399; // KP_0
constexpr char32_t kitty_keypad_digits_last = 57408; // KP_9
constexpr char32_t kitty_keypad_text_last = 57416; // KP_SEPARATOR
constexpr char32_t kitty_keypad_last = 57426;  // KP_DELETE

constexpr std::optional<named_key> kitty_keypad_named(char32_t code) noexcept {
	switch (code) {
	case 57417:
		return named_key::left;
	case 57418:
		return named_key::right;
	case 57419:
		return named_key::up;
	case 57420:
		return named_key::down;
	case 57421:
		return named_key::page_up;
	case 57422:
		return named_key::page_down;
	case 57423:
		return named_key::home;
	case 57424:
		return named_key::end;
	case 57425:
		return named_key::insert;
	case 57426:
		return named_key::delete_forward;
	default:
		return std::nullopt;
	}
}

// KP_0..KP_9, then DECIMAL, DIVIDE, MULTIPLY, SUBTRACT, ADD, ENTER, EQUAL and
// SEPARATOR: what each types.
constexpr char32_t kitty_keypad_text(char32_t code) noexcept {
	if (code <= kitty_keypad_digits_last)
		return U'0' + (code - kitty_keypad_first);
	constexpr char32_t rest[] = {U'.', U'/', U'*', U'-', U'+', 0x0D, U'=', U','};
	return rest[code - kitty_keypad_digits_last - 1];
}

// One `CSI ... u` key in the codes the editor already speaks, or nothing.
std::optional<key_event> kitty_key_event(const kitty_key& key) noexcept {
	// A release is not a key press, and Super, Hyper and Meta have nowhere to go.
	if (key.event == kitty_release || (key.modifiers & kitty_unrepresentable) != 0)
		return std::nullopt;
	bool shift = (key.modifiers & kitty_shift) != 0;
	const bool alt = (key.modifiers & kitty_alt) != 0;
	const bool ctrl = (key.modifiers & kitty_ctrl) != 0;

	char32_t code = key.code;
	if (code >= kitty_keypad_first && code <= kitty_keypad_last) {
		if (code > kitty_keypad_text_last) {
			const std::optional<named_key> named = kitty_keypad_named(code);
			return key_event::of(*named, {.shift = shift, .alt = alt, .ctrl = ctrl});
		}
		code = kitty_keypad_text(code);
	}
	// Anything else in the private-use area - F13 and up, media keys, lone
	// modifier keys, KP_BEGIN - the floor has no name for. Nor a surrogate or a
	// zero.
	if (code == 0 || (code >= 0xD800 && code <= 0xDFFF) || (code >= 0xE000 && code <= 0xF8FF))
		return std::nullopt;

	// Escape, Enter, Tab and Backspace are their own codes with whatever
	// modifiers came with them. Unmodified, that is exactly the legacy byte.
	if (is_key_control(code))
		return key_event::of(code, {.shift = shift, .alt = alt, .ctrl = ctrl});

	if (ctrl) {
		// The base-layout key when the reported one is not ASCII: Ctrl-С on a
		// Russian layout is Ctrl-C, which is what a legacy terminal sends.
		const char32_t ascii = code < 0x80 || key.base == 0 ? code : key.base;
		if (const std::optional<char32_t> control = control_spelling(ascii))
			return key_event::of(*control, {.shift = shift, .alt = alt,
			                                .ctrl = is_key_control(*control)});
	}
	// Shift is already in the shifted key when flag 4 reported one, and a letter
	// with no report shifts itself. Either way Alt-Shift-. is `>` with `alt`, as
	// `ESC >` decodes, and not `.` with two modifiers.
	if (shift && key.shifted != 0) {
		code = key.shifted;
		shift = false;
	} else if (shift && code >= U'a' && code <= U'z') {
		code -= 0x20;
		shift = false;
	}
	return key_event::of(code, {.shift = shift, .alt = alt, .ctrl = ctrl});
}

} // namespace

tl::small_string well_formed(tl::small_string text) {
	// The overwhelmingly common answer is "it already is", and that path must not
	// copy: a 100 KiB paste of ordinary text has an N-1 budget of 50 ms and no
	// reason to spend any of it rebuilding itself byte by byte.
	size_t at = 0;
	while (at < text.size()) {
		const scalar_scan scan = scan_scalar(std::string_view{text}.substr(at));
		if (scan.incomplete || scan.malformed)
			break;
		at += scan.length;
	}
	if (at == text.size())
		return text;

	tl::small_string clean;
	clean.reserve(text.size());
	clean.append(text.substr(0, at));

	std::string_view rest = std::string_view{text}.substr(at);
	while (!rest.empty()) {
		const scalar_scan scan = scan_scalar(rest);
		if (scan.incomplete) {
			// Truncated at the end of the text, and nothing more is coming: what
			// was incomplete a byte ago is malformed now.
			clean.append(replacement_bytes);
			break;
		}
		if (scan.malformed) {
			clean.append(replacement_bytes);
		} else {
			clean.append(rest.substr(0, scan.length));
		}
		rest.remove_prefix(scan.length);
	}
	return clean;
}

void input_decoder::feed_to(std::string_view bytes, input_instant now, event_sink out) {
	// THE PROBE'S WINDOW (#410) is bounded from the first input after it: a
	// terminal that never sends DA1 gets Alt-] and Alt-P back after that.
	if (_awaiting_replies) {
		if (!_replies_until)
			_replies_until = now + reply_timeout;
		else if (now >= *_replies_until)
			_awaiting_replies = false;
	}
	_held.append(bytes);
	drain(out);
	arm(now);
}

void input_decoder::expire_to(input_instant now, event_sink out) {
	if (!_deadline || now < *_deadline)
		return;
	_deadline.reset();
	if (_held.empty() || _held.front() != escape_byte)
		return;
	// A REPORT CUT IN TWO (#396) waits `report_timeout` more, once: `ESC [`
	// and a private marker is never a key.
	// So is an OSC or an XTVERSION answer while the probe's are awaited (#410).
	const bool private_csi = _held.size() >= 3 && _held[1] == '['
	                         && static_cast<unsigned char>(_held[2]) >= '<'
	                         && static_cast<unsigned char>(_held[2]) <= '?';
	const bool probe_reply = _awaiting_replies && _held.size() >= 2
	                         && (_held[1] == ']' || (_held[1] == 'P' && (_held.size() == 2 || _held[2] == '>')));
	if (!_report_waited && (private_csi || probe_reply)) {
		_report_waited = true;
		_deadline = now + report_timeout;
		return;
	}
	_report_waited = false;

	// The prefix waited out its timeout with nothing to complete it, so the ESC
	// was the Escape key. Whatever followed - the `[` of a CSI the terminal never
	// finished, a letter that would have been Alt-something had it arrived in
	// time - goes back through the ordinary path as literal input. That is what
	// every editor with an escape timeout does, and the alternative (dropping the
	// tail) loses keystrokes.
	out(key_event::of(escape_codepoint));
	_held.erase(0, 1);
	drain(out);
	arm(now);
}

void input_decoder::reset() noexcept {
	_held.clear();
	_paste.clear();
	_pasting = false;
	_deadline.reset();
	_report_waited = false;
}

void input_decoder::arm(input_instant now) noexcept {
	// Only an ESC prefix waits on time. A partial UTF-8 scalar does not (a lead
	// byte is a promise the terminal keeps), and neither does a paste in flight
	// (F-6's payload may take many reads, and a timeout would cut it in half).
	if (_pasting || _held.empty() || _held.front() != escape_byte) {
		_deadline.reset();
		_report_waited = false;
		return;
	}
	// Anchored to when the ESC first arrived, not to the latest feed: bytes
	// trickling in one at a time must not push the deadline out forever.
	if (!_deadline)
		_deadline = now + _escape_timeout;
}

void input_decoder::drain(event_sink out) {
	size_t at = 0;
	while (at < _held.size()) {
		const std::string_view rest = std::string_view{_held}.substr(at);
		const size_t taken = _pasting ? consume_paste(rest, out) : consume_one(rest, out);
		if (taken == 0)
			break; // incomplete: hold it and wait for the next read
		at += taken;
	}
	_held.erase(0, at);
	// Something completed, so what is held now is a new prefix and its wait
	// starts at this feed, not at the last one's ESC.
	if (at != 0) {
		_deadline.reset();
		_report_waited = false;
	}
}

size_t input_decoder::consume_one(std::string_view rest, event_sink out) {
	if (byte_at(rest, 0) == static_cast<unsigned char>(escape_byte))
		return consume_escape(rest, out);
	// Everything else, control characters included, is text. C0 controls arrive
	// as their own codepoints because that is literally what the terminal sends
	// (event.h): Ctrl-W is U+0017, and there is no second name for it.
	return emit_text(rest, key_modifiers{}, out);
}

size_t input_decoder::consume_escape(std::string_view rest, event_sink out) {
	if (rest.size() < 2)
		return 0; // F-5's ambiguity: the timeout decides, in expire()

	const unsigned char next = byte_at(rest, 1);
	if (next == '[')
		return consume_csi(rest, out);
	if (next == 'O')
		return consume_ss3(rest, out);
	if (next == ']' && _awaiting_replies)
		return consume_osc(rest);
	// XTVERSION's `DCS > | text ST` (#410), only while the probe is answered:
	// otherwise `ESC P` is Alt-P. `ESC P` alone waits for its next byte.
	if (next == 'P' && _awaiting_replies) {
		if (rest.size() < 3)
			return 0;
		if (byte_at(rest, 2) == '>')
			return consume_dcs(rest);
	}
	if (next == static_cast<unsigned char>(escape_byte)) {
		// ESC ESC. The first is a key press in its own right and the second
		// begins whatever follows it; resolving that here rather than waiting is
		// what lets Escape repeat when it is held down.
		out(key_event::of(escape_codepoint));
		return 1;
	}

	if ((next == 'b' && _escape_b_is_left) || (next == 'f' && _escape_f_is_right)) [[unlikely]] {
		out(key_event::of(next == 'b' ? named_key::left : named_key::right, {.alt = true}));
		return 2;
	}

	// ESC then anything else, arriving before the timeout: Alt (F-5). The tail
	// may itself be a multi-byte character split across reads, in which case
	// emit_text answers zero and the whole prefix waits.
	const size_t taken = emit_text(rest.substr(1), key_modifiers{.alt = true}, out);
	return taken == 0 ? 0 : taken + 1;
}

size_t input_decoder::consume_csi(std::string_view rest, event_sink out) {
	size_t at = 2; // past the ESC and the '['
	while (at < rest.size() && byte_at(rest, at) >= 0x30 && byte_at(rest, at) <= 0x3F)
		++at;
	const size_t parameters_end = at;
	while (at < rest.size() && byte_at(rest, at) >= 0x20 && byte_at(rest, at) <= 0x2F)
		++at;
	if (at == rest.size())
		return 0; // still arriving

	const unsigned char final_byte = byte_at(rest, at);
	if (final_byte < 0x40 || final_byte > 0x7E) {
		// Not a final byte at all: the terminal aborted mid-sequence, or a
		// keystroke raced one. Drop what was collected and leave the offending
		// byte for the next pass, so a Ctrl-C that interrupted a sequence still
		// reaches the editor instead of being swallowed with it.
		return at;
	}

	const size_t consumed = at + 1;
	const csi_parameters parameters = parse_parameters(rest.substr(2, parameters_end - 2));
	if (parameters.private_use) {
		note_report(rest, at > parameters_end ? byte_at(rest, parameters_end) : 0, final_byte,
		            parameters.first, parameters.second);
		return consumed;
	}

	// A PLAIN POSITION REPORT (#381): only while one is awaited, and never at
	// row 1, where it reads exactly as a modified F3 and the key wins.
	if (final_byte == 'R' && _awaiting_position && parameters.has_first && parameters.first > 1) {
		_awaiting_position = false;
		_position_row = parameters.first;
		_reports |= terminal_report::cursor_position;
		return consumed;
	}

	// FOCUS (#410), `CSI I` and `CSI O` exactly: no key ends in either, so
	// taken whenever they come, mode 1004 asked for or not.
	if ((final_byte == 'I' || final_byte == 'O') && parameters_end == 2 && at == 2) {
		_replies.focus = final_byte == 'I' ? 1 : 2;
		_reports |= terminal_report::focus;
		return consumed;
	}

	if (final_byte == 'u') {
		// The kitty keyboard protocol (#278). A legacy terminal never sends this
		// form for a key, so it reaching here at all means the host pushed the
		// protocol - and nothing below can disturb a legacy sequence.
		if (const std::optional<key_event> key =
		        kitty_key_event(parse_kitty_key(rest.substr(2, parameters_end - 2))))
			out(*key);
		return consumed;
	}

	if (final_byte == '~') {
		if (parameters.first == paste_start_parameter) {
			// F-6 opens here; everything until the closing marker is payload.
			_pasting = true;
			return consumed;
		}
		if (parameters.first == paste_end_parameter)
			return consumed; // a close with no open: there is nothing to end
		if (const std::optional<named_key> key = key_for_tilde(parameters.first))
			out(key_event::of(*key, modifiers_from(parameters.second)));
		return consumed;
	}

	// Shift-Tab, which a terminal without the kitty protocol sends as terminfo's
	// kcbt.
	if (final_byte == 'Z' && (!parameters.has_first || parameters.first == 1)) {
		key_modifiers modifiers = modifiers_from(parameters.second);
		modifiers.shift = true;
		out(key_event::of(U'\t', modifiers));
		return consumed;
	}

	if (const std::optional<named_key> key = key_for_final(final_byte)) {
		// `ESC [ C` and `ESC [ 1 ; 5 C` are Right and Ctrl-Right: the first
		// parameter is the vestigial 1 and the second carries the modifiers. A
		// first parameter that is neither absent nor 1 is a sequence the floor
		// does not speak, and guessing at it would type garbage into the line.
		// xterm's older setting leaves the 1 out: `ESC [ 3 D` is Alt-Left.
		if (!parameters.has_first || parameters.first == 1)
			out(key_event::of(*key, modifiers_from(parameters.second)));
		else if (parameters.second == 0 && parameters.first <= 16)
			out(key_event::of(*key, modifiers_from(parameters.first)));
		return consumed;
	}

	// Above the floor - a mouse report, a status reply.
	// Consumed, so it cannot be mistaken for typing; never guessed at.
	return consumed;
}

namespace {

// `rgb:R/G/B`, each channel one to four hex digits (xterm's `XParseColor`).
bool parse_osc_rgb(std::string_view text, rgb& out) noexcept {
	if (text.substr(0, 4) != "rgb:")
		return false;
	text.remove_prefix(4);
	std::uint8_t channel[3];
	for (int i = 0; i < 3; ++i) {
		const std::size_t slash = text.find('/');
		const std::string_view part = i < 2 ? text.substr(0, slash) : text;
		if (part.empty() || part.size() > 4 || (i < 2 && slash == std::string_view::npos))
			return false;
		const auto limit = static_cast<std::uint64_t>(policy_for(numeric_site::osc_color_reply).high);
		const digit_run run = scan_digits(part, 16, limit);
		if (run.consumed != part.size())
			return false;
		const auto value = static_cast<unsigned>(run.value);
		const unsigned most = (1u << (4 * part.size())) - 1;
		channel[i] = static_cast<std::uint8_t>((value * 255 + most / 2) / most);
		if (i < 2)
			text.remove_prefix(slash + 1);
	}
	out = {channel[0], channel[1], channel[2]};
	return true;
}

} // namespace

// An OSC reply, `ESC ] body (BEL | ESC \)`: consumed whole, and read when it
// is one of the colour answers. Zero while its end has not arrived.
size_t input_decoder::consume_osc(std::string_view rest) {
	std::size_t end = 2;
	std::size_t length = 0;
	for (; end < rest.size(); ++end) {
		if (rest[end] == '\x07') {
			length = end + 1;
			break;
		}
		if (rest[end] == escape_byte && end + 1 < rest.size() && rest[end + 1] == '\\') {
			length = end + 2;
			break;
		}
	}
	if (length == 0)
		return 0;
	std::string_view body = rest.substr(2, end - 2);
	rgb value;
	if (body.substr(0, 3) == "10;" && parse_osc_rgb(body.substr(3), value)) {
		_colors.fg = value;
		_colors.fg_known = true;
		_reports |= terminal_report::colors;
	} else if (body.substr(0, 3) == "11;" && parse_osc_rgb(body.substr(3), value)) {
		_colors.bg = value;
		_colors.bg_known = true;
		_reports |= terminal_report::colors;
	} else if (body.substr(0, 2) == "4;") {
		body.remove_prefix(2);
		const std::size_t semi = body.find(';');
		bool digits = semi != 0 && semi != std::string_view::npos && semi <= 3;
		unsigned slot = 0;
		if (digits) {
			const digit_run run = scan_digits(body.substr(0, semi), 10,
			                                  static_cast<std::uint64_t>(policy_for(numeric_site::osc_color_reply).high));
			digits = run.consumed == semi;
			slot = static_cast<unsigned>(run.value);
		}
		if (digits && slot < 16 && parse_osc_rgb(body.substr(semi + 1), value)) {
			_colors.ansi[slot] = value;
			_colors.ansi_known = static_cast<std::uint16_t>(_colors.ansi_known | (1u << slot));
			_reports |= terminal_report::colors;
		}
	}
	return length;
}

// An XTVERSION answer, `ESC P > | text ESC \` (#410): consumed whole and
// kept. Zero while its end has not arrived; a string that runs past any
// plausible answer is dropped rather than held for ever.
size_t input_decoder::consume_dcs(std::string_view rest) {
	constexpr std::size_t kLongest = 512;
	const std::size_t end = rest.find("\x1b\\", 2);
	if (end == std::string_view::npos)
		return rest.size() > kLongest ? rest.size() : 0;
	std::string_view body = rest.substr(2, end - 2);
	if (body.substr(0, 2) == ">|") {
		body.remove_prefix(2);
		const std::size_t keep = std::min(body.size(), sizeof _replies.version);
		std::memcpy(_replies.version, body.data(), keep);
		_replies.version_size = static_cast<std::uint8_t>(keep);
		_reports |= terminal_report::probe;
	}
	return end + 2;
}

void input_decoder::note_report(std::string_view rest, unsigned char intermediate,
                                unsigned char final_byte, unsigned first,
                                unsigned second) noexcept {
	const unsigned row = first;
	// DA2, `CSI > Pp ; Pv ; Pc c` (#410): the terminal's type and version.
	if (byte_at(rest, 2) == '>') {
		if (final_byte == 'c') {
			_replies.secondary = true;
			_replies.secondary_type = first;
			_replies.secondary_version = second;
			_reports |= terminal_report::probe;
		}
		return;
	}
	// `?` straight after the `[`: the DEC private form the other answers use.
	if (byte_at(rest, 2) != '?')
		return;
	if (final_byte == 'u') {
		_replies.kitty_keyboard = true;
		_reports |= terminal_report::keyboard_flags;
	} else if (final_byte == 'c') {
		_reports |= terminal_report::primary_attributes;
		_replies.primary = true;
		// The attributes, each below 64 a bit: `62;22;52` is a VT220 with ANSI
		// colour and OSC 52.
		// The digits are the one numeric parser's, as in `parse_parameters`.
		const auto limit = static_cast<std::uint64_t>(policy_for(numeric_site::csi_parameter).high);
		std::uint64_t attributes = 0;
		for (std::size_t at = 3; at < rest.size();) {
			const digit_run run = scan_digits(rest.substr(at), 10, limit);
			if (run.consumed != 0 && run.value < 64)
				attributes |= std::uint64_t{1} << run.value;
			at += run.consumed;
			if (at >= rest.size() || rest[at] != ';')
				break;
			++at;
		}
		_replies.primary_attributes = attributes;
		// Every other answer comes before the DA1 one, or not at all.
		_awaiting_replies = false;
	}
	else if (final_byte == 'y' && intermediate == '$') {
		// DECRPM: 1 set, 2 reset, 3 and 4 permanently so, 0 not recognised.
		for (std::size_t i = 0; i < probed_mode_numbers.size(); ++i) {
			if (probed_mode_numbers[i] != first)
				continue;
			_replies.modes[i] = static_cast<std::uint8_t>(std::min(second, 4u));
			_reports |= first == 2026 ? terminal_report::synchronized_output : terminal_report::probe;
		}
	}
	else if (final_byte == 'n' && first == 997) {
		// DSR 997 (#410): unambiguous - no key ends in `n` after `CSI ?` - so
		// taken whenever it comes. Anything but 1 or 2 is noise.
		if (second == 1 || second == 2) {
			_replies.color_scheme = static_cast<std::uint8_t>(second);
			_reports |= terminal_report::color_scheme;
		}
	}
	else if (final_byte == 'R' && row > 0) {
		// DECXCPR, `CSI ? row ; column R`: unambiguous, so taken whenever it
		// comes - a late answer to a query the loop has stopped waiting for
		// still names the row the frame was on.
		_awaiting_position = false;
		_position_row = row;
		_reports |= terminal_report::cursor_position;
	}
}

size_t input_decoder::consume_ss3(std::string_view rest, event_sink out) {
	if (rest.size() < 3)
		return 0;
	const unsigned char final_byte = byte_at(rest, 2);
	if (final_byte < 0x40 || final_byte > 0x7E)
		return 2; // aborted, by the same rule CSI uses
	if (const std::optional<named_key> key = key_for_final(final_byte))
		out(key_event::of(*key));
	return 3;
}

size_t input_decoder::consume_paste(std::string_view rest, event_sink out) {
	const size_t marker = rest.find(paste_end_marker);
	if (marker != std::string_view::npos) {
		_paste.append(rest.substr(0, marker));
		_pasting = false;

		// ONE event for the whole payload (F-6). Moved rather than copied, so a
		// large paste is not held a second time and the buffer is not retained
		// after delivery (ADR-0007).
		tl::small_string text = std::move(_paste);
		_paste.clear();
		out(paste_event{well_formed(std::move(text))});
		return marker + paste_end_marker.size();
	}

	// No terminator yet. Everything is payload except a tail that could still
	// turn into one - a paste ending exactly on `ESC [ 20` must not be delivered
	// with those three bytes in it and then closed by the `1~` of the next read.
	size_t keep = std::min(rest.size(), paste_end_marker.size() - 1);
	while (keep > 0 && rest.substr(rest.size() - keep) != paste_end_marker.substr(0, keep))
		--keep;

	const size_t take = rest.size() - keep;
	if (take == 0)
		return 0;
	_paste.append(rest.substr(0, take));
	return take;
}

} // namespace lesh::leshper
