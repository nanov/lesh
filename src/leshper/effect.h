#pragma once

#include "leshper/state.h"
#include "leshtl/inline_vector.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>
#include <variant>

namespace lesh::leshper {

// Redraw (CONTEXT.md: an effect is the loop's, synchronous, and emitted
// alongside the new state).
//
// Opaque, and it stays opaque this ticket. #97 fixed the terminal floor and the
// cell's shape, but the renderer - surface, blitter, diff-based update,
// layout-as-value (F-37) - is not built, and inventing half of it here to give
// this struct a field would be building the thing the ticket says not to build.
// What the type buys today is the SHAPE: a turn that changed something visible
// says so once, rather than the editor calling a renderer it must not know
// about.
//
// EMPTY ON PURPOSE (#374). zsh's `clear-screen` is not a field here nor an
// alternative of its own: an 11th alternative pushed the variant's destructor
// out of line in `invoke`, and a field made every move of `effects` copy it -
// both on every keystroke. It is `lesh_registry::clear_screen_pending`, which
// the host reads once per turn.
struct render_request {
	friend constexpr bool operator==(const render_request&, const render_request&) noexcept {
		return true;
	}
};

// Recompute derived state on a worker (A-4, A-10).
//
// Generation-tagged on the way out and matched on the way back: this is the
// other half of worker_result's drop rule. The editor emits one when the buffer
// moved, and whatever comes back tagged with an older generation is dropped
// without being looked at.
//
// Which reactor is being asked, and what for, arrives with #93's subscription
// interface. #90 already fixed the machinery on the far side - one in-flight
// request plus one pending slot per reactor, overwritten on supersede, so queue
// depth is structurally at most one - and none of that changes this field.
struct worker_request {
	generation computed_against;

	friend bool operator==(const worker_request& a, const worker_request& b) noexcept {
		return a.computed_against == b.computed_against;
	}
};

// Run an external program (#92's lane 2).
//
// The port maps editing-time shell code onto three lanes: builtins and
// functions in-process (lane 1), externals via posix_spawn (lane 2), and forms
// that genuinely need a forked shell - subshells, `&`, non-external pipeline
// stages - refused loudly (lane 3). Only lane 2 leaves the process, so only
// lane 2 is an EFFECT; the other two are resolved inside the turn.
//
// exec-only, and argv is already expanded. That is #91's constraint, not a
// simplification: during editing the editor never forks, because fish's answer
// since 2.0 - "eliminate dangerous post-fork code" - is the one lesh took. A
// spawn request therefore carries what posix_spawn needs and nothing that would
// require a shell to exist between fork and exec.
struct spawn_request {
	tl::vector<tl::small_string> argv;
	generation computed_against;

	friend bool operator==(const spawn_request& a, const spawn_request& b) noexcept {
		return a.argv == b.argv && a.computed_against == b.computed_against;
	}
};

// The line is finished, and what happens next is the HOST's (#168).
//
// These four used to be a latch. An action asks for an outcome through the ABI
// (`lesh_accept_line`, `lesh_cancel_line`, `lesh_exit`, `lesh_recursive_edit`),
// and the request had to reach the driver - which on the keystroke path runs
// through `step`, a function of state and events that returns effects and
// nothing else. So the request was parked on `loop_harness` and the driver came
// back for it with `take_outcome`: a PULL, out of an editor object the host was
// not supposed to be reaching into. It is an effect now, returned by the turn
// that produced it, which is the one channel out of the editor there is.
//
// They carry what the latch carried and no more. `line_accepted` says nothing
// about WHICH line: the buffer is the editor's state and the host reads it
// there, as `accept_current_line` always has.
struct line_accepted {
	friend constexpr bool operator==(const line_accepted&, const line_accepted&) noexcept {
		return true;
	}
};

struct line_cancelled {
	friend constexpr bool operator==(const line_cancelled&, const line_cancelled&) noexcept {
		return true;
	}
};

// `lesh_exit`'s status, which the host reports as the shell's.
struct end_of_file {
	std::int32_t status = 0;

