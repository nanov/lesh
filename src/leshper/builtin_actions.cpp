// The built-in actions, registered through the ABI and reachable by no other
// route (#93, ADR-0008).
//
// LOOK AT THE INCLUDES. This file sees `leshper/abi.h`, and headers over it
// alone (default_actions.h, keymap.h), and nothing else from
// leshper - not state.h, not text.h, not registry.h. It cannot reach the buffer
// except by copying it out, cannot move the cursor except by staging a write,
// and cannot ask where a grapheme cluster ends except by asking the editor. It
// is a binding written in C++, held to exactly the surface the Lua binding will
// get, by the compiler rather than by anyone's care.
//
// That is what "no native side door" means, and it is why the friction is worth
// paying: ADR-0008 measured the copy-accessor cost as noise against N-1's
// millisecond and took it, so that the ABI is exercised by the thing that runs
// on every keystroke instead of rotting until the first plugin arrives.
//
// The one place the shortcut is visible: `register_builtin_actions` is declared
// in registry.h so the loop can call it, and defined here. The declaration
// crosses; nothing else does.
//
// NOT WIRED TO THE KEYMAP YET. editor.cpp still dispatches its `action` enum
// through a switch, and the first nine below are the same behaviours written
// against the ABI. The keymap stack that makes this the only implementation is
// the rest of #93's work; until it lands, LeshperAbiEquivalence in the unit
// tests asserts the two paths agree on buffer, cursor, generation and undo
// history, so the duplication is caught by a test rather than by a reader.
//
// The accepting actions (#133, and #149's per-character one) have no twin on the
// enum path and never will: there is nothing for a switch to dispatch to,
// because what they act on is a reactor's proposal and the enum path has no
// reactors.

#include "leshper/abi.h"
#include "leshper/default_actions.h"
#include "leshper/keymap.h"

#include <cstddef>
#include <cstdint>

namespace {

// The longest text these actions will copy through a stack buffer. A stack
// buffer, because an action runs on the keystroke path and the alternative is a
// heap allocation per keypress; a command line past 4 KiB is a paste, and a
// paste is not something anyone is autosuggesting or killing a word out of.
// Past it a read answers LESH_ERR_TOOSMALL, which is the honest "the bytes are
// there and they did not fit" rather than a truncation that would mean
// something else.
constexpr size_t kCandidateBytes = 4096;

// Every action here is: read the cursor, ask the editor a geometry question,
// stage one write. Two accessor calls and a motion, per keystroke, which is the
// friction the ADR priced.

// How many times an action repeats: its count, at least one, capped so
// a fat-fingered argument cannot spin the keystroke.
int64_t count_of(const lesh_invocation* how) {
	if (how == nullptr || how->has_numeric_argument == 0 || how->numeric_argument <= 1)
		return 1;
	return how->numeric_argument > 100000 ? 100000 : how->numeric_argument;
}

// Where `count` applications of `motion` from `from` land.
int32_t move_times(lesh_editor* editor, size_t from, lesh_motion motion, int64_t count,
                   size_t* out) {
	*out = from;
	for (; count > 0; --count) {
		size_t next = 0;
		const int32_t status = lesh_position_move(editor, *out, motion, &next);
		if (status != LESH_OK)
			return status;
		if (next == *out)
			break;
		*out = next;
	}
	return LESH_OK;
}

int32_t cursor_to(lesh_editor* editor, lesh_motion motion, int64_t count = 1) {
	size_t cursor = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status != LESH_OK)
		return status;
	size_t target = 0;
	status = move_times(editor, cursor, motion, count, &target);
	if (status != LESH_OK)
		return status;
	return lesh_cursor_set(editor, target);
}

// Deletes from the cursor back to wherever `motion` lands. Answers LESH_OK
// having done nothing when the motion did not move - backspace at the start of
// the line is the ordinary case, not an error.
int32_t delete_back_to(lesh_editor* editor, lesh_motion motion, int64_t count) {
	size_t cursor = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status != LESH_OK)
		return status;
	size_t from = 0;
	status = move_times(editor, cursor, motion, count, &from);
	if (status != LESH_OK)
		return status;
	if (from >= cursor)
		return LESH_OK;
	return lesh_buffer_replace(editor, from, cursor, nullptr, 0);
}

int32_t self_insert(lesh_editor* editor, const lesh_invocation* invocation, void*) {
	if (invocation == nullptr)
		return LESH_ERR_INVAL;
	if (invocation->keys == nullptr || invocation->keys_length == 0)
		return LESH_OK;  // invoked without a key: there is nothing to insert
	if (lesh_name_blank(editor) == LESH_OK && invocation->keys_length == 1 && invocation->keys[0] == ' ')
		return LESH_OK;  // a space parts the two words, and there it is
	int32_t status = LESH_OK;
	for (int64_t count = count_of(invocation); count > 0 && status == LESH_OK; --count) {
		size_t cursor = 0;
		status = lesh_cursor_get(editor, &cursor);
		if (status == LESH_OK)
			status = lesh_buffer_replace(editor, cursor, cursor, invocation->keys,
			                             invocation->keys_length);
	}
	return status;
}

int32_t delete_backward_char(lesh_editor* editor, const lesh_invocation* how, void*) {
	(void)lesh_name_blank(editor);
	return delete_back_to(editor, LESH_MOTION_PREV_CLUSTER, count_of(how));
}

// emacs's `backward-kill-word`, and the word KILL is the operative half: #99
// answer 3 says every kill feeds the one store, and this is the emacs side's
// only killing built-in. `delete_backward_char` deliberately does not - emacs's
// backspace does not kill either, and a store that filled up with single
// characters would make `C-y` useless.
int32_t delete_backward_word(lesh_editor* editor, const lesh_invocation* how, void*) {
	size_t cursor = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status != LESH_OK)
		return status;
	size_t from = 0;
	status = move_times(editor, cursor, LESH_MOTION_PREV_WORD, count_of(how), &from);
	if (status != LESH_OK)
		return status;
	if (from >= cursor)
		return LESH_OK;
	// A word longer than the scratch is deleted and not stored, rather than
	// stored truncated: half a word in the register is worse than none, and a
	// `C-w` over 4 KiB of one word is a paste being unpicked, not editing.
	char killed[kCandidateBytes];
	size_t length = 0;
	if (lesh_buffer_read(editor, from, cursor, killed, sizeof(killed), &length) == LESH_OK)
		lesh_kill_set(editor, nullptr, killed, length, LESH_KILL_CHARWISE);
	return lesh_buffer_replace(editor, from, cursor, nullptr, 0);
}

// readline/zsh's `unix-line-discard`, emacs's `C-u`. The other half of
// `delete_backward_word`'s argument: every kill feeds the one store, and this
// is the second of the emacs side's built-ins to reach it, motion swapped
// from `LESH_MOTION_PREV_WORD` to `LESH_MOTION_LINE_START` and nothing else -
// the store does not care which motion found the span.
int32_t unix_line_discard(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t cursor = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status != LESH_OK)
		return status;
	size_t from = 0;
	status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_START, &from);
	if (status != LESH_OK)
		return status;
	if (from >= cursor)
		return LESH_OK;  // already at the start of the line: nothing to kill
	// See `delete_backward_word`'s note on truncation over the same scratch: a
	// span past the scratch is dropped and not stored, never stored truncated.
	char killed[kCandidateBytes];
	size_t length = 0;
	if (lesh_buffer_read(editor, from, cursor, killed, sizeof(killed), &length) == LESH_OK)
		lesh_kill_set(editor, nullptr, killed, length, LESH_KILL_CHARWISE);
	return lesh_buffer_replace(editor, from, cursor, nullptr, 0);
}

