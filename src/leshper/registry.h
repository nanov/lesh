#pragma once

// The C++ side of the action/reactor ABI (#93, ADR-0008): the registries, the
// two handle types, and the loop-side operations that mint them.
//
// abi.h is what a binding sees. This is what leshper sees - the same objects
// from the inside, with the parts C must not be shown. The split is load
// bearing: src/leshper/builtin_actions.cpp includes abi.h and NOT this file, so
// the ten built-in actions are held to the same surface a Lua binding will be,
// by the compiler rather than by review.
//
// WHAT THE LOOP OWNS, and nothing else does:
//
//   Committing an action's staged writes. There is no commit function in
//   abi.h - the action returns and the loop commits, which is why "one undo
//   entry, one generation bump" is a property of the code path rather than of
//   an action author's discipline (#92, A-12).
//
//   Applying a reactor's batch. There is no apply function in abi.h either.
//   The token is the only mint for results, the loop is the only applier, and
//   it applies only what is still current - so N-4's "a stale result cannot be
//   applied" is structural (ADR-0008).
//
// THE HARNESS IS A FAKE SCHEDULER AND NOTHING ELSE NOW. `loop_harness` runs
// reactors synchronously on the calling stack instead of on their fibers, and
// dispatches an action by name. It no longer holds what it applied: applying is
// `apply_batch` below, the one implementation the real loop calls too, and what
// it applies lands in the state (#144). What was never fake is everything under
// that: staging, commit, generation binding, the drop rule.

#include "leshper/completion_settings.h"
#include "leshper/abi.h"
#include "leshper/default_actions.h"
#include "leshper/effect.h"
#include "leshper/event.h"
#include "leshper/host.h"
#include "leshper/panel.h"
#include "leshper/state.h"
#include "leshper/theme.h"
#include "leshtl/ordered_name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace lesh::leshper {

class keymap_registry;

// What a reactor emits. `decoration_span` and `virtual_text` are NOT declared
// here any more: they are `decoration.h`'s, which `state.h` includes, because
// `state::marks` holds them (#141). `proposal` went the same way for the same
// reason (#144): `state::proposals` holds the applied ones, so the type belongs
// under `state.h` rather than over it, and it is `proposal.h`'s.
//
// One reactor's whole answer, carrying both halves; defined below.
struct reactor_batch;

// The memo behind lesh_request_command_kind (#135), one per request.
//
// A $PATH walk is a stat per directory, and a line repeats command names -
// `git log | git shortlog`, or the same name in a loop body. Memoizing the whole
// answer means a repeat costs a comparison against at most `capacity` short
// names instead of a second sweep of the filesystem.
//
// FIXED AND INLINE, which is a departure from #130's "memoized in the request's
// arena" and stronger than it: no token has a per-request arena at all any more
// (the pool that handed one out went with #202; the highlighter carries its own,
// and a reactor reached through `loop_harness` never had one), and an array
// inside the token
// allocates nothing anywhere rather than allocating cheaply in one of the two
// places. Its life is exactly the request's, which is what "per request" asked
// for.
//
// A name too long to store, or one arriving at a full table, is simply not
// memoized. THE MEMO CAN NEVER CHANGE AN ANSWER, only the cost of asking twice -
// which is what lets both fallbacks be "walk again" rather than a growth policy.
struct command_kind_memo {
	// Long enough for a command name that is not really a command name; a
	// pathname argument to `stat` is bounded elsewhere.
	static constexpr std::size_t name_capacity = 48;
	// Deeper than any line's distinct command names, shallow enough that a miss
	// is a handful of length-compares.
	static constexpr std::size_t capacity = 32;

	struct entry {
		std::uint32_t kind;
		std::uint16_t length;
		char name[name_capacity];
	};

	// Deliberately without a member initializer: entries at or past `used` are
	// never read, and zeroing 1.8 KB per request would be work done for nothing
	// on the path this memo exists to make cheap.
	entry entries[capacity];
	std::uint32_t used = 0;
};

// zsh's buffer stack (#374): one line `push-line` set aside, with its cursor.
// zsh's default `$WORDCHARS`, and the 256-bit table of word bytes for a
// value: alphanumerics and the bytes at or above 0x80 always, the value's
// bytes besides (#374).
inline constexpr std::string_view kDefaultWordChars = "*?_-.[]~=/&;!#$%^(){}<>";

constexpr std::array<std::uint64_t, 4> word_chars_table(std::string_view chars) noexcept {
	std::array<std::uint64_t, 4> bits{0, 0, ~std::uint64_t{0}, ~std::uint64_t{0}};
	const auto set = [&bits](unsigned char c) {
		bits[c >> 6] |= std::uint64_t{1} << (c & 63);
	};
	for (unsigned c = 0; c < 10; ++c)
		set(static_cast<unsigned char>('0' + c));
	for (unsigned c = 0; c < 26; ++c) {
		set(static_cast<unsigned char>('a' + c));
		set(static_cast<unsigned char>('A' + c));
	}
	for (const char c : chars)
		set(static_cast<unsigned char>(c));
	return bits;
}

struct pushed_line {
	tl::small_string text;
	std::size_t cursor = 0;
};

// The actions by name: lesh's own from their constant tables, and in front of
// those what a user or the host registered, replaced or removed (#354).
class action_table {
public:
	struct action {
		lesh_action_fn fn = nullptr;
		void* userdata = nullptr;
		// NUL-terminated, as an invocation hands it to the action.
		const char* name = nullptr;
	};

