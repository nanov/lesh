#pragma once

#include "leshper/completion_settings.h"
#include "leshper/decoration.h"
#include "leshper/kill_store.h"
#include "leshper/panel_state.h"
#include "leshper/proposal.h"
#include "leshper/text.h"
#include "leshper/undo.h"
#include "substrate/assert.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace lesh::leshper {

// The action and keymap registries dispatch runs through, owned outside `state`
// and reached from it. Defined in keymap.h; forward-declared here because a
// state is copied and compared without ever needing to know what is in one.
class editing_context;

// How a state reaches its `editing_context`, and who frees it (#350 stage 6b).
//
// THE LIFETIME, AS BUILT. One state OWNS a context - the state `context_of`
// first built it for, or whatever a state that owned one was moved into - and
// destroys it with itself. Every COPY of a state BORROWS: it points at the same
// context and frees nothing, so copying a state does not fork the user's
// bindings (#118) and costs no allocation. A copy must therefore not outlive the
// state that owns its context. Each place lesh copies a state - the replay
// tests, and the loop's `zi` save and restore - keeps the copy inside the
// owner's lifetime.
//
// Assignment between two handles of the SAME context keeps ownership where it
// was, so `owner = copy` and `owner = std::move(copy)` (the loop's restore after
// `zi`) never free the context the owner is about to use. Assigning a
// different context releases the old one first, as a destructor would.
//
// This replaced a `std::shared_ptr`, the last one in src/, and with it the
// atomic count no single-threaded editor needed (ADR-0011).
class context_handle {
public:
	context_handle() noexcept = default;
	context_handle(const context_handle& other) noexcept : _context(other._context) {}
	context_handle(context_handle&& other) noexcept
		: _context(other._context), _owned(other._owned) {
		other._context = nullptr;
		other._owned = false;
	}
	context_handle& operator=(const context_handle& other) noexcept {
		if (_context != other._context) {
			release();
			_context = other._context;
		}
		return *this;
	}
	context_handle& operator=(context_handle&& other) noexcept {
		if (this == &other)
			return *this;
		if (_context == other._context) {
			_owned = _owned || other._owned;
		} else {
			release();
			_context = other._context;
			_owned = other._owned;
		}
		other._context = nullptr;
		other._owned = false;
		return *this;
	}
	~context_handle() { release(); }

	[[nodiscard]] editing_context* get() const noexcept { return _context; }
	[[nodiscard]] bool owns() const noexcept { return _owned; }
	explicit operator bool() const noexcept { return _context != nullptr; }
	editing_context& operator*() const noexcept { return *_context; }
	editing_context* operator->() const noexcept { return _context; }

	// A fresh default context that this handle owns (keymap.cpp).
	editing_context& make();
	// Destroys an owned context; forgets a borrowed one (keymap.cpp).
	void release() noexcept;

	friend bool operator==(const context_handle& a, const context_handle& b) noexcept {
		return a._context == b._context;
	}

private:
	editing_context* _context = nullptr;
	bool _owned = false;
};

// The counter that makes a stale async result droppable (spec §1, N-4).
//
// Bumped on every buffer mutation and on nothing else. A worker result carries
// the generation it was computed against; the editor compares and drops. A type
// of its own rather than a bare integer, so a result cannot be compared against
// a row count, a job id, or another state's counter by accident - N-4 asks that
// applying a stale result be structurally impossible, and the first structure
// that buys is not being able to name the wrong number.
class generation {
public:
	constexpr generation() noexcept = default;

	constexpr void bump() noexcept { ++_value; }
	[[nodiscard]] constexpr uint64_t value() const noexcept { return _value; }

	friend constexpr bool operator==(generation, generation) noexcept = default;

private:
	uint64_t _value = 0;
};

// ---------------------------------------------------------------------------
// The selection (A-1, F-10, spec §6.3), and the region derived from it.
// ---------------------------------------------------------------------------

// Half of the selection: an anchor and whether the region is live. The other
// half is the CURSOR, which is the head - there is no second stored position.
//
// #96's resolution, in one type: emacs's mark/point projects onto it exactly,
// vi visual projects onto it with `o` as a swap and inclusiveness as a +1
// grapheme the vi MODE applies, and helix uses it raw (a helix-mode motion
// writes `anchor := old head`, which makes noun-then-verb a keymap behaviour
// rather than a core variant). zle's `MARK`/`CURSOR`/`REGION_ACTIVE` is the
// same trio; zle's one divergence - linewise as `REGION_ACTIVE=2` - is
// information we keep in the mode, so nothing here knows about shape.
//
// The fields are private and only `state` may write them. That is the whole of
// what future-proofs multi-cursor (#96 decision 5): the primary selection is a
// scalar today and a plural accessor arrives additively, and neither is
// possible if callers poke fields.
class selection {
public:
	constexpr selection() noexcept = default;

	[[nodiscard]] constexpr position anchor() const noexcept { return _anchor; }
	[[nodiscard]] constexpr bool active() const noexcept { return _active; }

	friend constexpr bool operator==(const selection&, const selection&) noexcept = default;

private:
	friend struct state;

	position _anchor;
	bool _active = false;
};

// The derived region: exclusive half-open, in buffer positions, endpoints on
// grapheme-cluster boundaries.
//
// Exclusive to match the parser's spans and #93's decoration ranges, so that a
// selection can be handed to either without a fence-post translation at the
// boundary. Empty when `from == to`, which is what an active selection whose
// anchor sits on the cursor is - it renders as nothing and is still live.
struct region {
	position from;
	position to;

	[[nodiscard]] constexpr bool empty() const noexcept { return from == to; }

	friend constexpr bool operator==(const region&, const region&) noexcept = default;
};

