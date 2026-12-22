#pragma once

// UAX #29 extended grapheme cluster boundaries, and cluster width (#108).
//
// WHY THIS LIVES IN THE SUBSTRATE. The ticket left the placement open between
// here and src/leshper/. Three facts settle it:
//
//   It depends on nothing. The state machine reads one generated table and the
//   standard library, which is the substrate's entry requirement, and it is the
//   only module whose entry requirement it meets.
//
//   It has two consumers in two different modules. leshper's `position` (#107)
//   needs boundaries - where the cursor may rest, what one Backspace deletes.
//   Rendering needs cluster_width to place that cursor in a column. A type both
//   need and neither owns is what the substrate is for; putting it in leshper
//   would make the renderer link the editor to ask how wide a flag is.
//
//   syntax/ does not need it, and must not grow a reason to. POSIX tokenisation
//   is defined over bytes; a lexer that started asking about grapheme clusters
//   would be answering a question the shell language does not pose.
//
// Header-only, so lesh_substrate stays an INTERFACE target. The 33 KB of tables
// in unicode_tables.h are `inline constexpr`: one copy after linking, in
// .rodata, demand-paged, with no initialiser and nothing touched until the
// first non-ASCII byte arrives.
//
// WHAT IS DELIBERATELY ABSENT. UAX #29 word boundaries: editor word motion is a
// WORDCHARS-style configurable predicate, not a Unicode question - see §1 of
// docs/superpowers/research/2026-08-25-unicode-segmentation.md.

#include "substrate/unicode_tables.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::grapheme {

// ---------------------------------------------------------------------------
// Properties
// ---------------------------------------------------------------------------

struct properties {
	gcb cluster_break;
	incb conjunct;
	eaw east_asian_width;
	bool extended_pictographic;
	bool emoji_presentation;
};

constexpr properties lookup(char32_t cp) {
	using namespace tables;
	const std::uint16_t r = record(cp);
	return properties{
		static_cast<gcb>((r >> GCB_SHIFT) & GCB_MASK),
		static_cast<incb>((r >> INCB_SHIFT) & INCB_MASK),
		static_cast<eaw>((r >> EAW_SHIFT) & EAW_MASK),
		(r & EXT_PICT_BIT) != 0,
		(r & EMOJI_PRESENTATION_BIT) != 0,
	};
}

// ---------------------------------------------------------------------------
// UTF-8 decoding
//
// N-4: malformed input degrades, it does not abort and it does not stall. Every
// byte that cannot begin a well-formed sequence is consumed alone and reported
// as U+FFFD, so a caller walking a buffer of arbitrary bytes advances by at
// least one byte per step and terminates. Overlongs, surrogates and values above
// U+10FFFF are malformed by that definition, not merely unusual: accepting an
// overlong is how a length check gets bypassed downstream.
// ---------------------------------------------------------------------------

struct decoded {
	char32_t cp = 0xFFFD;
	std::size_t length = 0;   // bytes consumed; zero only at end of input
	bool valid = false;
};

constexpr bool is_continuation(unsigned char b) { return (b & 0xC0) == 0x80; }

constexpr decoded decode(std::string_view text, std::size_t pos) {
	if (pos >= text.size())
		return decoded{};

	const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(text[i]); };
	const decoded bad{0xFFFD, 1, false};

	const unsigned char lead = byte(pos);
	if (lead < 0x80)
		return decoded{lead, 1, true};

	std::size_t length = 0;
	char32_t cp = 0;
	if ((lead & 0xE0) == 0xC0) { length = 2; cp = lead & 0x1F; }
	else if ((lead & 0xF0) == 0xE0) { length = 3; cp = lead & 0x0F; }
	else if ((lead & 0xF8) == 0xF0) { length = 4; cp = lead & 0x07; }
	else return bad;                                   // continuation byte, or F8..FF

	if (pos + length > text.size())
		return bad;                                    // truncated at end of input
	for (std::size_t i = 1; i < length; ++i) {
		if (!is_continuation(byte(pos + i)))
			return bad;                                // truncated by a new lead byte
		cp = (cp << 6) | (byte(pos + i) & 0x3F);
	}

	constexpr char32_t MIN_FOR_LENGTH[5] = {0, 0, 0x80, 0x800, 0x10000};
	if (cp < MIN_FOR_LENGTH[length])
		return bad;                                    // overlong
	if (cp >= 0xD800 && cp <= 0xDFFF)
		return bad;                                    // surrogate half
	if (cp > 0x10FFFF)
		return bad;                                    // outside the codespace

	return decoded{cp, length, true};
}