	[[nodiscard]] std::optional<action> find(std::string_view name) const noexcept;
	// `name` has no dot. The first definition is `.name` too, for good.
	void define(std::string_view name, lesh_action_fn fn, void* userdata);
	// With its original. False when there is none.
	bool remove(std::string_view name);
	void add_defaults(const default_action_set& set, void* userdata);

	// All of them in name order, the originals too. For a listing: the first call
	// after a change sorts.
	[[nodiscard]] std::size_t size() const { return names().size(); }
	[[nodiscard]] const tl::vector<std::string_view>& names() const;

private:
	struct entry {
		lesh_action_fn fn = nullptr;   // null for one of lesh's own that was removed
		void* userdata = nullptr;
		tl::small_string name;
	};
	struct defaults {
		default_action_set set;
		void* userdata = nullptr;
	};

	[[nodiscard]] std::optional<action> find_default(std::string_view name) const noexcept;

	std::array<defaults, 5> _defaults{};
	std::size_t _default_sets = 0;
	tl::name_table<entry> _own;
	mutable tl::vector<std::string_view> _names;
	mutable bool _listed = false;
};

} // namespace lesh::leshper

// ---------------------------------------------------------------------------
// The three handles abi.h declares, defined.
//
// At global scope, because that is where the C typedefs put them, and with
// ordinary C++ members, because nothing outside this translation unit and its
// tests may see the definitions anyway. No reinterpret_cast in the whole
// implementation as a result.
// ---------------------------------------------------------------------------

// The registries and the style intern table.
//
// Owns everything it hands out, and frees it in its destructor (ADR-0007). The
// entries hold a function pointer and an opaque context pointer whose lifetime
// belongs to whoever registered it - the binding, which outlives the registry
// or takes it down with it.
struct lesh_registry {
	struct reactor_entry {
		lesh_reactor_fn fn = nullptr;
		void* userdata = nullptr;
		std::uint32_t event_mask = 0;
		// Registration order (#270): the n-th registration is `n`, and a
		// re-registration is a new one. Whose overlay wins is decided by it -
		// see `lesh_emit_overlay`.
		std::uint64_t priority = 0;
		// The paint priority (#424, `lesh_reactor_set_paint_priority`): 0 unless
		// a binding placed the layer above or below. Ranks before `priority`.
		std::int32_t paint_priority = 0;
		// `lesh_reactor_wake` was called and the host has not taken it yet.
		bool wake = false;

		// THE ONE ORDER the decorations are painted in and the overlay is picked
		// by (#424): paint priority, then registration order, folded into one
		// integer so a batch carries a single number. The paint priority is
		// biased into the top half so a negative one sorts below 0; registration
		// order keeps the bottom half, which four billion registrations fill.
		[[nodiscard]] std::uint64_t rank() const noexcept {
			const auto biased = static_cast<std::uint32_t>(paint_priority) ^ 0x80000000u;
			return (static_cast<std::uint64_t>(biased) << 32) | (priority & 0xffffffffu);
		}
	};

	// Looked up by `std::string_view` and listed in name order (#350 stage 6b:
	// they were `std::map`s with `std::less<>`). Dispatch happens once per
	// keystroke and has no business allocating; a lookup hashes the name.
	lesh::leshper::action_table actions;
	lesh::tl::ordered_name_table<reactor_entry> reactors;

	// Bumped whenever `reactors` changes shape or content.
	//
	// FOR A HOST THAT CACHES THE TABLE. Notifying reactors is a per-keystroke
	// walk, and a host that flattens this map into a vector to avoid walking a
	// tree needs to know when its copy went stale. An integer compare is the
	// whole protocol; the registry does not know or care who is watching.
	std::uint64_t reactors_generation = 0;

	// How many reactor registrations there have been, ever: the source of
	// `reactor_entry::priority`.
	std::uint64_t reactor_registrations = 0;

	// Bumped by every `lesh_reactor_wake` (#424). The host compares it with the
	// value it last took, one integer per turn, and walks `reactors` for the
	// `wake` flags only when it moved.
	std::uint64_t reactor_wakes = 0;

	// THE TIMER TABLE IS THE HOST'S NOW (#168). What was here was a declaration -
	// `{id, interval_ms, action}` - which the driver walked on every turn to diff
	// against its own list of due instants, so each side held half a scheduler and
	// the arming was a table comparison rather than news. `lesh_timer_start` and
	// `lesh_timer_stop` emit `arm_timer`/`disarm_timer` effects instead, and
	// `{id, action, interval, due}` lives whole in the host.
	//
	// TWO THINGS STAY, and neither is a schedule. The id counter, because minting
	// ids is what hands the caller its handle; and the ids currently armed,
	// because the ABI promises that stopping a timer twice is LESH_ERR_NOTFOUND -
	// an id the caller has lost track of may now be somebody else's - and an
	// answer no side of the boundary can give is a promise that cannot be kept.
	// No interval, no action name, no clock.
	lesh::tl::vector<std::uint64_t> armed_timers;
	std::uint64_t next_timer_id = 0;