// ---------------------------------------------------------------------------
// The keymap stack, and what is still a placeholder beside it.
//
// NOTHING BELOW IS A PLACEHOLDER ANY MORE. Each of the three began as a NAMED
// type with no behaviour, so that A-1's state struct already had the field the
// spec says it has and its ticket could fill a type in rather than thread a new
// member through every signature. The keymap stack was the first and stopped
// being one with #118; the pager was the second and stopped being one with
// #138; the decorations were the third and stopped being one with #141.
// ---------------------------------------------------------------------------

// The stack of keymaps dispatch runs against (A-8, F-8 to F-12, spec §6.4).
//
// NOT a placeholder any more (#118). The mode is the BASE of this stack and the
// enum that used to be a mode never existed: `set_mode` swaps `layers.front()`,
// sub-modes - visual, operator-pending, the pager, history search - are pushes
// above it, and dispatch walks top-down.
//
// It holds NAMES, not keymaps. Three things follow, and each of them is why:
// the tables themselves live in the keymap registry, which is environment
// rather than editor state; a state stays copyable and comparable for N-3's
// replay, which a pointer into a registry would not survive; and `bind`
// replacing `emacs` re-points every stack that names it, with no stack able to
// outlive the table it points into.
//
// It holds ENCODED KEY BYTES for the held prefix, not key events, which is what
// lets this type live here rather than in keymap.h: event.h includes this file,
// so a member of type `std::vector<key_event>` would close a cycle. The
// encoding is keymap.h's `encode_key` - a canonical six bytes per symbolic key
// event, not a terminal's bytes.
struct keymap_stack {
	// Base first. `layers.front()` is the mode; everything above it is a push.
	// Default-constructed to emacs, which is what every state in leshper meant
	// before there was anything else to mean.
	tl::vector<tl::small_string> layers{tl::small_string(default_mode)};

	// The prefix being held while something longer might still arrive (F-5).
	// Encoded key events, empty when nothing is held.
	tl::small_string pending;

	// WHEN the hold resolves, and the whole of F-5's "take a deadline, do not own
	// a clock" in one member. leshper never calls a clock: the loop, which read
	// the bytes and therefore knows when they arrived, hands the instant in and
	// asks for it back to arm its poll timeout. The same steady_clock instant
	// decode.h calls `input_instant`, spelled out so this header need not include
	// the decoder. Unset when nothing is held, or when a hold began on a path
	// that had no instant to give (a test, or the replay harness - both of which
	// resolve the hold by pressing the next key instead).
	std::optional<std::chrono::steady_clock::time_point> hold_deadline;

	// ESC HAS RUN ALREADY, and is held for a second one (#539): the two together are
	// bound, and nothing else that begins with it. What vi's insert mode had then: the
	// second Esc runs there, as if the first had not left it.
	bool escape_ran = false;
	bool escape_left_insert = false;
	std::size_t escape_cursor = 0;

	// zle's `viopp`, written down (#117 decision 6): the verb stores itself here
	// and pushes the operator-pending keymap; the next motion runs with extend
	// semantics; dispatch pops, invokes this, and clears. Empty means none.
	// Helix mode never sets it - its verbs read the always-present selection.
	tl::small_string pending_operator;

	// The COUNT a digit action has accumulated and dispatch has not yet handed
	// to anything (#99: counts that multiply, `d2w` and `3dd`).
	//
	// Here rather than in the vi module for the same reason `pending_operator`
	// is here: it is dispatch state, read and cleared by the loop's own turn,
	// and a mode swap has to be able to drop it. It is also not vi's alone -
	// emacs's `universal-argument` is the identical mechanism under another
	// name, which is why the ABI door onto it (`lesh_numeric_argument_set`) is
	// spelled in neither paradigm's vocabulary.
	//
	// An integer pair rather than an accumulating string, because this is the
	// keystroke path and a digit must not allocate.
	std::int64_t pending_count = 0;
	bool has_pending_count = false;

	// The mode every state starts in.
	static constexpr std::string_view default_mode = "emacs";

	[[nodiscard]] std::string_view mode() const noexcept {
		return layers.empty() ? std::string_view{} : std::string_view{layers.front()};
	}

	// A full mode switch: the base is replaced and everything pushed above it
	// goes with it.
	//
	// Dropping the pushes is the decision. A sub-mode is a modifier ON a mode -
	// visual over vi_command, operator-pending over the map whose verb pushed it -
	// and leaving one stranded over a base it was never pushed onto would shadow
	// the new mode with bindings that no longer mean anything. `i` from visual
	// mode lands in insert mode, not in visual-over-insert.
	void set_mode(std::string_view name) {
		layers.clear();
		layers.emplace_back(name);
		clear_hold();
		pending_operator.clear();
		clear_count();
	}

	// A sub-mode arrives (visual, operator-pending, the pager, history search).
	void push(std::string_view name) {
		layers.emplace_back(name);
		clear_hold();
	}

	// Pops the topmost sub-mode. False - and nothing happens - at the base: a
	// mode is not something one can pop out of, only something one swaps.
	bool pop() {
		if (layers.size() <= 1)
			return false;
		layers.pop_back();
		clear_hold();
		return true;
	}

	[[nodiscard]] bool holding() const noexcept { return !pending.empty(); }

	void clear_hold() noexcept {
		pending.clear();
		hold_deadline.reset();
		escape_ran = false;
	}

	void clear_count() noexcept {
		pending_count = 0;
		has_pending_count = false;
	}

	friend bool operator==(const keymap_stack&, const keymap_stack&) noexcept = default;
};