// readline/zsh's `kill-line`, emacs's `C-k` - the forward twin of
// `unix_line_discard` above. Charwise, like both its neighbours: `C-k` kills
// what is ahead on the same line, not the line as vi's `dd` means it, and `p`
// after it must put the bytes back inline rather than on a line of their own.
int32_t kill_line(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t cursor = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status != LESH_OK)
		return status;
	size_t to = 0;
	status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_END, &to);
	if (status != LESH_OK)
		return status;
	if (to <= cursor)
		return LESH_OK;  // already at the end of the line: nothing to kill
	char killed[kCandidateBytes];
	size_t length = 0;
	if (lesh_buffer_read(editor, cursor, to, killed, sizeof(killed), &length) == LESH_OK)
		lesh_kill_set(editor, nullptr, killed, length, LESH_KILL_CHARWISE);
	return lesh_buffer_replace(editor, cursor, to, nullptr, 0);
}

int32_t backward_char(lesh_editor* editor, const lesh_invocation* how, void*) {
	return cursor_to(editor, LESH_MOTION_PREV_CLUSTER, count_of(how));
}

int32_t forward_char(lesh_editor* editor, const lesh_invocation* how, void*) {
	return cursor_to(editor, LESH_MOTION_NEXT_CLUSTER, count_of(how));
}

int32_t beginning_of_line(lesh_editor* editor, const lesh_invocation*, void*) {
	return cursor_to(editor, LESH_MOTION_LINE_START);
}

int32_t end_of_line(lesh_editor* editor, const lesh_invocation*, void*) {
	return cursor_to(editor, LESH_MOTION_LINE_END);
}

// emacs's `forward-word`, and LESH_MOTION_NEXT_WORD is the motion that means it:
// blank-separated, landing PAST the end of the word rather than on its last
// byte, which is the difference abi.h names between the two word families.
//
// Registered but bound to nothing until #140's table below reaches it through
// `accept_suggestion_or_forward_word` - `<A-f>` had no binding before, and the
// wrapper needs a name to delegate to rather than a motion of its own.
int32_t forward_word(lesh_editor* editor, const lesh_invocation* how, void*) {
	return cursor_to(editor, LESH_MOTION_NEXT_WORD, count_of(how));
}

// --- Accepting an autosuggestion (#133, F-25) -------------------------------
//
// A proposal becomes buffer text HERE and nowhere else. The reactor that found
// it cannot write - there is no apply path on a request token - and these three
// write the way every other action does, by staging (A-12), so accepting a
// suggestion is one undo entry and one generation bump and undoing it puts back
// exactly what the user had typed.
//
// Nothing here knows what a history is. `lesh_proposal_read` answers with bytes
// under a kind; whether they came from history (#125), from a completer, or
// from a plugin nobody has written yet is the proposing reactor's business.

// Reads the suggestion currently on screen. `*length` is its full length.
//
// LESH_ERR_NOTFOUND when nothing is suggested, which every caller below turns
// into LESH_OK having done nothing: pressing the accept key with no suggestion
// showing is the ordinary case, not an error - the same rule undo already
// follows for pressing undo once too often.
int32_t read_suggestion(lesh_editor* editor, char* out, size_t capacity, size_t* length) {
	return lesh_proposal_read(editor, LESH_PROPOSAL_AUTOSUGGESTION, 0, out, capacity, length);
}

int32_t accept_autosuggestion(lesh_editor* editor, const lesh_invocation*, void*) {
	char candidate[kCandidateBytes];
	size_t length = 0;
	int32_t status = read_suggestion(editor, candidate, sizeof(candidate), &length);
	if (status == LESH_ERR_NOTFOUND)
		return LESH_OK;
	if (status != LESH_OK)
		return status;

	// The WHOLE candidate, not the buffer plus a tail. The proposal is what the
	// line becomes, and a batch is applied only against the generation it was
	// computed for (N-4), so the bytes on screen and the bytes here agree by
	// construction. Appending a tail instead would be this action deriving the
	// answer a second time from two halves - and getting it wrong exactly when
	// they had drifted, which is the case worth being right about.
	//
	// The commit diffs this against the buffer and records the one replacement
	// that explains the difference, so "set the whole line" is still one
	// insertion at the end in the undo history.
	status = lesh_buffer_set(editor, candidate, length);
	if (status != LESH_OK)
		return status;
	// lesh_buffer_set deliberately leaves the cursor where it was ($BUFFER= in
	// the lesh binding), and accepting a suggestion is exactly the case that
	// wants it at the end.
	return lesh_cursor_set(editor, length);
}

int32_t accept_autosuggestion_word(lesh_editor* editor, const lesh_invocation*, void*) {
	char candidate[kCandidateBytes];
	size_t length = 0;
	int32_t status = read_suggestion(editor, candidate, sizeof(candidate), &length);
	if (status == LESH_ERR_NOTFOUND)
		return LESH_OK;
	if (status != LESH_OK)
		return status;

	size_t typed = 0;
	status = lesh_buffer_length(editor, &typed);
	if (status != LESH_OK)
		return status;
	if (length <= typed)
		return LESH_OK;  // nothing past what is typed: nothing to accept

	// WHERE THE NEXT WORD ENDS, asked of the editor rather than worked out here.
	//
	// The trick is that the staging area is what `lesh_position_move` reads, so
	// staging the whole candidate first puts the suggested text somewhere the
	// editor's own segmentation can be pointed at, and the truncation that
	// follows is a second staged write in the same action. One undo entry either
	// way (A-12), and no second word-boundary rule anywhere in the tree - which
	// is the whole reason the motion is on the ABI at all.
	status = lesh_buffer_set(editor, candidate, length);
	if (status != LESH_OK)
		return status;
	size_t boundary = 0;
	status = lesh_position_move(editor, typed, LESH_MOTION_NEXT_WORD, &boundary);
	if (status != LESH_OK)
		return status;
	// A motion that did not move means there is no further word - trailing
	// blanks, or a continuation that is one unbroken run already consumed. Take
	// the rest, which is what the user asked for and what accept-whole would
	// have done.
	if (boundary <= typed)
		boundary = length;
	if (boundary < length) {
		status = lesh_buffer_replace(editor, boundary, length, nullptr, 0);
		if (status != LESH_OK)
			return status;
	}
	return lesh_cursor_set(editor, boundary);
}