namespace detail {

// True when `tail` - which runs to the end of the input - is a proper prefix of
// a well-formed sequence: a lead that can start one, followed only by bytes that
// could continue it. The second byte carries the overlong, surrogate and
// codespace limits (Unicode Table 3-7), so `E0 80` and `ED A0` are not viable.
constexpr bool is_viable_tail(std::string_view tail) {
	const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(tail[i]); };
	const unsigned char lead = byte(0);
	std::size_t need = 0;
	unsigned char lo = 0x80, hi = 0xBF;
	if (lead >= 0xC2 && lead <= 0xDF) need = 2;
	else if (lead >= 0xE0 && lead <= 0xEF) {
		need = 3;
		if (lead == 0xE0) lo = 0xA0;
		if (lead == 0xED) hi = 0x9F;
	} else if (lead >= 0xF0 && lead <= 0xF4) {
		need = 4;
		if (lead == 0xF0) lo = 0x90;
		if (lead == 0xF4) hi = 0x8F;
	} else
		return false;
	if (tail.size() >= need)
		return false;
	if (tail.size() > 1 && (byte(1) < lo || byte(1) > hi))
		return false;
	for (std::size_t i = 2; i < tail.size(); ++i)
		if (!is_continuation(byte(i)))
			return false;
	return true;
}

} // namespace detail

// The length of the leading run of ASCII bytes - all of `text` when it is pure
// ASCII. Eight bytes per step: the scan every "is there anything to decode at
// all" question in the shell asks first.
inline std::size_t ascii_prefix(std::string_view text) noexcept {
	const char* const data = text.data();
	const std::size_t size = text.size();
	std::size_t i = 0;
	for (; i + 8 <= size; i += 8) {
		std::uint64_t word;
		__builtin_memcpy(&word, data + i, 8);
		if (word & 0x8080808080808080ull)
			break;
	}
	while (i < size && static_cast<unsigned char>(data[i]) < 0x80)
		++i;
	return i;
}

// THE ONE DEFINITION OF A CHARACTER, as a step: the length in bytes of the
// character that starts at `pos`, which must be a character boundary of `text`
// (zero, or the end of an earlier step). A well-formed sequence is its length,
// an invalid byte is one, and a viable but unfinished sequence that runs to the
// end of `text` is the rest of it. characters() counts these steps; the pattern
// matcher (#238) and $CURSOR (#186) walk them, so a character is the same thing
// to `${#x}`, to `?` and to the cursor.
//
// Judged against the WHOLE of `text`: a viable tail is one only at the true end,
// so a caller measuring a prefix passes the full value and stops early rather
// than handing over a substring, whose end would invent a tail.
inline std::size_t character_length(std::string_view text, std::size_t pos) noexcept {
	if (static_cast<unsigned char>(text[pos]) < 0x80)
		return 1;
	const decoded d = decode(text, pos);
	if (d.valid)
		return d.length;
	if (detail::is_viable_tail(text.substr(pos)))
		return text.size() - pos;
	return 1;
}

// The start of the character that ENDS at `at`, which must be a character
// boundary of `text` greater than zero: character_length run backwards, for a
// caller that walks from the end - the longest-prefix and shortest-suffix trims.
//
// Local, because the rule synchronises: every byte that is not a continuation
// starts a character (nothing but continuations follow a lead, valid or viable),
// so the only question is whether a continuation before `at` belongs to the
// nearest lead at most three bytes back, and stepping from that lead answers it.
inline std::size_t character_before(std::string_view text, std::size_t at) noexcept {
	const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(text[i]); };
	if (!is_continuation(byte(at - 1)))
		return at - 1;
	const std::size_t floor = at >= 4 ? at - 4 : 0;
	std::size_t lead = at - 1;
	while (lead > floor && is_continuation(byte(lead)))
		--lead;
	if (!is_continuation(byte(lead)) && lead + character_length(text, lead) == at)
		return lead;
	return at - 1;   // a stray continuation byte: a character of its own
}