// ---------------------------------------------------------------------------
// What `.` repeats (#99 answer 4, spec §6.5): the last change, recorded as the
// keys that made it.
//
// THE DEPARTURE, AND THE ARGUMENT. #99 writes the record as "(action name,
// count)". That is not enough for the four things #99's own resolution names as
// having to repeat: `dw`, `x`, `dd`, `diw`. Three of those four are TWO OR THREE
// dispatches - an operator that pushes, a count, a motion or a text object, and
// then the operator run by dispatch on the region - so there is no single
// (action, count) that is the change. What there is, is the KEY SEQUENCE, which
// is one thing for all four, and which F-7 already has a door for: a replay is
// `lesh_push_input` of what was typed, read back through the keymap exactly as
// though the user had typed it again. vim's `.` is literally this.
//
// So the record is the typed text of the sequence, plus the two questions that
// decide whether replaying it HERE would mean what it meant THERE:
//
//   `mode_changed` - the change also left the mode it was made in. That is what
//   an insert-carrying change looks like from dispatch's side: `ciw` deletes and
//   lands in insert mode, and replaying the keys alone would delete and then sit
//   waiting for text nobody is about to type. #99's "an insert-carrying last
//   change makes `.` a no-op" is this bit, and dispatch can see it without
//   knowing what an insert mode is.
//
//   `mode` - the mode base the sequence began in. This is what keeps the letters
//   of an insert-mode word out of the record's way: typing `foo` in insert mode
//   IS three buffer changes, and each is recorded, but each is recorded as having
//   been made in `vi_insert`, so `.` pressed in `vi_command` declines them.
//
// `typable` is the honest limit of the mechanism: F-7's door carries BYTES, so a
// sequence containing a key that types nothing - `<Up>`, `<C-w>` - cannot be
// pushed back through it. Such a change is recorded and marked unreplayable
// rather than half-replayed.
//
// Paradigm-neutral by construction: nothing here names vi, and helix's `.` -
// when helix mode arrives - reads the same record.
struct change_replay {
	// --- The sequence being typed now ------------------------------------
	tl::small_string in_progress;
	tl::small_string started_in;
	bool in_progress_typable = true;
	// The stack depth the sequence began at. What makes "is the machine still
	// mid-command" answerable without dispatch knowing what a mode is: a layer
	// pushed DURING the sequence (`f` waiting for its target character) is the
	// command asking for more input, where a layer that was already there
	// (visual mode, which one sits in) is not.
	std::size_t in_progress_depth = 1;

	// --- The last completed change ---------------------------------------
	bool present = false;
	tl::small_string keys;
	tl::small_string mode;
	bool mode_changed = false;
	bool typable = false;

	[[nodiscard]] bool recorded() const noexcept { return present; }

	// Whether replaying the record in `current_mode` would mean what it meant.
	[[nodiscard]] bool replayable(std::string_view current_mode) const noexcept {
		return present && typable && !mode_changed && mode == current_mode;
	}

	// A new sequence begins. `clear()` rather than assignment on the accumulator
	// keeps the capacity it grew to, so a steady state of `x x x` allocates once.
	void begin(std::string_view in_mode, std::size_t depth) {
		in_progress.clear();
		started_in.assign(in_mode);
		in_progress_typable = true;
		in_progress_depth = depth;
	}

	// The sequence is over and was a change: it is what `.` types again.
	void complete(std::string_view mode_now) {
		present = true;
		keys.assign(in_progress);
		mode.assign(started_in);
		mode_changed = mode_now != started_in;
		typable = in_progress_typable;
		abandon();
	}

	// The sequence is over and was not a change. Everything the accumulator held
	// goes back to its default, not just the keys: two states that are both
	// between commands must COMPARE equal (N-3), and a leftover "the last
	// sequence started in emacs" would make a state that had pressed a key
	// differ from one that had not.
	void abandon() {
		in_progress.clear();
		started_in.clear();
		in_progress_typable = true;
		in_progress_depth = 1;
	}

	friend bool operator==(const change_replay&, const change_replay&) noexcept = default;
};

// Namespaced annotations anchored to buffer positions (A-7) - NOT a placeholder
// any more (#141). The type is `decoration.h`'s, which this file includes: the
// spans #93's reactors emit with interned semantic style ids, and the virtual
// text #133's autosuggester draws beyond the end of what was typed. It lives in
// its own header because the normalization that turns nested spans into the
// sorted, disjoint list the renderer walks wants a translation unit, and this
// header is included by nearly everything in leshper.

// ---------------------------------------------------------------------------
// The pager (#138, F-28 to F-30, spec §6.9). NOT a placeholder any more.
//
// ONE PAGER, THREE CLIENTS (#137's resolution): tab completion, history search
// (F-32) and the autosuggestion candidate view are the same surface with the
// same keymap over the same list. Nothing below names any of the three, which
// is what makes that true rather than aspirational - a client fills the list,
// says which span of the buffer an accepted candidate replaces, and commits.
// ---------------------------------------------------------------------------

// What a candidate IS, in `ls -F`'s vocabulary, and the whole of v1's
// description (#137 decision 3: "a kind marker as the only description").
//
// The kind decides two things and only two: the one-character marker drawn
// after the candidate, and what an accepted candidate is followed by. A richer
// description column is recorded as later work and arrives as a FIELD on the
// candidate, not as a change here.
//
// `plain` and `word` are both marker-less and differ only in the second
// question. A history line is `plain` - it replaces the buffer and nothing
// trails it; a command name, an option or a variable is `word`, and a space
// follows, because the next thing the user types is an argument. That
// distinction is the reason the enum is not simply the file-type set.
//
// `file` (#229) is an ORDINARY FILE, and it exists because `word` conflated
// TYPE with TRAILER: a completed file argument closes with a space exactly as
// a variable does, but only the file is something the FILE PALETTE colours -
// `*.ext` first, `fi` after - and the renderer needs the two told apart to
// colour one and never the other. Marker-less like `word`, space-trailed like
// `word`, file-shaped for colour like the three marked kinds.
//
// Numbered explicitly and appended to, never reordered: the ABI's
// LESH_PAGER_* constants are these numbers (registry.cpp static_asserts it).
enum class pager_kind : std::uint32_t {
	plain = 0,       // no marker, nothing trails it
	word = 1,        // no marker, a space trails it
	directory = 2,   // `/`, and a `/` trails it
	executable = 3,  // `*`, a space trails it
	symlink = 4,     // `@`, a space trails it
	file = 5,        // no marker, a space trails it, wears the file palette
};