	// The action names those timers name, interned (#168).
	//
	// THERE IS A TABLE AT ALL because an effect and an event must be trivially
	// copyable - they are values on the channel between the editor and its host,
	// and a `std::string` in one is a heap allocation per arm and another per
	// expiry, which on a `{time}` prompt is one per second forever.
	//
	// THE HANDLE IS THE INDEX, not a pointer and not a view: a
	// `std::vector<std::string>` MOVES its elements when it grows, so a view into
	// one is stable only until the next arm, while an index into one is stable for
	// the registry's life. (`styles` above is interned the same way, for the same
	// reason.)
	//
	// The name is still resolved at DISPATCH and not here: a timer armed before
	// its action is registered is legal, and re-registering the action replaces
	// what the timer runs. Interning fixes the allocation without touching that.
	lesh::tl::vector<lesh::tl::small_string> timer_actions;

	// Effects an ABI verb produced with no action dispatch to hang them on
	// (#168), drained by the host on its next turn.
	//
	// THE VERBS THAT NEED IT TAKE A REGISTRY AND NOT AN EDITOR. `lesh_timer_start`
	// is called from the wiring site - the prompt arms its own tick from
	// `src/ui/session.cpp`, outside any dispatch - so there is no `action_result`
	// in scope to return an effect through. A queue on the object the verb was
	// handed is the smallest thing that reaches the driver, and it keeps the ABI
	// signature frozen (abi.h grows additively or not at all).
	//
	// LOOP-ORDERED, not synchronised, exactly as the timer table it replaces was:
	// the shell side touches this only from inside the `execute` the driver
	// called, which is ADR-0008's "the registry is the loop's" holding rather than
	// being bent. It was a second thread and a `wait_on_shell` until #201; the
	// ordering argument is the one that mattered and it is unchanged.
	lesh::leshper::effects pending;

	// Interned style names. Index 0 is LESH_STYLE_NONE and is never a name.
	// An empty name past index 0 is a literal pen (#310), kept below.
	lesh::tl::vector<lesh::tl::small_string> styles{lesh::tl::small_string{}};
	// Each catalogue role's interned id (`theme_roles.h`), 0 until interned:
	// interning a built-in name is the perfect hash and one load, not a scan.
	std::array<std::uint32_t, lesh::leshper::role_row_count> role_style_ids{};
	// What the terminal said its colours are (OSC 10, 11, 4) and whether it
	// draws truecolor: the loop's, kept here so `lesh.color.get` sees them.
	lesh::leshper::terminal_colors terminal_colors{};

	// The pens `lesh_style_intern_pen` minted ids for, in id order, at most
	// `kMaxLiteralPens` of them (theme.h).
	lesh::tl::vector<lesh::leshper::literal_pen> literal_pens;

	// Bumped per action call so a stashed handle can be told from a live one.
	std::uint64_t calls = 0;

	// THE HOST (#168 Phase B; host.h).
	//
	// ONE BORROWED POINTER WHERE THERE WERE TWO. `completion` was #94's
	// `Completer` override point and `knowledge` was #135's shell tables; both
	// were leshper-declared interfaces filled in by the ui layer, and Phase B
	// found they were one door with two names. `host` is that door: it answers
	// `lesh_request_command_kind` and it carries out `want_completion`.
	//
	// Whoever set it owns it and must outlive the registry (ADR-0007: the owner
	// takes the view away as it takes the object). Null is "no host attached" and
	// is not an error - `lesh_complete` reports LESH_ERR_NOTFOUND, the same answer
	// a leshper embedded with no completer should give, and a name classifies as
	// LESH_COMMAND_UNKNOWN.
	lesh::leshper::host* host = nullptr;

	// The host's prompt engine, OPAQUE TO THE EDITOR (#157 §6.10, #170).
	//
	// A BORROWED POINTER ON THE REGISTRY, for `host`'s reason exactly: the
	// ABI's only long-lived handle is the registry, so a registry of a second
	// kind has to hang off it. Null is "no prompt engine wired up" - a
	// non-interactive shell - and every prompt verb reports it as
	// LESH_ERR_NOTFOUND rather than pretending the configuration landed
	// somewhere.
	//
	// A `void*` AND NOT A DECLARED TYPE, since #170. The engine renders shell
	// facts - cwd, exit status, jobs, time, the git branch - so it is the host's
	// state and lives in `src/ui/prompt/`; leshper carries the slot and does not
	// name what fills it. `src/ui/prompt/abi.h`'s verbs are the only code that
	// casts it back, and they are compiled on the host's side of the line, which
	// is what keeps this field from being a `ui/` include in the editor. The
	// host sets it (`src/ui/session.cpp`); whoever sets it owns it and must
	// outlive the registry.
	//
	// NOT const: configuring is the point of the door.
	void* host_prompt = nullptr;

	// What a paste becomes before it lands (#418), or null: a zsh rc file's
	// `zle -N bracketed-paste bracketed-paste-magic`, which is the host's to
	// answer. False leaves the text as it came.
	bool (*rewrite_paste)(void* userdata, std::string_view pasted,
	                      lesh::tl::small_string& into) = nullptr;
	void* rewrite_paste_data = nullptr;

	// What the word that ends at `end` becomes when a key has ended it (#383), or null:
	// the host has no abbreviations. False leaves the line alone.
	struct word_expansion {
		std::size_t from = 0;
		std::size_t to = 0;
		lesh::tl::small_string text;
		std::size_t cursor = no_word;  // in `text`, where it says so
	};
	bool (*expand_word)(void* userdata, std::string_view text, std::size_t end,
	                    word_expansion& into) = nullptr;
	void* expand_word_data = nullptr;