// Characters - code points, not clusters - in `text`: what `${#x}` counts (#235).
// bash 5.3 and zsh 5.9 both say `e` + U+0301 is two, so this is not
// cluster-aware, and a combining sequence is no special case.
//
// MALFORMED INPUT COUNTS AS ZSH 5.9 COUNTS IT (macOS, measured), which is
// mbrtowc's: every byte that cannot start a well-formed sequence is one
// character, except a viable but unfinished sequence at the very end, which is
// one character in all - `printf '\343\201'` is 1, `printf '\340\200'` is 2.
// bash 5.3 counts that tail byte by byte; zsh is the parity target.
//
// ASCII costs no decode: the leading ASCII run is skipped eight bytes at a time,
// and a value that is all ASCII is answered by that scan alone.
inline std::size_t characters(std::string_view text) noexcept {
	std::size_t i = ascii_prefix(text);
	std::size_t count = i;
	for (; i < text.size(); i += character_length(text, i))
		++count;
	return count;
}

// The byte offset `count` characters past `pos`, counted by characters()'s rule
// - so the slices of `${x:offset:length}` (#239) fall where `${#x}` counts, and
// `${x:0:${#x}}` is all of x. Stops at the end of `text`. `pos` must be a
// boundary this function or characters() would reach.
//
// ASCII costs no decode: eight bytes at a time while at least eight remain to
// skip, then one at a time.
inline std::size_t advance_characters(std::string_view text, std::size_t pos,
                                      std::size_t count) noexcept {
	const char* const data = text.data();
	const std::size_t size = text.size();
	while (count >= 8 && pos + 8 <= size) {
		std::uint64_t word;
		__builtin_memcpy(&word, data + pos, 8);
		if (word & 0x8080808080808080ull)
			break;
		pos += 8;
		count -= 8;
	}
	for (; count > 0 && pos < size; --count) {
		if (static_cast<unsigned char>(data[pos]) < 0x80) {
			++pos;
			continue;
		}
		pos += character_length(text, pos);
	}
	return pos;
}

// ---------------------------------------------------------------------------
// The boundary state machine: GB1-GB13 plus GB999, sixteen rules.
//
// Evaluated at runtime rather than compiled to a DFA. The rules stay legible
// against UAX #29 revision 47, which is what makes the next GB9c a diff instead
// of an archaeology exercise; the cost is a handful of predictable branches over
// one table lookup, and the lookup is the part that misses cache.
// ---------------------------------------------------------------------------

class breaker {
public:
	constexpr breaker() = default;

	constexpr void reset() { *this = breaker{}; }

	// True if a cluster boundary falls immediately before `cp`. The first call
	// after construction or reset() is GB1 (sot / Any) and always says yes.
	constexpr bool boundary_before(char32_t cp) {
		const properties p = lookup(cp);
		const bool brk = _started ? decide(p) : true;
		advance(p, brk);
		return brk;
	}

private:
	bool _started = false;
	gcb _prev = gcb::other;
	bool _ri_odd = false;            // GB12/GB13: parity of the RI run ending at _prev
	std::uint8_t _conjunct = 0;      // GB9c: 0 none, 1 consonant seen, 2 linker seen
	std::uint8_t _pictographic = 0;  // GB11: 0 none, 1 ExtPict Extend*, 2 ...ZWJ

	constexpr bool decide(const properties& p) const {
		const gcb next = p.cluster_break;

		if (_prev == gcb::cr && next == gcb::lf)
			return false;                                                    // GB3
		if (_prev == gcb::control || _prev == gcb::cr || _prev == gcb::lf)
			return true;                                                     // GB4
		if (next == gcb::control || next == gcb::cr || next == gcb::lf)
			return true;                                                     // GB5
		if (_prev == gcb::l && (next == gcb::l || next == gcb::v
		                        || next == gcb::lv || next == gcb::lvt))
			return false;                                                    // GB6
		if ((_prev == gcb::lv || _prev == gcb::v) && (next == gcb::v || next == gcb::t))
			return false;                                                    // GB7
		if ((_prev == gcb::lvt || _prev == gcb::t) && next == gcb::t)
			return false;                                                    // GB8
		if (next == gcb::extend || next == gcb::zwj)
			return false;                                                    // GB9
		if (next == gcb::spacingmark)
			return false;                                                    // GB9a
		if (_prev == gcb::prepend)
			return false;                                                    // GB9b
		if (_conjunct == 2 && p.conjunct == incb::consonant)
			return false;                                                    // GB9c
		if (_pictographic == 2 && p.extended_pictographic)
			return false;                                                    // GB11
		if (next == gcb::regional_indicator && _ri_odd)
			return false;                                              // GB12/GB13
		return true;                                                       // GB999
	}