struct pager_candidate {
	// What is SHOWN and what is inserted, before the kind's trailing byte. The
	// bare name: the completer hands `bin`, not `bin/`, and the kind says the
	// rest. Two spellings of the same candidate would otherwise disagree the
	// first time one of them was filtered.
	tl::small_string text;
	pager_kind kind = pager_kind::plain;
	// The header the candidate is listed under (#371), a `pager_group`; 0 is
	// none. Set by a completer only while `groups` is on, and the list arrives
	// sorted by it, so a group is one contiguous run.
	std::uint8_t group = 0;
	// Which table the name came from (#381), a `pager_origin`: what the
	// popup's kind letter and detail say. Set by the completer whatever the
	// settings, because it costs a byte of padding and no sort.
	std::uint8_t origin = 0;
	// The candidate's match spans (#381, ADR-0023 B14): a run of the owner's
	// span vector - `pager_state::spans` here, `completion_result::spans` in
	// the completer. Filled only for the popup.
	std::uint16_t span_count = 0;
	std::uint32_t first_span = 0;
	// THE CANDIDATE'S DESCRIPTION (#308, #381): a run of the owner's text arena
	// - `pager_state::descriptions` here, `completion_result::descriptions` in
	// the completer - `description_length()` bytes from `description_at()`.
	// Zero is none. The popup's `description` column and its documentation
	// window read it; a source that knows what a name does fills it.
	//
	// PACKED INTO ONE WORD: the offset in the high 22 bits, the length (at most
	// 1023 bytes) in the low 10. One word sits in what was the row's tail
	// padding; two fields grew every candidate by 8 bytes, and every Tab
	// copies and sorts the whole list - +2.9% instructions on Tab after `gi`,
	// a path no source describes. The static_assert below holds the size.
	std::uint32_t description = 0;

	static constexpr std::uint32_t kDescriptionLengthBits = 10;
	static constexpr std::size_t kDescriptionMaxLength = (std::size_t{1} << kDescriptionLengthBits) - 1;
	static constexpr std::size_t kDescriptionMaxOffset =
		(std::size_t{1} << (32 - kDescriptionLengthBits)) - 1;

	[[nodiscard]] std::size_t description_at() const noexcept {
		return description >> kDescriptionLengthBits;
	}
	[[nodiscard]] std::size_t description_length() const noexcept {
		return description & kDescriptionMaxLength;
	}
	// The run [at, at + length). `length` is clipped to the most one word
	// holds, and the caller appends that many bytes. False, and no
	// description, for an empty run or an offset past what the word holds.
	bool set_description(std::size_t at, std::size_t& length) noexcept {
		if (length > kDescriptionMaxLength)
			length = kDescriptionMaxLength;
		if (length == 0 || at > kDescriptionMaxOffset) {
			description = 0;
			length = 0;
			return false;
		}
		description = static_cast<std::uint32_t>((at << kDescriptionLengthBits) | length);
		return true;
	}

	friend bool operator==(const pager_candidate&, const pager_candidate&) noexcept = default;
};

// The row is the name and 16 bytes, as it was before descriptions (#308).
static_assert(sizeof(pager_candidate) == sizeof(tl::small_string) + 16);

// Where a candidate's name came from (#381): numbered as the ABI's
// LESH_PAGER_ORIGIN_* constants, appended to and never reordered.
enum class pager_origin : std::uint8_t {
	none = 0,
	command = 1,   // an external command on `$PATH`
	builtin = 2,
	function = 3,
	alias = 4,
	variable = 5,
	option = 6,    // an option of the command being completed (#308)
	branch = 7,    // a git branch or remote (#308)
	danger = 8,    // marked as one to take care with, a make target (#407)
};

// The pager's whole state (F-28: candidates, selection, scroll).
//
// THERE IS NO FILTER AND NO SECOND LIST (#230, retiring F-29). What the user
// types over an open pager edits the BUFFER through the ordinary `self_insert`
// floor, and the client re-runs itself over the grown token - so the one list
// below is always exactly what the client last offered, and `selected` indexes
// it directly. The retired shape was a `filter` string plus a `matching` index
// vector narrowing `candidates`; it died because the filter had no visible
// representation, and the screen and the buffer silently disagreed until an
// accept.
//
// IN THE REPLAY COMPARE, CANDIDATES INCLUDED, and that is the deliberate answer
// N-3 asks for. `decorations` is compared-always-equal because a reactor's
// output arrives asynchronously and the loop applies it whenever it lands;
// this list does not. §6.9 decision 2 makes v1 completion SYNCHRONOUS on the
// loop thread - the list is written by an action, inside the turn the key
// started, exactly like a buffer edit - and everything a turn of the machine
// writes is what a replay compares. A replayed session that offered a different
// list offered a different pager, and the one component the comparison could
// not see would be the newest one.
struct pager_state {
	// Everything the client offered, in the order it offered it.
	tl::vector<pager_candidate> candidates;

	// Into `candidates`.
	std::size_t selected = 0;

	// The first grid row shown. A HINT rather than the answer: the renderer
	// clamps it and overrides it when the selection would fall outside, which is
	// what makes a resize need no reflow here (#123's argument, kept). It is
	// still stored, because it is where an explicit page-scroll writes and
	// because what a key did to the pager belongs in the replay compare.
	std::uint16_t scroll_row = 0;

	// Whether the pager is SHOWING. False while a client is filling it, and
	// false after F-30 inserted a common prefix instead of opening.
	bool open = false;

	// OPEN WITH NOTHING SELECTED (#371, #381): a `list` menu, a `popup` with
	// `preselect = false`, what a folder holds, and a list typed at, until a move
	// picks an entry.
	bool unselected = false;