	// Who else a bound key's action is for (#488), or null: zsh's `zle -N
	// self-insert f`, which the host answers. Given the action the key is bound
	// to, it says which one runs. A paste is `bracketed_paste`, an action no
	// editor has: answered as it came, the text lands as a paste does.
	std::string_view (*on_binding)(void* userdata, const lesh::leshper::state& current,
	                               std::string_view action) = nullptr;
	void* on_binding_data = nullptr;
	// The text of the paste that went to another action.
	lesh::tl::small_string pasted;

	// THE KEYMAPS, BORROWED (#259). `lesh_keymap_*` take the registry - the one
	// long-lived handle a binding keeps - and the keymap table is its sibling in
	// `editing_context`, which points this at it on construction. Null for a
	// registry with no editing context: every keymap verb answers NOTFOUND.
	lesh::leshper::keymap_registry* keymaps = nullptr;

	// The names behind action and keymap ids (#259): the id is the index plus
	// one. Interned on first ask and never removed, so an id stays the same name
	// for the registry's life - and a name, not an entry: re-registering an action
	// re-points every binding to it, the late binding a keymap always had.
	lesh::tl::vector<lesh::tl::small_string> action_ids;
	lesh::tl::vector<lesh::tl::small_string> keymap_ids;
	// `lesh_keymap_bind`'s scratch for one entry's encoded keys, reused.
	lesh::tl::small_string key_scratch;

	// zsh's WORD CHARACTERS (#374), one bit per byte: alphanumerics, every
	// byte at or above 0x80, and `$WORDCHARS`. Pushed by `lesh_word_chars_set`
	// when the shell's variable changes; the word motions test a bit and never
	// ask the host. Starts as zsh's default.
	std::array<std::uint64_t, 4> word_chars =
		lesh::leshper::word_chars_table(lesh::leshper::kDefaultWordChars);

	// THE PANEL DEFINITIONS (ADR-0023, #381): config time, beside the keymaps,
	// environment and not state. `lesh_panel_define` writes them; a paint
	// borrows them by pointer.
	lesh::leshper::panel_registry panels;
	// The panels' reload tokens (ADR-0024 section 6): the user's layers of a
	// panel's option sets as `lesh_panel_save` found them.
	struct panel_saved {
		std::uint64_t token = 0;
		std::uint32_t panel = 0;
		lesh::leshper::panel_options user;
		std::uint32_t user_set = 0;
		lesh::tl::vector<lesh::leshper::panel_action_options> actions;
		std::array<std::uint32_t, lesh::leshper::panel_role_count> styles{};
	};
	lesh::tl::vector<panel_saved> panel_saves;
	std::uint64_t next_panel_save = 1;

	// THE COMPLETION SETTINGS (#371), written by `lesh_complete_setting_set`
	// (`lesh.complete{}`) and read by a field load: the completer through its
	// query, the pager when it opens.
	lesh::leshper::completion_settings completion;

	// THE THEME'S KIND GLYPHS (#381, owner 2026-12-21): one table for every
	// reader that marks a row's kind - the completion popup today, the other
	// panels, `ls` and the prompt as they take it. Written by
	// `lesh_theme_kind_set` (`lesh.theme.kinds{}`), read by the paint.
	lesh::leshper::kind_glyphs kinds;

	// #374's editor memory that no keystroke reads, HERE AND NOT IN `state` on
	// purpose (owner, 2026-12-20): growing `state::walk` cost the type-x /
	// backspace bench 4% in cycles at an unchanged instruction count.
	//
	// `push-line`'s stack, newest last: what a line BEFORE this one set aside,
	// popped by `restore_pushed_line` when the host starts a fresh one.
	lesh::tl::vector<lesh::leshper::pushed_line> pushed;
	// The walk in `state::walk` is a SEARCH (`lesh_history_search`) and this is
	// its prefix, or a QUERY walk (`lesh_history_query_move`), whose indices
	// count the host's matches. Meaningful only while that walk is live; every
	// call that starts a walk sets both.
	lesh::tl::small_string search_prefix;
	bool walk_searching = false;
	bool walk_querying = false;
	// `clear-screen` asked for a cleared terminal (#374): the host clears it,
	// and this, when it carries out the turn's effects, and repaints.
	bool clear_screen_pending = false;
	// The key sequence whose action runs, in the keymap's encoding (#488): a
	// widget's $KEYS. Good only inside the action.
	std::string_view running_keys;
	// THE WORD ESCAPE CLOSED THE AUTOMATIC POPUP ON (#453), by where it starts;
	// `no_word` when none. Read only while `completion.auto_open` is on.
	static constexpr std::size_t no_word = static_cast<std::size_t>(-1);
	std::size_t popup_dismissed = no_word;
	// THE WORD A BACKSPACE MAY BRING THE LIST BACK ON (#457), by where it starts:
	// the one a candidate was just accepted for, or one with nothing to offer. A
	// Backspace in any other word leaves a closed popup closed.
	std::size_t popup_returns = no_word;
	// `lesh_pager_accept` ran in this event, for a word that starts there.
	std::size_t popup_accepted = no_word;
	// The automatic query being made is a key's, from what is held (#457).
	bool popup_from_held = false;
	// The action being run has waited for its completion already (#475).
	bool completion_waited = false;
	// Or runs for a source that answered after that (#407). The popup on the screen
	// as it was, while its rows are gathered again.
	bool completion_late = false;
	lesh::leshper::pager_state popup_before;
};