	constexpr void advance(const properties& p, bool brk) {
		const gcb next = p.cluster_break;

		// GB12/GB13 count RIs from the start of the run, and a break restarts it.
		_ri_odd = next == gcb::regional_indicator && (brk || !_ri_odd);

		// GB9c: Consonant [Extend Linker]* Linker [Extend Linker]* x Consonant.
		// Anything outside {Extend, Linker} after a Consonant abandons the run.
		if (p.conjunct == incb::consonant)
			_conjunct = 1;
		else if (p.conjunct == incb::linker)
			_conjunct = _conjunct == 0 ? 0 : 2;
		else if (p.conjunct != incb::extend)
			_conjunct = 0;

		// GB11: ExtPict Extend* ZWJ x ExtPict. Tested in this order because an
		// Extended_Pictographic codepoint restarts the run rather than extending it.
		if (p.extended_pictographic)
			_pictographic = 1;
		else if (_pictographic == 1 && next == gcb::extend)
			_pictographic = 1;
		else if (_pictographic == 1 && next == gcb::zwj)
			_pictographic = 2;
		else
			_pictographic = 0;

		_prev = next;
		_started = true;
	}
};

// ---------------------------------------------------------------------------
// Boundaries over a byte buffer
//
// Offsets are byte offsets, and `pos` is expected to sit on a codepoint start -
// which is what #107's opaque `position` will guarantee. A `pos` in the middle
// of a sequence still terminates and still returns a codepoint start, because
// the decoder treats every stray byte as its own unit.
// ---------------------------------------------------------------------------

// True when the byte at `at` is printable ASCII (U+0020-U+007E) and a whole
// cluster on its own: the next byte is ASCII too, or there is none. Such a
// cluster is one column under every `width_policy` - no ASCII codepoint is
// East_Asian_Width A, W or F, or Extended_Pictographic - and it is no line
// break and no control. A non-ASCII byte after it may be a combining mark, a
// ZWJ or a variation selector that joins it (U+0023 U+FE0F is a two-column
// keycap), which is why that case takes the general path. Controls, tab and DEL
// are not printable and take it too; their answer there is zero columns under
// every policy. The one definition of the fast path: next_boundary,
// cluster_width and string_width ask it, and so do leshper's layout walk and
// `surface::write` (#301, #305).
[[nodiscard]] constexpr bool is_lone_printable_ascii(std::string_view text,
                                                     std::size_t at) noexcept {
	const auto byte = static_cast<unsigned char>(text[at]);
	return byte >= 0x20 && byte < 0x7F
	       && (at + 1 == text.size() || static_cast<unsigned char>(text[at + 1]) < 0x80);
}

namespace detail {

// next_boundary without its ASCII shortcut: the state machine from any
// position, correct for every input. Out of line so the shortcut in front of it
// stays small enough to inline into every caller's loop (#305); the property
// test compares the two.
[[gnu::noinline]] constexpr std::size_t next_boundary_general(std::string_view text,
                                                              std::size_t pos) {
	if (pos >= text.size())
		return text.size();

	breaker state;
	std::size_t i = pos;
	decoded d = decode(text, i);
	state.boundary_before(d.cp);          // GB1, consumed to prime the state
	i += d.length;

	while (i < text.size()) {
		d = decode(text, i);
		if (state.boundary_before(d.cp))
			return i;
		i += d.length;
	}
	return text.size();
}

} // namespace detail

// Index of the first boundary after `pos`, or text.size(). O(cluster).
constexpr std::size_t next_boundary(std::string_view text, std::size_t pos) {
	if (pos >= text.size())
		return text.size();

	// Two ASCII codepoints always break, the sole exception being CR LF. No
	// codepoint below U+0080 carries Extended_Pictographic, Indic_Conjunct_Break,
	// or any Grapheme_Cluster_Break value but Other, Control, CR and LF, so no
	// rule can join them - the generator asserts that vocabulary, so this stays
	// true or the tables stop building. A shell prompt is mostly this path.
	if (static_cast<unsigned char>(text[pos]) < 0x80
	    && (pos + 1 == text.size()
	        || static_cast<unsigned char>(text[pos + 1]) < 0x80))
		return text[pos] == '\r' && pos + 1 < text.size() && text[pos + 1] == '\n'
			? pos + 2 : pos + 1;

	return detail::next_boundary_general(text, pos);
}