// fish's `forward-single-char` (fish 3.5), and DELIBERATELY BOUND TO NO KEY -
// #149, which is fish's own answer too: fish registers the function and ships no
// binding for it, because the key it would want is `<Right>`, and `<Right>` is
// already the accept-whole. Registered and one
// `bind '<A-Right>' accept_suggestion_char_or_forward_char` away, which is what
// a name with no key is for. The wrapper row below carries the same note.
//
// ONE GRAPHEME CLUSTER PER PRESS, never one byte. The trick is the word twin's:
// stage the whole candidate first, so the suggested text is somewhere the
// editor's own segmentation can be pointed at, then ask `LESH_MOTION_NEXT_CLUSTER`
// where the cluster after the typed prefix ends and truncate there. Two staged
// writes, one undo entry (A-12), and no second boundary rule in the tree - a
// combining sequence, a flag and a ZWJ emoji are each one press because F-3's
// unit says so and this action never learns what a cluster is.
//
// COALESCING: this breaks the typing run, like every other block write, and that
// is #146's RULE READ OFF AS WRITTEN rather than a new decision here. The
// discriminator asks whether the commit wears all three marks of a keystroke -
// plain insertion at a point, exactly one cluster, and the inserted bytes ARE
// the key that dispatched the action. A one-cluster accept wears the first two.
// It fails the third: the cluster comes off the candidate, and the key that
// dispatched it (`<A-Right>`, or whatever a user binds) contributes different
// bytes - usually none at all. So it is a block write, one undo step of its own,
// and the run breaks on both sides. The tempting exception - "this one is
// byte-identical to typing that cluster, let it join" - is exactly the reasoning
// #146 rejected when it made the third mark load-bearing, and it is not reopened
// here.
int32_t accept_autosuggestion_char(lesh_editor* editor, const lesh_invocation*, void*) {
	char candidate[kCandidateBytes];
	size_t length = 0;
	int32_t status = read_suggestion(editor, candidate, sizeof(candidate), &length);
	if (status == LESH_ERR_NOTFOUND)
		return LESH_OK;
	if (status != LESH_OK)
		return status;

	size_t typed = 0;
	status = lesh_buffer_length(editor, &typed);
	if (status != LESH_OK)
		return status;
	if (length <= typed)
		return LESH_OK;  // nothing past what is typed: nothing to accept

	status = lesh_buffer_set(editor, candidate, length);
	if (status != LESH_OK)
		return status;
	size_t boundary = 0;
	status = lesh_position_move(editor, typed, LESH_MOTION_NEXT_CLUSTER, &boundary);
	if (status != LESH_OK)
		return status;
	// A motion that did not move means there is no cluster boundary further on -
	// take the rest, the same answer the word twin gives for the same reason.
	// Unreachable while `length > typed`, and cheaper than a wrong truncation if
	// it ever is not.
	if (boundary <= typed)
		boundary = length;
	if (boundary < length) {
		status = lesh_buffer_replace(editor, boundary, length, nullptr, 0);
		if (status != LESH_OK)
			return status;
	}
	return lesh_cursor_set(editor, boundary);
}

// DELIBERATELY BOUND TO NO KEY, in any keymap, and it is a decision rather than
// an omission (#140 decision 4, fish's answer). A suggestion changes as you
// type, so it dismisses itself; Ctrl-C clears the whole line when it does not.
// A default key here would be a key spent on the case the user can already
// reach - and it is one `bind '<C-g>' dismiss_autosuggestion` away for anyone
// who wants it, which is what registering a name with no key is FOR.
int32_t dismiss_autosuggestion(lesh_editor* editor, const lesh_invocation*, void*) {
	// Requested, never performed: the loop drops the batch once this action's
	// writes have been committed. Answers LESH_OK with nothing showing, because
	// dismissing nothing is not an error either.
	return lesh_proposal_dismiss(editor, LESH_PROPOSAL_AUTOSUGGESTION);
}

// Escape over an overlay box (#270). Bound to `<Esc>` in the emacs keymap: a bare
// Escape there had no binding, so the key costs nothing it used to do. vi's
// Escape actions call the same verb themselves (vi.cpp), because in vi Escape
// already means something and the dismissal rides along with it rather than
// replacing it. Never consumes Enter or Tab: no other key is touched.
int32_t dismiss_overlay(lesh_editor* editor, const lesh_invocation*, void*) {
	return lesh_overlay_dismiss(editor);
}

// --- Accepting by FALLTHROUGH (#140 decision 2, #147) -----------------------
//
// THE ACCEPTING ACTION IS THE BOUND ACTION AND THE MOTIONS STAY PURE. The
// alternative fish takes - teaching `forward_char` to accept when it is at the
// end of the buffer - was rejected on one argument: vi operators drive motions,
// so `d$` and `dw` with a suggestion showing would accept while deleting. Here
// the `w` in `dw` dispatches inside the opaque operator-pending keymap, which
// binds the pure motion table (#119), and safety is a fact about the tables
// rather than about a condition somebody has to remember to check.
//
// ONE IMPLEMENTATION, six registrations. What differs between `<Right>` and
// `e` is two action NAMES, and a name is data - so it rides in as registration
// userdata (the ABI's third argument, the same door the vi repertoire's context
// comes through) and the wrapper is a lookup and a delegation.
//
// COMPOSED, NEVER REIMPLEMENTED. Both halves go through `lesh_action_invoke`
// (#110), which shares the caller's staging area and undo group - so accepting
// through `<Right>` is the one undo entry accepting through
// `accept_autosuggestion` is, and the fallthrough is the same single motion the
// key meant before. The PLAIN names and not `.name`: a user who replaces
// `forward_char` or `accept_autosuggestion` has replaced what these keys do,
// which is the whole point of a name being rebindable.

struct fallthrough {
	const char* accept;   // what the key means with a suggestion showing
	const char* motion;   // what it means otherwise - and what it always meant
};

// True when the accept half should run.
//
// THREE QUESTIONS, and each is load-bearing. Something is proposed; the cursor
// is at the END of the buffer - in vi's command mode on its last character, which
// is as far as it goes there - because that is where a suggestion is a
// continuation of what you typed and anywhere else `<Right>` means what
// `<Right>` means; and the proposal is LONGER than the buffer, so a key never
// disappears into an accept that had nothing left to accept.
bool suggestion_is_acceptable(lesh_editor* editor) {
	// A LENGTH-ONLY ASK: capacity zero, so a non-empty proposal answers
	// LESH_ERR_TOOSMALL having filled the length in. LESH_ERR_NOTFOUND is the
	// one answer that means nothing is showing, and it is not an error - see
	// `read_suggestion` above. Nothing is copied, which is what keeps a key
	// that only moved the cursor from touching 4 KiB of stack.
	size_t suggested = 0;
	const int32_t showing =
		lesh_proposal_read(editor, LESH_PROPOSAL_AUTOSUGGESTION, 0, nullptr, 0, &suggested);
	if (showing != LESH_OK && showing != LESH_ERR_TOOSMALL)
		return false;

	size_t typed = 0;
	if (lesh_buffer_length(editor, &typed) != LESH_OK)
		return false;
	if (suggested <= typed)
		return false;

	size_t cursor = 0;
	if (lesh_cursor_get(editor, &cursor) != LESH_OK)
		return false;
	if (cursor == typed)
		return true;
	size_t next = 0;
	char mode[32];
	size_t mode_length = 0;
	return lesh_position_move(editor, cursor, LESH_MOTION_NEXT_CLUSTER, &next) == LESH_OK
	       && next == typed && lesh_mode_get(editor, mode, sizeof(mode), &mode_length) == LESH_OK
	       && std::string_view{mode, mode_length} == lesh::leshper::keymap_registry::vi_command;
}

int32_t accept_suggestion_or(lesh_editor* editor, const lesh_invocation* invocation,
                             void* userdata) {
	const fallthrough* which = static_cast<const fallthrough*>(userdata);
	if (which == nullptr)
		return LESH_ERR_INVAL;
	// The invocation travels UNCHANGED, so a count typed before the key reaches
	// `vi_word_next` the way it would have without the wrapper. A null one - an
	// action invoked from somewhere that was not a key - becomes an empty
	// invocation rather than LESH_ERR_INVAL, on the stack, because a keystroke
	// path takes nothing from the heap.
	lesh_invocation none{};
	const lesh_invocation* how = invocation != nullptr ? invocation : &none;
	return lesh_action_invoke(
		editor, suggestion_is_acceptable(editor) ? which->accept : which->motion, how);
}