// The editor, for the duration of one action call.
//
// The staged buffer is a copy, not a view: no accessor lends a pointer into
// editor state, and that has to be true of the implementation and not only of
// the signatures, or the WASM insurance ADR-0006 bought is void.
struct lesh_editor {
	lesh::leshper::state* target = nullptr;
	lesh_registry* registry = nullptr;

	// Staging. `staged` starts as a copy of the buffer and the action edits it;
	// the loop diffs it against the real buffer at commit and applies the one
	// replacement that explains the difference.
	lesh::tl::small_string staged;
	std::size_t staged_cursor = 0;
	bool buffer_written = false;
	bool cursor_written = false;

	// The selection, staged like everything else (#96, spec §6.3). The head is
	// `staged_cursor` - the model has no second stored position - so only the
	// anchor and the flag need a home here. Staged rather than written straight
	// through to the target, because an action that sets the selection and then
	// edits would otherwise have its anchor adjusted a second time by the marker
	// rules at commit, against a diff it had already accounted for.
	std::size_t staged_anchor = 0;
	bool staged_selection_active = false;
	bool selection_written = false;

	// Input pushed with lesh_push_input, delivered at commit so it drains
	// through the keymap after the action's edits have landed.
	lesh::tl::small_string pushed_input;

	// WHAT THE LOOP HAS APPLIED IS REACHED THROUGH `target` (#144). There was a
	// borrowed `applied` pointer here, re-pointed on every `invoke` at a vector
	// the harness owned - and the real loop, whose applier is `take_batch`, never
	// pointed it anywhere, so `lesh_proposal_read` in the running shell walked an
	// empty view while the suggestion was on screen. The view lives in
	// `state::proposals` now, beside the decorations it is the other half of, and
	// the field that has to be set for an action to see it is the one every
	// dispatch path already sets.
	//
	// Still READ-ONLY from the ABI's side: there is no emit function on this
	// handle, so an accepting action can learn what was proposed and can reach
	// the buffer only by staging a write (A-12).

	// A dismissal the action REQUESTED (lesh_proposal_dismiss), honoured by the
	// loop after the action's writes have been committed - the same shape the
	// loop outcomes have, for the same reason: the action goes on running.
	std::uint32_t dismissed_kind = 0;
	bool dismiss_requested = false;
	// `lesh_overlay_dismiss` (#270), the same requested-not-performed shape.
	bool overlay_dismiss_requested = false;

	// What `lesh_complete` found, this call (#139, #168 Phase B).
	//
	// A MEMBER AND NOT A RETURN VALUE, because three ABI calls read it - the
	// count, the span, and the candidates one at a time - and because the handle
	// is reused across dispatches.
	//
	// A BORROWED VIEW AND NOT A LIST. It was a `completion_result` with a
	// `std::vector<candidate>` in it, which put the shell's candidate strings
	// inside the editor handle - a second copy of a list the completer already
	// held. It is the `completion_candidates` EVENT now: a pointer into the
	// host's own storage, valid until the next `want_completion` that host
	// carries out, which is exactly as long as the action that asked.
	//
	// It does NOT become a proposal and the loop never takes it: the candidates'
	// destination is the pager (#138), which the action fills through
	// `lesh_pager_add` before it returns, and a second copy of the list living on
	// past the call would be a second answer to "what is showing".
	lesh::leshper::completion_candidates completion;
	bool completion_ran = false;
	// This call fills the automatic popup (#453, `lesh_pager_auto_begin`).
	bool automatic = false;
	// And it is a key's (#457, `lesh_pager_auto_ask`).
	bool by_key = false;
	// A list this call opens is on no row (`lesh_pager_preselect`).
	bool no_row = false;
	// This call wrote a row of the list into `staged`.
	bool placed = false;
	// `staged` is the line without the list's row, for a question about what was
	// typed. Unless a row is written over it, the commit forgets it.
	bool as_typed = false;
	// This call put a name in front of a blank that was there (`state::on_blank`).
	bool on_blank = false;

	// `lesh_history_move` staged a history entry or the draft this call (#253).
	// The commit reads it to stamp `state::walk.landed` with the generation the
	// write produced - the one the next Up compares against to tell "still
	// walking" from "edited since".
	bool history_landed = false;

	std::uint8_t outcome = 0;  // lesh::leshper::loop_outcome
	std::int32_t exit_status = 0;
	// The function `lesh_run_shell_function` named, meaningful only while
	// `outcome` is `run_shell_function` (#186). A member so its capacity is kept
	// across dispatches.
	lesh::tl::small_string shell_function;

	// Validity, debug-asserted. Zero between calls, so the common bug - an
	// action stashing the handle and using it later - fires an assertion instead
	// of reading a stale buffer. A stashed handle used re-entrantly DURING
	// another call is indistinguishable from the real one and is not caught;
	// catching it would need the token inside the pointer, which C does not
	// give us, and the ABI says "valid for the receiving call" rather than
	// pretending otherwise.
	std::uint64_t call_token = 0;

	// Action recursion depth (#92's ceiling of 64).
	int depth = 0;

	[[nodiscard]] bool live() const noexcept { return call_token != 0; }
};

// The request token: one snapshot, one generation, and the only mint for
// results.
struct lesh_request {
	lesh::tl::small_string buffer;
	std::size_t cursor = 0;
	std::size_t selection_start = 0;
	std::size_t selection_end = 0;
	bool selection_active = false;
	lesh::leshper::generation computed_against;
	std::uint32_t event_kind = 0;