	// THE POPUP'S ENTER RULE (#381, ADR-0023 B6): set by the first move, and by
	// the completion key that opened it on a row. Under
	// `enter = "moved"` an Enter on a popup nobody moved in runs the line.
	bool moved = false;

	// `complete_enter`, copied from the settings when the popup opens.
	complete_enter enter = complete_enter::moved;

	// THE POPUP OPENED BY ITSELF (#453). It holds no layer until the host has
	// drawn it (`give_automatic_popup_its_keys`): a key typed before that was not
	// typed at a popup, and is the line's whatever it is. Then it holds
	// `pager_auto`, which lets every key but the ones that enter or close it
	// through; entered, it holds `pager`, as a popup Tab opened does.
	bool automatic = false;
	// It is a KEY'S all the same (#457): Tab put in what the names have in common
	// and opened it. So it lives with `auto` off, has its keys from the start -
	// `pager`'s, or `pager_auto`'s with `preselect` off and after typing - and is
	// asked about again as Tab asks.
	bool by_key = false;
	// Opened by this very event, whose edit is not the word moving on.
	bool opening = false;

	// THE ROW IT IS ON STANDS IN THE LINE, as in zsh's menu and in fish: a
	// completion's list, where a move writes the row over the last one. False for
	// a `list` menu and for every other client.
	bool writes = false;
	// It does now, over `[replace_from, replace_to)`, and the line was `line`
	// when it was written.
	bool written = false;
	generation line{};
	// All of that is ONE undo step, the last one: a swap replaces it, Escape takes
	// it back. False where the row is what was typed, and nothing changed.
	bool stepped = false;
	// It lists what the folder lesh has just put into the line holds, on no row.
	bool folder = false;

	// An automatic popup whose word has moved on from its list, where the list
	// could not follow at once (#457): it is the last word's until the pause ends
	// or a key moves into it.
	bool stale = false;

	// THE LIST AS IT WAS GATHERED (#457), while `candidates` holds the part of it
	// that matches the word as it is now: `held` in the order it was offered,
	// with a hole where a candidate is in `candidates`, and `rows[i]` the hole
	// `candidates[i]` came from. So a letter and a Backspace each move rows
	// between the two and copy no text. Both empty until the first of them.
	tl::vector<pager_candidate> held;
	tl::vector<std::uint32_t> rows;
	// The host's name for that answer; 0 for a list it cannot filter.
	std::uint64_t answer = 0;
	// This list took the place of one on the screen for the same word: the popup
	// stays on the side of the line it is on.
	bool stays = false;

	// The candidates' match spans, each candidate a run of it (`first_span`,
	// `span_count`). Empty unless the popup asked for them.
	tl::vector<panel_span> spans;

	// The candidates' descriptions, each candidate a run of it
	// (`pager_candidate::description`).
	tl::small_string descriptions;

	// THE LINKS' DIRECTORY (OSC 8, #410): the absolute directory the path
	// candidates are names in, set from the completion that filled the pager;
	// empty for no links.
	tl::small_string link_directory;

	// The titles of the groups from LESH_PAGER_GROUP_OWN on (#407), a line each.
	tl::small_string group_titles;

	// How the selection behaves, copied from the completion settings when a
	// COMPLETION fills the pager; every other client gets `select`.
	complete_menu menu = complete_menu::select;

	// THE MENU AN ACTION ASKED FOR (#381): `complete_popup` opens the popup
	// whatever `menu` the settings name. 0 is none, else a `complete_menu` plus
	// one. Kept across a re-list (`lesh_pager_open` over an open pager), and
	// dropped with everything else when the pager closes.
	std::uint8_t forced_menu = 0;

	// The span an accepted candidate replaces. The client's, set at open: the
	// token under the cursor for completion, the whole buffer for history
	// search, `[cursor, cursor)` for a suggestion.
	position replace_from;
	position replace_to;

	[[nodiscard]] bool showing() const noexcept { return open && !candidates.empty(); }

	void clear() {
		candidates.clear();
		selected = 0;
		scroll_row = 0;
		open = false;
		unselected = false;
		moved = false;
		enter = complete_enter::moved;
		automatic = false;
		by_key = false;
		opening = false;
		writes = false;
		written = false;
		line = generation{};
		stepped = false;
		folder = false;
		stale = false;
		held.clear();
		rows.clear();
		answer = 0;
		stays = false;
		spans.clear();
		descriptions.clear();
		link_directory.clear();
		group_titles.clear();
		menu = complete_menu::select;
		forced_menu = 0;
		replace_from = position{};
		replace_to = position{};
	}

	friend bool operator==(const pager_state&, const pager_state&) noexcept = default;
};

// The description `one` carries in `pager`'s arena; empty for none.
[[nodiscard]] inline std::string_view description_of(const pager_state& pager,
                                                     const pager_candidate& one) noexcept {
	const std::string_view all = pager.descriptions;
	if (one.description == 0 || one.description_at() >= all.size())
		return {};
	return all.substr(one.description_at(), one.description_length());
}

// Input delivered but not yet consumed (A-1, F-7).
//
// Today it holds only what lesh code injected (zle's `zle -U`), because that is
// this ticket's one producer. The other producer is F-5's incremental decoder -
// a codepoint may arrive split across reads and the tail waits here for the
// rest. That half is a later ticket: map #82 carries input decoding as fog,
// unblocked by #97's terminal floor.
struct pending_input {
	tl::small_string injected;

	[[nodiscard]] bool empty() const noexcept { return injected.empty(); }

	friend bool operator==(const pending_input& a, const pending_input& b) noexcept {
		return a.injected == b.injected;
	}
};

// ---------------------------------------------------------------------------

