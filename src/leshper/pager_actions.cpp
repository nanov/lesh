// The pager's actions, registered through the ABI and reachable by no other
// route (#138, ADR-0008, spec §6.9).
//
// LOOK AT THE INCLUDES, the same way builtin_actions.cpp and vi.cpp ask you to.
// This file sees `leshper/abi.h` and nothing else from leshper - not state.h,
// not pager.h, not surface.h. It cannot touch `pager_state`, cannot push the
// pager's keymap, and cannot decide what an accepted candidate inserts; every
// one of those is a door abi.h opens, which means a Lua binding can write this
// file's contents and a plugin can replace any action in it.
//
// THAT IS WHY THE PAGER IS TWO TRANSLATION UNITS. pager.cpp renders and decides
// and must see `state` and `surface` to do it; this one must NOT see them, or
// the compiler stops being what holds the boundary. Splitting them is the
// cheapest way to have both, and registry.h says so where the declaration
// crosses.
//
// #117 CALLED THIS ONE OUT BY NAME: "the pager needs zero special dispatch".
// Nothing below is reached by a branch in editor.cpp. The pager's keymap is
// opaque with a default action, and that is the whole mechanism - unbound
// printables arrive at `pager_self_insert` through the same per-keymap default
// that hands `f` its target character in vi.

#include "leshper/abi.h"
#include "leshper/default_actions.h"

#include <cstddef>
#include <cstdint>