	// Cooperative cancellation. Points at the loop's flag; never owned.
	const std::atomic<bool>* superseded = nullptr;

	// THE MID-COMPUTE YIELD (#202), AND WHY IT HANGS OFF THE CANCELLATION POLL.
	//
	// A reactor that runs on a fiber must give the host the thread back often
	// enough that a keystroke is not left waiting behind a `$PATH` walk. The place
	// a reactor ALREADY checks in is `lesh_request_superseded` - #124's
	// `kPollEvery` in the token sweep, the per-entry poll in the autosuggester's
	// history walk, the poll adjacent to every command NAME `classify_command`
	// classifies (#212: the `$PATH` walk it then makes is the un-yielded unit) - so
	// THE POLL IS THE YIELD, which is #145's record in its own words. Every one of
	// those sites becomes a yield point at no cost to the published interface:
	// `abi.h` is unchanged, `lesh_reactor_fn` is unchanged, and a reactor written
	// against the header gains a yield it never asked for and cannot misuse.
	//
	// CALLED BEFORE THE FLAG IS READ, never after. The host's reason for wanting
	// the thread back is that it may then dispatch a keystroke, and a keystroke
	// that changes the buffer is what SETS the flag - so a poll that read first
	// and yielded second would answer with news one yield out of date and walk one
	// more block for a line the user has already left.
	//
	// NULL IS THE ORDINARY CASE and means "there is nobody to yield to": a reactor
	// dispatched from `loop_harness::react` runs on the host's own stack, where
	// yielding would be yielding to itself. Only `run_reactor_here` called from
	// inside a fiber fills these in.
	//
	// A FUNCTION POINTER AND A `void*`, not a `std::function`, for the reason
	// every other seam in this file is: the token is minted per call on a path
	// that runs per keystroke, and a capturing lambda would allocate there.
	void (*cooperate)(void* userdata) = nullptr;
	void* cooperate_userdata = nullptr;

	// THE HOST (#168 Phase B; host.h). Never owned.
	//
	// Copied onto the token when it is minted, so a reactor on a worker asks the
	// same host the registry holds without reaching back through it. Read-only by
	// construction: ADR-0009 makes the shell thread the sole owner of
	// `shell_state`, and a highlight, a port call and an execution are serialized
	// on it.
	//
	// Null is "no host attached", and it is not an error: every name classifies as
	// LESH_COMMAND_UNKNOWN, which is what a leshper embedded in something that is
	// not this shell would see.
	//
	// CONST, where `registry::host` is not, and the difference is the caller. The
	// only verb a token asks is `classify_command`, which is const and re-entrant;
	// `carry_out` writes the host's own scratch and is the loop's alone. A token
	// that cannot name the second cannot be the route by which a worker reaches
	// it.
	const lesh::leshper::host* host = nullptr;
	// The line is accepted and this is its last frame (#462): the host answers
	// without waiting for a slow filesystem, or not at all.
	bool at_once = false;

	// Mutable because classifying is a QUERY - `lesh_request_command_kind` takes
	// a `const lesh_request*` beside every other reader on this token - and the
	// memo is the cost of asking, not part of the answer.
	mutable lesh::leshper::command_kind_memo command_kinds;

	// The batch under construction. Emit-only from C's side - abi.h has no
	// function that reads any of this back.
	lesh::tl::vector<lesh::leshper::decoration_span>* spans = nullptr;
	lesh::tl::vector<lesh::leshper::virtual_text>* texts = nullptr;
	lesh::tl::vector<lesh::leshper::proposal>* proposals = nullptr;
	lesh::leshper::overlay_decoration* overlay = nullptr;  // #270

	// The virtual clock the snapshot was taken at, in 10 ms ticks, and where
	// `lesh_request_wake_in` records its request (#424): 0 is none, otherwise the
	// ticks asked for, at least 1. Null from a minter that serves no reruns.
	std::uint64_t tick = 0;
	std::uint64_t* wake_in = nullptr;

	std::uint64_t call_token = 0;

	[[nodiscard]] bool live() const noexcept { return call_token != 0; }
};

