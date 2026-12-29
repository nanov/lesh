#ifndef LESH_LESHPER_ABI_H
#define LESH_LESHPER_ABI_H

/* The action/reactor ABI (#93, ADR-0008, architecture spec 6.1).
 *
 * This file is C, and that is the whole point. ADR-0006 fixed the outer
 * boundary as flat C - no C++ type crosses it, no arena pointer is handed out -
 * and NG-4 requires that adding the second binding (Lua, later) need no change
 * here. The lesh binding and the ten built-in actions are its first clients,
 * registered through the identical signatures a binding would use. There is no
 * native side door: src/leshper/builtin_actions.cpp includes this header and
 * nothing else from leshper, so a built-in that wanted a shortcut would not
 * compile.
 *
 * THE TWO PROPERTIES C HAS NO TYPE FOR, and how they are expressed anyway:
 *
 *   Applying a stale reactor result must be structurally impossible (N-4).
 *   There is no apply function anywhere below. Emission functions exist only on
 *   `lesh_request*`, a token you are handed and cannot mint, and the loop - the
 *   only applier - drops a completed batch whose generation has moved on.
 *   Staleness is unexpressible rather than checked. Capability, where C has no
 *   affine type.
 *
 *   No lent pointers, ever (the WASM insurance). Every accessor copies in or
 *   copies out at the call site. A reactor's arena dies with its request (#90)
 *   and nothing it allocated is retained, so an emit call copies too.
 *
 * GROWTH IS ADDITIVE ONLY. New capability functions, new `lesh_motion`
 * enumerators, new event-mask bits, new emit kinds. Signature changes are
 * forbidden - which is why an action returns status and nothing else, and a new
 * loop outcome is a new function rather than a new return value. The two
 * recorded future doors are both new functions: syntax queries on the request
 * token (deliberately absent in v1 - the only clients are native and call the
 * syntax layer directly), and provider access (#94).
 *
 * REQUIRED ARGUMENTS ARE POSITIONAL; OPTIONAL ONES TRAVEL IN A STRUCT, passed BY
 * VALUE, when a verb has more than one: the required ones cannot be forgotten
 * because they have no default and no field to leave unset, and an options value
 * zero-initialized (`{0}` in C, `{}` in C++) means every optional at its default,
 * so a call reads as the configuration it stands for rather than a run of
 * positional NULLs. Each such struct is FROZEN AT BIRTH, the same rule as above
 * applied to structs rather than functions: a field is never appended, because
 * growth already has its one mechanism - a new verb taking a new struct - and a
 * second one, a `sizeof`-tagged version an old caller's struct might be too small
 * for, would tax every call for a case the first already covers for free. This is
 * not the copy-out convention below (`char* out, size_t capacity,
 * size_t* length_out`), which is a different contract for a different problem and
 * is untouched by it.
 *
 * LISTS ARE A POINTER AND A COUNT, NEVER `...`. A real variadic is not
 * `printf`-portable across a binding and would put the calling convention back in
 * the caller's hands, so no verb on this boundary is one. `count == 0` is the
 * empty list, and the pointer is unread when it is; otherwise a NULL pointer is
 * LESH_ERR_INVAL, the same rule a required struct pointer would get.
 *
 * Both rules are the boundary's and not this file's: the sibling header named
 * below states them again, and carries the worked examples, because its verbs are
 * the ones that exercise them.
 *
 * THREADING, and it is not advisory. Registration, lookup, and every action run
 * on the loop thread. A reactor's compute call and its token live on a worker.
 * Handles are valid only for the duration of the call that received them;
 * stashing one is undefined behaviour, asserted in debug builds.
 */