// Where Up/Down are in the history (#253): the editor's half of a walk whose
// entries are the host's (`want_history`, effect.h).
//
// `active` from the first Up that found something until the line is EDITED or
// ACCEPTED; `index` 0 is the draft, 1 the newest entry. `landed` is the
// generation the last move left the buffer at, and an edit is any generation
// that is not it - one comparison, no hook in every editing action. Walking back
// down to the draft keeps the walk active, so a second Up reads the same held
// snapshot instead of a newer one (#253's stable walk).
struct history_walk {
	bool active = false;
	std::size_t index = 0;
	tl::small_string draft;
	generation landed;

	// A fresh line. Keeps the draft's capacity, so the next walk's first Up
	// costs no heap for a line no longer than this one.
	void end() noexcept {
		active = false;
		index = 0;
		draft.clear();
	}
};

// ---------------------------------------------------------------------------
// The picker (#251): Ctrl-R's history search and `zi`'s directory list.
//
// THE STATE OF THE TWO PICKER PANELS (ADR-0023 step 4, #381). Ctrl-R opens the
// `history` panel and `zi` the `directories` panel; both are definitions in the
// panel registry, drawn by the panel core and driven by the panel verbs. Their
// slot is HERE rather than in `state::panels` because their rows come through
// `want_picker` - one text per row, the host's #251 lane - and this is the
// state that lane fills. `definition` says which of the two is open, `options`
// the option set it was opened with. The split below is the panel slot's.
//
// A QUERY THE EDITOR OWNS OVER ROWS THE HOST OWNS. The user types into
// `query` - a line of its own, not the buffer, so the command line being typed
// is untouched until something is accepted and Esc has nothing to restore - and
// every change to it, or to `filter`, or a selection that leaves the window,
// asks the host for the rows again (`want_picker`, effect.h). The host holds
// ONE snapshot for the whole session of the picker and answers a WINDOW of its
// match list: `rows[0]` is match number `first`, and `total` is how many there
// are. The editor copies the window it is shown, never the whole list, so a
// keystroke over 100k entries copies at most a screenful.
//
// NOTHING HERE NAMES HISTORY. `source` is a number the host interprets
// (LESH_PICKER_HISTORY today; `zi`'s directories next), `filter` is an index
// into whatever filters that source has, and `label` is the host's own words
// for it - "global", "session", "directory" are history knowledge and live on
// the host's side.
// ---------------------------------------------------------------------------

// A matched span of one row: half-open byte offsets into that row's text.
struct picker_span {
	std::uint32_t start = 0;
	std::uint32_t end = 0;

	friend bool operator==(const picker_span&, const picker_span&) noexcept = default;
};

// One row of the window. Its spans are a run of `picker_state::spans`, so a
// row is one string and two integers and the window's spans are one vector.
//
// THE FACTS (ADR-0023 step 5) are copied only when the open's options asked
// for them (`picker_fact_mask`): Ctrl-R's plain list never does, and its rows
// stay a string and two integers' worth of work.
struct picker_row {
	tl::small_string text;
	std::uint32_t first_span = 0;
	std::uint32_t span_count = 0;
	std::int64_t time = 0;          // unix seconds; 0 unknown
	std::int64_t duration_ms = -1;  // -1 unknown
	std::int32_t status = 0;
	bool has_status = false;
	bool own = false;               // this session's
	tl::small_string path{};
	tl::small_string time_text{};

	friend bool operator==(const picker_row&, const picker_row&) noexcept = default;
};

struct picker_state {
	bool active = false;
	// The panel definition this picker is (`history`, `directories`); 0 for
	// none, which draws as either - the two look the same.
	std::uint32_t definition = 0;
	panel_options options;
	std::uint32_t source = 0;
	std::uint32_t filter = 0;
	tl::small_string query;
	// Byte offset into `query`, on a grapheme boundary.
	std::size_t cursor = 0;
	// The view (ADR-0023 step 5): 0 the list, 1 the history panel's Inspect.
	std::uint16_t view = 0;

	// The host's last answer: its words for the filter, the window and the
	// count. Rows and spans are REUSED across answers - assigned into, never
	// rebuilt - so a keystroke that refills the window allocates nothing once
	// the window has held rows as long as these.
	tl::small_string label;
	// The filter's short name (`GLOBAL`) and the clock the ages are against,
	// when the answer carried them.
	tl::small_string mode;
	std::int64_t now = 0;
	tl::vector<picker_row> rows;
	std::size_t row_count = 0;   // rows in use; `rows` may hold more, idle
	tl::vector<picker_span> spans;
	std::size_t first = 0;
	std::size_t total = 0;

	// The selected match, as an index into the WHOLE list (0 = best).
	std::size_t selected = 0;

	// Bumped by every change a repaint must show - query, cursor, rows,
	// selection - so the commit can ask for a repaint without comparing
	// contents (the pager's #214 rule, one integer instead of four).
	std::uint64_t revision = 0;

	// Which host answer the label, rows, spans, window and count are: a
	// process-wide number `ask_picker` takes for each one, so the layout copies
	// the rows into its panel window only when they changed - a Down inside the
	// window repaints from the copy it has. 0 is "not from an answer" (a caller
	// that wrote the rows itself), which is copied every paint.
	std::uint64_t answer = 0;

	// The row of the window the selection is on, or `row_count` when it is not
	// in the window (which a settled picker never is).
	[[nodiscard]] std::size_t selected_row() const noexcept {
		return selected >= first && selected - first < row_count ? selected - first : row_count;
	}

	// Closed. Keeps every capacity, so the next Ctrl-R's first answer reuses
	// what this one grew.
	void end() noexcept {
		active = false;
		definition = 0;
		options = panel_options{};
		source = 0;
		filter = 0;
		query.clear();
		cursor = 0;
		view = 0;
		label.clear();
		mode.clear();
		now = 0;
		row_count = 0;
		spans.clear();
		first = 0;
		total = 0;
		selected = 0;
		answer = 0;
		++revision;
	}