namespace detail {

// A codepoint before which a boundary is guaranteed whatever precedes it -
// provided what precedes it is not Prepend, which joins anything (GB9b).
constexpr bool is_safe_start(char32_t cp) {
	const properties p = lookup(cp);
	switch (p.cluster_break) {
		case gcb::extend: case gcb::zwj: case gcb::spacingmark:   // GB9, GB9a
		case gcb::lf:                                             // GB3
		case gcb::l: case gcb::v: case gcb::t:                    // GB6-GB8
		case gcb::lv: case gcb::lvt:
		case gcb::regional_indicator:                             // GB12/GB13
			return false;
		default:
			break;
	}
	return !p.extended_pictographic                               // GB11
	       && p.conjunct != incb::consonant;                      // GB9c
}

constexpr std::size_t prev_codepoint_start(std::string_view text, std::size_t pos) {
	std::size_t k = pos - 1;
	while (k > 0 && pos - k < 4 && is_continuation(static_cast<unsigned char>(text[k])))
		--k;
	const decoded d = decode(text, k);
	return d.valid && d.length == pos - k ? k : pos - 1;
}

} // namespace detail

// Index of the last boundary strictly before `pos`, or 0.
//
// Grapheme breaking is not decidable backwards - GB12/GB13 need the parity of
// the whole regional-indicator run, GB9c the whole conjunct sequence - so this
// backs up to a codepoint no rule can reach across and re-runs forwards. That is
// O(cluster) for ordinary text and O(run) for a line of flags, which is inherent
// rather than an implementation choice.
constexpr std::size_t prev_boundary(std::string_view text, std::size_t pos) {
	if (pos > text.size())
		pos = text.size();
	if (pos == 0)
		return 0;

	std::size_t safe = pos;
	while (safe > 0) {
		const std::size_t start = detail::prev_codepoint_start(text, safe);
		safe = start;
		if (start == 0 || !detail::is_safe_start(decode(text, start).cp))
			continue;
		const std::size_t before = detail::prev_codepoint_start(text, start);
		if (lookup(decode(text, before).cp).cluster_break != gcb::prepend)
			break;
	}

	breaker state;
	std::size_t last = safe;
	for (std::size_t i = safe; i < pos;) {
		const decoded d = decode(text, i);
		if (state.boundary_before(d.cp))
			last = i;
		i += d.length;
	}
	return last;
}

// ---------------------------------------------------------------------------
// Width
//
// UAX #11 tells implementers not to do the obvious thing: "The East_Asian_Width
// property is not intended for use by modern terminal emulators without
// appropriate tailoring on a case-by-case basis." So the tables answer with a
// CLASS, after widecharwidth's design, and a policy object resolves the class to
// a column count. Callers that want a number get one; callers that care are made
// to see that Ambiguous was a choice somebody made for them.
//
// And the width is of the CLUSTER, not the sum of its codepoints - the half of
// the problem no surveyed library solves. Summing utf8proc's per-codepoint
// widths over U+1F469 U+200D U+1F466 gives 4 where a clustering terminal renders
// 2, which is a cursor two columns from where the user can see it.
//
// The policy is a hook, not a configuration surface: #108 asks only that the
// answer not be hardcoded somewhere unreachable, because the right answer
// belongs to the terminal on the far side of the pty and changes with it. helix
// had to pin unicode-width *backwards* to stop rendering glitches; wezterm
// defaults to Unicode 9. Whatever lesh eventually negotiates - mode 2027, kitty
// text sizing, OSC 1337 UnicodeVersion - lands as a different width_policy and
// touches nothing here.
// ---------------------------------------------------------------------------

enum class width_class : std::uint8_t {
	zero,        // combining marks, controls, ZWJ: no cell of their own
	one,
	two,         // East_Asian_Width W or F, and emoji in emoji presentation
	ambiguous,   // UAX #11 A: "require additional information not contained in
	             // the character code". 138,739 codepoints; nobody can be sure.
};