	friend constexpr bool operator==(const end_of_file& a, const end_of_file& b) noexcept {
		return a.status == b.status;
	}
};

// F-18's recovery shape, requested and not implemented in v1. It is an effect
// rather than a silence for the reason the other three are: the host is the one
// side that could ever honour it, and an outcome with no way out of the editor
// is an outcome that cannot be honoured later either.
struct recursive_edit_request {
	friend constexpr bool operator==(const recursive_edit_request&,
	                                 const recursive_edit_request&) noexcept {
		return true;
	}
};

// Arm a repeating timer (#168; #128 decision 3's ABI verbs, re-plumbed).
//
// THE INTERVAL TRAVELS AND THE DUE INSTANT DOES NOT, which was already the
// rule - leshper asks no clock (F-5) - but the declaration used to live in the
// registry as a table the driver walked every turn to diff against its own. Half
// a scheduler on each side. Now the arming is an EVENT'S WORTH OF NEWS, said
// once, and `{id, action, interval, due}` is the host's, whole.
//
// The action is an INTERNED HANDLE, not a name and not a pointer: an effect is a
// value on the channel out of the editor and carries no allocation (see
// `registry::timer_actions` for why the handle is an index). It is resolved to a
// name when the timer FIRES, not here, so a timer armed before its action is
// registered is still legal and re-registering the action still replaces what the
// timer runs - the late-binding rule a key follows.
struct arm_timer {
	std::uint64_t id = 0;
	std::uint64_t interval_ms = 0;
	std::uint32_t action = 0;

	friend constexpr bool operator==(const arm_timer& a, const arm_timer& b) noexcept {
		return a.id == b.id && a.action == b.action && a.interval_ms == b.interval_ms;
	}
};

struct disarm_timer {
	std::uint64_t id = 0;

	friend constexpr bool operator==(const disarm_timer& a, const disarm_timer& b) noexcept {
		return a.id == b.id;
	}
};

// Ask the HOST for completion candidates (#168 Phase B).
//
// WHAT TAB NEEDED TO KNOW WAS NEVER THE EDITOR'S. Finding the token under the
// cursor is a lex, classifying it needs the shell's alias, function and builtin
// tables, and turning it into candidates is a `$PATH` sweep and a readdir. All
// of that is knowledge and filesystem; the editor's half of a completion is the
// pager and the insertion. So the question leaves as an effect and the answer
// comes back as `completion_candidates`.
//
// THE BUFFER IS BORROWED, NOT COPIED. It points at the STAGED buffer of the
// action that asked (`lesh_editor::staged`), which is alive for the whole of the
// call that produced this effect and is the text the user can actually see -
// completing the target's buffer instead would complete text an earlier edit in
// the same action had already replaced. Nothing on this channel allocates, so
// the alternative to a view would be a fixed array and a length cap on the line.
//
// SYNCHRONOUS, and that is `lesh_complete`'s contract rather than a shortcut:
// the ABI verb answers a count that the action reads back in the same call, so
// the host performs this one where it is raised (`registry::host`) instead of
// after `step` returns. The generation still travels, because the pair is the
// same pair a worker would use if #139's deferral to an index stage ever lands,
// and an answer that cannot be told stale is an answer that cannot be moved off
// the loop later.
struct want_completion {
	generation computed_against;
	const char* buffer = nullptr;
	std::size_t length = 0;
	std::size_t cursor = 0;
	// The registry's completion settings (#371), borrowed; null is the defaults.
	const completion_settings* settings = nullptr;
	// The answer is for the completion popup (#381): the settings name it, or
	// an action (`complete_popup`) asked for it. The completer records match
	// spans for it and for nothing else.
	bool popup = false;
	// Nobody pressed a key for this (#453): the completer answers only what a
	// pause in the typing may ask for.
	bool automatic = false;
	// A key in the open popup did, after `want_refilter` said `at_once` (#457):
	// what the providers said for this word stands.
	bool held = false;
	// The popup will filter the answer (#457): every automatic question, and the
	// one of a Tab that opens the popup nobody has moved into.
	bool follows = false;
	// A list of completions is on the screen (#461): an answer for the same word
	// keeps the order the last one had.
	bool open = false;
	// WHAT TO DO ABOUT A SOURCE THAT IS NOT DONE YET (#475): make the list without
	// it, say so and be asked again, or - that second time - take what is there.
	// `late` is a source that answered after that (#407): `waited`, and an open
	// list takes it too.
	enum class patience : std::uint8_t { none, may_wait, waited, late };
	patience waits = patience::none;