// The five rows of #140's table plus #149's unbound sixth, as registration
// userdata. File scope and
// non-const because the ABI's context argument is a `void*`; constant-
// initialized and never written, so nothing here is a mutable global in any
// sense that matters.
fallthrough to_forward_char{"accept_autosuggestion", "forward_char"};
fallthrough to_end_of_line{"accept_autosuggestion", "end_of_line"};
// #149's row, and the one row of this table BOUND TO NOTHING. Same shape as the
// others - accept when a suggestion is acceptable, otherwise the motion the key
// always meant - and the same reason it has no key as the action it composes:
// fish ships `forward-single-char` unbound, because `<Right>` is spent on the
// whole accept. It is here so that `bind '<A-Right>'
// accept_suggestion_char_or_forward_char` is the whole of what a user has to do.
fallthrough to_forward_char_by_one{"accept_autosuggestion_char", "forward_char"};
fallthrough to_forward_word{"accept_autosuggestion_word", "forward_word"};
// vi command mode gets the WORD accepts only, and falls through to its own
// class-aware motions. `b` is not here: a suggestion exists only forward of the
// cursor, so backward has nothing to accept.
fallthrough to_vi_word_next{"accept_autosuggestion_word", "vi_word_next"};
fallthrough to_vi_word_end{"accept_autosuggestion_word", "vi_word_end"};

// --- Completion (#139, F-28/F-30, spec 6.9) ---------------------------------
//
// THE WHOLE TAB BEHAVIOUR, in one action and through the ABI like everything
// else in this file. What is NOT here is any knowledge of what a completion IS:
// where the token starts, which of the trio it belongs to, how a name is quoted
// and whether it is a directory are the `Completer` provider's (#94's override
// point), reached through `lesh_complete`. What is also not here is F-30 - the
// choice between inserting and listing belongs to `lesh_pager_commit`, so that
// this action, the history search and a plugin cannot disagree about it.
//
// So the action is three moves: ask, feed, commit. That it stages no write of
// its own is the point - the pager's insertion is the staged write, and A-12
// holds for a completion exactly as it holds for an accepted suggestion.

// Feeds one completion into the pager and commits it. `*outcome` is what commit
// decided; `*inserted_length` is how many bytes the span grew by, which is how
// the caller below learns whether a directory was just entered.
//
// With `list_only` the set is SHOWN (`lesh_pager_show`) rather than committed:
// F-30's insert branch is not taken, which is what `delete_char_or_list` wants
// of zsh's `list-choices` (#374).
// Candidate `index`'s match spans (#381) onto the candidate just added. False
// once the answer has none, so a menu that is not the popup asks once per Tab
// and not once per candidate. pager_actions.cpp has the same eight lines for
// its re-list: each file sees abi.h and nothing else.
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

// `*offered` is how many candidates went in.
//
// `action` is what to run again when a source is not done yet (#475); nothing is
// offered then.
int32_t offer_completion(lesh_editor* editor, const char* action, uint32_t* outcome,
                         bool list_only = false, size_t* offered = nullptr) {
	size_t count = 0;
	int32_t waiting = 0;
	int32_t status = lesh_complete_or_wait(editor, &count, action, &waiting);
	if (waiting != 0)
		return LESH_OK;
	// No completer wired up. Not an error to report: Tab in a leshper with no
	// completer is the same ordinary nothing that Tab on an unmatched prefix is.
	if (status == LESH_ERR_NOTFOUND)
		return LESH_OK;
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
	char text[kCandidateBytes];
	for (size_t index = 0; index < count; ++index) {
		size_t length = 0;
		uint32_t kind = LESH_PAGER_WORD;
		// A candidate too long for the scratch is SKIPPED and not truncated: a
		// truncated candidate would insert bytes that name a different file, which
		// is the one failure worse than not offering it. Nothing anyone completes
		// is 4 KiB long; a paste is, and a paste is not a candidate.
		if (lesh_completion_candidate(editor, index, text, sizeof(text), &length, &kind)
		    != LESH_OK)
			continue;
		if (length > sizeof(text))
			continue;
		if (lesh_pager_add(editor, text, length, kind) != LESH_OK)
			continue;
		if (offered != nullptr)
			++*offered;
		if (spans)
			spans = copy_completion_spans(editor, index);
		if (described)
			described = copy_completion_description(editor, index);
	}
	// COMMIT EVEN WITH NOTHING ADDED. An empty commit closes whatever the pager
	// held and answers NOTHING, which is what Tab on an unmatched prefix should
	// do - and leaving a stale list open instead would be a pager showing
	// candidates for a line that has moved on.
	if (list_only)
		return lesh_pager_show(editor);
	return lesh_pager_commit(editor, outcome);
}

// True when the byte just before the cursor is a `/`.
//
// How "directories stay open" is detected, and it is deliberately a question
// about the BUFFER rather than about what was inserted: the `/` is appended by
// the pager from the candidate's kind (pager.h: "this is the byte that makes
// re-running find a directory rather than a prefix"), so reading it back is
// reading the pager's own answer rather than guessing at it.
int32_t just_entered_a_directory(lesh_editor* editor, int32_t* answer) {
	*answer = 0;
	size_t cursor = 0;
	const int32_t status = lesh_cursor_get(editor, &cursor);
	if (status != LESH_OK || cursor == 0)
		return status;
	char last = 0;
	size_t length = 0;
	if (lesh_buffer_read(editor, cursor - 1, cursor, &last, 1, &length) != LESH_OK)
		return LESH_OK;
	*answer = length == 1 && last == '/' ? 1 : 0;
	return LESH_OK;
}

// A POPUP THAT OPENED BY ITSELF IS THE ONE THE KEY MEANS (#453): a completion key
// enters it instead of asking again. True when it did; false when there is none,
// or when the word it was for has moved on and nothing matches any more.
bool enter_automatic_popup(lesh_editor* editor, const char* move, int32_t* status) {
	int32_t stale = 0;
	if (lesh_pager_auto_state(editor, &stale) != LESH_OK)
		return false;
	lesh_invocation none{};
	if (stale != 0) {
		(void)lesh_action_invoke(editor, "popup_open_automatically", &none);
		if (lesh_pager_auto_state(editor, nullptr) != LESH_OK)
			return false;
	}
	*status = lesh_action_invoke(editor, move, &none);
	return true;
}

constexpr const char* completion_action(bool as_popup) noexcept {
	return as_popup ? "complete_popup" : "complete_word";
}

// ONE TAB, BOTH STEPS (#457): what the names have in common went in, and where
// the menu is the popup it opens on them at once, on the row `preselect` says.
// True when it did.
bool open_popup_on_the_rest(lesh_editor* editor, bool as_popup, uint32_t outcome, size_t offered,
                            int32_t* status) {
	if (outcome != LESH_PAGER_INSERTED || offered < 2)
		return false;
	if (as_popup)
		(void)lesh_pager_force_menu(editor, LESH_PAGER_MENU_POPUP);
	if (lesh_pager_auto_ask(editor) != LESH_OK)
		return false;
	*status = offer_completion(editor, completion_action(as_popup), &outcome, true);
	return true;
}