struct width_policy {
	// UAX #11 Ambiguous. 1 matches a terminal in a Latin locale, which is the
	// conservative default; CJK locales widen it.
	std::uint8_t ambiguous = 1;
	// Extended_Pictographic with Emoji_Presentation=Yes. 2 is every terminal
	// since Unicode 9; 1 is what a Unicode 8-era terminal shows.
	std::uint8_t emoji_presentation = 2;
	// THE TERMINAL CLUSTERS (#410). True: a cluster is one glyph with one width,
	// as a terminal draws it with mode 2027 on - the woman-ZWJ-boy, a flag, a
	// skin-toned thumb are 2 each. False: every codepoint takes its own cells
	// and the cluster is their sum, wcswidth's answer and what Ghostty draws
	// with 2027 off (`width` in its src/build/uucode_config.zig: a combining
	// mark, ZWJ and a variation selector 0, a regional indicator and a skin
	// tone 2) - the woman-ZWJ-boy is 4, a flag 4. One byte read once per
	// non-ASCII cluster, not a call through a table: the switch costs a branch.
	bool clusters = true;

	constexpr int resolve(width_class w) const {
		switch (w) {
			case width_class::zero: return 0;
			case width_class::two: return 2;
			case width_class::ambiguous: return ambiguous;
			case width_class::one: break;
		}
		return 1;
	}
};

inline constexpr width_policy default_width_policy{};

constexpr width_class codepoint_width_class(char32_t cp) {
	const properties p = lookup(cp);
	switch (p.cluster_break) {
		case gcb::control: case gcb::cr: case gcb::lf:
		case gcb::extend: case gcb::zwj:
			return width_class::zero;
		default:
			break;
	}
	switch (p.east_asian_width) {
		case eaw::w: case eaw::f: return width_class::two;
		case eaw::a: return width_class::ambiguous;
		default: return width_class::one;
	}
}

namespace detail {

// One codepoint's cells on a terminal that does not cluster: Ghostty's `width`
// with mode 2027 off (src/build/uucode_config.zig over uucode's wcwidth).
// Emoji_Presentation first, because the skin-tone modifiers are Extend to
// UAX #29 and still two cells on their own; a regional indicator is the other
// Emoji_Presentation codepoint that is not East Asian Wide, and two cells too.
// Hangul V and T jamo join the syllable an L started, at no width of their own.
constexpr int codepoint_columns(char32_t cp, const width_policy& policy) {
	const properties p = lookup(cp);
	switch (p.cluster_break) {
		case gcb::control: case gcb::cr: case gcb::lf:
			return 0;
		default:
			break;
	}
	if (p.emoji_presentation)
		return policy.emoji_presentation;
	switch (p.cluster_break) {
		case gcb::extend: case gcb::zwj: case gcb::v: case gcb::t:
			return 0;
		default:
			break;
	}
	switch (p.east_asian_width) {
		case eaw::w: case eaw::f: return 2;
		case eaw::a: return policy.ambiguous;
		default: return 1;
	}
}

// The non-clustering width of `cluster`'s first `end` bytes: the sum.
[[gnu::noinline]] constexpr int codepoints_width(std::string_view cluster, std::size_t end,
                                                 const width_policy& policy) {
	int sum = 0;
	for (std::size_t i = 0; i < end;) {
		const decoded d = decode(cluster, i);
		sum += codepoint_columns(d.cp, policy);
		i += d.length;
	}
	return sum;
}

} // namespace detail