namespace lesh::leshper {

using registry = ::lesh_registry;
using editor_handle = ::lesh_editor;
using request_token = ::lesh_request;

// ---------------------------------------------------------------------------
// What crosses back into the loop.
// ---------------------------------------------------------------------------

// A loop outcome an action REQUESTED (ADR-0008: requested, never performed).
enum class loop_outcome : std::uint8_t {
	none,
	accept_line,
	cancel_line,
	exit,
	recursive_edit,
	// `bind -x` (#186): the host runs a shell function with the terminal and may
	// answer with a `set_buffer`. An outcome rather than a side channel, so "two
	// requests in one action: the last wins" holds for it as for the other four.
	run_shell_function,
};

// One invocation, C++-side. Copied into a lesh_invocation at the call.
//
// No name in it: the loop dispatched, so the loop knows the name, and it hands
// the registry's own key across rather than a second copy that could disagree
// with it - or allocate, on a path that runs once per keystroke.
struct invocation {
	lesh::tl::small_string keys;
	// The last key as an abi.h key code (#259); 0 when no key dispatched.
	std::uint32_t key = 0;
	std::int64_t numeric_argument = 0;
	bool has_numeric_argument = false;
};

// What the loop learns from running one action.
struct action_result {
	std::int32_t status = LESH_OK;
	loop_outcome outcome = loop_outcome::none;
	std::int32_t exit_status = 0;
	bool buffer_changed = false;
	bool cursor_moved = false;
	effects produced;
};

// A reactor's output is copied at the emit call site: nothing in a batch points
// into the worker's arena, which is what lets #90 reset it under us.
// `decoration_span` and `virtual_text` are in `decoration.h`; `proposal` is in
// `proposal.h`, beside the store that holds the applied ones (#144). Neither
// includes abi.h, so both spell a defaulted constant as a literal, and this is
// where the spellings are checked against each other rather than commented on.
static_assert(LESH_STYLE_NONE == 0u,
              "decoration.h defaults style_id to 0 and means LESH_STYLE_NONE");
static_assert(LESH_PROPOSAL_AUTOSUGGESTION == 0u,
              "proposal.h defaults kind to 0 and means LESH_PROPOSAL_AUTOSUGGESTION");
static_assert(LESH_OVERLAY_MAX_ROWS == overlay_max_rows,
              "decoration.h spells the overlay row cap without abi.h");

// One reactor's answer to one event.
//
// The emitting reactor is the decoration namespace (ADR-0008), so the name
// travels with the batch: replacing a reactor replaces its decorations, and no
// second namespacing mechanism is needed.
struct reactor_batch {
	lesh::tl::small_string reactor;
	generation computed_against;
	std::uint32_t event_kind = 0;
	std::int32_t status = LESH_OK;
	lesh::tl::vector<decoration_span> spans;
	lesh::tl::vector<virtual_text> texts;
	lesh::tl::vector<proposal> proposals;
	// The batch's overlay (#270): empty text is none. One, not a list - see
	// `lesh_emit_overlay`.
	overlay_decoration overlay;
	// The emitting reactor's rank (`reactor_entry::rank`: paint priority, then
	// registration order), stamped by whoever minted the token, so the applier
	// can order layers and rank overlays without reaching the registry.
	std::uint64_t priority = 0;
	// The rerun the compute asked for, in ticks from its snapshot's (#424):
	// 0 is none. Read by the host that minted the token; the harness ignores it.
	std::uint64_t wake_in = 0;
};

// ---------------------------------------------------------------------------
// The loop's three operations. Applying is the first of them, and it is a free
// function rather than a member because there is exactly ONE of it (#144).
// ---------------------------------------------------------------------------

// Interns an action name for a timer effect, answering the handle (#168).
//
// Deduplicated, so arming the same name twice is the same handle and the table is
// bounded by the distinct names ever armed rather than by how often a cadence
// changed. The allocation is here, at arm time, and nowhere on the expiry path.
std::uint32_t intern_timer_action(registry& reg, std::string_view name);

// The name behind a handle; empty for a handle this registry never minted.
[[nodiscard]] std::string_view timer_action_name(const registry& reg,
                                                 std::uint32_t handle) noexcept;

// Applies a batch, if and only if it was computed against the generation the
// editor is still at. Answers whether it was applied.
//
// N-4, AND THE ONLY PLACE IT IS DECIDED. There is no other applier and no other
// way in, so a stale batch is not rejected here so much as it has nowhere else
// to go: `event_loop::take_batch` is this plus a log line and a repaint, and the
// harness path is this and nothing else.
//
// THERE USED TO BE TWO. `loop_harness::apply` kept whole batches in a member and
// `take_batch` wrote `state::marks`, which was survivable while the harness was
// the only thing anybody dispatched through - and stopped being survivable the
// moment the real loop ran actions, because the halves had drifted: the loop
// painted the suggestion and the accessor read the harness's empty vector (#144,
// returned by #141). #118 retired the enum path the same way, and for the same
// reason: one implementation, reached by both callers.
//
// SWAPS, never copies, on both halves. The batch is pooled storage (#126's
// message pool, or the shell channel's recycler) and moving out of it would hand
// the pool back vectors with no capacity, defeating the pooling on the very path
// it was built for. What comes back in the batch is the previous layer's
// storage, which is what the pool wants and what `release` clears.
bool apply_batch(state& target, reactor_batch& batch);

// The same, also answering in `changed` whether the application could have
// changed what is on screen (#270). False only for an empty batch landing on
// an empty layer, which is what most reactors answer about most lines - a
// host may skip the repaint for it.
bool apply_batch(state& target, reactor_batch& batch, bool& changed);

// A stand-in for the event loop, sufficient to exercise every rule the ABI
// makes and honest about being a stand-in.
//
// One handle, reused for every call: an action dispatch must not allocate, and
// a per-call handle would be a heap allocation on the keystroke path.
class loop_harness {
public:
	explicit loop_harness(registry& reg) noexcept : _registry(&reg) {}

	loop_harness(const loop_harness&) = delete;
	loop_harness& operator=(const loop_harness&) = delete;

	// Dispatches an action by name and commits what it staged.
	//
	// LESH_ERR_NOTFOUND when nothing is registered under that name - dispatch
	// through a name the user has not bound is a miss, not a crash.
	action_result invoke(state& target, std::string_view name, const invocation& how);

	// Opens a picker over `source` with `query` on `target`, as
	// `lesh_picker_open` does from an action - for the HOST, which opens one for
	// a command rather than for a key (`zi`, #251). No action runs and nothing is
	// staged: the picker is state of its own. The ABI's status.
	int32_t open_picker(state& target, std::uint32_t source, std::string_view query);