// `as_popup`: `complete_popup` asked, whatever `menu` says.
int32_t complete_as(lesh_editor* editor, bool as_popup) {
	if (int32_t entered = LESH_OK; enter_automatic_popup(editor, "pager_next", &entered))
		return entered;
	uint32_t outcome = LESH_PAGER_NOTHING;
	size_t offered = 0;
	if (as_popup)
		if (const int32_t forced = lesh_pager_force_menu(editor, LESH_PAGER_MENU_POPUP);
		    forced != LESH_OK)
			return forced;
	int32_t status = offer_completion(editor, completion_action(as_popup), &outcome, false, &offered);
	if (status != LESH_OK || open_popup_on_the_rest(editor, as_popup, outcome, offered, &status))
		return status;

	// SPEC 6.9: "directories complete with `/` and stay open". Staying open is
	// the completer's half - the pager appended the `/` and closed - so the
	// completion runs once more, and what it finds this time is the directory's
	// contents rather than a prefix.
	//
	// ONCE, NOT A LOOP. A second pass that also entered a directory would descend
	// again, and a chain of single-entry directories would walk the tree on one
	// keypress. One re-run is what makes `cd sr<Tab>` show what is in `src/`;
	// going further is the user pressing Tab again, which is a decision they get
	// to take.
	if (outcome != LESH_PAGER_INSERTED)
		return LESH_OK;
	int32_t entered = 0;
	status = just_entered_a_directory(editor, &entered);
	if (status != LESH_OK || entered == 0)
		return status;
	if (as_popup)
		(void)lesh_pager_force_menu(editor, LESH_PAGER_MENU_POPUP);
	// What was asked for is in the line, so the folder's list is on no row: Enter
	// runs `cd src/`, and the next Tab writes the first name in it.
	(void)lesh_pager_preselect(editor, 0);
	offered = 0;
	status = offer_completion(editor, completion_action(as_popup), &outcome, false, &offered);
	if (status == LESH_OK)
		(void)open_popup_on_the_rest(editor, as_popup, outcome, offered, &status);
	return status;
}

int32_t complete_word(lesh_editor* editor, const lesh_invocation*, void*) {
	return complete_as(editor, false);
}

// THE POPUP'S TRIGGER (#381, owner 2026-12-21): `complete_word`, opened as the
// completion popup whatever `lesh.complete{ menu }` says, so the popup can live
// on any key - `lesh.keymap.set("viins", "C-k", "complete_popup")` - while Tab
// keeps the menu below. A Tab under `menu = "popup"` is the same popup.
int32_t complete_popup(lesh_editor* editor, const lesh_invocation*, void*) {
	const int32_t status = complete_as(editor, true);
	// Nothing opened: the request goes with the pager it was for.
	int32_t open = 0;
	if (lesh_pager_status(editor, &open, nullptr, nullptr) == LESH_OK && open == 0)
		(void)lesh_pager_close(editor);
	return status;
}

// zsh's `up-line-or-history` / `down-line-or-history`, and fish's `up-or-search`
// without the search (#253): inside a multi-line buffer the key moves between
// lines, and only from the first line (last, for Down) does it step through
// the history. A recalled entry lands with the cursor at its END, so Up on a
// recalled multi-line entry walks up its lines before it walks on - zsh 5.9
// does exactly that.
//
// A count repeats the whole decision, one step at a time; a walk that hits the
// oldest entry stops the count rather than spinning on it.
using history_stepper = int32_t (*)(lesh_editor*, int64_t, int64_t*);

int32_t line_or_history(lesh_editor* editor, const lesh_invocation* how, int64_t older,
                        history_stepper step = lesh_history_move) {
	for (int64_t count = count_of(how); count > 0; --count) {
		size_t cursor = 0;
		int32_t status = lesh_cursor_get(editor, &cursor);
		if (status != LESH_OK)
			return status;
		size_t edge = 0;
		bool at_edge = false;
		if (older > 0) {
			status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_START, &edge);
			at_edge = edge == 0;
		} else {
			size_t length = 0;
			status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_END, &edge);
			if (status == LESH_OK)
				status = lesh_buffer_length(editor, &length);
			at_edge = edge >= length;
		}
		if (status != LESH_OK)
			return status;
		if (!at_edge) {
			status = cursor_to(editor, older > 0 ? LESH_MOTION_LINE_UP : LESH_MOTION_LINE_DOWN);
			if (status != LESH_OK)
				return status;
			continue;
		}
		int64_t moved = 0;
		status = step(editor, older, &moved);
		// No host is no history: the key does nothing, which is not an error.
		if (status == LESH_ERR_NOTFOUND)
			return LESH_OK;
		if (status != LESH_OK)
			return status;
		if (moved == 0)
			break;
	}
	return LESH_OK;
}

int32_t up_line_or_history(lesh_editor* editor, const lesh_invocation* how, void*) {
	return line_or_history(editor, how, 1);
}

int32_t down_line_or_history(lesh_editor* editor, const lesh_invocation* how, void*) {
	return line_or_history(editor, how, -1);
}

// lesh's own Up and Down (#374, owner 2026-12-20), bound by default: the line
// half as above, and the history half queried by what was typed. On an empty
// line it is the plain walk; with text it walks the host's matches for it -
// the entries that begin with it, then those that contain it, each once, in
// Ctrl-R's rank order with the current directory's first (#378,
// `ui::history_picker::open_walk`). zsh's `up-line-or-history` and
// `up-line-or-beginning-search` stay as they were for a .zshrc that binds them.
int32_t up_line_or_search(lesh_editor* editor, const lesh_invocation* how, void*) {
	return line_or_history(editor, how, 1, lesh_history_query_move);
}

int32_t down_line_or_search(lesh_editor* editor, const lesh_invocation* how, void*) {
	return line_or_history(editor, how, -1, lesh_history_query_move);
}

