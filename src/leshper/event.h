#pragma once

#include "leshper/state.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <variant>

namespace lesh::leshper {

// A key that is not a character: what a terminal sends as an escape sequence
// and the decoder resolves before the editor ever sees it.
//
// Small and closed on purpose. F-12 says any key sequence binds to any action,
// which makes the real key model keymap data (#93) over a decoder's output (F-5,
// map #82's input-decoding fog). This enum is neither - it is the closed set of
// named keys the decoder can produce, and the keymap (#93) binds sequences of
// them; it grows only when the decoder learns a new escape.
enum class named_key : uint8_t {
	backspace,
	left,
	right,
	home,
	end,

	// The rest of the #97 floor's CSI/SS3 repertoire, added by #111 because a
	// decoder that resolves `ESC [ A` has to have somewhere to put the answer.
	// Arrows without their siblings would have been the odd shape: `up` and
	// `down` arrive down the same code path as `left` and `right`, off the same
	// three-byte sequence, and leaving them out would mean the decoder either
	// dropped them or invented a second vocabulary for them.
	//
	// `escape` is deliberately NOT here: a bare ESC is U+001B, and the rule two
	// paragraphs down - C0 controls arrive as codepoints - already answers it.
	up,
	down,
	page_up,
	page_down,
	insert,
	// Forward delete (`ESC [ 3 ~`), which is a different key from `backspace`
	// even though both are called Delete on some keyboards.
	delete_forward,
	f1,
	f2,
	f3,
	f4,
	f5,
	f6,
	f7,
	f8,
	f9,
	f10,
	f11,
	f12,
};

// What the terminal reported alongside a key (F-5).
//
// Three bools rather than a bit-set: the flags are read one at a time by a
// keymap lookup and never combined arithmetically, and a POD with named fields
// compares and prints without an operator overload set to maintain.
//
// The asymmetry is the terminal's, not ours. Ctrl-A does NOT arrive as `a` with
// `ctrl` set - it arrives as U+0001, because that is literally the byte, and
// inventing the other spelling here would give the same key two names. `ctrl`
// is set only where a terminal says so in a CSI parameter (`ESC [ 1 ; 5 C` is
// Ctrl-Right, which has no control-character spelling at all). `alt` is set by
// the decoder's ESC-prefix rule: `ESC` then `a` within the timeout is Alt-a.
struct key_modifiers {
	bool shift = false;
	bool alt = false;
	bool ctrl = false;

	[[nodiscard]] constexpr bool any() const noexcept { return shift || alt || ctrl; }

	friend constexpr bool operator==(key_modifiers, key_modifiers) noexcept = default;
};

// One key press (A-9).
//
// A key is EITHER a decoded codepoint or one of the named keys above. C0
// controls arrive as codepoints, because that is literally what the terminal
// sends: Ctrl-W is U+0017 and there is no reason to invent a second name for
// it. Backspace is both - terminals send DEL (U+007F), and the table binds the
// codepoint and the named key to the same action.
//
// Decoded ALREADY, by `input_decoder` in decode.h (#111). F-5's incremental
// UTF-8 - a codepoint may arrive split across reads - and the configurable
// timeout that resolves an ambiguous ESC prefix both live there, on the far
// side of this type. A test may still construct key events directly, which is
// what A-2 promises and what every editor test below does.
struct key_event {
	char32_t codepoint = 0;
	bool named = false;
	named_key key = named_key::backspace;
	key_modifiers modifiers;

	[[nodiscard]] static key_event of(char32_t codepoint, key_modifiers modifiers = {}) noexcept {
		return key_event{codepoint, false, named_key::backspace, modifiers};
	}
	[[nodiscard]] static key_event of(named_key key, key_modifiers modifiers = {}) noexcept {
		return key_event{0, true, key, modifiers};
	}