	// The INPUT half, for N-3: what the user typed and chose is replayed and
	// compared; the rows are the host's snapshot - environment, like `walk`'s
	// index - and are not.
	friend bool operator==(const picker_state& a, const picker_state& b) noexcept {
		return a.active == b.active && a.definition == b.definition && a.options == b.options
		    && a.source == b.source && a.filter == b.filter && a.query == b.query
		    && a.cursor == b.cursor && a.view == b.view;
	}
};

// The one editor state (A-1).
//
// Explicit and whole: no editor state in globals. That is the thing zle got
// wrong - `zsh Src/Zle/zle.h` scatters it across globals - and fish got right
// with `reader_data_t`. Everything a turn of the state machine may read or
// write is reachable from here, which is what lets a test build a state, feed
// it events and assert on the result with no terminal anywhere (A-2, N-3).
//
// Copyable and comparable, both for N-3: a recorded event sequence replayed
// against a fresh state must produce a state EQUAL to the first run's, and
// equality has to be one operator over every field rather than a comparison of
// whichever fields a test remembered to check.
struct state {
	text_buffer buffer;
	position cursor;
	keymap_stack keymaps;
	// What the reactors have said about the buffer, applied (#93, #141). The
	// loop writes it in `take_batch` under the generation drop rule, and
	// `lay_out` reads it: this is the whole of the highlighter's and the
	// autosuggester's visible output.
	//
	// DERIVED, AND DELIBERATELY OUT OF `operator==` - see the argument there.
	decorations marks;
	// The OTHER half of the same applied batches (#133, #144): what an accepting
	// action would put in the buffer, which nothing paints. Written by the same
	// applier as `marks`, dropped by the same dismissal, and cleared with it at
	// the line boundary - they are two halves of one thing and giving them two
	// owners is how they drift apart. Out of `operator==` for `marks`'s reason.
	applied_proposals proposals;
	// The last frame did not show the whole suggestion, because an open list hid
	// some of it (`layout::rest_hidden`). The loop's, and out of `operator==`.
	bool suggestion_hidden = false;
	pending_input pending;
	pager_state pager; // #138
	generation gen;
	undo_history undo;

	// Up/Down's position in the history (#253). OUT OF `operator==` for
	// `marks`'s reason: what an index means is the host's snapshot, which is
	// environment, not input - the buffer a recall produced is compared, the
	// walk that produced it is not.
	history_walk walk;

	// The cursor went behind the blank that stood behind a completed name, where
	// lesh would have added one: to `on_blank_at` in the line `on_blank_line`. That blank is what
	// parts the name from the next word, so what is typed here gets one of its own
	// (`lesh_name_blank`). Out of `operator==`: the completion's doing.
	bool on_blank = false;
	generation on_blank_line{};
	position on_blank_at;
	// Text that goes in at `at` wants that blank of its own behind it.
	[[nodiscard]] bool wants_blank_behind(position at) const noexcept {
		return on_blank && on_blank_line == gen && on_blank_at == at;
	}

	// Ctrl-R's picker (#251). Its input half is in `operator==`; see the type.
	picker_state picker;

	// The open panels (ADR-0023, #381): the input half compared, the host's
	// row windows not - the picker's split, see the type.
	panel_set panels;

	// The one kill store (#99 answer 3, spec §6.5): emacs's kill ring and vi's
	// unnamed register, keyed, with the unnamed key as the default.
	//
	// EDITOR STATE, not environment, and that is the decision. It goes here
	// beside the undo history rather than into `editing_context` because it is
	// something a TURN of the machine writes - `dw` puts text in it - and because
	// N-3's replay compares states: a recorded session that killed and then put
	// must reproduce what was put, and a store living in the shared environment
	// would be invisible to that comparison. It outlives a line for the same
	// reason the loop's state does: the loop clears the buffer at accept and
	// keeps the state, so `dd` on one line and `p` on the next reach the same
	// entry.
	kill_store kills;

	// What `.` repeats, and the in-progress half dispatch accumulates into.
	change_replay repeat;

	// The terminal size the last resize event reported. Here rather than in the
	// renderer because A-3 delivers resize as an event on the ordinary input path
	// and the state machine needs somewhere to put it. Reflow (F-38) belongs to
	// the renderer, which does not exist yet.
	uint16_t columns = 0;
	uint16_t rows = 0;

	// The environment dispatch runs through: the action registry (#110), the
	// keymap registry (#118), and the loop-side dispatcher over both.
	//
	// REACHED, not owned by value, and not a global. A registry is what the user
	// has bound and registered - environment, not editor state - so copying a
	// state must not fork it and N-3's equality must not compare it. The state
	// that built it owns it and its copies borrow it; `context_handle` above has
	// the lifetime rule. Null until the first dispatch, which builds the default
	// environment.
	context_handle context;

	// --- The selection (spec §6.3) ------------------------------------------
	//
	// Methods, not a field, and that is the decision rather than a style: #96's
	// answer to multi-cursor is access discipline. Every read and every write
	// goes through here, so the day the primary selection becomes one of several
	// these bodies change and no call site does.

	[[nodiscard]] bool selection_active() const noexcept { return _selected.active(); }
	[[nodiscard]] position selection_anchor() const noexcept { return _selected.anchor(); }

	// The region, derived: `active ? [min(anchor, cursor), max(anchor, cursor)) : none`.
	//
	// Derived rather than stored, because a stored pair is a pair that can
	// disagree with the cursor - and the cursor moves on every motion, which is
	// exactly when helix says the selection moved too.
	[[nodiscard]] std::optional<region> selection_range() const noexcept {
		if (!_selected.active())
			return std::nullopt;
		const position at = _selected.anchor();
		return at <= cursor ? region{at, cursor} : region{cursor, at};
	}