// The two halves alone, unbound by default: zsh's `up-history` and
// `down-history`, readline's `previous-history` / `next-history`. For a user
// who wants Up to skip the lines of a multi-line buffer.
int32_t previous_history(lesh_editor* editor, const lesh_invocation* how, void*) {
	const int32_t status = lesh_history_move(editor, count_of(how), nullptr);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

int32_t next_history(lesh_editor* editor, const lesh_invocation* how, void*) {
	const int32_t status = lesh_history_move(editor, -count_of(how), nullptr);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

// The LINE halves alone (#256): zsh's `up-line` / `down-line`, unbound by
// default, for a user who wants Up to move within a multi-line buffer and
// never recall. The move is the same `cursor_to(LESH_MOTION_LINE_UP)` the
// *_or_history pair makes between lines, so the column rule is theirs (and
// `vi_line_up`'s: one motion behind all three).
//
// At the first line (last, for down) the cursor stays and the action still
// answers LESH_OK. zsh fails the widget there, and its `up-line` also drops the
// cursor to the start of the line on the way out; lesh has no failed-widget
// beep, and a key that does nothing is the clearer edge.
int32_t line_only(lesh_editor* editor, const lesh_invocation* how, lesh_motion motion) {
	for (int64_t count = count_of(how); count > 0; --count) {
		size_t before = 0;
		int32_t status = lesh_cursor_get(editor, &before);
		if (status == LESH_OK)
			status = cursor_to(editor, motion);
		size_t after = 0;
		if (status == LESH_OK)
			status = lesh_cursor_get(editor, &after);
		if (status != LESH_OK)
			return status;
		if (after == before)
			break;
	}
	return LESH_OK;
}

int32_t up_line(lesh_editor* editor, const lesh_invocation* how, void*) {
	return line_only(editor, how, LESH_MOTION_LINE_UP);
}

int32_t down_line(lesh_editor* editor, const lesh_invocation* how, void*) {
	return line_only(editor, how, LESH_MOTION_LINE_DOWN);
}

int32_t undo_action(lesh_editor* editor, const lesh_invocation*, void*) {
	return lesh_undo(editor);
}

int32_t redo_action(lesh_editor* editor, const lesh_invocation*, void*) {
	return lesh_redo(editor);
}

// --- zsh's editing widgets (#374) -------------------------------------------
//
// The actions behind the zsh widget names a .zshrc binds that lesh had nothing
// for, each read off zsh 5.9's own (zle_word.c, zle_misc.c, zle_hist.c and the
// contrib functions) and written against the ABI. The word boundaries are the
// editor's `LESH_MOTION_SHELL_WORD_*` and `LESH_SPAN_SHELL_WORD` - zsh's
// `$WORDCHARS` rule, asked of the editor - and never a second rule here.

// Kills [from, to) into the one store, as the three kills above do: a span past
// the scratch is deleted and not stored, never stored truncated.
int32_t kill_span(lesh_editor* editor, size_t from, size_t to) {
	if (to <= from)
		return LESH_OK;
	char killed[kCandidateBytes];
	size_t length = 0;
	if (lesh_buffer_read(editor, from, to, killed, sizeof(killed), &length) == LESH_OK)
		lesh_kill_set(editor, nullptr, killed, length, LESH_KILL_CHARWISE);
	return lesh_buffer_replace(editor, from, to, nullptr, 0);
}

// `backward-word` and `emacs-backward-word`, which zsh 5.9 implements alike.
int32_t backward_word(lesh_editor* editor, const lesh_invocation* how, void*) {
	size_t cursor = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	size_t target = 0;
	if (status == LESH_OK)
		status = move_times(editor, cursor, LESH_MOTION_SHELL_WORD_PREV, count_of(how),
		                    &target);
	return status == LESH_OK ? lesh_cursor_set(editor, target) : status;
}

// `kill-word`: from the cursor to the end of the next word, into the store.
int32_t kill_word(lesh_editor* editor, const lesh_invocation* how, void*) {
	size_t cursor = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	size_t to = 0;
	if (status == LESH_OK)
		status = move_times(editor, cursor, LESH_MOTION_SHELL_WORD_END_NEXT,
		                    count_of(how), &to);
	return status == LESH_OK ? kill_span(editor, cursor, to) : status;
}

// `kill-whole-line`: the cursor's line and the newline after it, into the
// store; on the last line of several, the newline before it stays. At the very
// end of the buffer zsh steps back one first, so `a\n|` kills `a\n`.
int32_t kill_whole_line(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t cursor = 0;
	size_t length = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status == LESH_OK)
		status = lesh_buffer_length(editor, &length);
	if (status == LESH_OK && cursor == length && cursor > 0)
		status = lesh_position_move(editor, cursor, LESH_MOTION_PREV_CLUSTER, &cursor);
	size_t from = 0;
	size_t to = 0;
	if (status == LESH_OK)
		status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_START, &from);
	if (status == LESH_OK)
		status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_END, &to);
	if (status != LESH_OK)
		return status;
	if (to < length)
		++to;  // the newline that ends the line
	return kill_span(editor, from, to);
}

// `delete-char`, the Delete key: the cluster under the cursor, not killed. At
// the end of the buffer - an empty line included - nothing.
int32_t delete_char(lesh_editor* editor, const lesh_invocation* how, void*) {
	for (int64_t count = count_of(how); count > 0; --count) {
		size_t cursor = 0;
		size_t next = 0;
		int32_t status = lesh_cursor_get(editor, &cursor);
		if (status == LESH_OK)
			status = lesh_position_move(editor, cursor, LESH_MOTION_NEXT_CLUSTER, &next);
		if (status != LESH_OK)
			return status;
		if (next <= cursor)
			break;
		status = lesh_buffer_replace(editor, cursor, next, nullptr, 0);
		if (status != LESH_OK)
			return status;
	}
	return LESH_OK;
}

// `delete-char-or-list`, zsh's Ctrl-D: end of input on an empty line (through
// `end_of_file`, the session's), the completions listed at the end of the
// line, and `delete-char` anywhere else.
int32_t delete_char_or_list(lesh_editor* editor, const lesh_invocation* how, void*) {
	size_t cursor = 0;
	size_t length = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status == LESH_OK)
		status = lesh_buffer_length(editor, &length);
	if (status != LESH_OK)
		return status;
	if (length == 0) {
		lesh_invocation none{};
		status = lesh_action_invoke(editor, "end_of_file", how != nullptr ? how : &none);
		return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
	}
	if (cursor < length)
		return delete_char(editor, how, nullptr);
	uint32_t outcome = LESH_PAGER_NOTHING;
	return offer_completion(editor, "delete_char_or_list", &outcome, true);
}

// `clear-screen`: the host clears and repaints once the action returns.
int32_t clear_screen(lesh_editor* editor, const lesh_invocation*, void*) {
	return lesh_clear_screen(editor);
}

// The buffer's first word and the blank after it: `history-search-backward`'s
// prefix. Answers its length, 0 for an empty buffer.
size_t first_word(lesh_editor* editor, char* out, size_t capacity) {
	size_t length = 0;
	if (lesh_buffer_read(editor, 0, capacity, out, capacity, &length) != LESH_OK)
		return 0;
	size_t at = 0;
	while (at < length && out[at] != ' ' && out[at] != '\t' && out[at] != '\n')
		++at;
	return at < length ? at + 1 : at;
}

// `history-search-backward` / `-forward`: the next entry beginning with the
// buffer's first word, cursor at its end.
int32_t history_search_by_first_word(lesh_editor* editor, int64_t by) {
	char prefix[kCandidateBytes];
	const size_t length = first_word(editor, prefix, sizeof(prefix));
	const int32_t status = lesh_history_search(editor, prefix, length, by, 0, nullptr);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

int32_t history_search_backward(lesh_editor* editor, const lesh_invocation*, void*) {
	return history_search_by_first_word(editor, 1);
}

int32_t history_search_forward(lesh_editor* editor, const lesh_invocation*, void*) {
	return history_search_by_first_word(editor, -1);
}

// `history-beginning-search-backward` / `-forward`: the next entry beginning
// with the text before the cursor, and the cursor stays where it was. With
// `to_end`, the contrib `up-`/`down-line-or-beginning-search`'s half: the
// cursor goes to the end of a hit, and the prefix is the one the walk began
// with rather than the text before the cursor now.
int32_t beginning_search(lesh_editor* editor, int64_t by, bool to_end) {
	size_t cursor = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status != LESH_OK)
		return status;
	char prefix[kCandidateBytes];
	size_t length = 0;
	if (lesh_buffer_read(editor, 0, cursor, prefix, sizeof(prefix), &length) != LESH_OK)
		return LESH_OK;  // a prefix past the scratch is a paste, not a search
	int64_t moved = 0;
	status = lesh_history_search(editor, prefix, length, by,
	                             to_end ? LESH_HISTORY_SEARCH_CONTINUE : 0u, &moved);
	if (status == LESH_ERR_NOTFOUND)
		return LESH_OK;
	if (status != LESH_OK || moved == 0 || to_end)
		return status;
	return lesh_cursor_set(editor, cursor);
}

int32_t history_beginning_search_backward(lesh_editor* editor, const lesh_invocation*, void*) {
	return beginning_search(editor, 1, false);
}

int32_t history_beginning_search_forward(lesh_editor* editor, const lesh_invocation*, void*) {
	return beginning_search(editor, -1, false);
}