	friend constexpr bool operator==(const key_event&, const key_event&) noexcept = default;
};

// The terminal changed size (A-3): SIGWINCH, re-queried by the loop and
// delivered here as an ordinary event rather than as a signal handler poking
// editor state.
struct resize_event {
	uint16_t columns = 0;
	uint16_t rows = 0;
};

// A reactor's answer, arriving from a worker (A-4, A-9).
//
// The generation is the whole point and the only field this ticket needs: the
// result was computed against a snapshot, the buffer may have moved on, and a
// result whose generation is not the current one is DROPPED. #90 makes that
// cheap to trust from the other side too - a worker parses into its own arena
// and resets it per request, so a stale parse's backing memory is gone rather
// than merely ignored.
//
// What a result CARRIES - decorations for the highlighter (F-20), a proposal
// for the autosuggester (F-24) - waits on #93's reactor interface, and so does
// the identity of which reactor answered. Nothing is added here before then;
// the drop rule is testable without a payload, and that is what this ticket
// owes.
struct worker_result {
	generation computed_against;
};

// Something happened to a job (F-39): a child finished, was stopped, was
// reaped. leshper's interest is narrow - the loop prints above the prompt and
// the edit line repaints intact beneath - so the event exists to trigger that
// repaint without state loss.
//
// Job control as a user-visible feature is out of scope for map #82; the
// terminal-ownership plumbing that produces these is #98's. The fields stay at
// what a repaint needs until a supervisor exists to say more.
struct job_notice {
	int pid = 0;
	int status = 0;
};

// Synthetic input from lesh code (F-7) - zle's `zle -U`.
//
// Text, not keys: `zle -U` pushes characters onto the input stack and they are
// read back as though typed, including through the keymap. So this lands in
// pending_input and is drained through the same dispatch a real key takes,
// rather than being spliced into the buffer behind the user's back (A-12 would
// not survive the shortcut).
struct injected_input {
	tl::small_string text;
};

// A signal, delivered as an event rather than handled inside the editor (A-3,
// A-9, #98).
//
// #98 settled what the shell does about each one - Ctrl-C while typing runs the
// rebindable `cancel-line` action AND fires the INT trap, the zsh way - but a
// signal binding is keymap data like any other and the keymap stack is #93's.
// So this ticket carries the event in and binds it to nothing: the entrance
// exists, which is what A-9 asks for.
struct signal_event {
	int signal_number = 0;
};

// A bracketed paste, whole (F-6), added by #111.
//
// ONE event carrying the entire payload, and that is the requirement rather
// than an optimisation: F-6 says one buffer mutation, one undo step, one
// generation bump, one redraw, never per-character. A paste delivered as a
// thousand key events cannot be any of those things afterwards - the undo
// history would already hold a thousand records - so the wholeness has to be
// established here, at the decoder, before anything downstream gets a say.
//
// NOT injected_input, which is the other text-shaped event. That one is `zle
// -U`: text pushed onto the input stack and read back AS THOUGH TYPED, through
// the keymap, one key at a time. Routing a paste through it would re-introduce
// exactly the per-character path F-6 forbids, and would run every pasted
// control character's binding besides - which is the attack bracketed paste
// exists to stop.
//
// The payload is well-formed UTF-8: the decoder substitutes U+FFFD for
// malformed bytes here the same way it does for typed input (N-4). Nothing else
// is stripped - a pasted newline is a newline in the buffer, not Enter, because
// the event is a mutation rather than a key.
struct paste_event {
	tl::small_string text;
};

// An armed timer came due (#168; #128 decision 3's `timer` topic).
//
// THE HOST SAYS WHEN AND THE EDITOR SAYS WHAT. The driver owns the clock and the
// due instants, so it is the only side that can notice; the dispatch is the
// editor's, because dispatching a name through the action registry is what
// `step` does for every other input and a second dispatcher in the driver was a
// second implementation of it. Before this, the loop looked the name up in the
// registry's timer table and invoked it through a harness of its own - which is
// how a timer expiry and a keystroke came to run through two different objects
// (#144's defect, in the one place it had survived).
//
// THE ACTION IS AN INTERNED HANDLE (see `registry::timer_actions`). It travels
// beside the id because the driver holds the timer table now and is the side that
// knows which action an id means - and it is a handle rather than a name because
// this event is constructed on every expiry, once a second on a `{time}` prompt,
// and an event that allocates is an event that allocates forever. `step` turns it
// back into a name with one indexed read.
struct timer_fired {
	std::uint64_t id = 0;
	std::uint32_t action = 0;
};

// The buffer a bound shell function left behind (#186).
//
// `run_shell_function`'s answer, and the only way a function's writes to
// `$BUFFER`, `$LBUFFER`, `$RBUFFER` and `$CURSOR` reach the editor: the host
// collects them while the function runs (last write wins) and hands the result
// back as ONE event when it returns, so `step` applies it as one mutation - one
// undo entry, one generation bump, one repaint - however many assignments the
// function made.
//
// `computed_against` is the generation the function ran against. An answer for
// a buffer that has since moved is dropped, the rule every other answer from
// outside the editor follows (N-4). `cursor` is a byte offset; it clamps into
// the text and snaps back onto a cluster boundary (F-3), so no host has to know
// where a cluster ends.
//
// `then` is what the function asked the editor to DO once its writes are in
// (#186 step 2, the `leshper` builtin): registry action names, invoked in order
// right after the buffer lands, inside the same `step` - so `leshper
// accept-line` accepts the function's FINAL buffer through the action Enter is
// bound to, history and all. A stale answer drops them with the text: an accept
// meant for a line the user has since changed is not an accept of the new one.
// A function that asked for an action and wrote nothing still answers, with the
// buffer it was given.
struct set_buffer {
	generation computed_against;
	tl::small_string text;
	std::size_t cursor = 0;
	tl::vector<tl::small_string> then{};
};

// The HOST's answer to `want_completion` (#168 Phase B).
//
// BORROWED, AND THE HOST OWNS THE STORAGE. `items` points into a list the host
// keeps across Tabs - `ui::editor_host` reuses one `completion_result` - and it
// is valid until the next `want_completion` that host carries out. That is the
// whole lifetime contract, and it is enough because the only consumer is
// `lesh_complete`'s caller reading candidates out one at a time inside the call
// that asked (`offer_completion` in builtin_actions.cpp copies each into its own
// scratch before it feeds the pager). A `std::vector<pager_candidate>` here
// would put the shell's candidate list, strings and all, on a channel N-2 says
// allocates nothing - and would be a second copy of a list the host already has.
//
// The generation is the one it was computed against, so the pair reads the same
// as `worker_request`/`worker_result` and stays droppable if #139's index stage
// ever moves this off the loop. Today the round trip is inside one turn and the
// generation cannot have moved.
struct completion_candidates {
	generation computed_against;
	const pager_candidate* items = nullptr;
	std::size_t count = 0;
	// The half-open byte range of the buffer the candidates REPLACE - the
	// COMPONENT under the cursor, not the whole token, so a `~/` or a `$` stays
	// in the buffer. `lesh_completion_range` hands these two out unchanged.
	std::size_t replace_from = 0;
	std::size_t replace_to = 0;
	// The candidates' match spans (#381), each candidate's `first_span` /
	// `span_count` a run of it. Null when the completer recorded none - every
	// menu but the popup - which `lesh_completion_spans` answers NOTFOUND.
	const panel_span* spans = nullptr;
	// The candidates' descriptions (#308, #381), each candidate's
	// packed `description` a run of it. Null when the
	// completer recorded none, which `lesh_completion_description` answers
	// NOTFOUND.
	const char* descriptions = nullptr;
	std::size_t descriptions_size = 0;
	// THE LINKS' DIRECTORY (#410): the absolute directory the path candidates
	// are names in, for the popup's OSC 8 links. Null for none.
	const char* link_directory = nullptr;
	std::size_t link_directory_size = 0;
	const char* group_titles = nullptr;  // `pager_state::group_titles`
	std::size_t group_titles_size = 0;
	// A source is not done yet and there are no candidates (#475); only for a
	// question that `may_wait`.
	bool waiting = false;
	// And it is a shell function, which the host runs before it asks again (#487).
	bool runs_function = false;
	// WHICH ANSWER THIS IS (#457), never 0 from a host that can filter it again
	// (`want_refilter`).
	std::uint64_t serial = 0;
};

// One row of an answer that still matches (#457): its index in that answer, and
// where it matches now.
struct refiltered_row {
	std::uint32_t row = 0;
	std::uint32_t first_span = 0;
	std::uint16_t span_count = 0;
};

// The HOST's answer to `want_refilter` (#457). BORROWED, valid until the next
// question.
struct refiltered_candidates {
	enum class verdict : std::uint8_t {
		later,    // ask the sources, after the pause
		at_once,  // `want_completion` with `held` set answers from memory, now
		rows,     // `rows` is the whole list
	};
	verdict what = verdict::later;
	const refiltered_row* rows = nullptr;
	std::size_t count = 0;
	const panel_span* spans = nullptr;
	std::size_t span_count = 0;
};

// The HOST's answer to `want_history` (#253).
//
// BORROWED, like `completion_candidates`: `text` points into the snapshot the
// host is holding for this walk (a frozen item, or a record in the mapped
// blob), which stays alive until the walk ends. The one reader is
// `lesh_history_move`, which copies it into the staged buffer inside the call
// that asked, so the editor never keeps the pointer.
struct history_entry {
	generation computed_against;
	const char* text = nullptr;
	std::size_t length = 0;
};

// The HOST's answer to `want_picker` (#251).
//
// BORROWED, like the other two answers: every pointer is into storage the host
// keeps until the next `want_picker` it carries out, and the one reader is the
// `lesh_picker_*` call that asked, which copies the window into
// `state::picker` before it returns.
//
// `filter` is the filter the host APPLIED, which is the asked one wrapped into
// the source's range - so cycling is "ask for the next one" and the editor never
// needs to know how many filters a source has. `label` is the host's word for
// it, drawn in the list's header row.
//
// FACTS (ADR-0023 step 5, #381): what a row is beside its text, filled only
// when the question asked for them (`want_picker::facts`, the
// `picker_facts_*` bits), so Ctrl-R's plain list costs the host nothing more.
// The numbers are generic - a time, a duration, a status, a path and whether
// the row is this session's own - and the host says what they mean: for
// history, when the command ran, how long it took, its exit status and its
// directory. `time_text` is the host's local rendering of `time` (the editor
// knows no time zone). -1 is an unknown duration, 0 an unknown time.
// The `want_picker::facts` bits: the numbers (time, duration, status, own),
// the path, and the host's rendering of the time.
inline constexpr std::uint32_t picker_facts_numbers = 1u << 0;
inline constexpr std::uint32_t picker_facts_path = 1u << 1;
inline constexpr std::uint32_t picker_facts_time_text = 1u << 2;

struct picker_facts {
	std::int64_t time = 0;
	std::int64_t duration_ms = -1;
	std::int32_t status = 0;
	bool has_status = false;
	bool own = false;
	const char* path = nullptr;
	std::size_t path_length = 0;
	const char* time_text = nullptr;
	std::size_t time_text_length = 0;
};

struct picker_row_view {
	const char* text = nullptr;
	std::size_t length = 0;
	const picker_span* spans = nullptr;
	std::size_t span_count = 0;
	picker_facts facts{};
};

// `now` is the host's clock when it answered (unix seconds), what an age is
// measured against; 0 when it did not say. `mode` is the filter's short name
// (`GLOBAL`), drawn in an in-panel query's footer as `[ GLOBAL ]`.
struct picker_rows {
	generation computed_against;
	std::uint32_t filter = 0;
	const char* label = nullptr;
	std::size_t label_length = 0;
	std::size_t total = 0;
	const picker_row_view* rows = nullptr;
	std::size_t row_count = 0;
	std::int64_t now = 0;
	const char* mode = nullptr;
	std::size_t mode_length = 0;
};

// The HOST's answer to `want_panel` (ADR-0023, #381), borrowed like
// `picker_rows`: one row is cells, a cell is bytes the formatter already made,
// a style id and its match spans. The asking call copies it into the panel's
// window - snapping and merging the spans - before it returns.
struct panel_cell_view {
	const char* text = nullptr;
	std::size_t length = 0;
	std::uint32_t style_id = 0;
	const panel_span* spans = nullptr;
	std::size_t span_count = 0;
};

struct panel_row_view {
	const panel_cell_view* cells = nullptr;
	std::size_t cell_count = 0;
	std::uint8_t group = 0;
	std::uint8_t kind = 0;
	bool header = false;
};

struct panel_rows {
	generation computed_against;
	std::uint32_t filter = 0;
	const char* label = nullptr;
	std::size_t label_length = 0;
	std::size_t total = 0;
	const panel_row_view* rows = nullptr;
	std::size_t row_count = 0;
};

// NOTHING THE HOST CONSTRUCTS PER TURN ALLOCATES (N-2), and the compiler says so.
//
// TWO EXCEPTIONS, both of them text the user produced and neither of them a
// per-turn event: `injected_input` is `zle -U`'s payload and `paste_event` is a
// whole bracketed paste, which F-6 requires to arrive as ONE event precisely
// because the alternative is a thousand of them. A pasted kilobyte has to live
// somewhere; a timer's action name does not.
static_assert(std::is_trivially_copyable_v<key_event>);
static_assert(std::is_trivially_copyable_v<resize_event>);
static_assert(std::is_trivially_copyable_v<worker_result>);
static_assert(std::is_trivially_copyable_v<job_notice>);
static_assert(std::is_trivially_copyable_v<signal_event>);
static_assert(std::is_trivially_copyable_v<timer_fired>);
static_assert(std::is_trivially_copyable_v<completion_candidates>);
static_assert(std::is_trivially_copyable_v<history_entry>);
static_assert(std::is_trivially_copyable_v<picker_rows>);
static_assert(std::is_trivially_copyable_v<panel_rows>);

// The only way into the editor (A-9).
//
// A closed variant rather than an interface with methods, so that "no side
// channel calls" is a property of the type: to make the editor do something you
// construct one of these eight and hand it to step(). There is no other entry
// point, and a ninth kind of input has to be argued for by adding an
// alternative here - which is what #111 did for paste_event, F-6 being
// unstateable in the other six, and what #168 did for timer_fired.
using event = std::variant<key_event, resize_event, worker_result, job_notice,
                           injected_input, signal_event, paste_event, timer_fired,
                           set_buffer>;

} // namespace lesh::leshper