// cluster_width without its printable-ASCII shortcut, correct for every input.
// Out of line for the same reason as detail::next_boundary_general, and
// compared with the shortcut by the same property test.
//
// Public for a caller that has ALREADY asked is_lone_printable_ascii and been
// told no - leshper's layout walk and `surface::write`. Calling cluster_width
// there inlines a second copy of a test that cannot pass into the caller's hot
// loop, and that cost the repaint 4-6% when it was measured (#305).
[[gnu::noinline]] constexpr int cluster_width_general(std::string_view cluster,
                                                      const width_policy& policy) {
	constexpr char32_t VS15 = 0xFE0E;   // text presentation
	constexpr char32_t VS16 = 0xFE0F;   // emoji presentation

	const std::size_t end = next_boundary(cluster, 0);
	if (!policy.clusters)
		return detail::codepoints_width(cluster, end, policy);

	// THE CLUSTERING TERMINAL, which is what Ghostty draws with mode 2027 on
	// (src/unicode/grapheme.zig `graphemeWidthEffect`): the first codepoint's
	// cells, widened to two by any later codepoint that is not zero-width in a
	// cluster, by VS16 on an emoji base, narrowed by VS15 on one.
	std::size_t i = 0;
	char32_t base = 0;
	bool have_base = false;
	bool has_zwj = false, has_vs15 = false, has_vs16 = false, has_modifier = false;
	int pictographs = 0, regional_indicators = 0;
	// Every codepoint's own columns, summed: what a cluster with no emoji rule
	// below costs (#406). A conjunct (`U+0915 U+094D U+0937`) or a base with
	// a spacing mark is as wide as its spacing letters, two at most - which is
	// what libghostty (Rex, Ghostty) draws, measured cell for cell.
	int spacing = 0;

	while (i < end) {
		const decoded d = decode(cluster, i);
		if (!have_base) { base = d.cp; have_base = true; }
		const properties p = lookup(d.cp);
		if (p.cluster_break == gcb::zwj) has_zwj = true;
		if (p.cluster_break == gcb::regional_indicator) ++regional_indicators;
		// A skin-tone modifier: Extend to UAX #29, Emoji_Presentation to UTS #51.
		if (p.cluster_break == gcb::extend && p.emoji_presentation) has_modifier = true;
		if (p.extended_pictographic) ++pictographs;
		if (d.cp == VS15) has_vs15 = true;
		if (d.cp == VS16) has_vs16 = true;
		spacing += policy.resolve(codepoint_width_class(d.cp));
		i += d.length;
	}
	if (!have_base)
		return 0;

	// A regional-indicator pair is one flag, and a lone one is two cells as
	// well: uucode's wcwidth gives a regional indicator 2, which is the cell
	// count Ghostty starts the cluster with.
	if (regional_indicators >= 1)
		return policy.emoji_presentation;

	if (has_zwj && pictographs >= 2)
		return policy.emoji_presentation;

	// A skin tone asks for the emoji form of whatever it follows (UTS #51
	// section 2.4), so U+261D U+1F3FB is two cells though U+261D alone is one;
	// Ghostty widens on it as it does on VS16 (src/unicode/props_uucode.zig).
	if (has_modifier)
		return policy.emoji_presentation;

	// A variation selector is an explicit request, and it outranks the default
	// presentation of the base, which is how U+2764 U+FE0F becomes a two-column
	// heart. Either selector acts only on a base that HAS both presentations - a
	// pictograph, or a keycap base (`1`, `#`, `*`). Elsewhere it is ignored:
	// `a` U+FE0F is one column, as libghostty draws it (#406), and U+4E00
	// U+FE0E stays two.
	const properties p = lookup(base);
	const bool presentable = p.extended_pictographic || (base >= U'0' && base <= U'9')
	                         || base == U'#' || base == U'*';
	if (has_vs15 && presentable)
		return 1;
	if (has_vs16 && presentable)
		return policy.emoji_presentation;

	if (p.extended_pictographic && p.emoji_presentation)
		return policy.emoji_presentation;

	const int own = policy.resolve(codepoint_width_class(base));
	return spacing > own ? (spacing > 2 ? 2 : spacing) : own;
}

// Columns for one grapheme cluster. Given more than one cluster it measures the
// first, which keeps a caller that mis-segmented from silently getting a sum.
constexpr int cluster_width(std::string_view cluster,
                            const width_policy& policy = default_width_policy) {
	if (!cluster.empty() && is_lone_printable_ascii(cluster, 0))
		return 1;
	return cluster_width_general(cluster, policy);
}

// Columns for a run of text, cluster by cluster. Two trie lookups per codepoint,
// one pass, no allocation.
constexpr int string_width(std::string_view text,
                           const width_policy& policy = default_width_policy) {
	int total = 0;
	for (std::size_t i = 0; i < text.size();) {
		if (is_lone_printable_ascii(text, i)) {
			++total;
			++i;
			continue;
		}
		const std::size_t next = next_boundary(text, i);
		total += cluster_width(text.substr(i, next - i), policy);
		i = next;
	}
	return total;
}

} // namespace lesh::grapheme