	friend bool operator==(const want_completion& a, const want_completion& b) noexcept {
		return a.computed_against == b.computed_against && a.buffer == b.buffer
		       && a.length == b.length && a.cursor == b.cursor && a.settings == b.settings
		       && a.popup == b.popup && a.automatic == b.automatic && a.held == b.held
		       && a.follows == b.follows && a.open == b.open && a.waits == b.waits;
	}
};

// Ask the HOST which rows of an answer the word still matches (#457): the open
// automatic popup's question on every letter and Backspace, inside the key's
// turn. The buffer is the TARGET's, borrowed for the call. `serial` names the
// answer the list came from; a host that has given another since says `later`.
struct want_refilter {
	const char* buffer = nullptr;
	std::size_t length = 0;
	std::size_t cursor = 0;
	const completion_settings* settings = nullptr;
	std::uint64_t serial = 0;
};

// Ask the HOST for one entry of a history walk (#253; #168's skeleton named the
// pair `want_history` / `history_entry`).
//
// THE EDITOR OWNS THE POSITION AND THE HOST OWNS THE SNAPSHOT. Which entry the
// user is on, the line they were typing before the first Up (the draft), and
// whether they have edited since are all editor state - a keystroke decides
// each of them. What the entries ARE is the store's, and #253's owner decision
// is that one walk reads ONE view of it: taken at the first Up, held until the
// line is edited or accepted, so a sibling session's arrival never shifts the
// next Up. So the question carries an INDEX into that held walk rather than a
// direction: 1 is the newest entry, and `fresh` says "this is a new walk, take a
// new snapshot". The skeleton wrote `{direction/prefix, generation}`; an index
// is what lets the host stay a pure function of (snapshot, index), lets Down
// re-read an entry it already produced without a second cursor, and keeps the
// draft - which is buffer text - on the side that owns buffers. A prefix
// (F-33's constrained navigation) is a field this grows when that ticket lands.
//
// SYNCHRONOUS, carried out where it is raised, for `want_completion`'s reason:
// `lesh_history_move` stages the answer in the same ABI call. The generation
// travels anyway so the pair stays droppable if it ever moves off the loop.
//
// `query` (#374) is that prefix field, grown: the FRESH question of a walk
// started with text typed (`lesh_history_query_move`) carries the text, and
// from then on `index` counts MATCHES for it, in the order the host yields
// them (`ui::history_picker::open_walk`, #378). Only the fresh question carries
// it: the host keeps the query beside the cursor it opened, and the editor
// keeps nothing of it (owner, 2026-12-20). Empty on a fresh question is the
// plain walk. BORROWED for the call.
struct want_history {
	generation computed_against;
	std::size_t index = 0;
	bool fresh = false;
	std::string_view query;