	// Closes `target`'s picker as `lesh_picker_close` does: its keymap layer,
	// the host's `closing` question and the state. For an END that no picker
	// key made - a Ctrl-C, an accept from outside - so the host's snapshot goes
	// whichever way the picker ended. A closed picker is a no-op.
	void close_picker(state& target);

	// Runs every reactor subscribed to `kinds`, against a snapshot of `target`.
	//
	// Synchronous, on this thread, which is the fake part. The token each
	// reactor receives is the real one, generation-bound and emit-only.
	[[nodiscard]] lesh::tl::vector<reactor_batch> react(const state& target, std::uint32_t kinds);

	// APPLYING IS NOT A MEMBER any more, and neither is the store it wrote to:
	// `apply_batch` above is the one applier and `state::proposals` is where the
	// proposals land. See the argument there.

	// Supersedes whatever is in flight. Called by the loop when the buffer moves
	// on; called by a test from inside a reactor to watch the poll notice.
	void supersede() noexcept { _superseded.store(true, std::memory_order_relaxed); }

	// THE OUTCOME LATCH IS GONE (#168). `take_outcome` parked what an action had
	// asked for - accept, cancel, exit, recursive edit - and the driver pulled it
	// off this object after `step` returned, because `step` answers with effects
	// and a latch was the only way an outcome could ride out of the keystroke
	// path. It rides out as an EFFECT now: `invoke` pushes `line_accepted`,
	// `line_cancelled`, `end_of_file` or `recursive_edit_request` onto
	// `action_result::produced`, `invoke_action` folds that into what `step`
	// returns, and the driver carries it out with every other effect. Same "last
	// wins" for two verbs on one key, now because effects are carried out in
	// order rather than because a slot was overwritten.

	// The handle the last invoke used. Exposed so a test can hold what an action
	// would have stashed and see that it went dead, without a death test having
	// to be the only evidence that handle validity is enforced.
	[[nodiscard]] const editor_handle* handle() const noexcept { return &_handle; }

	// THE HOST IS THE REGISTRY'S (#168). `set_shell_knowledge` was here, which
	// made a setter on the FAKE host the way a real shell told the editor where
	// its own tables were. It hangs off `registry::host` now - one borrowed
	// pointer beside `host_prompt`, answering command kinds and completion
	// alike - and `react` reads it from there.

private:
	registry* _registry;
	editor_handle _handle;
	std::atomic<bool> _superseded{false};
};

// True when the handle is one a call is currently allowed to use. The predicate
// behind the debug assertion in every accessor, exposed so it can be asserted
// on directly rather than only by dying.
[[nodiscard]] bool handle_is_live(const editor_handle* handle) noexcept;
[[nodiscard]] bool token_is_live(const request_token* token) noexcept;

// Hands the registry the built-in actions (F-13), a constant table of functions
// that reach the editor through the ABI and by no other route (default_actions.h).
//
// Defined in builtin_actions.cpp, which includes abi.h and nothing else from
// this module. Answers how many were registered.
std::size_t register_builtin_actions(registry& reg);

// Registers the pager's actions (#138; #230 replaced the filter pair) -
// cycling, typing and backspacing into the buffer, accepting, closing, and
// the three that fill it from a reactor's proposals.
//
// ITS OWN TRANSLATION UNIT, and that is the no-side-door rule showing where the
// boundary is. src/leshper/pager.cpp renders and decides, and to do either it
// must see `state` and `surface`; a file that has seen those cannot also be
// held to the ABI by the compiler. So the actions live in
// src/leshper/pager_actions.cpp, which includes abi.h and nothing else from
// leshper - exactly builtin_actions.cpp's shape, declared here for the same
// reason `register_builtin_actions` is. Answers how many were registered.
std::size_t register_pager_actions(registry& reg);

// Registers the panel actions (ADR-0023, #381): moving, accepting, picking,
// switching views and filters, closing and editing the query of the focused
// panel. Its own translation unit against abi.h alone, `register_pager_actions`'s
// shape and reason.
std::size_t register_panel_actions(registry& reg);

// Defines the built-in picker panels (ADR-0023 step 4, #381): `history`, which
// Ctrl-R's `history_search` opens, and `directories`, `zi`'s. Each is the
// picker's look (`make_picker_panel`) with today's option set - ten rows,
// below, the query on the edit line, the source's first filter - and its rows
// through the picker's lane. Called once, on a registry with no panels yet,
// so the ids are LESH_PANEL_HISTORY and LESH_PANEL_DIRECTORIES. The role
// names are interned at the first open, as the popup's are, not here.
void install_builtin_panels(registry& reg);

// THE BUILT-IN REACTORS ARE THE HOST'S (#168 Phase B). The highlighter
// (F-20/F-21/F-22) and the autosuggester (F-24 to F-26) were declared here and
// defined in `src/leshper/builtin_reactors.cpp`; they are `src/ui/reactors.h`
// and `src/ui/reactors.cpp` now, in `lesh::ui`. Nothing about how they reach the
// editor changed - each is a function pointer and a `void*` in the reactor
// table, registered through the ABI and reachable by no other route (A-11) -
// which is why the move cost this header a deletion and the ui layer one
// include. What they DO is knowledge: a parse, the shell's tables, a `$PATH`
// sweep, a history walk. The editor only colours regions.

} // namespace lesh::leshper