namespace {

// The longest candidate these actions will copy through a stack buffer, and the
// same number builtin_actions.cpp picked for the same reason: an action runs on
// the keystroke path and the alternative is a heap allocation per keypress. A
// completion candidate past 4 KiB is not a candidate anybody is reading.
constexpr size_t kCandidateBytes = 4096;

// --- Moving ----------------------------------------------------------------

// A `list` menu's answer to a key it does not navigate with (#371): the list
// closes and the key goes back through the keymap the line had, as though the
// list had never been there - so Enter runs the line, an arrow moves the
// cursor, and Tab completes again (which lists again, bash's second Tab).
int32_t give_the_key_back(lesh_editor* editor, const lesh_invocation* how) {
	const int32_t status = lesh_pager_close(editor);
	if (status != LESH_OK || how == nullptr)
		return status;
	if (how->keys == nullptr || how->keys_length == 0) {
		(void)lesh_push_running_keys(editor);   // an arrow
		return LESH_OK;
	}
	return lesh_push_input(editor, how->keys, how->keys_length);
}

int32_t list_the_folder(lesh_editor* editor, bool as_popup);
bool is_popup(lesh_editor* editor);

int32_t move_by(lesh_editor* editor, const lesh_invocation* how, int64_t by, uint32_t axis) {
	// INTO AN AUTOMATIC POPUP WHOSE WORD HAS MOVED ON (#453): the list is the
	// last word's, so it is filled again first. Nothing left to walk is the key
	// pressed with no popup, and it goes back to the line.
	int32_t stale = 0;
	if (lesh_pager_auto_state(editor, &stale) == LESH_OK && stale != 0) {
		(void)lesh_action_invoke(editor, "popup_open_automatically", how);
		if (lesh_pager_auto_state(editor, nullptr) != LESH_OK)
			return give_the_key_back(editor, how);
	}
	size_t count = 0;
	size_t selected = 0;
	const bool only = lesh_pager_status(editor, nullptr, &count, &selected) == LESH_OK
	                  && count == 1 && selected == SIZE_MAX;
	const int32_t status = lesh_pager_move(editor, by, axis);
	// INTO A LIST OF ONE: there is nothing to swap it for, so it is completed, as
	// Tab with no list open completes the only match.
	uint32_t trailer = 0;
	if (only && status == LESH_OK && lesh_pager_written(editor, &trailer) == LESH_OK) {
		const bool popup = is_popup(editor);
		const int32_t accepted = lesh_pager_accept(editor);
		return accepted == LESH_OK && trailer == '/' ? list_the_folder(editor, popup) : accepted;
	}
	// A move with no pager is not an error: a key bound in the pager's map can
	// only arrive while it is pushed, and a user who bound one elsewhere gets
	// nothing rather than a beep.
	if (status == LESH_ERR_NOTFOUND)
		return LESH_OK;
	if (status == LESH_ERR_REFUSED)
		return give_the_key_back(editor, how);
	return status;
}

bool is_popup(lesh_editor* editor) {
	uint32_t menu = LESH_PAGER_MENU_SELECT;
	return lesh_pager_menu(editor, &menu) == LESH_OK && menu == LESH_PAGER_MENU_POPUP;
}

// Tab moves on, wrapping, in every menu. In the completion popup (#381) it is
// a move like Down: from nothing highlighted it picks the first entry, and it
// counts for `enter = "moved"`. A lone candidate never opens a popup, because
// F-30 inserts it directly.
int32_t pager_next(lesh_editor* editor, const lesh_invocation* how, void*) {
	return move_by(editor, how, 1, LESH_PAGER_BY_CANDIDATE);
}

int32_t pager_previous(lesh_editor* editor, const lesh_invocation* how, void*) {
	return move_by(editor, how, -1, LESH_PAGER_BY_CANDIDATE);
}

int32_t pager_next_row(lesh_editor* editor, const lesh_invocation* how, void*) {
	return move_by(editor, how, 1, LESH_PAGER_BY_ROW);
}

int32_t pager_previous_row(lesh_editor* editor, const lesh_invocation* how, void*) {
	return move_by(editor, how, -1, LESH_PAGER_BY_ROW);
}

// --- Accepting and closing --------------------------------------------------

// A-12's accepting action, and it is one call because the decision it carries
// out - what a candidate of this kind inserts - belongs to the editor, where
// F-30's common-prefix insertion also reads it. Two copies of the trailing-byte
// rule would be two answers to "does a directory get a slash".
int32_t pager_accept(lesh_editor* editor, const lesh_invocation* how, void*) {
	// THE POPUP'S ENTER (#381, ADR-0023 B6), by the `enter` setting: `line`
	// never takes the row, `moved` takes it only after a move, `accept` takes
	// whatever is highlighted. With nothing highlighted Accept finds nothing
	// below and Enter is the line's in every mode.
	if (is_popup(editor)) {
		uint32_t rule = 0;
		int32_t moved = 1;
		if (lesh_pager_enter(editor, &rule) == LESH_OK) {
			if (rule == 2)
				return give_the_key_back(editor, how);
			if (rule == 0 && lesh_pager_moved(editor, &moved) == LESH_OK && moved == 0)
				return give_the_key_back(editor, how);
		}
	}
	const int32_t status = lesh_pager_accept(editor);
	if (status != LESH_ERR_NOTFOUND)
		return status;
	// OPEN ON NOTHING (#371): a `list` menu, or a re-listed `cycle` one. Enter
	// there is the line's Enter.
	int32_t open = 0;
	size_t selected = 0;
	if (lesh_pager_status(editor, &open, nullptr, &selected) == LESH_OK && open != 0
	    && selected == SIZE_MAX)
		return give_the_key_back(editor, how);
	return LESH_OK;
}

// Ctrl-Y (#381): takes the highlighted row whatever `enter` says, and does
// nothing when none is highlighted.
int32_t pager_confirm(lesh_editor* editor, const lesh_invocation*, void*) {
	const int32_t status = lesh_pager_accept(editor);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

// Escape: the line is what was typed again, and a popup stays closed for this
// word (#453).
int32_t pager_close(lesh_editor* editor, const lesh_invocation*, void*) {
	return lesh_pager_cancel(editor);
}

// --- Typing (#230, which retired F-29's filter) -----------------------------

// Re-runs completion over the just-edited buffer and SHOWS what it finds -
// the second half of both actions below, and the fill loop is deliberately
// `offer_completion`'s (builtin_actions.cpp) with `lesh_pager_show` where
// that one commits: a re-run under a typed key must never take F-30's insert
// branch, or typing `p` over `album.txt alpha.txt` would write `alpha.txt `
// into the buffer - text nobody typed. `show` keeps a one-entry list ON
// SCREEN for the same reason.
//
// WHY THE PAGER STAYS OPEN ACROSS THE RE-RUN: continuity is the point of
// typing-to-narrow. The list closes and reopens inside this one action turn -
// `lesh_pager_open` drops the old set, `show` raises the new one - and the
// screen only ever sees the finished state, so to the user the menu simply
// narrows as the token grows. fish is the reference: it inserts the character
// and re-runs completion with the pager up.
//
// WHY A TOKEN THAT MATCHES NOTHING CLOSES rather than showing an empty menu:
// an empty menu paints zero rows (`showing()` is already false), so "open but
// empty" would be an INVISIBLE pager whose opaque keymap still swallowed
// Enter and Tab - the exact silently-disagreeing-state shape this ticket
// retired the filter for. Closing pops the keymap too, so the next key means
// what the line says it means.
//
// AND NO COMPLETER AT ALL ALSO CLOSES: the buffer just changed under a list
// that only a re-run could vouch for, and the span the pager opened on may no
// longer be the token's. With nothing to re-ask, dropping the stale menu is
// the honest degrade - zsh's `menu-select` does exactly this (a self-insert
// ends menu selection), and zsh is the lineage F-11 names.
//
// WHAT THE RE-RUN COSTS, per keystroke and only while a menu is open: exactly
// one Tab. Synchronous on the loop thread, which is §6.9 decision 2's v1
// shape, and the same price `complete_word` already pays a SECOND time when a
// completed directory stays open. For a path token that is one readdir of one
// directory - never a tree walk; for command position it is the `$PATH` walk,
// memoized per call (completion.cpp). The pager's own keys - cycling, accept,
// close - never come through here and pay nothing, and the paint path is
// untouched: `render_pager` allocates nothing new for a shorter list.
// Candidate `index`'s match spans (#381) onto the candidate just added. False
// once the answer has none, so a menu that is not the popup asks once per Tab
// and not once per candidate. builtin_actions.cpp has the same eight lines for
// `offer_completion`: each file sees abi.h and nothing else.
bool copy_completion_spans(lesh_editor* editor, size_t index) {
	constexpr size_t kMostSpans = LESH_COMPLETION_MOST_SPANS;
	uint32_t pairs[2 * kMostSpans];
	size_t count = 0;
	if (lesh_completion_spans(editor, index, pairs, kMostSpans, &count) != LESH_OK)
		return false;
	for (size_t i = 0; i < count && i < kMostSpans; ++i)
		(void)lesh_pager_span(editor, pairs[2 * i], pairs[2 * i + 1]);
	return true;
}

// Candidate `index`'s description (#308, #381) onto the candidate just added.
// False once the answer carries none, so a list with no descriptions asks
// once. One too long for the scratch is left out, never cut mid-character.
bool copy_completion_description(lesh_editor* editor, size_t index) {
	char text[1024];
	size_t length = 0;
	if (lesh_completion_description(editor, index, text, sizeof text, &length) == LESH_ERR_NOTFOUND)
		return false;
	if (length != 0 && length <= sizeof text)
		(void)lesh_pager_describe(editor, text, length);
	return true;
}

int32_t relist_completions(lesh_editor* editor) {
	size_t count = 0;
	int32_t waiting = 0;
	int32_t status = lesh_complete_or_wait(editor, &count, "popup_open_automatically", &waiting);
	if (status == LESH_ERR_NOTFOUND)
		return lesh_pager_close(editor);   // no completer can vouch for the list
	if (waiting != 0)
		return LESH_OK;   // no list is open: one that is open is never kept waiting
	if (status != LESH_OK)
		return status;
	size_t from = 0;
	size_t to = 0;
	status = lesh_completion_range(editor, &from, &to);
	if (status != LESH_OK)
		return status;
	status = lesh_pager_open(editor, from, to);
	if (status != LESH_OK)
		return status;
	(void)lesh_pager_link_completion(editor);
	bool spans = true;
	bool described = true;
	char candidate[kCandidateBytes];
	for (size_t index = 0; index < count; ++index) {
		size_t length = 0;
		uint32_t kind = LESH_PAGER_WORD;
		// A candidate too long for the scratch is SKIPPED, not truncated -
		// offer_completion's rule, for offer_completion's reason.
		if (lesh_completion_candidate(editor, index, candidate, sizeof(candidate),
		                              &length, &kind) != LESH_OK)
			continue;
		if (length > sizeof(candidate))
			continue;
		if (lesh_pager_add(editor, candidate, length, kind) != LESH_OK)
			continue;
		if (spans)
			spans = copy_completion_spans(editor, index);
		if (described)
			described = copy_completion_description(editor, index);
	}
	return lesh_pager_show(editor);
}

// What the folder just named in the line holds, on no row.
int32_t list_the_folder(lesh_editor* editor, bool as_popup) {
	(void)lesh_pager_preselect(editor, 0);
	if (as_popup)
		(void)lesh_pager_force_menu(editor, LESH_PAGER_MENU_POPUP);
	(void)lesh_pager_auto_ask(editor);   // refused where the list is not the popup
	return relist_completions(editor);
}

// A CHARACTER TYPED BEHIND A NAME FROM THE LIST keeps the name and closes the
// list, as in zsh and in fish: it is the next word's, or the next part of the
// path. The byte lesh added behind the name gives way as zsh's does: `/` and a
// space are not doubled, and `;`, `&` and `|` take the space's place. `/` behind
// a folder lists what is in it.
int32_t type_behind_the_name(lesh_editor* editor, const lesh_invocation* how, uint32_t trailer) {
	const char one = how->keys_length == 1 ? how->keys[0] : '\0';
	const bool popup = is_popup(editor);
	int32_t status = lesh_pager_accept(editor);
	if (status != LESH_OK)
		return status;
	if (one == '/' && trailer == '/')
		return list_the_folder(editor, popup);
	if (trailer == ' ' && (one == ' ' || one == ';' || one == '&' || one == '|'))
		(void)lesh_name_blank(editor);
	if (one == ' ' && trailer == ' ')
		return LESH_OK;
	size_t cursor = 0;
	if (trailer == ' ' && (one == ';' || one == '&' || one == '|')
	    && lesh_cursor_get(editor, &cursor) == LESH_OK && cursor > 0)
		status = lesh_buffer_replace(editor, cursor - 1, cursor, nullptr, 0);
	return status != LESH_OK ? status : lesh_action_invoke(editor, "self_insert", how);
}

// The keymap's DEFAULT ACTION (#230). #117 decision 4 built the per-keymap
// default for exactly this dispatch shape; what changed is what it DOES: the
// key edits the buffer through the ordinary `self_insert` - composed by name,
// so it is the same staged write with the same F-4 coalescing a bare keystroke
// gets - and then the menu is re-listed over the grown token.
//
// ONLY A PRINTABLE TYPES. Dispatch sends nothing else here since #492, but a
// user may bind this name to any key, and a control byte is not text.
int32_t pager_self_insert(lesh_editor* editor, const lesh_invocation* how, void*) {
	if (how == nullptr || how->keys == nullptr || how->keys_length == 0)
		return LESH_OK;
	const unsigned char first = static_cast<unsigned char>(how->keys[0]);
	if (how->keys_length == 1 && (first < 0x20 || first == 0x7F))
		return LESH_OK;
	uint32_t trailer = 0;
	if (lesh_pager_written(editor, &trailer) == LESH_OK)
		return type_behind_the_name(editor, how, trailer);
	if (first == '/' && lesh_pager_slash(editor) == LESH_OK)
		return LESH_OK;
	if (lesh_pager_auto_state(editor, nullptr) == LESH_OK)
		return lesh_action_invoke(editor, "self_insert", how);   // `pager_auto`'s slash
	// An automatic popup is filtered after the step (`follow_typing`, #457),
	// entered or not, and a typed character is the line's again: nothing stays selected.
	const bool waits = lesh_pager_auto_leave(editor) == LESH_OK;
	const int32_t status = lesh_action_invoke(editor, "self_insert", how);
	if (status != LESH_OK || waits)
		return status;
	return relist_completions(editor);
}

// Backspace: an ordinary `delete_backward_char` on the buffer, then the same
// re-run - so backing out of a typed character returns to the wider menu the
// shorter token earns. At the start of the line the delete is its usual
// no-op and the re-run simply re-lists; the close-when-empty rule above is
// what retires the old "backspace on an empty filter closes" special case.
// THE PAUSE IS OVER (#453): the host runs this when typing has rested on a word.
// The re-list's own calls, marked as nobody's request.
int32_t popup_open_automatically(lesh_editor* editor, const lesh_invocation*, void*) {
	if (lesh_pager_auto_begin(editor) != LESH_OK)
		return LESH_OK;
	return relist_completions(editor);
}

// Escape over a popup nobody moved into. In vi's insert mode the key also does
// what it does there: the popup came unasked, and leaving insert mode must not
// take a second Escape because of it.
int32_t popup_dismiss(lesh_editor* editor, const lesh_invocation*, void*) {
	if (lesh_pager_auto_dismiss(editor) != LESH_OK)
		return LESH_OK;
	static constexpr char insert[] = "vi_insert";
	char mode[sizeof insert];
	size_t length = 0;
	if (lesh_mode_get(editor, mode, sizeof mode, &length) != LESH_OK || length != sizeof insert - 1)
		return LESH_OK;
	for (size_t i = 0; i < length; ++i)
		if (mode[i] != insert[i])
			return LESH_OK;
	return lesh_push_input(editor, "\x1b", 1);
}

int32_t pager_backspace(lesh_editor* editor, const lesh_invocation* how, void*) {
	lesh_invocation none{};
	// Behind a name from the list it is the line's Backspace, as in zsh and fish.
	if (lesh_pager_written(editor, nullptr) == LESH_OK) {
		const int32_t kept = lesh_pager_accept(editor);
		return kept != LESH_OK
		           ? kept
		           : lesh_action_invoke(editor, "delete_backward_char", how != nullptr ? how : &none);
	}
	const bool waits = lesh_pager_auto_leave(editor) == LESH_OK;
	const int32_t status =
		lesh_action_invoke(editor, "delete_backward_char", how != nullptr ? how : &none);
	if (status != LESH_OK || waits)
		return status;
	return relist_completions(editor);
}

// --- The three clients (#137 decision 3: one pager, three clients) ----------

// Fills the pager from the proposals of one kind and commits it.
//
// This is what makes "one pager, three clients" a fact rather than a claim: the
// three actions below differ in a proposal kind and a span, and in nothing else.
// A reactor proposed; an action decides (ADR-0008's asymmetry) - and the
// deciding is F-30's, taken by `lesh_pager_commit` on everyone's behalf.
int32_t show_proposals(lesh_editor* editor, uint32_t proposal_kind, uint32_t candidate_kind,
                       size_t from, size_t to) {
	int32_t status = lesh_pager_open(editor, from, to);
	if (status != LESH_OK)
		return status;

	char candidate[kCandidateBytes];
	for (size_t index = 0;; ++index) {
		size_t length = 0;
		status = lesh_proposal_read(editor, proposal_kind, index, candidate,
		                            sizeof(candidate), &length);
		if (status == LESH_ERR_NOTFOUND)
			break;
		// A candidate too long to copy is SKIPPED rather than truncated: half a
		// pathname inserted into a command line is worse than an absent one.
		if (status == LESH_ERR_TOOSMALL)
			continue;
		if (status != LESH_OK)
			return status;
		status = lesh_pager_add(editor, candidate, length, candidate_kind);
		if (status != LESH_OK)
			return status;
	}
	return lesh_pager_commit(editor, nullptr);
}

int32_t pager_show_completions(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t cursor = 0;
	const int32_t status = lesh_cursor_get(editor, &cursor);
	if (status != LESH_OK)
		return status;
	// `[cursor, cursor)` is the honest default and not the last word: a
	// completer knows the token it classified (C-6) and opens the pager over
	// that span itself. This action exists for a reactor that proposed
	// completions with no completer in front of it.
	return show_proposals(editor, LESH_PROPOSAL_COMPLETION, LESH_PAGER_WORD, cursor, cursor);
}

int32_t pager_show_history_matches(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t length = 0;
	const int32_t status = lesh_buffer_length(editor, &length);
	if (status != LESH_OK)
		return status;
	// A history entry replaces the WHOLE line, and nothing trails it - which is
	// what LESH_PAGER_PLAIN means and why the kind is not a file-type set.
	return show_proposals(editor, LESH_PROPOSAL_HISTORY_MATCH, LESH_PAGER_PLAIN, 0, length);
}

int32_t pager_show_suggestions(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t cursor = 0;
	const int32_t status = lesh_cursor_get(editor, &cursor);
	if (status != LESH_OK)
		return status;
	// A suggestion is a CONTINUATION: it is inserted at the cursor and replaces
	// nothing, which is the same span an empty completion uses and a different
	// meaning for it.
	return show_proposals(editor, LESH_PROPOSAL_AUTOSUGGESTION, LESH_PAGER_PLAIN, cursor,
	                      cursor);
}

// --- The picker (#251): Ctrl-R's incremental history search ------------------
//
// THE PAGER'S SHAPE, ONE LAYER OVER. An opaque keymap with a default action,
// verbs through abi.h and nothing else - so a binding could write every one of
// these, and `zi` (#251's second track) reuses all but the opener.

// `<C-r>` in emacs: open the `history` panel (ADR-0023 step 4) with the LINE
// AS THE QUERY, atuin's and fish's behaviour - `git` then Ctrl-R searches for
// `git` - and the definition's option set, which is today's: ten rows below
// the line, the query on the edit line, the global filter first. A line longer
// than the scratch opens with an empty query rather than a truncated one: half
// a query matches things the whole one would not.
//
// SINCE ADR-0023 STEP 5 the open is `history_search`'s option set, which is
// that by default (B9) and whatever `lesh.panels.history{...}` made it since.
int32_t history_search(lesh_editor* editor, const lesh_invocation*, void*) {
	static constexpr char action[] = "history_search";
	const int32_t status = lesh_panel_open_as(editor, LESH_PANEL_HISTORY, action, sizeof action - 1);
	// No host is no history: the key does nothing, which is not an error.
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

// `history_up` (ADR-0023 step 5): the same panel with its own set - the
// owner's atuin-like look, the query typed in the panel from the line's
// prefix. Unbound: Up stays the history walk (B1), and
// `lesh.keymap.set("emacs", "<Up>", "history_up")` is how one opts in.
int32_t history_up(lesh_editor* editor, const lesh_invocation*, void*) {
	static constexpr char action[] = "history_up";
	const int32_t status = lesh_panel_open_as(editor, LESH_PANEL_HISTORY, action, sizeof action - 1);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

int32_t picker_edit(lesh_editor* editor, uint32_t op) {
	const int32_t status = lesh_picker_edit(editor, op, nullptr, 0);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

// The keymap's default: a printable types into the QUERY. A lone control byte
// is swallowed, `pager_self_insert`'s rule and reason.
int32_t picker_self_insert(lesh_editor* editor, const lesh_invocation* how, void*) {
	if (how == nullptr || how->keys == nullptr || how->keys_length == 0)
		return LESH_OK;
	const unsigned char first = static_cast<unsigned char>(how->keys[0]);
	if (how->keys_length == 1 && (first < 0x20 || first == 0x7F))
		return LESH_OK;
	const int32_t status =
		lesh_picker_edit(editor, LESH_PICKER_INSERT, how->keys, how->keys_length);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

int32_t picker_backward_delete_char(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_edit(e, LESH_PICKER_DELETE_BACKWARD);
}
int32_t picker_delete_char(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_edit(e, LESH_PICKER_DELETE_FORWARD);
}
int32_t picker_backward_kill_word(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_edit(e, LESH_PICKER_KILL_WORD_BACKWARD);
}
int32_t picker_kill_to_start(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_edit(e, LESH_PICKER_KILL_TO_START);
}
int32_t picker_kill_to_end(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_edit(e, LESH_PICKER_KILL_TO_END);
}
int32_t picker_backward_char(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_edit(e, LESH_PICKER_CURSOR_LEFT);
}
int32_t picker_forward_char(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_edit(e, LESH_PICKER_CURSOR_RIGHT);
}
int32_t picker_beginning_of_line(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_edit(e, LESH_PICKER_CURSOR_START);
}
int32_t picker_end_of_line(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_edit(e, LESH_PICKER_CURSOR_END);
}

int32_t picker_step(lesh_editor* editor, int64_t by) {
	const int32_t status = lesh_picker_move(editor, by);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}
int32_t picker_next(lesh_editor* e, const lesh_invocation*, void*) { return picker_step(e, 1); }
int32_t picker_previous(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_step(e, -1);
}
// A page is the ten rows a picker shows on an ordinary terminal; on a short one
// the window scrolls by its own height regardless, because the selection leads.
int32_t picker_next_page(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_step(e, 10);
}
int32_t picker_previous_page(lesh_editor* e, const lesh_invocation*, void*) {
	return picker_step(e, -10);
}

int32_t picker_cycle_filter(lesh_editor* editor, const lesh_invocation*, void*) {
	const int32_t status = lesh_picker_cycle_filter(editor);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

// Tab and Right (#251, owner): the selection goes on the line to be EDITED.
int32_t picker_accept(lesh_editor* editor, const lesh_invocation*, void*) {
	const int32_t status = lesh_picker_accept(editor);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

// Enter (#251, owner; atuin's `enter_accept = true`): the selection RUNS. By
// name through `accept_line`, so it is the action Enter runs anywhere - the
// syntax layer's F-35 decision included - and a user who rebound
// `accept_line` gets theirs. With nothing selected Enter does nothing: running
// the query, or the line the picker opened over, would be running something the
// user did not pick.
int32_t picker_accept_line(lesh_editor* editor, const lesh_invocation*, void*) {
	const int32_t status = lesh_picker_accept(editor);
	if (status == LESH_ERR_NOTFOUND)
		return LESH_OK;
	if (status != LESH_OK)
		return status;
	lesh_invocation none{};
	return lesh_action_invoke(editor, "accept_line", &none);
}

// Esc and Ctrl-G: close, and the line is what it was - it was never touched.
int32_t picker_cancel(lesh_editor* editor, const lesh_invocation*, void*) {
	return lesh_picker_close(editor);
}

// snake_case, per #93.
//
// NOT BOUND OUTSIDE THE PAGER'S OWN KEYMAP, and deliberately. The keys that
// OPEN a pager belong to the completer (#139) and to the suggestion-binding
// ticket (#140); what is decided here is only what the keys inside one mean.
constexpr lesh::leshper::default_action builtins[] = {
	{".pager_next", pager_next},
	{".pager_previous", pager_previous},
	{".pager_next_row", pager_next_row},
	{".pager_previous_row", pager_previous_row},
	{".pager_accept", pager_accept},
	{".pager_close", pager_close},
	{".pager_confirm", pager_confirm},
	{".pager_self_insert", pager_self_insert},
	{".pager_backspace", pager_backspace},
	{".popup_open_automatically", popup_open_automatically},
	{".popup_dismiss", popup_dismiss},
	{".pager_show_completions", pager_show_completions},
	{".pager_show_history_matches", pager_show_history_matches},
	{".pager_show_suggestions", pager_show_suggestions},
	// #251's. `history_search` is what emacs's `<C-r>` opens; the rest are the
	// picker keymap's.
	{".history_search", history_search},
	{".history_up", history_up},
	{".picker_self_insert", picker_self_insert},
	{".picker_backward_delete_char", picker_backward_delete_char},
	{".picker_delete_char", picker_delete_char},
	{".picker_backward_kill_word", picker_backward_kill_word},
	{".picker_kill_to_start", picker_kill_to_start},
	{".picker_kill_to_end", picker_kill_to_end},
	{".picker_backward_char", picker_backward_char},
	{".picker_forward_char", picker_forward_char},
	{".picker_beginning_of_line", picker_beginning_of_line},
	{".picker_end_of_line", picker_end_of_line},
	{".picker_next", picker_next},
	{".picker_previous", picker_previous},
	{".picker_next_page", picker_next_page},
	{".picker_previous_page", picker_previous_page},
	{".picker_cycle_filter", picker_cycle_filter},
	{".picker_accept", picker_accept},
	{".picker_accept_line", picker_accept_line},
	{".picker_cancel", picker_cancel},
};
constexpr auto builtins_index = lesh::leshper::index_default_actions(builtins);
constexpr lesh::leshper::default_action_set builtins_set =
	lesh::leshper::default_actions_of(builtins, builtins_index);

} // namespace

// Out of line rather than in registry.h, so that this file needs no leshper
// header but abi.h. Declared in registry.h; see the note at the top.
namespace lesh::leshper {

std::size_t register_pager_actions(lesh_registry& reg) {
	return add_default_actions(reg, builtins_set);
}

} // namespace lesh::leshper