	friend bool operator==(const want_history& a, const want_history& b) noexcept {
		return a.computed_against == b.computed_against && a.index == b.index
		       && a.fresh == b.fresh && a.query == b.query;
	}
};

// Ask the HOST for a window of a picker's rows (#251: Ctrl-R, and `zi` next).
//
// `want_history`'s split, for the same reason: the editor owns the query, the
// filter and where the selection is, because a keystroke decides each; the host
// owns what the rows ARE and holds ONE snapshot of them per picker session,
// taken when `fresh` is set at the open, so a sibling session's command never
// reorders the list while the user is typing. The question names a WINDOW -
// `count` matches starting at `first` - because the editor shows a screenful
// and the host may hold a hundred thousand.
//
// `query` is BORROWED from the editor's own state for the length of the call.
// `closing` is the one question with no answer: the picker is gone, so the
// host may drop the snapshot it was holding for it. A closing question with
// `accepted` set says the picker closed BY AN ACCEPT, of match number `first`
// (`zi`, #251: a picker the host opened for a command is answered this way,
// and the buffer the accept also staged is not the answer).
//
// SYNCHRONOUS, carried out where raised, like the other two: `lesh_picker_*`
// copies the answer into the editor's state inside the call that asked. The
// generation travels so the pair stays droppable if it ever moves off the loop.
struct want_picker {
	generation computed_against;
	std::uint32_t source = 0;
	std::uint32_t filter = 0;
	const char* query = nullptr;
	std::size_t query_length = 0;
	std::size_t first = 0;
	std::size_t count = 0;
	bool fresh = false;
	bool closing = false;
	bool accepted = false;
	// Which `picker_facts` the rows should carry (the `picker_facts_*` bits,
	// event.h);
	// 0, Ctrl-R's plain list, asks for none.
	std::uint32_t facts = 0;
};

// Ask the HOST for a window of a PANEL's rows (ADR-0023, #381): `want_picker`
// generalised. The same split and the same lane (sync, carried out inside the
// call that asked); it adds the panel's definition id and active view, so one
// host answers many panels, and `selected` for a closing-by-accept.
struct want_panel {
	generation computed_against;
	std::uint32_t panel = 0;
	std::uint32_t source = 0;
	std::uint32_t view = 0;
	std::uint32_t filter = 0;
	const char* query = nullptr;
	std::size_t query_length = 0;
	std::size_t first = 0;
	std::size_t count = 0;
	std::size_t selected = 0;
	bool fresh = false;
	bool closing = false;
	bool accepted = false;
};

// The keys a held sequence did not use (#488).
//
// `j` is bound and `jk` is, and `j` `x` was typed: `j` runs, and `x` is a key of
// its own, as in zle. An effect because what `j` runs may be a shell function,
// which the host calls after `step` - and which may read that `x` itself. It
// comes before what the held keys raised.
struct type_again {
	tl::small_string keys;  // `encode_key`'s

	friend bool operator==(const type_again& a, const type_again& b) noexcept {
		return a.keys == b.keys;
	}
};

// Run a shell function with the terminal, mid-edit (#186).
//
// `bind -x KEY FUNCTION`'s whole effect. The editor knows nothing about shell
// functions - it carries a NAME that an action asked for (`lesh_run_shell_
// function`) and the generation the buffer was at when it asked, and the host
// does the rest: hands the terminal back, runs the function the way it runs an
// accepted line, and answers with a `set_buffer` event if the function wrote
// `$BUFFER`, `$LBUFFER`, `$RBUFFER` or `$CURSOR`. The generation travels so that
// answer can be told stale, exactly as a worker's can.
//
// Raised AFTER the action's writes are committed, like the four outcomes above:
// the function reads the buffer the user can see, edits and all.
struct run_shell_function {
	tl::small_string name;
	generation computed_against;

	friend bool operator==(const run_shell_function& a, const run_shell_function& b) noexcept {
		return a.name == b.name && a.computed_against == b.computed_against;
	}
};

// NOTHING ON THIS CHANNEL ALLOCATES (N-2), and the compiler is what says so.
//
// An effect is emitted per turn and, for a timer, per expiry - once a second on a
// `{time}` prompt, forever. A `std::string` field would be a malloc and a free on
// each of those, which is why `arm_timer` carries an interned handle rather than
// the action's name.
//
// `spawn_request` is the ONE exception and is listed by name rather than left
// silent: it carries an already-expanded argv, it has no producer anywhere in the
// tree (#168 kept it as lane 2's future hook), and giving it a bounded shape is
// the work of the ticket that gives it a caller.
//
// `run_shell_function` is the second, also by name: it is emitted once per press
// of a key that is about to hand the terminal to a shell function and, usually,
// fork a process. A copy of a function's name is noise beside that, and a
// handle would need a table the host and the editor both read.
// A word was typed with `lesh.complete.auto` on (#453): the host waits out the
// pause and then runs `popup_open_automatically`, unless the buffer or the
// cursor has moved on from these two. One wait at a time - the next of these
// replaces it - so a run of keys costs one deadline, moved.
//
// `refresh`: the popup is open and its list is an earlier word's (#457). That
// wait is shorter than the first opening's.
struct popup_pause {
	generation computed_against;
	position cursor;
	bool refresh = false;