// zsh's contrib `up-line-or-beginning-search`, the Up most .zshrc files bind:
// below the first line of a multi-line buffer, up a line; otherwise the
// beginning search, cursor to the end of the hit. A search that finds nothing
// leaves the cursor where it was, where zsh's moves it to the end anyway - the
// next press then searches for the same prefix rather than the whole line.
int32_t up_line_or_beginning_search(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t cursor = 0;
	size_t start = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status == LESH_OK)
		status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_START, &start);
	if (status != LESH_OK)
		return status;
	if (start > 0)
		return cursor_to(editor, LESH_MOTION_LINE_UP);
	return beginning_search(editor, 1, true);
}

int32_t down_line_or_beginning_search(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t cursor = 0;
	size_t end = 0;
	size_t length = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status == LESH_OK)
		status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_END, &end);
	if (status == LESH_OK)
		status = lesh_buffer_length(editor, &length);
	if (status != LESH_OK)
		return status;
	if (end < length)
		return cursor_to(editor, LESH_MOTION_LINE_DOWN);
	return beginning_search(editor, -1, true);
}

// `transpose-chars`, cluster-wise: the cluster before the cursor and the one
// under it trade places, and the cursor moves past both. At the start of a line
// the first two trade; at its end, the last two. Within one line only.
int32_t transpose_chars(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t cursor = 0;
	size_t start = 0;
	size_t end = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status == LESH_OK)
		status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_START, &start);
	if (status == LESH_OK)
		status = lesh_position_move(editor, cursor, LESH_MOTION_LINE_END, &end);
	if (status != LESH_OK || start == end)
		return status;
	if (cursor == start)
		status = lesh_position_move(editor, cursor, LESH_MOTION_NEXT_CLUSTER, &cursor);
	if (status == LESH_OK && cursor == end)
		status = lesh_position_move(editor, cursor, LESH_MOTION_PREV_CLUSTER, &cursor);
	size_t before = 0;
	size_t after = 0;
	if (status == LESH_OK)
		status = lesh_position_move(editor, cursor, LESH_MOTION_PREV_CLUSTER, &before);
	if (status == LESH_OK)
		status = lesh_position_move(editor, cursor, LESH_MOTION_NEXT_CLUSTER, &after);
	if (status != LESH_OK || before >= cursor || after <= cursor || before < start
	    || after > end)
		return status;
	char pair[kCandidateBytes];
	char swapped[kCandidateBytes];
	size_t length = 0;
	if (lesh_buffer_read(editor, before, after, pair, sizeof(pair), &length) != LESH_OK)
		return LESH_OK;
	const size_t first = cursor - before;
	for (size_t i = first; i < length; ++i)
		swapped[i - first] = pair[i];
	for (size_t i = 0; i < first; ++i)
		swapped[length - first + i] = pair[i];
	status = lesh_buffer_replace(editor, before, after, swapped, length);
	return status == LESH_OK ? lesh_cursor_set(editor, after) : status;
}

// The zsh word `at` is in, or false when `at` is on a separator.
bool shell_word(lesh_editor* editor, size_t at, size_t* start, size_t* end) {
	return lesh_span_at(editor, at, LESH_SPAN_SHELL_WORD, start, end) == LESH_OK
	       && *end > *start;
}

// `transpose-words`: the word at or after the cursor and the word before it
// trade places, what lies between them staying put, and the cursor lands after
// both. With no word ahead, the last word before the cursor is the second of
// the pair. One word alone is zsh's failure, and nothing here.
int32_t transpose_words(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t cursor = 0;
	size_t end = 0;
	int32_t status = lesh_cursor_get(editor, &cursor);
	if (status == LESH_OK)
		status = lesh_position_move(editor, cursor, LESH_MOTION_SHELL_WORD_END_NEXT, &end);
	if (status != LESH_OK)
		return status;
	size_t second_start = 0;
	size_t second_end = 0;
	size_t last = 0;
	const bool ahead =
		end > cursor && lesh_position_move(editor, end, LESH_MOTION_PREV_CLUSTER, &last) == LESH_OK
		&& shell_word(editor, last, &second_start, &second_end);
	size_t back = 0;
	if (!ahead
	    && (lesh_position_move(editor, cursor, LESH_MOTION_SHELL_WORD_PREV, &back) != LESH_OK
	        || !shell_word(editor, back, &second_start, &second_end)))
		return LESH_OK;
	size_t first_start = 0;
	size_t first_end = 0;
	if (second_start == 0
	    || lesh_position_move(editor, second_start, LESH_MOTION_SHELL_WORD_PREV, &back) != LESH_OK
	    || !shell_word(editor, back, &first_start, &first_end) || first_end > second_start)
		return LESH_OK;
	char text[kCandidateBytes];
	char swapped[kCandidateBytes];
	size_t span = 0;
	if (lesh_buffer_read(editor, first_start, second_end, text, sizeof(text), &span) != LESH_OK)
		return LESH_OK;
	// The second word, what lay between, the first word - offsets from
	// `first_start`.
	const size_t first_length = first_end - first_start;
	const size_t second = second_start - first_start;
	size_t out = 0;
	for (size_t i = second; i < span; ++i)
		swapped[out++] = text[i];
	for (size_t i = first_length; i < second; ++i)
		swapped[out++] = text[i];
	for (size_t i = 0; i < first_length; ++i)
		swapped[out++] = text[i];
	status = lesh_buffer_replace(editor, first_start, second_end, swapped, span);
	return status == LESH_OK ? lesh_cursor_set(editor, second_end) : status;
}

// The three case words, from the cursor to the end of the next word, cursor
// after it. ASCII letters only: a non-ASCII letter keeps its case, and in
// `capitalize` it still counts as the word's first letter.
enum class word_case { up, down, capitalize };

int32_t case_words(lesh_editor* editor, const lesh_invocation* how, word_case which) {
	for (int64_t count = count_of(how); count > 0; --count) {
		size_t cursor = 0;
		size_t end = 0;
		int32_t status = lesh_cursor_get(editor, &cursor);
		if (status == LESH_OK)
			status = lesh_position_move(editor, cursor, LESH_MOTION_SHELL_WORD_END_NEXT, &end);
		if (status != LESH_OK)
			return status;
		if (end <= cursor)
			return LESH_OK;
		char text[kCandidateBytes];
		size_t length = 0;
		if (lesh_buffer_read(editor, cursor, end, text, sizeof(text), &length) != LESH_OK)
			return lesh_cursor_set(editor, end);
		bool lettered = false;
		for (size_t i = 0; i < length; ++i) {
			const unsigned char c = static_cast<unsigned char>(text[i]);
			if (c >= 0x80) {
				// A lead byte is a letter for `capitalize`'s count; no case
				// mapping reaches it.
				lettered = lettered || c >= 0xC0;
				continue;
			}
			const bool lower = c >= 'a' && c <= 'z';
			const bool upper = c >= 'A' && c <= 'Z';
			if (!lower && !upper)
				continue;
			bool to_upper = which == word_case::up;
			if (which == word_case::capitalize) {
				to_upper = !lettered;
				lettered = true;
			}
			if (to_upper && lower)
				text[i] = static_cast<char>(c - 'a' + 'A');
			else if (!to_upper && upper)
				text[i] = static_cast<char>(c - 'A' + 'a');
		}
		status = lesh_buffer_replace(editor, cursor, end, text, length);
		if (status == LESH_OK)
			status = lesh_cursor_set(editor, end);
		if (status != LESH_OK)
			return status;
	}
	return LESH_OK;
}

int32_t up_case_word(lesh_editor* editor, const lesh_invocation* how, void*) {
	return case_words(editor, how, word_case::up);
}