#include "substrate/abi_status.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Status: LESH_OK and the LESH_ERR_* negatives live in substrate/abi_status.h,
 * shared with the shell-state verbs (runtime/abi.h, #276) so the boundary keeps
 * ONE status space. */

/* ------------------------------------------------------------------------- */
/* Handles                                                                    */
/* ------------------------------------------------------------------------- */

/* The registries: actions, reactors, and the style intern table. Loop-thread
 * only, and long-lived - it is the one handle a binding keeps.
 *
 * ARGUED ADDITION, and the only place this header departs from the letter of
 * #93, which writes registration as the tuple `(name, mask, fn, userdata)`.
 * Something has to own the tables. ADR-0007 requires every allocation to have
 * an owner that frees it before main returns, and a file-scope registry has
 * none; a process-global one would also make "one loop, one registry" a comment
 * rather than a type. So the tuple is carried, as #93 says, and the registry it
 * is carried into is named - the same opaque-handle pattern as `lesh_editor`
 * and `lesh_request`, which is the pattern the rest of the design already is. */
typedef struct lesh_registry lesh_registry;

/* The editor, during one action call. Everything an action may read or write
 * goes through this and copies at the boundary. */
typedef struct lesh_editor lesh_editor;

/* The request token: the generation-bound snapshot a reactor computes against,
 * and the only mint for results. Valid only during the compute call. */
typedef struct lesh_request lesh_request;

/* ------------------------------------------------------------------------- */
/* Actions                                                                    */
/* ------------------------------------------------------------------------- */

/* What invoked an action.
 *
 * `action_name` is the name dispatch went through, which is not always the
 * action's own: a wrapper registered over `accept_line` and delegating to
 * `.accept_line` sees the name the user's key was bound to. `keys` is a byte
 * sequence, not a string - it is what the terminal sent - and is NULL with
 * length zero when the invocation did not come from a key.
 *
 * `key` (#259) is the LAST key of the sequence that dispatched it, as a key
 * code (see "Key codes" below): what `lesh_key_lookup` and the modifier bits
 * spell, so Ctrl-G from a legacy terminal (U+0007) is ctrl plus `g`, and
 * Alt-7 - which `keys` cannot show, being no text - is alt plus `7`. Which
 * digit an `any_digit` binding was pressed with. 0 when no key did. */
typedef struct lesh_invocation {
	const char* action_name;
	const char* keys;
	size_t keys_length;
	int64_t numeric_argument;
	int32_t has_numeric_argument;
	uint32_t key;
} lesh_invocation;

/* An action.
 *
 * The signature #93 resolved, unchanged and unchangeable: opaque editor handle,
 * invocation, registration-time context pointer. The return is STATUS ONLY.
 * Loop outcomes - accept, cancel, exit, recursive edit - are capability calls
 * on the handle, so a new outcome is a new function and never a change here. */
typedef int32_t (*lesh_action_fn)(lesh_editor* editor,
                                  const lesh_invocation* invocation,
                                  void* userdata);

/* Registers an action under `name`, replacing any existing registration.
 *
 * Names are snake_case: a lowercase letter, then lowercase letters, digits and
 * underscores. Anything else is LESH_ERR_INVAL.
 *
 * REGISTRATION REPLACES, so re-sourcing an rc file is idempotent (#101) rather
 * than an error or a duplicate.
 *
 * THE FIRST registration of a name also mints `.name` - the unshadowable
 * original. A later registration of `name` replaces it; `.name` keeps pointing
 * at the first definition forever, and registering a dot-prefixed name directly
 * is LESH_ERR_REFUSED. That is what lets a wrapper delegate to the behaviour it
 * wrapped, and what keeps F-18's recovery path from dispatching through a name
 * the user has replaced. Minting it for every action rather than only for
 * built-ins is deliberate: a wrapper over a plugin's action needs the same
 * escape hatch a wrapper over a built-in does, and one rule is cheaper to
 * remember than two. */
int32_t lesh_action_register(lesh_registry* registry,
                             const char* name,
                             lesh_action_fn fn,
                             void* userdata);

/* True (1) when an action of that name is registered. */
int32_t lesh_action_exists(lesh_registry* registry, const char* name, int32_t* out);

/* What `name` is registered to (#277's reload): its function and userdata,
 * copied out. LESH_ERR_NOTFOUND when nothing is. For a binder that replaces a
 * registration and may have to put it back - `lesh_action_register` with the
 * two values restores it exactly, its `.name` original untouched. */
int32_t lesh_action_lookup(lesh_registry* registry, const char* name, lesh_action_fn* fn_out,
                           void** userdata_out);

/* Removes `name` AND the `.name` original its first registration minted
 * (#277's reload): the undo of a registration that was the name's first, and
 * nothing else should call it, since the original is otherwise for ever. A
 * key still bound to the name dispatches to nothing. LESH_ERR_NOTFOUND when
 * nothing is registered; LESH_ERR_REFUSED for a dot name. */
int32_t lesh_action_unregister(lesh_registry* registry, const char* name);

/* Invokes another action from inside one (F-15).
 *
 * The invoked action shares the caller's staging area and its undo group, which
 * is what makes a wrapper delegating to `.accept_line` one undo entry and one
 * generation bump rather than two. The recursion ceiling is 64 (#92);
 * LESH_ERR_RECURSION past it. */
int32_t lesh_action_invoke(lesh_editor* editor,
                           const char* name,
                           const lesh_invocation* invocation);

/* ------------------------------------------------------------------------- */
/* Editor state: copy-in, copy-out                                            */
/*                                                                            */
/* No accessor lends a pointer into editor state. Native built-ins pay a       */
/* line-sized copy per access at keystroke rate; ADR-0008 measured that as     */
/* noise against N-1's millisecond and took it, so that the ABI cannot rot     */
/* unexercised.                                                               */
/*                                                                            */
/* Writes STAGE. The loop commits them atomically when the action returns -    */
/* one undo entry, one generation bump (#92, A-12) - so an action that edits   */
/* six times is one step of undo, and an action that edits and then changes    */
/* its mind can leave the buffer as it found it.                              */
/*                                                                            */
/* Positions are byte offsets into the buffer. They clamp into range, and a    */
/* write range snaps outward to grapheme cluster boundaries, so no binding     */
/* needs grapheme geometry and no binding can split a cluster (#108 stays      */
/* inside leshper). The cursor clamps and snaps at commit.                     */
/* ------------------------------------------------------------------------- */

/* The buffer's length in bytes. */
int32_t lesh_buffer_length(lesh_editor* editor, size_t* out);

/* Copies the buffer out. `*length_out` is always set to the buffer's full
 * length, whether or not it fit; LESH_ERR_TOOSMALL when it did not. `out` may
 * be NULL with `capacity` zero, which is how a caller asks for the length
 * before allocating. No NUL is appended - the buffer is bytes. */
int32_t lesh_buffer_get(lesh_editor* editor, char* out, size_t capacity, size_t* length_out);

/* Copies out the bytes in [from, to). The range clamps; `*length_out` is the
 * slice's full length. */
int32_t lesh_buffer_read(lesh_editor* editor, size_t from, size_t to,
                         char* out, size_t capacity, size_t* length_out);

/* Replaces [from, to) with `length` bytes. `bytes` may be NULL with `length`
 * zero, which deletes. */
int32_t lesh_buffer_replace(lesh_editor* editor, size_t from, size_t to,
                            const char* bytes, size_t length);

/* Replaces the whole buffer. `$BUFFER=...` in the lesh binding. */
int32_t lesh_buffer_set(lesh_editor* editor, const char* bytes, size_t length);

int32_t lesh_cursor_get(lesh_editor* editor, size_t* out);
int32_t lesh_cursor_set(lesh_editor* editor, size_t offset);

/* The selection (F-10, #96).
 *
 * An anchor and a flag, with the CURSOR as the head - so setting a region moves
 * the cursor to `end`, and moving the cursor moves the region. The pair the
 * getter reports is the derived one, `[min, max)`, exclusive half-open and on
 * cluster boundaries; `*active_out` is the separate question of whether it
 * means anything, and the anchor outlives a clear (emacs's mark). `start > end`
 * in the setter is a direction, not an error.
 *
 * Singular by decision, not by omission: multi-cursor arrives as ADDITIONAL
 * plural functions and leaves these three alone. */
int32_t lesh_selection_get(lesh_editor* editor,
                           size_t* start_out, size_t* end_out, int32_t* active_out);
int32_t lesh_selection_set(lesh_editor* editor, size_t start, size_t end);
int32_t lesh_selection_clear(lesh_editor* editor);

/* The generation the editor is at (A-10, N-4). Bumped by buffer mutation and
 * by nothing else. */
int32_t lesh_generation(lesh_editor* editor, uint64_t* out);

/* ------------------------------------------------------------------------- */
/* Text geometry                                                              */
/*                                                                            */
/* The editor owns it and answers questions about it. This is the other half   */
/* of "no binding needs grapheme geometry": a binding does not need it because */
/* it can ASK, not because it never wants to know. `backward_char` written any */
/* other way is a binding reimplementing UAX #29, which is the C-5 bug class   */
/* one layer down.                                                            */
/*                                                                            */
/* Additive: a new motion is a new enumerator, and an unknown one is           */
/* LESH_ERR_INVAL rather than a guess.                                        */
/* ------------------------------------------------------------------------- */

typedef enum lesh_motion {
	/* The grapheme cluster boundary before / after `from` (F-3). */
	LESH_MOTION_PREV_CLUSTER = 0,
	LESH_MOTION_NEXT_CLUSTER = 1,
	/* The line `from` is on - the buffer is a 2D text object (F-2), so these
	 * stop at newlines and not at the ends of the buffer. */
	LESH_MOTION_LINE_START = 2,
	LESH_MOTION_LINE_END = 3,
	/* Word-wise. Blank-separated today; C-6 makes the lexer independently
	 * callable so this can become token-wise without the ABI noticing. */
	LESH_MOTION_PREV_WORD = 4,
	LESH_MOTION_NEXT_WORD = 5,
	LESH_MOTION_BUFFER_START = 6,
	LESH_MOTION_BUFFER_END = 7,

	/* --- Appended by #119, never reordered --------------------------------
	 *
	 * The vi repertoire needed geometry the first eight do not have, and every
	 * one of them is a question about TEXT rather than about vi, so they are
	 * spelled in neither paradigm's vocabulary and helix mode will reuse them
	 * unchanged. A binding asks; it does not reimplement - the same rule that
	 * put cluster stepping here in the first place.
	 *
	 * The two WORD FAMILIES are the one thing worth naming carefully.
	 * LESH_MOTION_*_WORD_* (4, 5) are blank-separated, which is what emacs's
	 * word motions and vi's `W B E` both mean. The `WORD_*` family below is
	 * CLASS-AWARE: a word is a run of identifier bytes or a run of punctuation,
	 * which is what vi's `w b e` mean and what a shell user wants when a path
	 * and its slashes are one blank-separated blob. C-6 makes the lexer
	 * independently callable and both families become token-wise without this
	 * enum noticing. */

	/* The first non-blank byte on the line `from` is on (vi's `^`). */
	LESH_MOTION_LINE_FIRST_NONBLANK = 8,

	/* The same byte column on the previous / next line, clamped to that line's
	 * end. The 2D buffer (F-2) is what makes these mean anything at a prompt. */
	LESH_MOTION_LINE_UP = 9,
	LESH_MOTION_LINE_DOWN = 10,

	/* Class-aware word geometry (vi's `w`, `b`, `e`). */
	LESH_MOTION_WORD_START_NEXT = 11,
	LESH_MOTION_WORD_START_PREV = 12,
	LESH_MOTION_WORD_END_NEXT = 13,

	/* Blank-separated word geometry (vi's `W`, `B`, `E`). START_NEXT is not
	 * LESH_MOTION_NEXT_WORD: that one lands past the END of the word, which is
	 * what emacs's `forward-word` means and is a different place. */
	LESH_MOTION_BLANK_WORD_START_NEXT = 14,
	LESH_MOTION_BLANK_WORD_START_PREV = 15,
	LESH_MOTION_BLANK_WORD_END_NEXT = 16,

	/* --- Appended by #374 ---------------------------------------------------
	 *
	 * zsh's words: a cluster is a WORD cluster when its first code point is an
	 * ASCII letter or digit, any non-ASCII code point (the class rule above), or
	 * a character of `$WORDCHARS` - the table `lesh_word_chars_set` last
	 * pushed, `*?_-.[]~=/&;!#$%^(){}<>` when it is unset. Everything else, blanks and
	 * newlines included, separates words.
	 *
	 * PREV is `backward-word`: back over separators, then over the word, to its
	 * start. END_NEXT is `emacs-forward-word` and the end `kill-word` and the
	 * case words stop at: forward over separators, then over the word. */
	LESH_MOTION_SHELL_WORD_PREV = 17,
	LESH_MOTION_SHELL_WORD_END_NEXT = 18
} lesh_motion;

int32_t lesh_position_move(lesh_editor* editor, size_t from, lesh_motion motion, size_t* out);

/* ------------------------------------------------------------------------- */
/* Loop outcomes, as capabilities                                             */
/*                                                                            */
/* Requested, never performed, and never returned. The action goes on running  */
/* after one of these; the loop reads the request once the action's writes     */
/* have been committed. Two requests in one action: the last wins.             */
/* ------------------------------------------------------------------------- */

int32_t lesh_accept_line(lesh_editor* editor);
int32_t lesh_cancel_line(lesh_editor* editor);
int32_t lesh_exit(lesh_editor* editor, int32_t status);
int32_t lesh_recursive_edit(lesh_editor* editor);

/* Asks the host to run the shell function `name` with the terminal, once the
 * action's writes are committed (#186, `bind -x`). The host hands the terminal
 * back the way it does for an accepted line, runs the function, and applies
 * whatever it left in `$BUFFER`/`$LBUFFER`/`$RBUFFER`/`$CURSOR` as one edit.
 * What a name means is the host's business; the editor only carries it.
 * LESH_ERR_INVAL for a null or empty name. */
int32_t lesh_run_shell_function(lesh_editor* editor, const char* name);

/* Undo and redo (F-1, F-4).
 *
 * History movement, not a staged write: it restores text AND cursor and bumps
 * the generation on its own. LESH_ERR_REFUSED when the action has staged buffer
 * writes that have not been committed - an action that edits and then undoes in
 * the same call is not asking for anything the history can mean. Answers
 * LESH_OK when there was nothing to undo, having changed nothing, because
 * pressing undo once too often is not an error. */
int32_t lesh_undo(lesh_editor* editor);
int32_t lesh_redo(lesh_editor* editor);

/* Pushes bytes onto the input stack, read back as though typed (F-7, zle's
 * `zle -U`) - through the keymap, not around it. */
int32_t lesh_push_input(lesh_editor* editor, const char* bytes, size_t length);

/* Has the keys that run this action typed once more, when the turn is over: an
 * arrow has no bytes for `lesh_push_input` (#492). LESH_ERR_NOTFOUND when no key
 * runs it. */
int32_t lesh_push_running_keys(lesh_editor* editor);

/* ------------------------------------------------------------------------- */
/* Reactors                                                                   */
/* ------------------------------------------------------------------------- */

/* v1 event kinds. A mask, reserved for additive growth. */
#define LESH_EVENT_BUFFER_CHANGED 0x1u
#define LESH_EVENT_CURSOR_MOVED 0x2u
#define LESH_EVENT_SELECTION_CHANGED 0x4u
/* A rerun the reactor asked for (#424): lesh_request_wake_in or
 * lesh_reactor_wake. Never part of a registration mask - a reactor is not
 * subscribed to time, it asks for it - so lesh_reactor_register still refuses
 * this bit; it is only ever the event kind of a request. */
#define LESH_EVENT_TIMER 0x8u

/* A reactor's compute, run on a worker against a token it did not mint.
 *
 * The token carries the snapshot - buffer, cursor, selection, generation - and
 * NOTHING ELSE. It is the only place emission exists. */
typedef int32_t (*lesh_reactor_fn)(lesh_request* request, void* userdata);

/* Registers a reactor. Names are snake_case, and registration replaces, as for
 * actions. `event_mask` is a bitwise or of LESH_EVENT_*; zero, or any bit
 * outside the defined set, is LESH_ERR_INVAL.
 *
 * No dot-prefixed original is minted, and that is not an oversight: the dot
 * name exists so a wrapper can delegate to what it replaced along a dispatch
 * path, and a reactor has no dispatch path - it is pushed to, and the emitting
 * reactor IS the decoration namespace, so replacing one replaces its
 * decorations too, which is the whole of what a user wants. */
int32_t lesh_reactor_register(lesh_registry* registry,
                              const char* name,
                              uint32_t event_mask,
                              lesh_reactor_fn fn,
                              void* userdata);

int32_t lesh_reactor_exists(lesh_registry* registry, const char* name, int32_t* out);

/* Removes a reactor (#262): it receives no further events, a compute in flight
 * is dropped, and its decorations and proposals go with it at the host's next
 * notification. What a setting that turns autosuggest or highlight off calls, so
 * that nothing subscribed costs nothing. LESH_ERR_NOTFOUND when no reactor has
 * the name, having changed nothing. */
int32_t lesh_reactor_unregister(lesh_registry* registry, const char* name);

/* What reactor `name` is registered to (#277's reload): function, userdata and
 * event mask, copied out. LESH_ERR_NOTFOUND when none is. Registering the three
 * again restores it, as the newest registration. */
int32_t lesh_reactor_lookup(lesh_registry* registry, const char* name, lesh_reactor_fn* fn_out,
                            void** userdata_out, uint32_t* event_mask_out);

/* A reactor's registration order (#312), which decides whose overlay wins: the
 * n-th registration is n. LESH_ERR_NOTFOUND when no reactor has the name. */
int32_t lesh_reactor_priority(lesh_registry* registry, const char* name, uint64_t* out);

/* Registers as lesh_reactor_register does, but at `priority` - one that
 * lesh_reactor_priority read - rather than as the newest: a reload's rollback
 * putting a reactor back where it was (#312). A `priority` of 0, or one no
 * registration has had yet, registers as the newest. */
int32_t lesh_reactor_restore(lesh_registry* registry, const char* name, uint32_t event_mask,
                             lesh_reactor_fn fn, void* userdata, uint64_t priority);

/* A reactor's PAINT priority (#424): where its layer of spans sits among the
 * others. Layers paint in ascending order of (paint priority, registration
 * order), so a higher paint priority paints above, and on equal paint priority
 * the later registration does - the default, every reactor's 0, is plain
 * registration order. The same order picks the overlay shown (see
 * lesh_emit_overlay). A registration starts at 0; registering the name again
 * resets it. LESH_ERR_NOTFOUND when no reactor has the name. */
int32_t lesh_reactor_set_paint_priority(lesh_registry* registry, const char* name,
                                        int32_t paint_priority);
int32_t lesh_reactor_paint_priority(lesh_registry* registry, const char* name, int32_t* out);

/* Asks the host to run reactor `name` again on the current line, with event kind
 * LESH_EVENT_TIMER, at its next opportunity (#424) - from a timer callback or
 * anything else on the loop thread that wants a reactor to look again without
 * the buffer having changed. Equivalent to the reactor's own
 * lesh_request_wake_in at the current tick. Wakes asked for while a command
 * runs wait for the next prompt; a line accepted or cancelled drops them.
 * LESH_ERR_NOTFOUND when no reactor has the name. */
int32_t lesh_reactor_wake(lesh_registry* registry, const char* name);

/* --- The request token ---------------------------------------------------- */

int32_t lesh_request_buffer_length(const lesh_request* request, size_t* out);
int32_t lesh_request_buffer(const lesh_request* request,
                            char* out, size_t capacity, size_t* length_out);
int32_t lesh_request_cursor(const lesh_request* request, size_t* out);
int32_t lesh_request_selection(const lesh_request* request,
                               size_t* start_out, size_t* end_out, int32_t* active_out);
int32_t lesh_request_generation(const lesh_request* request, uint64_t* out);
int32_t lesh_request_event_kind(const lesh_request* request, uint32_t* out);

/* The virtual clock the request was taken at, in 10 ms ticks (#424): the same
 * clock lesh_prompt_tick reads (spec 6.10), ticks of the monotonic clock. An
 * animation derives its frame from this - `frame = tick / cadence % n` - and
 * stores nothing, so two animations stay in phase. Zero from a host that keeps
 * no clock (a test harness dispatching on its own stack). */
int32_t lesh_request_tick(const lesh_request* request, uint64_t* out);

/* Asks to be run again on the same line in `ticks` ticks, counted from the
 * request's tick, with event kind LESH_EVENT_TIMER (#424). Zero means the next
 * tick, not "never". Asking twice in one compute keeps the SMALLEST request,
 * as lesh_prompt_wake_in does.
 *
 * ONE PENDING RERUN PER REACTOR, replaced by whatever the reactor's next
 * completed compute asks: a reactor still animating asks again, one that is
 * done does not ask and is not run again. Any other event - a keystroke - runs
 * the reactor as it always does and drops the pending rerun, since that compute
 * asks afresh. A superseded compute's request is dropped with its batch. The
 * host keeps ONE deadline for all reactors' reruns, so a reactor that never asks
 * costs no wakeup. Reruns wait while a command runs, and a line accepted or
 * cancelled drops them. */
int32_t lesh_request_wake_in(lesh_request* request, uint64_t ticks);

/* The cooperative cancellation poll. `*out` is 1 once a newer request has
 * superseded this one; a long compute checks it and returns
 * LESH_ERR_SUPERSEDED. Not checking is safe - the loop drops the batch anyway -
 * it just wastes the worker. */
int32_t lesh_request_superseded(const lesh_request* request, int32_t* out);

/* --- What the shell knows (#130, #135) ------------------------------------ */

/* What a command name is. Additive, like every other enumerated space here: a
 * new kind is a new number, and a consumer that does not know it reads it as
 * something it cannot classify rather than as a wrong class. LESH_COMMAND_
 * UNKNOWN is zero so an ignored failure reads as the harmless answer. */
#define LESH_COMMAND_UNKNOWN 0u
#define LESH_COMMAND_EXTERNAL 1u
#define LESH_COMMAND_BUILTIN 2u
#define LESH_COMMAND_FUNCTION 3u
#define LESH_COMMAND_ALIAS 4u

/* Classifies a command name against the shell's own tables and $PATH.
 *
 * `name` is BYTES, `length` bytes of them, as they appear in the buffer - no
 * NUL, no quote removal, no expansion. The caller decides whether the bytes name
 * a command at all; the highlighter asks only for words the lexer marked
 * literal, because `$cmd` names a command only after expansion.
 *
 * Resolution is the shell's: alias, then function, then builtin, then a $PATH
 * walk with a stat per directory, then LESH_COMMAND_UNKNOWN. A name containing a
 * slash is a pathname and is not looked up in any table (POSIX 2.9.1.1). An
 * alias is resolved ONE level - the answer is `alias` and the body is neither
 * re-resolved nor expanded (#95: spans stay on the typed bytes).
 *
 * THE FILESYSTEM IS WHY THIS IS ON THE TOKEN and not on the editor handle. The
 * walk is the one cost F-22 moved off the keystroke path, so it belongs where a
 * cooperative poll can abandon it: a caller polls lesh_request_superseded before
 * each call, and a stat storm then delays the next highlight rather than a
 * keypress. The answers are memoized for the life of the request, so a name
 * repeated on one line is walked once.
 *
 * With no shell attached to the token the tables are empty and $PATH is the
 * process environment's - what a leshper embedded in something that is not this
 * shell sees.
 *
 * LESH_ERR_REFUSED when only a slow disk or a server has the answer (#462, #474),
 * which nothing here waits for. Not known is not LESH_COMMAND_UNKNOWN: a
 * highlighter leaves the name plain. It is asked meanwhile, and the highlighter
 * runs again when the answer is there. */
int32_t lesh_request_command_kind(const lesh_request* request,
                                  const char* name, size_t length, uint32_t* out);

/* --- Emission: only here, and only outward ------------------------------- */

/* A highlight span over [start, end) carrying an interned semantic style id
 * (F-21). Positions clamp into the snapshot. */
int32_t lesh_emit_span(lesh_request* request, size_t start, size_t end, uint32_t style_id);

/* Virtual text shown at `at` without being in the buffer - what the
 * autosuggester (F-24) draws. */
int32_t lesh_emit_virtual_text(lesh_request* request, size_t at,
                               const char* bytes, size_t length);

/* The same, carrying an interned semantic style id (F-21).
 *
 * ADDITIVE, and a new function rather than a fifth parameter, because #93 wrote
 * the emit as `emit_virtual_text(pos, bytes)` and a signature change is the one
 * kind of growth this header forbids. The unstyled call is exactly this one
 * with LESH_STYLE_NONE, which is what "no style, the renderer decides" already
 * meant.
 *
 * The autosuggester (#133) is the consumer that asked: its continuation is
 * muted, and "muted" is the THEME's word for the id it interns as `suggestion`
 * - a reactor that named a colour here would be the thing F-21 exists to
 * prevent. Without an id to carry, interning one would be ceremony. */
int32_t lesh_emit_virtual_text_styled(lesh_request* request, size_t at,
                                      const char* bytes, size_t length,
                                      uint32_t style_id);

/* Proposal kinds (a proposal becomes a buffer edit only through an accepting
 * action; it never auto-applies). */
#define LESH_PROPOSAL_AUTOSUGGESTION 0u
#define LESH_PROPOSAL_COMPLETION 1u
/* A history entry matching the query (F-32); the search UI's kind. */
#define LESH_PROPOSAL_HISTORY_MATCH 2u

int32_t lesh_propose(lesh_request* request, uint32_t kind, const char* bytes, size_t length);

/* --- Overlays (#270): a box of text floating near a buffer offset --------- */

/* The most rows of text one overlay box shows. Rows past it are not drawn. */
#define LESH_OVERLAY_MAX_ROWS 8u

/* An overlay: up to LESH_OVERLAY_MAX_ROWS rows of text in a bordered box drawn
 * near `anchor_byte`, OVER the screen rather than in the buffer. A description
 * of the word under the cursor, a signature, a logo. It is the same family as
 * spans and virtual text and follows their rules, with three of its own.
 *
 * WHAT IS PASSED. `text` is `length` bytes, rows separated by `\n`; one trailing
 * `\n` does not make an empty last row. Copied at the call site, like every
 * emit. `anchor_byte` clamps into the snapshot, and the box's left edge starts
 * at the column that offset lands on. `style_id` is an interned semantic id
 * for the TEXT; the border is the same pen dimmed, so a producer makes one
 * styling decision. A built-in interns `overlay`, which the theme owns
 * (`LESH_COLOR_OVERLAY`); LESH_STYLE_NONE is the terminal's default pen.
 * `length` zero is LESH_OK and is no overlay, which is also what a request
 * that never calls this says. A null `text` with a non-zero length is
 * LESH_ERR_INVAL.
 *
 * ONE PER REQUEST: a second call in the same compute replaces the first.
 *
 * ASYNC AND GENERATION-BOUND, exactly like a span. The overlay rides the batch
 * of the request that emitted it, so a batch the editor has moved past is
 * dropped whole and its overlay never paints (N-4). It is also shown ONLY while
 * the buffer generation AND the cursor are still the ones the request was
 * computed against: an edit or a cursor move that the reactor does not answer
 * again takes the box off the screen without anyone clearing it.
 *
 * ONE ON SCREEN. Each reactor's latest batch holds at most one overlay; when
 * more than one reactor holds one, the reactor REGISTERED MOST RECENTLY wins
 * (among those of the highest paint priority, lesh_reactor_set_paint_priority,
 * when any was set). It is the decorations' "later wins" rule with registration
 * order as "later", which is what lets a binding override a built-in's box by
 * registering a reactor of its own. Boxes are never merged.
 *
 * PLACEMENT is the editor's, and the box never scrolls the terminal to make
 * room for itself above the prompt: below the anchor's row when the whole box
 * (rows + 2 border rows) fits on the screen, else above it in rows the edit
 * line already owns, else not at all. A row wider than the terminal is cut
 * with an ellipsis. An open completion menu or picker suppresses it.
 *
 * IT NEVER TAKES INPUT. No key is consumed for it; Enter and Tab mean what they
 * meant. Escape dismisses it (`lesh_overlay_dismiss`, below) until the buffer
 * changes. */
int32_t lesh_emit_overlay(lesh_request* request, size_t anchor_byte,
                          const char* text, size_t length, uint32_t style_id);

/* ------------------------------------------------------------------------- */
/* Styles                                                                     */
/*                                                                            */
/* A span carries a SEMANTIC id - "comment.todo" - and the theme maps ids to   */
/* attributes at render (F-21). A plugin that insists on a literal colour      */
/* interns a fixed-attribute id and gets one; a plugin that does not stays     */
/* themeable for free.                                                        */
/*                                                                            */
/* Interning is loop-thread only, like everything else on the registry: a      */
/* binding interns the ids it will use when it registers, and the id is a      */
/* plain integer thereafter, which is what a worker needs. Id 0 is reserved    */
/* and means "no style".                                                      */
/* ------------------------------------------------------------------------- */

#define LESH_STYLE_NONE 0u

int32_t lesh_style_intern(lesh_registry* registry, const char* name, uint32_t* out);

/* A LITERAL PEN, interned (#310): the id for `fg` and `bg` as LESH_COLOR_*
 * values (below) and `attrs` as LESH_ATTR_* bits. This is the fixed-attribute
 * id the note above promises. It shares the id space with the names and goes
 * wherever a semantic id goes, but no theme recolours it: a `LESH_COLOR_*`
 * variable names a semantic id, and a literal pen has no name.
 *
 * The same pen interned twice is the same id. A registry holds at most 256
 * distinct literal pens; past that this is LESH_ERR_REFUSED and nothing grows.
 * LESH_ERR_INVAL for a colour outside the three LESH_COLOR_* ranges or an
 * attribute bit outside LESH_ATTR_*. */
int32_t lesh_style_intern_pen(lesh_registry* registry, uint32_t fg, uint32_t bg, uint32_t attrs,
                              uint32_t* out);

/* The name an id was interned under, copied out. LESH_ERR_NOTFOUND for an id
 * nobody interned, and for a literal pen, which has no name. */
int32_t lesh_style_name(lesh_registry* registry, uint32_t style_id,
                        char* out, size_t capacity, size_t* length_out);

/* ------------------------------------------------------------------------- */
/* Timers (#128 decision 3, #129)                                             */
/*                                                                            */
/* THE LOOP'S TIMER TOPIC, MADE PUBLIC. There is no timer file descriptor and  */
/* no `EVFILT_TIMER`: the loop's poll timeout IS `min(deadlines) - now` on a   */
/* monotonic clock, and these two calls are how a binding puts a deadline into */
/* that minimum. Spinners and plugin ticks, and §8's hook-table timers         */
/* arriving early. Unarmed, the mechanism costs nothing - the timeout is -1    */
/* and the loop blocks.                                                       */
/*                                                                            */
/* ADDITIVE, as growth here always is: two new functions, no signature         */
/* changed, and a binding that never calls them cannot tell they exist.        */
/*                                                                            */
/* REPEATING, and rearmed FROM THE MOMENT IT FIRES rather than from the        */
/* instant it was due. A loop that spent a minute inside a command must not    */
/* then dispatch a one-second timer sixty times; catch-up is a behaviour a     */
/* caller would have to ask for and nobody has.                                */
/*                                                                            */
/* Loop-thread only, like everything else on the registry (ADR-0008).          */
/* ------------------------------------------------------------------------- */

/* Arms a repeating timer that dispatches the action named `action` every
 * `interval_ms` milliseconds. `*id_out` receives the handle `lesh_timer_stop`
 * takes.
 *
 * The action is looked up BY NAME AT EXPIRY, not resolved here: a timer armed
 * before its action is registered is legal, and re-registering the action
 * replaces what the timer runs - which is the same rule dispatch follows for a
 * key. LESH_ERR_INVAL for a zero interval or a name that is not snake_case. */
int32_t lesh_timer_start(lesh_registry* registry, uint64_t interval_ms,
                         const char* action, uint64_t* id_out);

/* Disarms it. LESH_ERR_NOTFOUND for an id that is not armed, so stopping twice
 * is reported rather than silently accepted. */
int32_t lesh_timer_stop(lesh_registry* registry, uint64_t id);

/* ------------------------------------------------------------------------- */
/* Proposals, from the ACTION side (#133, F-25)                               */
/*                                                                            */
/* A reactor proposes; an accepting action decides. The two halves are         */
/* deliberately not symmetric: `lesh_propose` exists only on the request       */
/* token, and there is no way to read a proposal back from there, because a    */
/* reactor reading its own stale output is the loop's job to prevent and not   */
/* a thing to be careful about. These two exist only on the EDITOR handle,     */
/* which an action holds and a reactor never does.                            */
/*                                                                            */
/* There is still no apply path. An accepting action reads the bytes and       */
/* stages a buffer write like any other action (A-12), so accepting a          */
/* suggestion is one undo entry and one generation bump, and nothing about it  */
/* is privileged. That is why this is an ACCESSOR and not `lesh_accept`.       */
/* ------------------------------------------------------------------------- */

/* Copies out the `index`-th proposal of `kind` that is currently on screen.
 *
 * Currently on screen, not "ever emitted": the loop applies only batches
 * computed against the generation the editor is still at (N-4), so what this
 * reads is by construction a proposal about the text the buffer holds now.
 *
 * `index` walks the proposals of that kind in emission order across the applied
 * batches, so an autosuggester's single candidate is index 0 and the search
 * UI's list (#118) is 0, 1, 2, ... LESH_ERR_NOTFOUND once they run out, which
 * is also the answer when nothing has been proposed - pressing the accept key
 * with no suggestion showing is not an error.
 *
 * Copy-out, like every other reading accessor: `*length_out` is the proposal's
 * full length whether or not it fit, and `out` may be NULL with `capacity`
 * zero to ask the length first. No NUL is appended. */
int32_t lesh_proposal_read(lesh_editor* editor, uint32_t kind, size_t index,
                           char* out, size_t capacity, size_t* length_out);

/* Dismisses what is on screen for `kind` (F-25's third action).
 *
 * REQUESTED, NEVER PERFORMED, the same shape the loop outcomes have: the action
 * goes on running and the loop drops the batches when it returns. Two dismisses
 * in one action are one dismissal, and the last kind wins.
 *
 * It drops the whole batch that carried the proposal, virtual text and spans
 * included, because a suggestion the user dismissed must stop being drawn and
 * the drawn half is the virtual text. The reactor is free to propose again on
 * the next event - dismissal is about what is showing, not a mute. */
int32_t lesh_proposal_dismiss(lesh_editor* editor, uint32_t kind);

/* Dismisses the overlay on screen (#270), the action half of
 * `lesh_emit_overlay`. Requested, never performed, like the dismissal above:
 * the loop honours it once the action's writes are committed.
 *
 * Dismissed overlays stay off the screen until the buffer changes - a cursor
 * move or a reactor answering again at the same generation does not bring one
 * back - so "dismiss" means "not for this text". LESH_OK when nothing was
 * showing, because Escape pressed with no box up is not an error. Bound to
 * Escape in the emacs keymap and called by vi's Escape actions. */
int32_t lesh_overlay_dismiss(lesh_editor* editor);

/* ------------------------------------------------------------------------- */
/* Completion, from the ACTION side (#139, F-28/F-30, 6.9)                    */
/*                                                                            */
/* THE `Completer` PROVIDER, PULLED. #94 gave leshper four providers and two   */
/* trigger shapes: reactors receive tokens on EVENTS, providers on DEMAND.     */
/* Tab is the demand, and these three are the door abi.h recorded as a future  */
/* one ("provider access (#94)") arriving with its first consumer.             */
/*                                                                            */
/* WHY NOT A REACTOR. A reactor runs when the buffer changed; completion runs  */
/* when a key was pressed, and it must have finished before the action that    */
/* pressed it returns. There is no event to subscribe to and no batch to wait  */
/* for - which is also why the work is synchronous on the loop thread and why  */
/* 6.9 records that as the deviation from F-31 rather than hiding it.          */
/*                                                                            */
/* WHAT THEY DO NOT DO. They do not decide anything and they do not edit. F-30 */
/* lives in `lesh_pager_commit` so that every client of the pager gets one     */
/* rule (see the pager block below), and the one buffer write is the pager's   */
/* staged insertion. A completion action reads these three, feeds the pager,   */
/* and commits - which is the whole of it.                                     */
/* ------------------------------------------------------------------------- */

/* Runs the completer over the buffer as it stands and answers how many
 * candidates it found.
 *
 * LESH_ERR_NOTFOUND when no completer is wired up, which is not an error a
 * binding should report: a leshper embedded with no completer answers no
 * candidates. Calling it twice in one action recomputes; the previous set is
 * discarded. */
int32_t lesh_complete(lesh_editor* editor, size_t* count_out);

/* The same for an action that can be run again (#475): `*waiting_out` is 1 when
 * a source of this list is still being asked. There are no candidates then and
 * nothing is to be shown; the host runs `action` once the source has answered,
 * or after a short while without it, unless the line or the cursor has changed
 * by then. That run is never told to wait. `lesh_complete` does not wait: its
 * list is made without such a source. */
int32_t lesh_complete_or_wait(lesh_editor* editor, size_t* count_out, const char* action,
                              int32_t* waiting_out);

/* THE COMPLETION SETTINGS (#371): `lesh.complete{}`'s door. A setting is a
 * name and a value, both bytes; a boolean is spelled `true` or `false`.
 *
 *   case        sensitive | insensitive | smart          (smart)
 *   fuzzy       true | false                             (true)
 *   menu        select | cycle | list                    (select)
 *   colors      ls | none                                (ls)
 *   groups      true | false                             (false)
 *   dirs_first  true | false                             (false)
 *   preselect   true | false                             (true)
 *   enter       moved | accept | line                    (moved)
 *   popup.columns        groups by `;`, columns by `,`, `:N` a group's gap
 *                        (kind;label,description)
 *   popup.row            a preset (minimal, short, medium, long) or a row
 *                        template (#414, `row_template.h`); a columns write
 *                        empties it (the columns' own template)
 *   popup.max_width      a fraction in (0, 1] or cells 2..1000  (0.6)
 *   popup.max_height     1..100                          (10)
 *   popup.placement      below | above                   (below)
 *   popup.scrollbar      true | false                    (true)
 *   popup.doc.enabled    true | false                    (false)
 *   popup.doc.max_width  8..500                          (60)
 *   popup.doc.max_height 1..100                          (12)
 *
 * `_check` is pure: LESH_OK for a value the setting takes, LESH_ERR_NOTFOUND
 * for a name that is no setting, LESH_ERR_INVAL for a value it does not take.
 * `_set` answers the same and writes only on LESH_OK; the next Tab reads it.
 * `_get` copies the current value out, the copy-out rules of every reader. */
int32_t lesh_complete_setting_check(const char* name, size_t name_len, const char* value,
                                    size_t value_len);
int32_t lesh_complete_setting_set(lesh_registry* registry, const char* name, size_t name_len,
                                  const char* value, size_t value_len);
int32_t lesh_complete_setting_get(lesh_registry* registry, const char* name, size_t name_len,
                                  char* out, size_t capacity, size_t* length_out);
/* The default value of `name`, as `_get` would copy it out of a fresh registry. */
int32_t lesh_complete_setting_default(const char* name, size_t name_len, char* out,
                                      size_t capacity, size_t* length_out);

/* THE THEME'S KIND GLYPHS (#381): `lesh.theme.kinds{}`'s door. One table for
 * every reader that marks a row's kind - the completion popup, and the other
 * panels, `ls` and the prompt as they take it.
 *
 *   preset       letters | nerd                          (letters)
 *   command, file, directory (dir), executable (exec), symlink (link),
 *   option, variable, branch
 *                a glyph of at most 16 bytes and no control byte, or empty
 *                for the preset's
 *
 * `_check` is pure: LESH_OK, LESH_ERR_NOTFOUND for a name that is neither
 * `preset` nor a kind, LESH_ERR_INVAL for a value it does not take. `_set`
 * answers the same and writes only on LESH_OK. `_get` copies out the preset's
 * name, or for a kind: LESH_THEME_KIND_DRAWN the glyph drawn, LESH_THEME_KIND_ASCII
 * its ASCII fallback, LESH_THEME_KIND_OWN the override (empty when none). A null
 * registry answers the defaults. */
#define LESH_THEME_KIND_DRAWN 0u
#define LESH_THEME_KIND_ASCII 1u
#define LESH_THEME_KIND_OWN 2u
int32_t lesh_theme_kind_check(const char* name, size_t name_len, const char* glyph,
                              size_t glyph_len);
int32_t lesh_theme_kind_set(lesh_registry* registry, const char* name, size_t name_len,
                            const char* glyph, size_t glyph_len);
int32_t lesh_theme_kind_get(lesh_registry* registry, const char* name, size_t name_len,
                            uint32_t which, char* out, size_t capacity, size_t* length_out);

/* zsh's `$WORDCHARS` (#374), PUSHED and never pulled: the host calls this when
 * the variable is written or unset, and once at startup for an inherited
 * value, and the word motions (LESH_MOTION_SHELL_WORD_*, LESH_SPAN_SHELL_WORD)
 * test a bit of the table it builds. `chars` null is "unset": zsh's default,
 * `*?_-.[]~=/&;!#$%^(){}<>`. Set and empty is empty. Letters, digits and every
 * byte at or above 0x80 are word characters whatever it says. */
int32_t lesh_word_chars_set(lesh_registry* registry, const char* chars, size_t length);

/* The word characters the table holds now, besides the letters, digits and
 * bytes at or above 0x80 it always holds (#375): every other byte below 0x80
 * that is set, in byte order. Not the text that was pushed - a set, so
 * `*?_-.` reads back as `*-.?_`, and handing it back to the setter builds the
 * same table. A null registry answers zsh's default. LESH_ERR_TOOSMALL with
 * `*length_out` set when it does not fit (it never needs more than 128 bytes). */
int32_t lesh_word_chars_get(lesh_registry* registry, char* out, size_t capacity,
                            size_t* length_out);

/* The half-open byte range of the buffer the candidates replace - what
 * `lesh_pager_open` wants.
 *
 * It is the COMPONENT under the cursor, not the whole word: for `~/Doc` it
 * starts at the `D` so the `~` stays in the buffer (6.9), and for `$HOM` it
 * starts at the `H`. LESH_ERR_NOTFOUND before `lesh_complete` has run in this
 * call. */
int32_t lesh_completion_range(lesh_editor* editor, size_t* from_out, size_t* to_out);

/* Copies out the `index`-th candidate and its LESH_PAGER_* kind - the two
 * arguments `lesh_pager_add` takes, in the order it takes them.
 *
 * The bytes are the candidate as it goes INTO the buffer, quoted where the
 * shell would not read the name back literally (6.9's "needs-quoting applied to
 * the inserted part only" - the range above is the inserted part, so a `~` or a
 * directory prefix outside it is never re-quoted). They are bare of the kind's
 * trailer, because that is the pager's to append.
 *
 * Copy-out like every other reader: `*length_out` is the full length whether or
 * not it fit, and `out` may be NULL with `capacity` zero to ask the length
 * first. `kind_out` may be NULL. LESH_ERR_NOTFOUND past the last candidate. */
int32_t lesh_completion_candidate(lesh_editor* editor, size_t index, char* out,
                                  size_t capacity, size_t* length_out, uint32_t* kind_out);

/* The MATCH SPANS of the `index`-th candidate (#381, ADR-0023 B14): half-open
 * byte ranges of its text that the typed word matched - one span for a prefix
 * or a substring, one per matched byte for the fuzzy stage. Copied as
 * `start, end` pairs into `pairs_out`, at most `capacity` pairs;
 * `*count_out` is how many there are whether or not they fit.
 *
 * The completer records spans only for the completion popup
 * (`lesh.complete{ menu = "popup" }`). LESH_ERR_NOTFOUND when this answer has
 * none at all, so a caller can stop asking after the first candidate. */
int32_t lesh_completion_spans(lesh_editor* editor, size_t index, uint32_t* pairs_out,
                              size_t capacity, size_t* count_out);

/* Candidate `index`'s DESCRIPTION (#308, #381): what the name does, for the
 * popup's `description` column and its documentation window. LESH_OK with
 * `*length_out` 0 when this candidate has none; LESH_ERR_NOTFOUND when the
 * answer carries no descriptions at all, so a caller copying a list asks once
 * and stops. The copy-out rules of every reader. */
int32_t lesh_completion_description(lesh_editor* editor, size_t index, char* out,
                                    size_t capacity, size_t* length_out);

/* ------------------------------------------------------------------------- */
/* History navigation, from the ACTION side (#253)                            */
/*                                                                            */
/* `previous-history` / `next-history` as ONE verb with a signed step. The     */
/* host holds the walk's snapshot (`want_history`); the editor holds where the */
/* walk is and the draft, the line that was being typed before the first Up.  */
/* ------------------------------------------------------------------------- */

/* Moves the history walk `by` entries - positive is OLDER - and stages what it
 * lands on as the whole buffer, cursor at the end.
 *
 * The first move of a walk keeps the staged buffer as the draft and asks the
 * host for a fresh snapshot; walking newer past the newest entry stages the
 * draft again. A walk lasts until the line is EDITED (any generation other
 * than the one the last move left, an undo included) or accepted, and then the
 * next older move starts a new one - so a recalled line that was edited
 * becomes the next walk's draft.
 *
 * `*moved_out` (may be NULL) is how far the walk actually went, signed: zero
 * past the oldest entry, or newer than the draft, and then nothing is staged.
 * LESH_ERR_NOTFOUND when no host is attached. */
int32_t lesh_history_move(lesh_editor* editor, int64_t by, int64_t* moved_out);

/* zsh's `history-beginning-search-backward` and its kin (#374): the same walk,
 * moved to the next entry in direction `by` (positive is OLDER, and only its
 * sign counts) that begins with `prefix` and is not the text already staged -
 * so a run of duplicates is one step. Staged as `lesh_history_move` stages,
 * cursor at the end; the caller puts it elsewhere.
 *
 * With LESH_HISTORY_SEARCH_CONTINUE, a call that continues a walk the last
 * search left - no edit since - searches for THAT search's prefix and ignores
 * `prefix`: what `up-line-or-beginning-search` needs, whose cursor goes to the
 * end of each hit while the prefix stays what was typed.
 *
 * Newer than the newest match lands on the draft when the draft begins with the
 * prefix. `*moved_out` (may be NULL) is 1 when something was staged, 0 when no
 * entry matched and nothing changed. LESH_ERR_NOTFOUND when no host is
 * attached. */
#define LESH_HISTORY_SEARCH_CONTINUE 0x1u

int32_t lesh_history_search(lesh_editor* editor, const char* prefix, size_t length, int64_t by,
                            uint32_t flags, int64_t* moved_out);

/* `lesh_history_move` with the typed line as a query (#374, lesh's Up). A walk
 * that starts on an EMPTY line is the plain walk, exactly `lesh_history_move`'s.
 * One that starts with text walks the host's MATCHES for that text instead, in
 * the host's order (today: entries that begin with it, newest first, then
 * entries that contain it elsewhere, each text once), and a step newer than
 * the first match puts the typed text back. An edit ends the walk, so the
 * next call queries the new text. Same staging, cursor and `moved_out` as
 * `lesh_history_move`. */
int32_t lesh_history_query_move(lesh_editor* editor, int64_t by, int64_t* moved_out);

/* ------------------------------------------------------------------------- */
/* The screen and the buffer stack (#374)                                     */
/* ------------------------------------------------------------------------- */

/* zsh's `clear-screen`: clears the terminal and repaints the prompt and the
 * line at its top. Requested, never performed, like the loop outcomes: the host
 * clears once the action's writes are committed. Not one of the outcomes, so it
 * does not displace one asked for in the same call. */
int32_t lesh_clear_screen(lesh_editor* editor);

/* zsh's `push-line`: the staged buffer and cursor go onto a stack and the
 * buffer is emptied (a staged write, one undo entry). The host pops the stack
 * into the buffer when the next line starts, after the line typed meanwhile
 * has run or been cancelled. The stack outlives lines, not the editor. */
int32_t lesh_buffer_push(lesh_editor* editor);

/* ------------------------------------------------------------------------- */
/* The picker, from the ACTION side (#251)                                    */
/*                                                                            */
/* Ctrl-R's incremental history search, and the list `zi` will reuse: a query */
/* line the editor owns, drawn on the edit line while the picker is open, over */
/* rows the host owns, drawn as a list under it with a header row. The buffer */
/* is not touched until an accept, so closing without one leaves the line as  */
/* it was. Every verb that changes what the list shows asks the host for the   */
/* rows again inside the call.                                                 */
/* ------------------------------------------------------------------------- */

/* What the rows are. The host interprets it; the editor only carries it.
 * DIRECTORIES is `zi`'s (#251): the host's visited directories, best first. */
#define LESH_PICKER_HISTORY 1u
#define LESH_PICKER_DIRECTORIES 2u

/* The query edits `lesh_picker_edit` performs. Cursor-relative, grapheme-wise. */
#define LESH_PICKER_INSERT 0u             /* `bytes` at the cursor            */
#define LESH_PICKER_DELETE_BACKWARD 1u    /* one cluster before the cursor    */
#define LESH_PICKER_DELETE_FORWARD 2u     /* one cluster after it             */
#define LESH_PICKER_KILL_WORD_BACKWARD 3u /* back to the previous word start  */
#define LESH_PICKER_KILL_TO_START 4u      /* everything before the cursor     */
#define LESH_PICKER_KILL_TO_END 5u        /* everything after it              */
#define LESH_PICKER_CURSOR_LEFT 6u
#define LESH_PICKER_CURSOR_RIGHT 7u
#define LESH_PICKER_CURSOR_START 8u
#define LESH_PICKER_CURSOR_END 9u

/* Opens a picker over `source` with `query` as the initial query (may be
 * empty), cursor at its end, the selection on the best row, and pushes the
 * `picker` keymap. Asks the host for a FRESH snapshot. LESH_ERR_NOTFOUND when
 * no host is attached or the host has no such source; nothing is opened then.
 * Opening over an open picker re-opens it.
 *
 * SINCE ADR-0023 STEP 4 (#381) the pickers are PANELS. This opens the
 * `directories` panel (LESH_PANEL_DIRECTORIES, `zi`'s) over `source`, which is
 * the #251 picture and the `picker` keymap whatever the source; Ctrl-R opens
 * LESH_PANEL_HISTORY through `lesh_panel_open`. The verbs below are thin
 * wrappers over the panel verbs, answering LESH_ERR_NOTFOUND as before when
 * no picker is open. */
int32_t lesh_picker_open(lesh_editor* editor, uint32_t source, const char* query,
                         size_t length);

/* One edit of the query (LESH_PICKER_*). A change of the text re-asks the
 * host and puts the selection back on the best row; a cursor move only moves
 * the cursor. LESH_ERR_NOTFOUND when no picker is open. */
int32_t lesh_picker_edit(lesh_editor* editor, uint32_t op, const char* bytes, size_t length);

/* Moves the selection `by` rows, positive toward WORSE matches, clamped at both
 * ends of the list. LESH_ERR_NOTFOUND when no picker is open. */
int32_t lesh_picker_move(lesh_editor* editor, int64_t by);

/* The next filter of the source, wrapping (Ctrl-R again: global, session,
 * directory for history). The selection goes back to the best row. */
int32_t lesh_picker_cycle_filter(lesh_editor* editor);

/* Stages the selected row as the WHOLE buffer, cursor at its end, and closes
 * the picker. One undo entry: undo brings back the line the picker opened over.
 * The host is told WHICH match was accepted as the picker closes, so a host
 * that opened the picker for its own question (`zi`) has its answer.
 * LESH_ERR_NOTFOUND - and the picker stays open - when nothing is selected
 * (no picker, or no matches). */
int32_t lesh_picker_accept(lesh_editor* editor);

/* Closes the picker, leaving the buffer as it is. LESH_OK when none is open. */
int32_t lesh_picker_close(lesh_editor* editor);

/* What is open: `*open_out` 1 or 0, the source, the filter, how many matches,
 * which is selected. Any out pointer may be NULL. */
int32_t lesh_picker_status(lesh_editor* editor, int32_t* open_out, uint32_t* source_out,
                           uint32_t* filter_out, size_t* total_out, size_t* selected_out);

/* The query, copied out under the protocol `lesh_buffer_get` uses. */
int32_t lesh_picker_query(lesh_editor* editor, char* out, size_t capacity, size_t* length_out);

/* ------------------------------------------------------------------------- */
/* Panels (ADR-0023, #381)                                                    */
/*                                                                            */
/* One primitive for everything that is not the edit line: a window config    */
/* (data) over a component tree (data), placed below or above the line or     */
/* floating at an anchor, driven by a keymap layer of its own. A definition is */
/* config time, on the registry; opening one and the verbs a key runs inside  */
/* it are per keystroke, on the editor, and act on the FOCUSED panel (or the   */
/* last one opened when none is focusable; an open picker panel before any).  */
/* Rows come from the host through `want_panel`, or for the picker panels     */
/* through `want_picker`. The picker verbs above wrap these; the pager and    */
/* overlay verbs are unchanged.                                                */
/* ------------------------------------------------------------------------- */

#define LESH_PANEL_BELOW 0u
#define LESH_PANEL_ABOVE 1u
#define LESH_PANEL_FLOAT 2u

/* What a float's `row`/`col` are offsets from. */
#define LESH_PANEL_RELATIVE_CURSOR 0u
#define LESH_PANEL_RELATIVE_WORD_START 1u
#define LESH_PANEL_RELATIVE_LINE 2u
#define LESH_PANEL_RELATIVE_PROMPT 3u

/* Which corner of a float sits on the anchor point. */
#define LESH_PANEL_ANCHOR_NW 0u
#define LESH_PANEL_ANCHOR_NE 1u
#define LESH_PANEL_ANCHOR_SW 2u
#define LESH_PANEL_ANCHOR_SE 3u

/* The border: THEME keeps the theme's chrome; the rest override it. */
#define LESH_PANEL_BORDER_THEME 0u
#define LESH_PANEL_BORDER_NONE 1u
#define LESH_PANEL_BORDER_SINGLE 2u
#define LESH_PANEL_BORDER_ROUNDED 3u
#define LESH_PANEL_BORDER_DOUBLE 4u
#define LESH_PANEL_BORDER_HEAVY 5u

/* `flags` bits. */
#define LESH_PANEL_SHRINK (1u << 0)    /* as tall as the content, up to the constraint */
#define LESH_PANEL_FOCUSABLE (1u << 1) /* takes the keymap layer */
#define LESH_PANEL_MODAL (1u << 2)     /* the layer is opaque */
#define LESH_PANEL_TRANSIENT (1u << 3) /* erased before an accepted line runs */

/* Cells, or a fraction of the screen in thousandths; both zero is unset. */
typedef struct lesh_panel_extent {
	uint16_t cells;
	uint16_t permille;
} lesh_panel_extent;

/* `size` FIRST, so the struct grows at the end and an old caller keeps working:
 * fields past `size` bytes read as zero. */
typedef struct lesh_panel_config {
	uint32_t size;
	uint32_t placement;
	uint32_t relative;
	uint32_t anchor;
	int32_t row;
	int32_t col;
	lesh_panel_extent height, min_height, max_height;
	lesh_panel_extent width, min_width, max_width;
	uint32_t flags;
	int32_t zindex;
	uint32_t border;
	uint32_t source;          /* what the rows are; 0 is a static panel */
	const char* keys;         /* the keymap pushed while focused; NULL for none */
	size_t keys_length;
} lesh_panel_config;

/* Defines (or redefines, keeping its id) the panel `name`. Config time. Key
 * hints for its header are derived here from its keymap's bindings, so a
 * rebinding is seen by defining again. LESH_ERR_INVAL for an empty name, a
 * NULL config or a value outside its constants. LESH_ERR_REFUSED for a
 * built-in's name (`history`, `directories`): those are configured through
 * their option sets, never redefined. */
int32_t lesh_panel_define(lesh_registry* registry, const char* name, size_t name_length,
                          const lesh_panel_config* config, uint32_t* id_out);

/* THE BUILT-IN PICKER PANELS (ADR-0023 step 4, #381), defined when the editor
 * is made and before anything else, so their ids are fixed. `history` is
 * Ctrl-R's (`history_search`, the `history` keymap); `directories` is `zi`'s
 * (the `picker` keymap). Their rows come through the picker's lane - the host's
 * `want_picker`, one text per row - and every panel verb below acts on an open
 * one; `lesh_panel_status` names it by these ids. */
#define LESH_PANEL_HISTORY 1u
#define LESH_PANEL_DIRECTORIES 2u

/* Opens panel `panel` with `query` as its initial query (may be empty). A
 * focusable panel takes focus and pushes its keymap. A panel with a source asks
 * the host for a FRESH window. LESH_ERR_REFUSED when four panels are open,
 * LESH_ERR_INVAL for an unknown id, LESH_ERR_NOTFOUND when the host has no
 * such source (nothing is opened then). Opening an open panel re-opens it. */
int32_t lesh_panel_open(lesh_editor* editor, uint32_t panel, const char* query, size_t length);

/* Closes the focused panel; focus goes back to the last focusable one still
 * open, or to the line. LESH_OK when none is open. */
int32_t lesh_panel_close(lesh_editor* editor);

#define LESH_PANEL_BY_ROW 0u
#define LESH_PANEL_BY_PAGE 1u

/* Moves the selection `by` rows (or pages), clamped at both ends; a selection
 * leaving the window asks the host for the window it is in. */
int32_t lesh_panel_move(lesh_editor* editor, int64_t by, uint32_t axis);

/* One edit of the panel's query, with `lesh_picker_edit`'s LESH_PICKER_* ops.
 * A change of the text re-asks the host and puts the selection on row 0. */
int32_t lesh_panel_edit(lesh_editor* editor, uint32_t op, const char* bytes, size_t length);

#define LESH_PANEL_VIEW_NEXT 0xFFFFFFFFu

/* Shows view `index` (atuin's tabs), or the next one, wrapping. */
int32_t lesh_panel_view(lesh_editor* editor, uint32_t index);

/* The source's next filter, wrapping; the selection goes back to row 0. */
int32_t lesh_panel_cycle_filter(lesh_editor* editor);

#define LESH_PANEL_ACCEPT_EDIT 0u /* the selection replaces the line */
#define LESH_PANEL_ACCEPT_RUN 1u  /* ... and the line is accepted */

/* Stages the selected row's value as the WHOLE line (one undo entry), closes the
 * panel and tells the host which row was taken. LESH_ERR_NOTFOUND - and the
 * panel stays - when nothing is selected. */
int32_t lesh_panel_accept(lesh_editor* editor, uint32_t how);

/* Quick pick: row `n` (1-9) counted from the input, then an EDIT accept. */
int32_t lesh_panel_pick(lesh_editor* editor, uint32_t n);

/* What is focused: open, which definition, view, filter, how many rows, which
 * is selected. Any out pointer may be NULL. */
int32_t lesh_panel_status(lesh_editor* editor, int32_t* open_out, uint32_t* panel_out,
                          uint32_t* view_out, uint32_t* filter_out, size_t* total_out,
                          size_t* selected_out);

/* Cell `column` of the selected row, copied out under `lesh_buffer_get`'s
 * protocol. LESH_ERR_NOTFOUND when nothing is selected. */
int32_t lesh_panel_selected(lesh_editor* editor, uint32_t column, char* out, size_t capacity,
                            size_t* length_out);

/* --- Option sets (ADR-0023 section 6, step 5) ----------------------------- */
/*                                                                            */
/* An action opens a panel with an option set of its own: `history_search`   */
/* (Ctrl-R) and `history_up` open `history` with different ones. A set is     */
/* three layers: the built-in set for the action (B9), the user's defaults    */
/* for the panel (action ""), and the user's set for the action, each option  */
/* taken from the last layer that names it. The options, as names and values: */
/*                                                                            */
/*   height      rows of list, 1-1000                                         */
/*   max_height  the band's ceiling: cells (2-1000) or a fraction `0.5`       */
/*   placement   below | above                                                */
/*   input       line | panel        where the query is typed (B7)            */
/*   filter      global | session | directory                                 */
/*   query       empty | line | prefix   what the query starts as             */
/*   columns     duration,age,exit,cwd,command (any order, each once)         */
/*   row         a preset or a row template (#414): one option with columns  */
/*   reverse, numbers, hints, tabs   true | false                             */
/* ------------------------------------------------------------------------- */

/* The id of the panel named `name`. LESH_ERR_NOTFOUND for none. */
int32_t lesh_panel_id(lesh_registry* registry, const char* name, size_t name_length,
                      uint32_t* id_out);

/* Opens `panel` with `action`'s option set, its query from the line as the set
 * says (`query`). Otherwise `lesh_panel_open`. */
int32_t lesh_panel_open_as(lesh_editor* editor, uint32_t panel, const char* action,
                           size_t action_length);

/* Whether `name = value` is an option it takes: LESH_OK, LESH_ERR_NOTFOUND for
 * no such option, LESH_ERR_INVAL for a value it does not take. With a registry,
 * an `action` the panel has no option set for is LESH_ERR_NOTFOUND too
 * (`*which_out` 1 then, else 0); without one only the name and value are
 * checked. Writes nothing. */
int32_t lesh_panel_option_check(lesh_registry* registry, uint32_t panel, const char* action,
                                size_t action_length, const char* name, size_t name_length,
                                const char* value, size_t value_length, uint32_t* which_out);

/* Sets option `name` in `action`'s layer of `panel` (action "" is the user's
 * defaults for every action) and re-resolves the panel's sets. An open panel
 * keeps the set it opened with. Errors as `lesh_panel_option_check`'s. */
int32_t lesh_panel_option_set(lesh_registry* registry, uint32_t panel, const char* action,
                              size_t action_length, const char* name, size_t name_length,
                              const char* value, size_t value_length);

/* Option `name` of the set `action` opens with (action "": the default set),
 * copied out under `lesh_buffer_get`'s protocol. */
int32_t lesh_panel_option_get(lesh_registry* registry, uint32_t panel, const char* action,
                              size_t action_length, const char* name, size_t name_length,
                              char* out, size_t capacity, size_t* length_out);

/* A panel's own pen for theme role `role` (`panel.scale.1`, `panel.marker`,
 * ...; Neovim's `winhighlight`), from a style spec in the theme grammar; an
 * empty spec is the theme's again. LESH_ERR_NOTFOUND for no such role,
 * LESH_ERR_INVAL for a spec that does not parse. `check` writes nothing and
 * takes no registry. */
int32_t lesh_panel_style_check(const char* role, size_t role_length, const char* spec,
                               size_t spec_length);
int32_t lesh_panel_style_set(lesh_registry* registry, uint32_t panel, const char* role,
                             size_t role_length, const char* spec, size_t spec_length);

/* ADR-0024 section 6's reload token: `save` remembers the user's layers of
 * `panel` and its own pens, `restore` puts them back and ends the token,
 * `discard` ends it. */
int32_t lesh_panel_save(lesh_registry* registry, uint32_t panel, uint64_t* token_out);
int32_t lesh_panel_restore(lesh_registry* registry, uint64_t token);
int32_t lesh_panel_discard(lesh_registry* registry, uint64_t token);

/* ------------------------------------------------------------------------- */
/* Modes and the keymap stack (#117 decision 5, #119)                         */
/*                                                                            */
/* THE DECISION #118 LEFT OPEN, and it is decided here. The actions that enter */
/* and leave insert, command, visual and operator-pending modes could have     */
/* been native C++ over `state` - `set_mode`, `push` and `pop` are already     */
/* there, one call each. They are not, and the reason is ADR-0008's first      */
/* sentence: there is no native side door. An `i` implemented in C++ over the  */
/* state would be a capability the built-in vi mode has and the Lua binding    */
/* cannot have, and NG-4 says the second binding needs NO ABI change - which   */
/* it would need, on the day someone writes a plugin that enters a mode. Mode  */
/* entry is the single most-bound behaviour in a modal editor; a surface that  */
/* cannot express it is not the surface a binding writes against.              */
/*                                                                            */
/* So the ABI grows, additively, by the six functions below - exactly the      */
/* growth the ADR sanctions ("new capability functions"). src/leshper/vi.cpp   */
/* includes abi.h and nothing else from leshper, the same as                   */
/* builtin_actions.cpp, and so is held to this surface by the compiler.        */
/*                                                                            */
/* WRITTEN THROUGH, NOT STAGED, and that is deliberate. Staging exists so an   */
/* action's buffer writes commit as one undo entry; a mode is not in the undo  */
/* history and never was (zle's `i` is not undoable either), and dispatch has  */
/* to READ the stack back the instant the action returns to decide whether an  */
/* operator is now pending. A staged mode would be a mode dispatch could not   */
/* see.                                                                        */
/* ------------------------------------------------------------------------- */

/* The name of the keymap at the BASE of the stack - the mode. Copy-out, like
 * every other reader. */
int32_t lesh_mode_get(lesh_editor* editor, char* out, size_t capacity, size_t* length_out);

/* A full mode switch: the base is replaced and every sub-mode pushed above it
 * goes with it (state.h gives the argument). LESH_ERR_INVAL for a null or empty
 * name; a name no keymap has is accepted, because `bind` may create it later
 * and a mode naming a table that does not exist yet dispatches to nothing
 * rather than crashing. */
int32_t lesh_mode_set(lesh_editor* editor, const char* name);

/* A sub-mode arrives: visual, operator-pending, the pager, history search. */
int32_t lesh_keymap_push(lesh_editor* editor, const char* name);

/* Pops the topmost sub-mode. LESH_ERR_REFUSED at the base: a mode is not
 * something one can pop out of, only something one swaps. */
int32_t lesh_keymap_pop(lesh_editor* editor);

/* zle's `viopp` slot (#117 decision 6): the action name the verb parked here,
 * empty when none. Dispatch consumes it after the next motion or text object,
 * runs it on the selection region, and clears it - so an action setting this
 * is asking dispatch for the NEXT key's span, not performing anything.
 *
 * Not vi's alone by construction: helix mode never sets it, because its verbs
 * read the always-present selection, and nothing here knows the difference. */
int32_t lesh_pending_operator_get(lesh_editor* editor, char* out, size_t capacity,
                                  size_t* length_out);

/* Sets it; NULL or "" clears it, which is how an operator aborts itself. */
int32_t lesh_pending_operator_set(lesh_editor* editor, const char* action);

/* ------------------------------------------------------------------------- */
/* The numeric argument, pending (#99: counts that multiply)                  */
/*                                                                            */
/* `lesh_invocation::numeric_argument` is what an action RECEIVES. This is how */
/* an action leaves one for the NEXT dispatch, which is the half a digit key   */
/* needs and the half that did not exist. vi's `3dd` and emacs's `M-3 C-f` are */
/* the same mechanism; the name is neither one's.                              */
/*                                                                            */
/* Dispatch reads the pending argument into the invocation and clears it        */
/* BEFORE calling, so an action that sets one is always setting the next key's  */
/* and never re-reading its own.                                               */
/* ------------------------------------------------------------------------- */

int32_t lesh_numeric_argument_set(lesh_editor* editor, int64_t value);
int32_t lesh_numeric_argument_clear(lesh_editor* editor);

/* ------------------------------------------------------------------------- */
/* The kill store (#99 answer 3, spec §6.5)                                   */
/*                                                                            */
/* One keyed store, the unnamed key as default: F-1's kill ring and vi's       */
/* unnamed register are the same object under two paradigms' names. Named      */
/* registers and a clipboard-backed key are both OUT of v1 and both arrive as  */
/* new KEYS rather than as new functions, which is the whole reason the door   */
/* takes a key at all.                                                         */
/*                                                                            */
/* `key` may be NULL, which is the unnamed key - so an action that has never   */
/* heard of registers passes NULL and reaches the one entry v1 has.            */
/* ------------------------------------------------------------------------- */

/* How the text was taken, because `p` has to put it back the same way. A mask,
 * reserved for additive growth: blockwise is a bit, not a third enumerator. */
#define LESH_KILL_CHARWISE 0x0u
#define LESH_KILL_LINEWISE 0x1u

int32_t lesh_kill_set(lesh_editor* editor, const char* key,
                      const char* bytes, size_t length, uint32_t flags);

/* LESH_ERR_NOTFOUND when nothing has ever been put under `key` - which is what
 * `p` with an empty register reads, and is not an error. `flags_out` may be
 * NULL. Copy-out otherwise: `*length_out` is the full length whether or not it
 * fit, and `out` may be NULL with capacity zero to ask the length first. */
int32_t lesh_kill_get(lesh_editor* editor, const char* key,
                      char* out, size_t capacity, size_t* length_out, uint32_t* flags_out);

/* ------------------------------------------------------------------------- */
/* Matching a delimiter pair (#99 answer 2: ONE helper, in neither paradigm's  */
/* idiom)                                                                     */
/*                                                                            */
/* The innermost pair of `open`/`close` that ENCLOSES `at`, as the offsets of  */
/* the opener and one past the closer. Nesting counts when the two differ;     */
/* when they are equal - a quote - the run is paired in order along the line,  */
/* because `'` has no nesting and pretending it does finds the wrong pair.     */
/*                                                                            */
/* `at` sitting ON a delimiter counts as inside its own pair, which is what    */
/* makes `di(` work with the cursor on either parenthesis.                     */
/*                                                                            */
/* LESH_ERR_NOTFOUND when `at` is not enclosed. Both codepoints must be ASCII  */
/* delimiters; anything else is LESH_ERR_INVAL, because a multi-byte pair is a */
/* question nobody has asked and guessing at it would fix the answer.          */
/*                                                                            */
/* Written for vi's `i(`/`a(` and consumed unchanged by helix's `mi(` later -  */
/* which is why it is a geometry question on the editor rather than a piece of */
/* either mode.                                                                */
/* ------------------------------------------------------------------------- */
int32_t lesh_match_pair(lesh_editor* editor, size_t at, uint32_t open, uint32_t close,
                        size_t* start_out, size_t* end_out);

/* ------------------------------------------------------------------------- */
/* The run at a position (#119)                                              */
/*                                                                            */
/* The other half of what a text object needs, and the half a MOTION cannot   */
/* answer: `iw` is not "move somewhere", it is "what is the extent of the     */
/* thing under the cursor". Asked of the editor for the same reason cluster   */
/* stepping is - a binding that worked it out itself would be a second        */
/* word-boundary rule, and the second one is always the one that is wrong.    */
/*                                                                            */
/* The two spans are the two word families the motions already distinguish.   */
/* A run of BLANKS is a run like any other, which is what makes `iw` on a     */
/* space select the whitespace, exactly as vim does, with no special case.    */
/*                                                                            */
/* `[start, end)`, on cluster boundaries, both equal to the buffer's length    */
/* when `at` is past the end. Additive: a new span is a new enumerator.        */
/* ------------------------------------------------------------------------- */
typedef enum lesh_span {
	/* Class-aware: identifier bytes, punctuation, or blanks (vi's `iw`). */
	LESH_SPAN_WORD = 0,
	/* Blank-separated (vi's `iW`). */
	LESH_SPAN_BLANK_WORD = 1,
	/* zsh's word under `at` (#374, the motions' classes): the run of word
	 * clusters `at` is in. EMPTY, `[at, at)`, when `at` is on a separator - the
	 * one span here that answers "is this a word" as well as "how far". */
	LESH_SPAN_SHELL_WORD = 2
} lesh_span;

int32_t lesh_span_at(lesh_editor* editor, size_t at, lesh_span which,
                     size_t* start_out, size_t* end_out);

/* ------------------------------------------------------------------------- */
/* The last change, for `.` (#99 answer 4)                                    */
/*                                                                            */
/* Dispatch records every buffer change as the KEY SEQUENCE that made it, plus */
/* the mode it was made in and whether it left that mode. See state.h's        */
/* `change_replay` for why the record is keys rather than (action, count) -    */
/* the short version is that `dw` is three dispatches and has no single action */
/* name, and that F-7's `lesh_push_input` already replays keys.                */
/*                                                                            */
/* An action reads the two below and pushes the keys back. Nothing about that  */
/* is vi's: helix's `.` is the same two calls.                                 */
/* ------------------------------------------------------------------------- */

/* The typed text of the last change's key sequence. LESH_ERR_NOTFOUND when
 * nothing has changed the buffer yet. */
int32_t lesh_last_change_keys(lesh_editor* editor, char* out, size_t capacity,
                              size_t* length_out);

/* Whether replaying that sequence HERE would mean what it meant THERE: it was
 * made in the mode the editor is in now, it did not leave that mode, and every
 * key in it is text a push-back can re-type. `*out` is 0 or 1; a 0 is the
 * answer, not an error - pressing `.` after `ciwfoo` is the documented no-op. */
int32_t lesh_last_change_replayable(lesh_editor* editor, int32_t* out);

/* ------------------------------------------------------------------------- */
/* The pager (#138, F-28 to F-30, spec 6.9)                                   */
/*                                                                            */
/* ONE PAGER, THREE CLIENTS: tab completion, history search (F-32) and the     */
/* autosuggestion candidate view are one surface with one keymap, and the      */
/* doors below are how any of them fills it. Nothing here names a client, and  */
/* nothing here generates a candidate - a completer (native or bound) decides  */
/* WHAT to offer and calls these to offer it.                                  */
/*                                                                            */
/* THE PROTOCOL IS THREE CALLS: open a span, add candidates, commit.           */
/*                                                                            */
/*     lesh_pager_open(editor, from, to);                                      */
/*     for each candidate: lesh_pager_add(editor, bytes, length, kind);        */
/*     lesh_pager_commit(editor, &outcome);                                    */
/*                                                                            */
/* COMMIT IS WHERE F-30 LIVES, and that is the decision worth naming. The      */
/* client does not choose between inserting a common prefix and opening a      */
/* list: it hands over what it found and the editor answers, so that every     */
/* client - the completer, the search UI, a plugin - gets the same rule and    */
/* nobody re-implements "is this unambiguous" three times. An unambiguous      */
/* extension INSERTS and the pager never opens; an ambiguous set opens and     */
/* pushes the pager's keymap.                                                  */
/*                                                                            */
/* WRITTEN THROUGH, NOT STAGED, like the mode and the keymap stack and for the */
/* same two reasons: the pager is not in the undo history, and dispatch has to */
/* see the pushed keymap the instant the action returns. The ONE thing that is */
/* staged is the only thing that touches the buffer - the insertion            */
/* `lesh_pager_commit` and `lesh_pager_accept` perform, which stages a write    */
/* exactly as `lesh_buffer_replace` does, so A-12 holds: a candidate becomes   */
/* buffer text through an accepting action, as one undo entry, and by no other */
/* route.                                                                      */
/* ------------------------------------------------------------------------- */

/* What a candidate IS, in `ls -F`'s vocabulary - the marker drawn after it and
 * what follows it into the buffer. The only description v1 has (#137).
 *
 * PLAIN and WORD are both marker-less and differ in the trailer: a history line
 * is PLAIN and nothing follows it, a command name or a plain file is WORD and a
 * space does, because an argument comes next. Appended to, never reordered. */
#define LESH_PAGER_PLAIN 0u
#define LESH_PAGER_WORD 1u
#define LESH_PAGER_DIRECTORY 2u   /* `/`, and a `/` follows it */
#define LESH_PAGER_EXECUTABLE 3u  /* `*` */
#define LESH_PAGER_SYMLINK 4u     /* `@` */
/* An ORDINARY FILE (#229): marker-less and space-trailed exactly like WORD -
 * appended, per the rule above, so every existing constant keeps its number.
 * The kind exists because WORD conflated TYPE with TRAILER: a completed
 * argument closes with a space whether it is a file or a variable, but only
 * the file is something `LS_COLORS` has an opinion about, and the renderer
 * needs the two told apart to colour one and never the other. */
#define LESH_PAGER_FILE 5u

/* THE GROUP A CANDIDATE IS LISTED UNDER (#371), in bits 8-15 of the same
 * `kind` word `lesh_pager_add` takes and `lesh_completion_candidate` gives:
 * `LESH_PAGER_FILE | (LESH_PAGER_GROUP_FILES << LESH_PAGER_GROUP_SHIFT)`.
 * Zero is no group, so every kind written before #371 means what it meant. A
 * pager whose candidates carry groups draws a header row above each run of
 * one group; a client that wants headers adds its candidates sorted by group.
 * The completer sets them only while `lesh.complete{ groups = true }`. */
#define LESH_PAGER_GROUP_SHIFT 8u
#define LESH_PAGER_GROUP_NONE 0u
#define LESH_PAGER_GROUP_COMMANDS 1u     /* external commands on `$PATH` */
#define LESH_PAGER_GROUP_BUILTINS 2u
#define LESH_PAGER_GROUP_FUNCTIONS 3u
#define LESH_PAGER_GROUP_ALIASES 4u
#define LESH_PAGER_GROUP_VARIABLES 5u
#define LESH_PAGER_GROUP_DIRECTORIES 6u
#define LESH_PAGER_GROUP_FILES 7u
/* From here to 255: a group of the completer's own, whose title it gave with the
 * answer (#407). A list another client fills has no title for one. */
#define LESH_PAGER_GROUP_OWN 128u

/* WHERE A NAME CAME FROM (#381), in bits 16-23 of the same `kind` word. The
 * completer sets it whatever the settings; the completion popup reads it for
 * its kind letter (`c` for a command, `v` for a variable) and its detail
 * (`builtin`, `function`, `alias`). Zero is unknown, so every kind written
 * before #381 means what it meant. */
#define LESH_PAGER_ORIGIN_SHIFT 16u
#define LESH_PAGER_ORIGIN_NONE 0u
#define LESH_PAGER_ORIGIN_COMMAND 1u   /* an external command on `$PATH` */
#define LESH_PAGER_ORIGIN_BUILTIN 2u
#define LESH_PAGER_ORIGIN_FUNCTION 3u
#define LESH_PAGER_ORIGIN_ALIAS 4u
#define LESH_PAGER_ORIGIN_VARIABLE 5u
#define LESH_PAGER_ORIGIN_OPTION 6u    /* an option of the command (#308) */
#define LESH_PAGER_ORIGIN_BRANCH 7u    /* a git branch or remote (#308) */
#define LESH_PAGER_ORIGIN_DANGER 8u    /* marked as one to take care with (#407) */

/* What `lesh_pager_commit` did. */
#define LESH_PAGER_NOTHING 0u   /* no candidates; nothing changed */
#define LESH_PAGER_INSERTED 1u  /* F-30: the span grew, the pager stayed closed */
#define LESH_PAGER_OPENED 2u    /* the list is showing and its keymap is pushed */

/* Which axis `lesh_pager_move` walks. A row is the grid's width at the current
 * terminal size, which is why this is a question for the editor and not
 * arithmetic a binding could do. */
#define LESH_PAGER_BY_CANDIDATE 0u
#define LESH_PAGER_BY_ROW 1u

/* Begins a candidate set that will replace `[from, to)`. Discards whatever the
 * pager held, closing it if it was open.
 *
 * The span is the client's statement of what it is completing: the token under
 * the cursor, the whole buffer for a history search, `[cursor, cursor)` for a
 * suggestion. Offsets clamp and snap to cluster boundaries like every other
 * offset the ABI takes. */
int32_t lesh_pager_open(lesh_editor* editor, size_t from, size_t to);

/* Offers one candidate. `bytes` is the BARE text - `bin`, not `bin/` - and
 * `kind` says the rest, so that what is filtered, what is shown and what is
 * inserted are one string. LESH_ERR_INVAL for a kind this ABI does not define
 * or for a null pointer with a non-zero length. */
int32_t lesh_pager_add(lesh_editor* editor, const char* bytes, size_t length,
                       uint32_t kind);

/* F-30's decision point. `*outcome_out` receives one of the LESH_PAGER_NOTHING
 * / _INSERTED / _OPENED constants; it may be NULL if the caller does not care.
 *
 * Committing an empty set closes the pager and answers NOTHING, which is what a
 * completer with no candidates should do and is not an error. */
int32_t lesh_pager_commit(lesh_editor* editor, uint32_t* outcome_out);

/* Stages the selected candidate over the span the pager was opened on, unless it
 * stands there already (`lesh_pager_written`), and closes it (A-12).
 * LESH_ERR_NOTFOUND when nothing is selected, which is the answer for a closed
 * pager rather than an error. */
int32_t lesh_pager_accept(lesh_editor* editor);

/* Closes it: the keymap it pushed is popped and the candidates are dropped.
 * LESH_OK on a pager that was not open - closing a closed pager is what Escape
 * pressed twice means. */
int32_t lesh_pager_close(lesh_editor* editor);

/* Whether it is showing, how many candidates it holds, and which one is
 * selected. Any out pointer may be NULL. */
int32_t lesh_pager_status(lesh_editor* editor, int32_t* open_out, size_t* count_out,
                          size_t* selected_out);

/* The span an accepted candidate would replace. LESH_ERR_NOTFOUND when the
 * pager is not open. */
int32_t lesh_pager_range(lesh_editor* editor, size_t* from_out, size_t* to_out);

/* The selected candidate's text, copied out, and its kind. Copy-out like every
 * other reader: `*length_out` is the full length whether or not it fit, and
 * `out` may be NULL with `capacity` zero. `kind_out` may be NULL.
 * LESH_ERR_NOTFOUND when nothing is selected. */
int32_t lesh_pager_selected(lesh_editor* editor, char* out, size_t capacity,
                            size_t* length_out, uint32_t* kind_out);

/* Moves the selection by `by`, wrapping at both ends so that Tab is a cycle.
 * `axis` is LESH_PAGER_BY_CANDIDATE or LESH_PAGER_BY_ROW. LESH_ERR_NOTFOUND
 * when the pager is not showing. */
int32_t lesh_pager_move(lesh_editor* editor, int64_t by, uint32_t axis);

/* Shows the offered candidate set as a LIST, taking none of F-30's decision:
 * a non-empty set opens the pager (selection at the first entry, keymap
 * pushed), an empty one closes it. Same fill protocol as `lesh_pager_commit` -
 * open, add, then this - and `commit` remains what a Tab-shaped client calls.
 *
 * WHY IT EXISTS (#230): a re-run under a TYPED character must add exactly the
 * character the user typed. `commit` would take F-30's insert branch the
 * moment the grown token became unambiguous, so typing `p` over a menu could
 * write `alpha.txt ` into the buffer - text nobody typed. This verb is the
 * refresh half of "typing narrows the menu because the token grew". */
int32_t lesh_pager_show(lesh_editor* editor);

/* The description of the candidate just added (#308, #381), drawn by the
 * popup's `description` column. Stored in the pager's own arena; at most 1023
 * bytes are kept, cut before a character. LESH_ERR_NOTFOUND with no candidate added. */
int32_t lesh_pager_describe(lesh_editor* editor, const char* bytes, size_t length);

/* The pager's candidates are the last completion's (#410): its paths take
 * that answer's directory for the popup's OSC 8 links. Called after
 * `lesh_pager_open`; LESH_OK with nothing taken when the answer has none. */
int32_t lesh_pager_link_completion(lesh_editor* editor);

/* THE MENU THIS COMPLETION OPENS AS (#381), whatever `lesh.complete{ menu }`
 * says: a LESH_PAGER_MENU_* value, set before `lesh_complete` so the completer
 * records what that menu draws. Kept across the re-lists typing makes, and
 * dropped when the pager closes - a caller that opened nothing closes it. The
 * `complete_popup` action is this, then `complete_word`'s three moves. */
int32_t lesh_pager_force_menu(lesh_editor* editor, uint32_t menu);

/* A MATCH SPAN on the candidate added last (#381): bytes `[start, end)` of its
 * text, drawn in the popup's `panel.match` pen. Spans are added in order and
 * touching ones merge. LESH_ERR_NOTFOUND before any candidate is added,
 * LESH_ERR_INVAL for an empty or reversed range. */
int32_t lesh_pager_span(lesh_editor* editor, size_t start, size_t end);

/* Whether the user MOVED the highlight since the pager opened or was last
 * re-listed (#381, ADR-0023 B6). `*moved_out` is 1 or 0.
 * LESH_ERR_NOTFOUND when the pager is not showing. */
int32_t lesh_pager_moved(lesh_editor* editor, int32_t* moved_out);

/* The popup's Enter rule (#381): 0 `moved`, 1 `accept`, 2 `line`, as the
 * `enter` completion setting held when the pager opened. LESH_ERR_NOTFOUND
 * when the pager is not showing. */
int32_t lesh_pager_enter(lesh_editor* editor, uint32_t* enter_out);

/* Which menu the showing pager is (#381): one of the LESH_PAGER_MENU_*
 * constants, numbered as `lesh.complete{ menu }`'s values. A pager a client
 * other than completion filled is always SELECT. LESH_ERR_NOTFOUND when the
 * pager is not showing. */
#define LESH_PAGER_MENU_SELECT 0u
#define LESH_PAGER_MENU_CYCLE 1u
#define LESH_PAGER_MENU_LIST 2u
#define LESH_PAGER_MENU_POPUP 3u
int32_t lesh_pager_menu(lesh_editor* editor, uint32_t* menu_out);

/* THE POPUP THAT OPENS BY ITSELF (#453, `lesh.complete{ auto = true }`). It is
 * the popup above filled by the same calls; these four are what differs while
 * nobody has asked for it.
 *
 * `begin` says this call fills it: LESH_OK, and the `lesh_complete`,
 * `lesh_pager_open` and `lesh_pager_show` after it are the automatic popup's -
 * no row selected, the `pager_auto` keymap instead of `pager` and only once the
 * host has drawn it, nothing shown when the only candidate is the word as typed. LESH_ERR_REFUSED when it
 * may not open here: the setting is off, a picker, a focused panel, another
 * menu or another sub-mode is up, or the mode is `vi_command`.
 *
 * `state` is LESH_OK while such a popup is on the screen and no key has moved
 * into it,
 * with `*stale_out` 1 when the word changed since it was filled. The first
 * `lesh_pager_move` enters it, and `leave` goes back to waiting. `dismiss`
 * closes it and keeps it closed until another word begins. Each is
 * LESH_ERR_NOTFOUND when there is no such popup. */
/* The most match spans one candidate carries into the pager. */
#define LESH_COMPLETION_MOST_SPANS 32u
int32_t lesh_pager_auto_begin(lesh_editor* editor);
/* `ask` is `begin` for a completion key (#457): Tab has put in what the names
 * have in common, and the calls after this one open the popup on the rest:
 * entered, on its first row, or with `preselect` off in the state above. It lives until it closes whatever `auto` says, and what a
 * completion key may ask is asked. LESH_ERR_REFUSED when a completion key does
 * not open the popup here: `auto` is off and `menu` is another one. */
int32_t lesh_pager_auto_ask(lesh_editor* editor);
int32_t lesh_pager_auto_state(lesh_editor* editor, int32_t* stale_out);
int32_t lesh_pager_auto_leave(lesh_editor* editor);
int32_t lesh_pager_auto_dismiss(lesh_editor* editor);

/* THE ROW IN THE LINE. In a completion's list every row the user is on is
 * written into the line, with its trailer, over the last one: by the commit that
 * opens the list on a row and by `lesh_pager_move`. The whole of it is one undo
 * step. `lesh_pager_accept` then only closes the list, and `lesh_pager_close`
 * keeps the line too.
 *
 * `written` is LESH_OK while a row stands in the line, with `*trailer_out` (NULL
 * allowed) the byte its kind added behind the name: ' ', '/' or 0.
 * LESH_ERR_NOTFOUND otherwise.
 *
 * `cancel` closes the list and gives the line back as it was typed. A popup
 * stays closed for that word. LESH_OK with no list open too.
 *
 * `preselect` with 0 has the lists this action opens open on no row, whatever
 * the setting says: nobody asked for a name yet. They are of the folder this
 * action has put into the line, and `slash` is LESH_OK for a '/' typed right
 * behind it: the slash is there already, and the list stays. LESH_ERR_NOTFOUND
 * for any other '/'. */
int32_t lesh_pager_written(lesh_editor* editor, uint32_t* trailer_out);
int32_t lesh_pager_cancel(lesh_editor* editor);
int32_t lesh_pager_slash(lesh_editor* editor);

/* A name completed in front of a blank gets no space of its own, and the cursor
 * goes behind that blank. This puts a blank behind the cursor there, so that what
 * comes next is a word of its own, and LESH_ERR_NOTFOUND anywhere else.
 * `lesh_buffer_replace` does it for text put in at the cursor; an action that
 * writes nothing there calls it first, as Backspace does. */
int32_t lesh_name_blank(lesh_editor* editor);
int32_t lesh_pager_preselect(lesh_editor* editor, int32_t on);

/* RETIRED (#230, with F-29): the filter these two verbs fed no longer exists -
 * a printable typed over an open pager edits the BUFFER through the ordinary
 * `self_insert` floor and the completer re-runs over the grown token. The
 * declarations stay because this boundary's growth rule is ADDITIVE ONLY
 * (see the head of this file): removing an exported symbol would break any
 * binding compiled against it, which is the same contract that keeps a
 * constant's number. Both are no-ops answering LESH_ERR_NOTFOUND - the
 * "nothing here changed" status each already had for an empty filter - so an
 * old binding's backspace fallback (pop failed -> close) still closes, and an
 * old filter push types nothing rather than half-working. */
int32_t lesh_pager_filter_push(lesh_editor* editor, const char* bytes, size_t length);
int32_t lesh_pager_filter_pop(lesh_editor* editor);

/* ------------------------------------------------------------------------- */
/* Key codes, keymap ids and action ids (#259, ADR-0013 "Keys are integers")  */
/*                                                                            */
/* A KEY IS ONE INTEGER: a codepoint, a named key or a key class in the low    */
/* 21 bits, and four modifiers above it. Each modifier owns TWO bits, its flag */
/* and a guard above the flag: OR-ing a modifier twice is harmless, and ADDING */
/* it twice carries into the guard, which every verb below refuses as          */
/* LESH_ERR_INVAL rather than reading as another modifier. 29 bits in all, so  */
/* a Lua number holds one exactly and `bit.bor` composes them.                 */
/*                                                                            */
/* An uppercase ASCII letter is SHIFT plus the lowercase letter: there is one  */
/* code per key. Ctrl plus a letter is the letter with LESH_KEY_CTRL, never    */
/* the C0 control - the verbs fold it into what the decoder produces.          */
/*                                                                            */
/* KEYMAPS AND ACTIONS HAVE IDS TOO: small integers minted by name, stable for */
/* the registry's life, never 0. A binding names both by id, so a crossing     */
/* carries integers only and no name is parsed or looked up at a keypress.     */
/* ------------------------------------------------------------------------- */

#define LESH_KEY_VALUE_MASK 0x1FFFFFu
#define LESH_KEY_NAMED_BASE 0x110000u /* + the decoder's named-key index */
#define LESH_KEY_CLASS_BASE 0x1F0000u /* + a class below */
#define LESH_KEY_ANY_DIGIT (LESH_KEY_CLASS_BASE + 1u)
#define LESH_KEY_ANY_LETTER (LESH_KEY_CLASS_BASE + 2u)
#define LESH_KEY_SHIFT (1u << 21)
#define LESH_KEY_ALT (1u << 23)
#define LESH_KEY_CTRL (1u << 25)
#define LESH_KEY_SUPER (1u << 27)
#define LESH_KEY_GUARDS ((1u << 22) | (1u << 24) | (1u << 26) | (1u << 28))

/* The code for one key NAME: a base key (`g`, `enter`, `f5`, `pageup`), a
 * modifier (`ctrl`, `alt`, `shift`, `super`), a class (`any_digit`,
 * `any_letter`), or any single UTF-8 character (`/`, `G` - which is shift plus
 * `g`). LESH_ERR_NOTFOUND for anything else. Pure: no handle. */
int32_t lesh_key_lookup(const char* name, size_t name_len, uint32_t* out);

/* The `index`th name `lesh_key_lookup` knows beyond single characters,
 * 0-based; LESH_ERR_NOTFOUND past the last. For a binding's did-you-mean and
 * for generating its constants. */
int32_t lesh_key_name(size_t index, char* out, size_t capacity, size_t* length_out);


/* An action's id. LESH_ERR_NOTFOUND when no action of that name is
 * registered. */
int32_t lesh_action_id(lesh_registry* registry, const char* name, size_t name_len,
                       uint32_t* out);

/* The `index`th registered action name in name order, `.name` originals
 * included; LESH_ERR_NOTFOUND past the last. */
int32_t lesh_action_name(lesh_registry* registry, size_t index, char* out, size_t capacity,
                         size_t* length_out);

/* A keymap's id. LESH_ERR_NOTFOUND when there is none of that name. */
int32_t lesh_keymap_id(lesh_registry* registry, const char* name, size_t name_len,
                       uint32_t* out);

/* The `index`th keymap name in name order; LESH_ERR_NOTFOUND past the last. */
int32_t lesh_keymap_name(lesh_registry* registry, size_t index, char* out, size_t capacity,
                         size_t* length_out);

/* Creates (or replaces) keymap `name`, empty or as a copy of `copy_of` (an id;
 * 0 for none), and answers its id. LESH_ERR_INVAL for an empty name,
 * LESH_ERR_NOTFOUND for a `copy_of` that is not a keymap. */
int32_t lesh_keymap_create(lesh_registry* registry, const char* name, size_t name_len,
                           uint32_t copy_of, uint32_t* out);

/* `lesh_keymap_bind` with an ORIGIN (#277): the binder's own tag for where the
 * batch came from, stored on every entry it binds and handed back by
 * `lesh_keymap_entry`. Opaque to the editor; 0 is "none", and a binding made
 * with 0 (every `bind`, every default) leaves a replaced entry's tag as it was.
 * LESH_ORIGIN_BY_HAND says that a user bound it, and no file is known.
 * Otherwise exactly `lesh_keymap_bind`, which is this with 0. */
#define LESH_ORIGIN_BY_HAND 0xFFFFFFFF00000001ull
int32_t lesh_keymap_bind_from(lesh_registry* registry, const uint32_t* keymaps,
                              const uint32_t* keys, const size_t* key_counts,
                              const uint32_t* actions, size_t count, uint64_t origin,
                              int32_t* status);

/* The `index`th binding of keymap `keymap` (an id), in table order (#277): its
 * keys in `bind`'s notation (`<C-x><C-e>`) and its action's name, copied out
 * under `lesh_buffer_get`'s convention - both lengths are always set, and
 * LESH_ERR_TOOSMALL when either did not fit - and its origin tag. NOTFOUND past
 * the last binding or for an unknown keymap. A walk, for config-time listing. */
int32_t lesh_keymap_entry(lesh_registry* registry, uint32_t keymap, size_t index,
                          char* keys_out, size_t keys_capacity, size_t* keys_length_out,
                          char* action_out, size_t action_capacity, size_t* action_length_out,
                          uint64_t* origin_out);

/* What `n` key codes are bound to in keymap `keymap` (#277): the action's name,
 * copied out as above. NOTFOUND when nothing is bound to exactly that sequence
 * or the keymap is unknown; LESH_ERR_INVAL for codes `lesh_keymap_bind` would
 * refuse. */
int32_t lesh_keymap_lookup(lesh_registry* registry, uint32_t keymap, const uint32_t* keys,
                           size_t n, char* action_out, size_t action_capacity,
                           size_t* action_length_out);

/* `lesh_keymap_lookup` with the binding's origin tag as well (#277's reload),
 * which `lesh_keymap_bind_from` takes back. */
int32_t lesh_keymap_lookup_from(lesh_registry* registry, uint32_t keymap, const uint32_t* keys,
                                size_t n, char* action_out, size_t action_capacity,
                                size_t* action_length_out, uint64_t* origin_out);

/* Deletes keymap `keymap` (an id) and every binding in it (#277's reload: the
 * undo of a `lesh_keymap_create`). Its id stays interned and answers NOTFOUND
 * until a keymap of that name exists again. LESH_ERR_NOTFOUND for no such
 * keymap. */
int32_t lesh_keymap_delete(lesh_registry* registry, uint32_t keymap);

/* Binds a batch: entry `i` binds the next `key_counts[i]` codes of `keys` in
 * keymap `keymaps[i]` to action `actions[i]`, or unbinds them when the action
 * is 0. The same table `bind` edits, so a key bound here costs at a keypress
 * exactly what a default binding costs.
 *
 * Per entry: LESH_OK; LESH_ERR_NOTFOUND for an unknown keymap or action id;
 * LESH_ERR_INVAL for a bad key - a guard bit set, a value that is no key, a
 * class anywhere but last or with ctrl or shift, `super` (which the decoder
 * cannot report yet), or no keys at all. Answers how many entries did not
 * apply, or LESH_ERR_INVAL for a malformed call. Reserves room for the whole
 * batch in one step: at most one allocation per stored binding. */
int32_t lesh_keymap_bind(lesh_registry* registry, const uint32_t* keymaps, const uint32_t* keys,
                         const size_t* key_counts, const uint32_t* actions, size_t count,
                         int32_t* status);

/* LESH_OK when `spec` is a style the theme's grammar accepts (`cyan.bold`,
 * `#89dceb`, `#fff+#333`, the empty spec), LESH_ERR_INVAL when not. Pure. */
int32_t lesh_style_check(const char* spec, size_t spec_len);

/* A COLOUR AS ONE INTEGER (#260): zero is the terminal's default,
 * LESH_COLOR_INDEXED | n the 256-colour palette's entry n (the first sixteen
 * are the named colours), LESH_COLOR_RGB | 0xRRGGBB a truecolour. */
#define LESH_COLOR_DEFAULT 0u
#define LESH_COLOR_INDEXED 0x100u
#define LESH_COLOR_RGB 0x1000000u

/* The attribute bits a style carries. */
#define LESH_ATTR_BOLD 0x01u
#define LESH_ATTR_DIM 0x02u
#define LESH_ATTR_ITALIC 0x04u
#define LESH_ATTR_UNDERLINE 0x08u
#define LESH_ATTR_UNDERCURL 0x10u
#define LESH_ATTR_STRIKETHROUGH 0x20u
#define LESH_ATTR_REVERSE 0x40u

/* `spec` parsed by `lesh_style_check`'s grammar into the three integers a
 * typed style is (#260): `*fg_out` and `*bg_out` as LESH_COLOR_* values,
 * `*attrs_out` as LESH_ATTR_* bits. LESH_ERR_INVAL when it does not parse,
 * with nothing written. Pure. */
int32_t lesh_style_parse(const char* spec, size_t spec_len, uint32_t* fg_out, uint32_t* bg_out,
                         uint32_t* attrs_out);

/* ------------------------------------------------------------------------- */
/* The prompt: `ui/prompt/abi.h` (#170)                                       */
/*                                                                            */
/* The `lesh_prompt_*` verbs were declared here through #157 and are declared  */
/* in `src/ui/prompt/abi.h` now - same names, same signatures, same            */
/* constants, and the same frozen-struct and additive-growth rules, restated   */
/* at that header's head. They moved because the engine did: a prompt renders  */
/* SHELL FACTS - cwd, exit status, jobs, time, the git branch - which is host  */
/* knowledge, so the engine is the host's state and the editor takes prompt    */
/* BYTES only (`loop_options::prompt` / `.continuation`, plus a pen). That     */
/* header includes this one, for the status codes and the handle and copy-out  */
/* conventions its verbs follow; the registry still carries the slot those     */
/* verbs resolve through, and this side declares it as a `void*` it never      */
/* dereferences and whose type it does not name. Include both headers to       */
/* configure a prompt; this one alone drives the editor.                       */
/* ------------------------------------------------------------------------- */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* LESH_LESHPER_ABI_H */