	// Starts a selection: anchor here, region live. The cursor is untouched -
	// it is the head, and the caller is about to move it.
	void set_anchor(position at) noexcept {
		assert_on_boundary(at);
		_selected._anchor = at;
		_selected._active = true;
	}

	// Deactivates the region and KEEPS the anchor.
	//
	// Emacs's mark outliving `deactivate-mark` is the reason the model is an
	// anchor plus a flag rather than an optional position: `C-x C-x` after the
	// region has gone inactive still has somewhere to go. Nothing in leshper
	// exercises that yet; the primitive is what #96 decided, not a subset of it.
	void drop_selection() noexcept { _selected._active = false; }

	// vi visual's `o`, and helix's `;`-family flip: the head becomes the tail.
	// Unconditional, because swapping an inactive pair is a no-op a caller
	// should not have to guard.
	void swap_anchor_and_cursor() noexcept {
		std::swap(_selected._anchor, cursor);
	}

	// Both halves at once. The undo restore and the ABI commit are its callers:
	// each has an anchor AND a flag to put back, and doing it in two calls would
	// leave a turn of the loop looking at half a restored selection.
	void set_selection(position at, bool active) noexcept {
		assert_on_boundary(at);
		_selected._anchor = at;
		_selected._active = active;
	}

	// Moves the anchor and leaves `active` alone. The marker rules in
	// `apply_edit` are the one caller: an edit relocates the anchor, it never
	// decides whether a region is live.
	void move_anchor(position to) noexcept {
		assert_on_boundary(to);
		_selected._anchor = to;
	}

	// One step of history, through the state (F-4, spec §6.3): text, cursor AND
	// selection go back together.
	//
	// Here rather than at each call site because the alternative is every caller
	// of `undo.undo` remembering to restore two more things - and the caller that
	// forgets leaves the anchor pointing into text that no longer exists. The
	// history itself still takes the pieces by reference and still knows nothing
	// about `state`, which is what keeps it testable against a bare buffer.
	bool undo_one() {
		if (!undo.undo(buffer, cursor, _selected._anchor, _selected._active))
			return false;
		assert_on_boundary(_selected._anchor);
		return true;
	}

	bool redo_one() {
		if (!undo.redo(buffer, cursor, _selected._anchor, _selected._active))
			return false;
		assert_on_boundary(_selected._anchor);
		return true;
	}

	// N-3's equality: one operator over every field a replay must reproduce,
	// rather than a comparison of whichever fields a test remembered to check.
	//
	// `marks` IS NOT IN IT, nor is `proposals` - the two halves of one applied
	// batch, in or out together - and that is a decision rather than an omission.
	//
	// N-3 replays a RECORDED EVENT SEQUENCE against a fresh state and demands an
	// equal state at the end. Decorations are not in that sequence: they are what
	// a reactor computed, on its own fiber, against a snapshot - and whether the
	// answer had come back by the time the last recorded event was consumed is a
	// matter of scheduling. Two
	// runs of the same recording can differ in `marks` while agreeing on every
	// byte the user typed and every byte the buffer holds, so comparing them
	// would make N-3's guarantee a race. Worse, the answers themselves are a
	// function of things the recording does not carry: `$PATH`, the filesystem,
	// and which functions the shell has defined (#135). A replay on another
	// machine paints a different picture of the same line, correctly.
	//
	// #118 kept the registries out for the neighbouring reason - they are
	// ENVIRONMENT, reached through `editing_context` rather than owned - and this
	// is the same boundary approached from the other side: `marks` is owned here,
	// because a turn of the loop writes it and it must travel with a copied
	// state, but it is DERIVED from environment and not from input. What
	// `operator==` compares is what the typed input determines.
	//
	// `decorations::operator==` still exists, and so does
	// `applied_proposals::operator==`, so a test that wants to assert on what was
	// applied compares them directly and says so - which is what the decoration
	// and proposal tests do.
	friend bool operator==(const state& a, const state& b) noexcept {
		return a.buffer == b.buffer && a.cursor == b.cursor && a._selected == b._selected
		    && a.keymaps == b.keymaps && a.pending == b.pending
		    && a.pager == b.pager && a.picker == b.picker && a.panels == b.panels && a.gen == b.gen && a.undo == b.undo
		    && a.kills == b.kills && a.repeat == b.repeat
		    && a.columns == b.columns && a.rows == b.rows;
	}

private:
	// F-3's invariant on the anchor, the same discipline the cursor is held to:
	// an endpoint of a region sits ON a cluster, never inside one. Debug-only,
	// and deliberately asked of the BUFFER rather than of #108's segmenter
	// directly - the buffer is the one thing that knows how positions map onto
	// bytes, and when text.h's stepping becomes grapheme-wise this assertion
	// tightens with it instead of having to be found and edited. The ABI's
	// clamp-and-snap (registry.cpp) already enforces the cluster-level rule on
	// every offset a binding hands in, which is where untrusted offsets enter.
	void assert_on_boundary([[maybe_unused]] position at) const noexcept {
		LESH_ASSERT(buffer.is_boundary(at));
	}

	selection _selected;
};

// The overlay the screen should show now, or null (#270).
//
// THE LIFETIME RULE, in one place: the winning overlay is shown only while the
// buffer generation AND the cursor are the ones its request was computed
// against, and not after Escape dismissed it at this generation. So an edit or
// a cursor move takes the box away on the very next paint, without waiting for
// the reactor - and a reactor that answers the move again puts it back.
[[nodiscard]] inline const overlay_decoration* visible_overlay(const state& s) noexcept {
	const overlay_decoration* const shown = s.marks.overlay();
	if (shown == nullptr || shown->generation != s.gen.value()
	    || shown->cursor != s.cursor.byte_offset() || s.marks.overlay_dismissed_at(s.gen.value()))
		return nullptr;
	return shown;
}

} // namespace lesh::leshper