int32_t down_case_word(lesh_editor* editor, const lesh_invocation* how, void*) {
	return case_words(editor, how, word_case::down);
}

int32_t capitalize_word(lesh_editor* editor, const lesh_invocation* how, void*) {
	return case_words(editor, how, word_case::capitalize);
}

// `push-line` and `push-input`: the line goes onto the buffer stack, the
// buffer empties, and the host puts the line back when the next one starts. An
// empty line pushes nothing.
int32_t push_line(lesh_editor* editor, const lesh_invocation*, void*) {
	size_t length = 0;
	const int32_t status = lesh_buffer_length(editor, &length);
	if (status != LESH_OK || length == 0)
		return status;
	return lesh_buffer_push(editor);
}

// zsh-autosuggestions' `autosuggest-execute`: accept what is suggested, then
// the line - both by name, so a user's replacement of either is what runs.
int32_t execute_autosuggestion(lesh_editor* editor, const lesh_invocation* how, void*) {
	lesh_invocation none{};
	const lesh_invocation* with = how != nullptr ? how : &none;
	int32_t status = lesh_action_invoke(editor, "accept_autosuggestion", with);
	if (status != LESH_OK)
		return status;
	status = lesh_action_invoke(editor, "accept_line", with);
	return status == LESH_ERR_NOTFOUND ? LESH_OK : status;
}

// `reverse-menu-complete`: with the menu open, the previous entry; without one,
// a completion that opens the menu on its LAST entry, zsh's Shift-Tab.
int32_t reverse_menu_complete(lesh_editor* editor, const lesh_invocation*, void*) {
	if (int32_t entered = LESH_OK; enter_automatic_popup(editor, "pager_previous", &entered))
		return entered;
	int32_t open = 0;
	if (lesh_pager_status(editor, &open, nullptr, nullptr) == LESH_OK && open != 0) {
		const int32_t moved = lesh_pager_move(editor, -1, LESH_PAGER_BY_CANDIDATE);
		return moved == LESH_ERR_NOTFOUND || moved == LESH_ERR_REFUSED ? LESH_OK : moved;
	}
	uint32_t outcome = LESH_PAGER_NOTHING;
	const int32_t status = offer_completion(editor, "reverse_menu_complete", &outcome);
	if (status != LESH_OK || outcome != LESH_PAGER_OPENED)
		return status;
	// A `list` menu has no entry to be on (#371): it stays a list.
	const int32_t moved = lesh_pager_move(editor, -1, LESH_PAGER_BY_CANDIDATE);
	return moved == LESH_ERR_REFUSED ? LESH_OK : moved;
}

// snake_case, per #93. The names are what a user types into a binding, what an
// rc file re-sources idempotently, and what `.name` shadows.
constexpr lesh::leshper::default_action builtins[] = {
	{".self_insert", self_insert},
	{".delete_backward_char", delete_backward_char},
	{".delete_backward_word", delete_backward_word},
	{".unix_line_discard", unix_line_discard},
	{".kill_line", kill_line},
	{".backward_char", backward_char},
	{".forward_char", forward_char},
	{".beginning_of_line", beginning_of_line},
	{".end_of_line", end_of_line},
	{".forward_word", forward_word},
	{".undo", undo_action},
	{".redo", redo_action},
	// #253's. The first two are what Up and Down are bound to; the second two
	// are their history halves, bound to nothing.
	{".up_line_or_history", up_line_or_history},
	{".down_line_or_history", down_line_or_history},
	{".up_line_or_search", up_line_or_search},
	{".down_line_or_search", down_line_or_search},
	{".previous_history", previous_history},
	{".next_history", next_history},
	// #256's: the line halves, also bound to nothing.
	{".up_line", up_line},
	{".down_line", down_line},
	// F-25's three, plus #149's. THE ACCEPTS ARE STILL BOUND TO NO KEY
	// THEMSELVES, and that is unchanged by #140: what the default table binds is
	// the five wrappers below, which compose these. A user who wants a key that
	// accepts and does nothing else binds one of these names, and a user who
	// wants no dismissal key gets that for free - see the note above the action.
	{".accept_autosuggestion", accept_autosuggestion},
	{".accept_autosuggestion_word", accept_autosuggestion_word},
	// #149's per-character accept, fish's `forward-single-char`. Bound to no key
	// here and to none through a wrapper either - see the note above the action.
	{".accept_autosuggestion_char", accept_autosuggestion_char},
	{".dismiss_autosuggestion", dismiss_autosuggestion},
	{".dismiss_overlay", dismiss_overlay},
	// #140's table, five thin names over one implementation, and #149's sixth
	// beside them with no key. Which accept each composes is in the userdata
	// beside it, not in the name - the fallback is what tells them apart to a
	// reader, and `bind -m emacs` shows the name a key really runs, which was the
	// argument for wrappers over overloading.
	{".accept_suggestion_or_forward_char", accept_suggestion_or, &to_forward_char},
	{".accept_suggestion_or_end_of_line", accept_suggestion_or, &to_end_of_line},
	{".accept_suggestion_or_forward_word", accept_suggestion_or, &to_forward_word},
	{".accept_suggestion_or_word_start_next", accept_suggestion_or, &to_vi_word_next},
	{".accept_suggestion_or_word_end_next", accept_suggestion_or, &to_vi_word_end},
	// #149's sixth row. Registered like the other five, bound like none of them.
	{".accept_suggestion_char_or_forward_char", accept_suggestion_or, &to_forward_char_by_one},
	// #139's. Bound to Tab in the ui layer (`ui/session.cpp`) rather than in
	// keymap.cpp's default tables, because it is only in a session that a
	// completer exists to complete WITH - the same reason `accept_line` is bound
	// there. zsh calls it `expand-or-complete`, readline `complete`, fish
	// `complete`; `complete_word` says which of the two things Tab could mean.
	{".complete_word", complete_word},
	{".complete_popup", complete_popup},
	// #374's: the zsh widgets a .zshrc binds, as lesh actions. zle.cpp maps the
	// widget names; keymap.cpp binds the ones fish and zsh give keys.
	{".backward_word", backward_word},
	{".kill_word", kill_word},
	{".kill_whole_line", kill_whole_line},
	{".delete_char", delete_char},
	{".delete_char_or_list", delete_char_or_list},
	{".clear_screen", clear_screen},
	{".history_search_backward", history_search_backward},
	{".history_search_forward", history_search_forward},
	{".history_beginning_search_backward", history_beginning_search_backward},
	{".history_beginning_search_forward", history_beginning_search_forward},
	{".up_line_or_beginning_search", up_line_or_beginning_search},
	{".down_line_or_beginning_search", down_line_or_beginning_search},
	{".transpose_chars", transpose_chars},
	{".transpose_words", transpose_words},
	{".capitalize_word", capitalize_word},
	{".up_case_word", up_case_word},
	{".down_case_word", down_case_word},
	{".push_line", push_line},
	{".execute_autosuggestion", execute_autosuggestion},
	{".reverse_menu_complete", reverse_menu_complete},
};
constexpr auto builtins_index = lesh::leshper::index_default_actions(builtins);
constexpr lesh::leshper::default_action_set builtins_set =
	lesh::leshper::default_actions_of(builtins, builtins_index);

} // namespace

// Out of line rather than in registry.h, so that this file needs no leshper
// header but abi.h. Declared in registry.h; see the note at the top.
namespace lesh::leshper {

std::size_t register_builtin_actions(lesh_registry& reg) {
	return add_default_actions(reg, builtins_set);
}

} // namespace lesh::leshper