	friend bool operator==(const popup_pause& a, const popup_pause& b) noexcept {
		return a.computed_against == b.computed_against && a.cursor == b.cursor
		       && a.refresh == b.refresh;
	}
};

// A completion found one of its sources still working (#475): the host runs
// `action` again when the source is done or its patience ends, unless the buffer
// or the cursor has moved on. One at a time. The event is a `timer_fired` whose
// id is `k_completion_waited`, which no timer has.
struct completion_wait {
	generation computed_against;
	position cursor;
	std::uint32_t action = 0;  // `intern_timer_action`'s
	bool automatic = false;    // no key asked
	bool runs_function = false;  // the source is a shell function, for the host to run now

	friend bool operator==(const completion_wait& a, const completion_wait& b) noexcept {
		return a.computed_against == b.computed_against && a.cursor == b.cursor
		       && a.action == b.action && a.automatic == b.automatic
		       && a.runs_function == b.runs_function;
	}
};
inline constexpr std::uint64_t k_completion_waited = ~std::uint64_t{0};
// A source answered after that (#407).
inline constexpr std::uint64_t k_completion_late = ~std::uint64_t{2};
// The id of the `timer_fired` that says a held key sequence's time is over
// (`keymap_deadline`).
inline constexpr std::uint64_t k_keys_waited = ~std::uint64_t{1};

static_assert(std::is_trivially_copyable_v<popup_pause>);
static_assert(std::is_trivially_copyable_v<completion_wait>);
static_assert(std::is_trivially_copyable_v<render_request>);
static_assert(std::is_trivially_copyable_v<worker_request>);
static_assert(std::is_trivially_copyable_v<line_accepted>);
static_assert(std::is_trivially_copyable_v<line_cancelled>);
static_assert(std::is_trivially_copyable_v<end_of_file>);
static_assert(std::is_trivially_copyable_v<recursive_edit_request>);
static_assert(std::is_trivially_copyable_v<arm_timer>);
static_assert(std::is_trivially_copyable_v<disarm_timer>);
static_assert(std::is_trivially_copyable_v<want_completion>);
static_assert(std::is_trivially_copyable_v<want_history>);
static_assert(std::is_trivially_copyable_v<want_picker>);
static_assert(std::is_trivially_copyable_v<want_panel>);

// What one turn of the state machine emits (A-2).
//
// A value, returned, rather than callbacks fired: the test harness A-2 requires
// from the first commit asserts on effects the same way it asserts on state,
// and a callback would have to be intercepted to be observed.
using effect = std::variant<render_request, worker_request, spawn_request, line_accepted,
                            line_cancelled, end_of_file, recursive_edit_request, arm_timer,
                            disarm_timer, run_shell_function, popup_pause, completion_wait, type_again>;

// EIGHT INLINE, THEN THE HEAP (the reorg cleanup). This was a `std::vector`, and
// since `step` returns it by value that was one malloc and one free per
// keystroke for a list that is almost always two elements long.
//
// WHERE EIGHT COMES FROM. `loop_harness::invoke` emits at most FOUR for one
// dispatch - a dismissal's repaint, the outcome the action asked for, and the
// repaint plus worker request a mutation earns - and `run_binding` may dispatch
// TWICE for one key, because an operator-pending verb runs after the motion that
// gave it its region. Four times two is the most one keystroke can produce.
//
// AND WHY IT IS A FALLBACK RATHER THAN A CAP. There is no provable maximum for
// `step` as a whole: injected input is drained inside the turn that produced it,
// one dispatch per codepoint, and an action may inject from inside that drain -
// so the count is bounded by what a binding chooses to inject, which is user
// code. `inline_vector` spills to the heap there instead of dropping an effect
// (which could lose a `line_accepted`) or asserting (which would make a legal
// script a crash). `AllocationTest.AKeystrokeStepCostsNoHeap` is the
// pin on the ordinary case.
using effects = tl::inline_vector<effect, 8>;

} // namespace lesh::leshper
