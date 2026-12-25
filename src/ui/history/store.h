#pragma once

// THE HISTORY ITSELF (#193, ADR-0010 §In memory, §Recording, §Read path): the
// object the running shell holds, sitting on top of Tier 1 (`blob.h`, #191) and
// Tier 2 (`log.h`, #192) and implementing the read seam the searcher and the
// autosuggester already speak.
//
// WHAT IT IS, IN ONE SENTENCE. `add` before a command runs, `resolve_pending`
// after it finishes, `for_each_newest_first` from anywhere - and the third of
// those runs on a keystroke, inside a reactor's slice, while the first two run
// at the boundary of a command.
//
// THAT IS THE WHOLE DESIGN PROBLEM, and ADR-0011 answers it with SNAPSHOT
// VIEWS. A mutation never edits anything a reader can see. A walk takes the
// current `view` ONCE, at the top, and from then on reads exactly the history
// that view describes, however many commands are recorded, vacuums run or
// files re-mapped before it finishes; the worst that can happen to a walk is
// that it reports a history one command out of date, which is what a snapshot
// IS. Under fibers that guarantee is doing MORE work than it looks: a walk
// yields at every entry (#202), so a boundary's `resolve_pending` really can
// land between two of its steps.
//
// HOW A VIEW IS KEPT WITHOUT SHARED OWNERSHIP (#350 stage 5). Until stage 5 a
// view was a `shared_ptr` graph - one `shared_ptr` per session item, a
// `make_shared` per publish, `std::atomic_load` per walk. ADR-0011 put lesh on
// one thread, so none of that needs to be atomic or shared, and the view is now
// a handful of numbers and three pointers, copied by value:
//
//   - THIS SESSION'S ITEMS are rows in one append-only array, their bytes in
//     `stable_bytes` that never move. A row is never edited once a view can see
//     it. Instead each row carries the GENERATION it became visible at, the one
//     it stopped being visible at (an adjacent-duplicate merge, an ephemeral
//     item's next add) and the one a vacuum archived it at; a view is a
//     generation, and a walk reads every row as that generation saw it.
//     Resolving and `fc`'s rewrite edit only a PENDING row, which no
//     generation has seen yet.
//   - THE OTHER SESSIONS' LOG FRAMES and THE MAPPING each live in a tier that
//     is replaced, never edited, when the log is re-read or Tier 1 re-mapped.
//     A view holds a PIN on each tier it reads - a plain count - and the store
//     RETIRES a replaced tier rather than freeing it; the last pin frees it. A
//     log tier grows by appends past what any older view counted.
//   - Pins are taken once per walk or held cursor and once per published view,
//     never per entry, and nothing on this path is atomic.
//
// THE LIFETIME CONTRACT, which the tests in `ui_history_tests.cpp`
// (`UiHistorySnapshot*`) hold it to: a walk or a cursor, once open, keeps
// yielding exactly its snapshot through an append, a merge, an ephemeral
// item's removal, a vacuum, a sibling's frames, a reload of Tier 1 and a
// re-`open` in another directory, and every `string_view` it has handed out
// stays valid until the cursor is destroyed. A store outlives its walks and
// cursors - the session's does, and a debug build asserts it.
//
// THE WALK ALLOCATES NOTHING once it is warm, because it is the autosuggest
// path and `UiAutosuggest`'s zero-heap tests are the gate on it. The per-walk
// dedup set is a generation-stamped open-address table this store keeps, so the
// second walk reuses the first walk's buckets and clears them by bumping an
// integer. `scratch_growths` below is the instrument that says so out loud.
//
// STALENESS IS HERE NOW (#195, ADR-0010 §Locking and staleness), and it is
// three facts and one flag. The APPEND takes an exclusive lock and checks, in
// the same breath, whether the `history.data` it has mapped is still the one on
// disk. The DIRECTORY WATCH answers the same question for a session that never
// appends - fish #3565, a tab left open all day that keeps serving a mapping of
// a file three vacuums ago. A REMOTE data directory turns both the lock and the
// `mmap` off and reads Tier 1 into a heap buffer instead (fish PR #5097). All
// three converge on `_reload_needed`, which the next `publish()` consumes by
// re-mapping. NOTHING IS CHECKED PER READ: the walk is what runs on a keystroke,
// and a `stat` on that path is the syscall this whole design removed.
//
// THE VACUUM IS HERE NOW TOO (#194, ADR-0010 §Vacuum): the LRU dedup, the
// 256 Ki cap and the temp-and-`rename` live in `vacuum.h`, and this class owns
// the countdown, the post-rename bookkeeping and `may_rewrite_tier1()`, the
// policy hook the rewrite asks before it writes. `save()` still only flushes -
// an exiting shell does not rewrite the file.
//
// WHAT IS NOT HERE, AND WHOSE IT IS. `remove`, `clear`, `clear_session`, the
// deletion set and a `history` builtin are phase 2 (ADR-0010 §Phase 2).
//
// ADR-0007: the mapping and the log descriptor are the two things that are not
// self-freeing, and the destructor closes both. Everything else is a leshtl
// container or a tier the destructor retires.

#include "ui/history/blob.h"
#include "ui/history/locking.h"
#include "ui/history/log.h"
#include "ui/history/vacuum.h"
#include "ui/history_search.h"
#include "substrate/file_watch.h"

#include "leshtl/function_ref.h"
#include "leshtl/stable_bytes.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include "leshtl/heap.h"
#include <optional>
#include <span>
#include <string_view>

namespace lesh::ui::history {

// ---------------------------------------------------------------------------
// What an item is
// ---------------------------------------------------------------------------

// Whether an item is written, remembered, or forgotten (ADR-0010 §In memory).
enum class persist_mode : std::uint8_t {
	// The ordinary one: this item reaches the log at `resolve_pending`.
	disk,
	// Remembered for this session and never written. `SAVEHIST=0` selects it
	// (#262); a future `HISTCONTROL`-shaped option may too.
	memory,
	// LEADING SPACE (fish's rule, unconditionally): retrievable until the next
	// add, never written. The privacy rule is a rule and not a preference in
	// v1; the option to switch it off is phase 2, and the whole of what that
	// option will do is choose this value or `disk` at `add`.
	ephemeral,
};

// How `add` ended.
enum class add_status : std::uint8_t {
	// A new item is at the back of `new_items`.
	added,
	// It was the same command line as the item already at the back, so that
	// item took the newer timestamp instead (fish `history_item_t::merge`) and
	// the write cursor rewound to it so the newer timestamp reaches the log.
	merged,
	// Empty or whitespace-only. Never added, never written, and not an error -
	// no shell records a blank line (fish #6032).
	rejected,
};

// What `open` found. Every field is a degradation this class RUNS THROUGH
// rather than an error it refuses on: a shell whose history file is unreadable
// is a shell with no history, never a shell that will not start.
struct open_report {
	// `history.data` mapped and verified. False on a first run, which is the
	// ordinary state of a shell that has never vacuumed.
	bool tier1_mapped = false;
	// `history.data` exists and MUST NEVER BE WRITTEN: an unknown
	// `file_identifier`, a future lesh's file or somebody else's entirely. The
	// session runs on Tier 2 plus memory and warns once; the vacuum asks
	// `may_rewrite_tier1()` and refuses.
	bool tier1_untouchable = false;
	// `history.data` is OURS and the Verifier rejected it. Not untouchable:
	// #194 decided that such a file is rebuilt, after being renamed aside to
	// `history.data.corrupt-<unix seconds>` so nothing is destroyed
	// (`vacuum.h` carries the argument). Until the next vacuum the session runs
	// on Tier 2 plus memory, exactly as it does for an untouchable one.
	bool tier1_corrupt = false;
	// The append log is open for writing. False costs this session's commands
	// their place on disk and nothing else.
	bool log_writable = false;
	// Frames the log yielded at open, and the bytes it could not account for -
	// `log_scan`'s counters, forwarded so a caller (and a test) can say
	// something precise about a damaged log.
	std::size_t log_frames = 0;
	std::size_t log_discarded_bytes = 0;
	// The data directory could not be created or reached. The session runs on
	// memory alone: reads work, `save()` writes nothing.
	bool directory_unusable = false;
	// The data directory is on a network filesystem (#195). Tier 1 is READ
	// rather than mapped and nothing in this process locks; everything a caller
	// can see is otherwise identical.
	bool directory_remote = false;
	// The directory watch is armed, so a vacuum in another terminal reaches this
	// session with no write on its side. False costs fish #3565's freshness and
	// nothing else - an appending session still notices at its next append.
	bool watching = false;
	// The append log itself is in that watch too (#248), so a sibling's
	// command reaches this session's walk as soon as it is written. False -
	// a remote directory, or a kernel out of watches - costs that liveness and
	// nothing else: a sibling's frames still arrive with the next vacuum.
	bool log_watched = false;
};

// ---------------------------------------------------------------------------
// The merge walk's yield
// ---------------------------------------------------------------------------

// One entry as the merge walk hands it over: a `record`, whose bytes are
// borrowed under `blob.h`'s rule, plus the one thing the walk knows and the
// record does not.
//
// THE TIER IS NOT DECORATION. "On equal `when`, own `session_id` wins"
// (ADR-0010 §Read path) is decided by the ORDER the three tiers are walked in,
// and a test that cannot see which tier an entry came from cannot tell that
// rule from a coincidence. #194's vacuum wants the same distinction for a
// different reason: this session's unwritten items have to be merged in, and
// the log's have to be dropped once they are in the blob.
struct merged_entry {
	record what;

	enum class origin : std::uint8_t {
		// This session's `new_items`.
		session,
		// A frame the append log gave up at open.
		log,
		// A record in the mapped `history.data`.
		blob,
	};

	origin from = origin::session;
};

// ---------------------------------------------------------------------------
// The history
// ---------------------------------------------------------------------------

class store final : public history_source {
public:
	// A history with no files behind it: reads and records in memory, writes
	// nothing, warns about nothing. This is what `vared` and every unit test
	// that must not touch the developer's own history get, and it is also the
	// state a shell runs in when `open` could not reach a data directory - one
	// object, one code path, no null checks at the call sites.
	store();
	~store() override;

	store(const store&) = delete;
	store& operator=(const store&) = delete;

	// Where the files live (ADR-0010 §Placement): `$XDG_DATA_HOME/lesh`, or
	// `~/.local/share/lesh`. `nullopt` when neither is usable, which is the
	// signal to build no store at all (#101's rule for `~/.lesh_history`, kept).
	//
	// A RELATIVE `$XDG_DATA_HOME` IS IGNORED, per the XDG basedir spec, rather
	// than resolved against the cwd: a history file that moves with `cd` is not
	// a history file.
	[[nodiscard]] static std::optional<tl::string> default_data_directory();
	// `$LESH_HISTDIR` when it is absolute (#262), else the default above. A
	// relative value is ignored for `$XDG_DATA_HOME`'s reason. `$HISTFILE` is
	// never read: it names one file in zsh's format, and lesh keeps a directory
	// of its own files, so a HISTFILE copied from a zshrc must not point lesh
	// at a zsh history.
	[[nodiscard]] static std::optional<tl::string> data_directory(std::string_view lesh_histdir);

	// Creates `directory` (0700, parents 0755), maps `history.data`, reads
	// `history.new.log` into memory and opens it for append.
	//
	// NEVER FAILS in the sense that matters: every way this can go wrong is a
	// field of `open_report` and a session that runs with less. The one warning
	// it can print goes to stderr, and #98 forbids that over a live edit line:
	// the session opens it as idle work after the first prompt (#356) and
	// repaints the frame below a warning when `warnings()` moved.
	//
	// A SECOND `open` RE-TARGETS (#262's `$LESH_HISTDIR`): this session's items
	// stay, the new directory's files replace the old ones', and a walk or cursor
	// opened before it keeps reading the old files' tiers until it is done.
	open_report open(std::string_view directory);

	// --- Recording (ADR-0010 §Recording), LOOP THREAD ONLY -------------------

	// Records `cmd`, run from `cwd`, as the newest item.
	//
	// `pending` is how `session::execute` says "this is about to run": the item
	// is in `new_items` but invisible to every read and unwritten until
	// `resolve_pending` supplies its exit status. False records a finished item
	// directly, which is what a test wants and what an importer would want.
	//
	// The three rules, all of them fish's and all of them here rather than at
	// the call site, because a second call site would otherwise get one wrong:
	// empty and whitespace-only are `rejected`; a leading space is `ephemeral`;
	// the same command line twice in a row merges into one item with the later
	// timestamp.
	add_status add(std::string_view cmd, std::string_view cwd, bool pending = true);

	// Finishes the pending item: its exit status, its visibility, and - for a
	// `disk` item - its frame in the log. THE APPEND HAPPENS HERE and nowhere
	// else on the ordinary path, which is what makes an exit code something the
	// file can hold at all.
	//
	// Nothing pending is not an error: a cancelled line, or a second call, does
	// nothing.
	//
	// `duration_ms` is how long it ran (ADR-0023 B8), measured by the caller
	// around the run it already times; -1 is unknown, the default, which is
	// what a record from before the field reads as.
	void resolve_pending(std::int32_t exit_code, std::int64_t duration_ms = -1);

	// `fc -s` and `fc -e` (#274): the pending item's text becomes the command
	// line `fc` ran in its place, before `resolve_pending` writes it - so the
	// history holds what ran, as in bash and zsh, and never the `fc`. Its mode
	// stays the one `add` chose for the `fc` line. False, and nothing changed,
	// when nothing is pending or `cmd` is blank.
	bool replace_pending(std::string_view cmd);

	// zsh's `print -s` (#347): a line nobody typed. While a typed line runs it
	// waits and goes in after that one is finished, so Up finds it first.
	void append(std::string_view cmd, std::string_view cwd);

	// The line running now, or empty.
	[[nodiscard]] std::string_view pending() const noexcept {
		return _new_items.empty() || !_rows[_new_items.back()].pending
		           ? std::string_view{}
		           : std::string_view{_rows[_new_items.back()].cmd};
	}

	// Flushes every unwritten resolved item to the log. Called on interactive
	// exit.
	//
	// `false` MEANS THE SESSION IS NOT WHOLLY ON DISK, not that this call
	// failed: an item dropped three commands ago (no log, or a failed write) is
	// just as absent from the file as one dropped now, and the question a
	// caller asks on the way out is the first one. `unwritable_items()` counts
	// them.
	//
	// NO VACUUM. `save()` never rewrites `history.data` - see the seam below.
	bool save();

	// FOR A DIRECTORY ON A SERVER (#477): `gate` says whether the files may be used
	// now. While it does not, a resolved item waits here and nothing is opened;
	// `write_waiting` is for the moment it does. The vacuum is one step then, for no
	// file of it may be left open between two answers. No gate, and nothing waits.
	using gate_fn = bool (*)(void*);
	void set_gate(gate_fn gate, void* userdata) noexcept {
		_gate = gate;
		_gate_userdata = userdata;
	}
	void write_waiting();
	// Whether an item is not written that `save` would write.
	[[nodiscard]] bool waiting() const noexcept {
		return _first_unwritten < _new_items.size() && !_rows[_new_items[_first_unwritten]].pending;
	}

	// --- Staleness (#195, ADR-0010 §Locking and staleness) -------------------

	// The descriptor the ui loop's `watch` topic polls, or -1 when this history
	// is watching nothing (memory-only, or a directory that would not give one
	// out). BORROWED: the loop never closes it, and this object outlives the
	// attachment.
	[[nodiscard]] int watch_fd() const noexcept { return _watch.fd(); }

	// WHAT THE LOOP RUNS WHEN THAT DESCRIPTOR IS READABLE. Consumes the
	// notification, re-`stat`s `history.data`, and - if it is not the file this
	// history has mapped - reloads and publishes, so the very next walk sees the
	// other terminal's commands.
	//
	// THE LOOP'S, like every other mutation (ADR-0009) - AND IT RUNS DURING A
	// COMMAND NOW (#208, corrected here by #211 §2.4). This used to say the loop
	// polls nothing while it is inside `shell_side::execute`, and since execution
	// became a fiber that is false: the watch topic stays in the poll set for the
	// whole of a command, so a `drain_watch` - and the `publish` and Tier 1 remap
	// behind it - can land BETWEEN `add(pending)` and `resolve_pending`.
	//
	// THE INVARIANT THAT HOLDS INSTEAD, and it is two sentences. NOT INSIDE EITHER
	// CALL: `add` and `resolve_pending` run on the execution fiber, and the host
	// only turns while that fiber is parked in a wait at the bottom of the
	// interpreter - which is inside neither. AND NOTHING IN THE WINDOW BETWEEN THEM
	// CAN SEE THE PENDING ITEM: `publish` excludes pending items from every view it
	// builds, so however many views this drain rebuilds, the command being recorded
	// is not in any of them; `resolve_pending` finishes the pending row in place -
	// no view has it - and publishes the one view that has it.
	//
	// A SPURIOUS WAKE IS THE COMMON CASE and costs one `stat`: the watch is on
	// the DIRECTORY (it has to be - a `rename` over a file never fires on that
	// file), so a sibling shell creating its vacuum temp file wakes every
	// terminal on the machine, and only the `rename` that follows changes the id.
	//
	// AND ON THE LOG (#248): a sibling's append wakes this drain, which reads
	// ONLY THE BYTES PAST `_log_read_offset` - never the whole log - and
	// publishes a view with the new frames in the log tier. A log that shrank
	// or changed inode (a vacuum truncated or replaced it), or a `history.data`
	// that changed (a vacuum always renames one before it truncates), re-reads
	// the log from zero instead. A drain that finds nothing new is two `stat`s
	// and allocates nothing (`AllocationTest` holds it to that).
	void drain_watch();

	// Whether something has told this history that its Tier 1 mapping is out of
	// date. Cleared by the reload the next `publish()` performs.
	[[nodiscard]] bool reload_needed() const noexcept { return _reload_needed; }

	// Re-maps, re-verifies and re-caches now, if anything is pending; a no-op
	// otherwise. `drain_watch` calls it, and so may a caller that wants the
	// freshest possible view at a chosen moment. LOOP THREAD.
	void incorporate_external_changes();

	// Times Tier 1 has been re-mapped after the initial `open`. A test
	// instrument, and the one that tells "the reload happened" from "the records
	// were there all along".
	[[nodiscard]] std::size_t reloads() const noexcept { return _reloads; }

	// Bytes of `history.new.log` this history has read, ever, and the times it
	// re-read the log from the start (#248). Test instruments: the first is how
	// "only the tail is read" is asserted, the second how "a vacuum re-opens"
	// is.
	[[nodiscard]] std::size_t log_bytes_read() const noexcept { return _log_bytes_read; }
	[[nodiscard]] std::size_t log_rereads() const noexcept { return _log_rereads; }

	// Whether Tier 1 is a heap buffer rather than a mapping, because the data
	// directory is remote (#195, fish PR #5097). Nothing above this line
	// branches on it; it is here so a test and a log line can say which path ran.
	[[nodiscard]] bool tier1_copied() const noexcept { return _remote; }

	// --- The vacuum (#194, ADR-0010 §Vacuum), LOOP THREAD ONLY ---------------

	// Rewrites `history.data` NOW, whatever the countdown says, and does the
	// bookkeeping a successful rewrite earns: the log is truncated, the write
	// cursor rewinds, the items that are now in the blob leave `new_items`, and
	// the new file is mapped and published in one step.
	//
	// PUBLIC BECAUSE THE TESTS DRIVE IT, and because the countdown is the only
	// thing between this and the ordinary path - twenty-five `resolve_pending`
	// calls do exactly this, and a suite that had to make twenty-five of them
	// per assertion would be a suite nobody reads.
	//
	// `imported` (#251) is merged with this vacuum: commands from another
	// shell's history, which the merge treats like any other session's -
	// deduplicated on `cmd`, the newest run kept, ranked by recency among the
	// OTHERS, because they enter the blob and never this session's archive -
	// and placed by their own timestamps, so the cap evicts the genuinely
	// oldest (`vacuum_request::imported`). Oldest first.
	vacuum_result vacuum_now(std::span<const record> imported = {});

	// THE PERIODIC VACUUM, OUT OF THE PROMPT'S WAY. A store on its own runs it
	// where the countdown ends, in `resolve_pending`: `vared`, an import, a test.
	// The session has idle work: there the countdown only notes that one is owed,
	// and `step_vacuum` does a step of it, false when there is none to do.
	//
	// The rows it merged are those of its first step, so a command ends it
	// (`settle_vacuum`, which `add` and `open` call): before the rename it is
	// dropped and still owed, after it the new file is taken and the log is left for
	// the next one. A store that goes with one owed or under way loses nothing, for
	// the frames are in the log. The countdown goes with it, and the next shell
	// draws its own.
	void set_vacuum_in_steps(bool in_steps) noexcept { _vacuum_in_steps = in_steps; }
	bool step_vacuum();
	void settle_vacuum();
	[[nodiscard]] bool vacuum_owed() const noexcept { return _vacuum_owed || _vacuum != nullptr; }

	// Vacuums begun this session, whatever they answered.
	[[nodiscard]] std::size_t vacuums() const noexcept { return _vacuums; }

	// Turns the periodic vacuum off, leaving `vacuum_now` available (fish's
	// `history_t::disable_automatic_saving`).
	//
	// THE COUNTDOWN STARTS AT A RANDOM VALUE, which is a correctness property
	// - a shell used for twenty commands and closed must still eventually
	// vacuum - and a menace to anyone asserting about the files: one command
	// in twenty-five triggers a rewrite, so a test that says "the log now
	// holds this frame" is right twenty-four times and then is not. Every
	// suite that is about the recording path rather than the rewrite turns
	// this off; #194's own suite drives `vacuum_now` directly.
	void set_automatic_vacuum(bool enabled) noexcept { _automatic_vacuum = enabled; }

	// TEST-ONLY CRASH INJECTION. Called after each of ADR-0010 §Vacuum's steps
	// (and after this class's own post-rename bookkeeping, `published`), so a
	// test can `_exit` a forked child between any two of them and then assert
	// on what a fresh `history` over the same directory can still see. Null in
	// every shipping call; the hook is passed into each `vacuum_request`.
	//
	// BORROWED (#350 stage 5): the caller keeps the callable alive until it sets
	// the hook back to `nullptr` or the store is destroyed.
	void set_vacuum_hook(tl::function_ref<void(vacuum_step)> hook) noexcept {
		_vacuum_hook = hook;
	}

	// The `vacuum_request::cap` this history's rewrites carry. #196 added it so
	// a test can reach the edge: honestly filling `k_history_save_max` is a
	// 256 Ki-record, ~25 MB rewrite - a benchmark, not a unit test - and the
	// eviction path is the one part of the merge that only runs there. Defaults
	// to the ADR's constant.
	void set_vacuum_cap(std::size_t cap) noexcept { _vacuum_cap = cap; }

	// `SAVEHIST` (#262), which is zsh's "lines saved in the history file": the
	// vacuum's cap, and at ZERO NOTHING REACHES THE DISK - every later command
	// is recorded `memory` (remembered this session, never appended), so the
	// log stops growing as well as the blob. `reset_save_limit` is SAVEHIST
	// unset: lesh's default, `k_history_save_max`, rather than zsh's 0.
	void set_save_limit(std::size_t cap) noexcept {
		_vacuum_cap = cap;
		_memory_only = cap == 0;
	}
	void reset_save_limit() noexcept { set_save_limit(k_history_save_max); }
	[[nodiscard]] bool memory_only() const noexcept { return _memory_only; }

	// --- The read seam (#125's `history_source`) -----------------------------

	// The merge walk, deduplicated on `cmd` bytes, in the owner's order (#248):
	// THIS SESSION FIRST - its resolved items since the last vacuum, then the
	// ones a vacuum archived - newest first; THEN EVERY OTHER SESSION by
	// recency - the log (live, a sibling's append included), then the mapping.
	// A command line shows ONCE, at its highest-ranked occurrence: one this
	// session ever ran sits in the own tiers however recently a sibling ran it
	// too. Safe from anywhere, at any time, including from a fiber suspended
	// across a recording.
	void for_each_newest_first(tl::function_ref<bool(std::string_view)> fn) const override;
	// The walk without the dedup: a line is compared and not hashed (#334).
	[[nodiscard]] bool for_each_with_prefix(std::string_view prefix,
	                                        tl::function_ref<bool(std::string_view)> fn,
	                                        tl::function_ref<bool()> cancelled) const override;

	// The same walk with the whole entry, for the callers that need more than
	// the text: #194's vacuum, and the tests that have to see WHICH tier won a
	// tie. The override above is this walk with everything but `cmd` dropped.
	void for_each_merged_newest_first(tl::function_ref<bool(const merged_entry&)> fn) const;

	// The same walk, HELD (#253): the view is taken now and kept by the cursor,
	// which yields one entry per `next` in exactly the order above - the two
	// share one stepping function, so the order cannot drift between Up and the
	// autosuggester. Copies nothing: entries point into the held view's items
	// and mapping, and stay valid until the cursor is destroyed. The dedup set is
	// the cursor's own, not the store's, because a cursor lives across reactor
	// slices that run walks of their own.
	[[nodiscard]] tl::unique<history_cursor> open_cursor() const override;
	// The file's records and its size, which is more than their texts.
	[[nodiscard]] extent about_how_much() const override;

	// A kept index's questions (#378). `layout` moves when a view's tiers
	// change (a sibling's frames, a reload, a vacuum, a re-`open`) and when an
	// ephemeral item leaves; recording a command - an adjacent duplicate's
	// merge included, which only moves a text to the top - does not. `own` is
	// a row index: rows below it that a view can see are in the current view.
	[[nodiscard]] revision revision_now() const override;
	std::uint64_t own_since(std::uint64_t from,
	                        tl::function_ref<void(const history_cursor::item&)> fn) const override;

	// The runs `mark` does not cover (#461): this session's rows, repeats of one
	// command among them; the log's frames since; and, when the log was read anew
	// - a vacuum has moved what it held into the mapping - whatever of the others'
	// is newer than the newest one covered. The first time, a record of the
	// mapping is all the runs it counts, this session's vacuumed ones included,
	// and those rows are left out; after that a newer record is one run more.
	[[nodiscard]] tl::unique<history_cursor> open_uses(uses_mark& mark) const override;

	// --- What the session and #194 ask -------------------------------------

	// Low 64 bits of this session's uuidv7 (ADR-0010 §Tier 1). It exists for the
	// dedup tie-break and for nothing else; nobody looks a session up by it.
	[[nodiscard]] std::uint64_t session_id() const noexcept { return _session_id; }

	// THE VACUUM SEAM, and the decision #194 made behind it.
	//
	// False ONLY for an unknown `file_identifier`: those bytes are not ours,
	// ADR-0010 says such a file is never destroyed, and `rename`-ing a rebuilt
	// blob over it would destroy it.
	//
	// TRUE FOR A `corrupt` ONE - ours, and rejected by the Verifier - which is
	// the question #193 left open and #194 closed. Refusing forever would let
	// one flipped byte permanently disable Tier 1: the log would grow without
	// bound and the condition would never clear, because nothing but a vacuum
	// ever writes `history.data`. So it is rebuilt, and the broken file is
	// renamed aside first so the decision stays reversible. `vacuum.h` carries
	// the full argument, and the vacuum re-derives the answer from the file's
	// CURRENT bytes as well - this is the early-out.
	//
	// A RELOAD RE-ASKS IT (#195), and that is the only way it ever changes
	// without a vacuum of our own. The answer used to be "settled at `open`",
	// which was true when `open` was the only thing that mapped Tier 1. It is a
	// statement about the bytes currently mapped, and a vacuum in another
	// terminal replaces those bytes: a foreign file that some other lesh has
	// since renamed ours over is a file this session may rewrite, and a good
	// file replaced by a future format's is not. `map_tier1` re-derives both
	// this flag and `_tier1_corrupt` on every remap, which is what keeps the two
	// in step.
	[[nodiscard]] bool may_rewrite_tier1() const noexcept { return !_tier1_untouchable; }

	// Items this session recorded and could not write - no log, or a failed
	// write. Zero for a healthy session, and the counter a caller reports from.
	[[nodiscard]] std::size_t unwritable_items() const noexcept { return _unwritable; }

	// Items recorded this session, pending and ephemeral ones included.
	[[nodiscard]] std::size_t session_items() const noexcept { return _new_items.size(); }

	// Warnings printed to stderr. At most one, ever - the latch is the point.
	[[nodiscard]] std::size_t warnings() const noexcept { return _warnings; }

	// TIMES A WALK'S DEDUP TABLE HAD TO GROW, process-wide.
	//
	// A test instrument, and the honest one for this class: the arena counter
	// `UiAutosuggest`'s zero-heap tests read sees only the arena's malloc
	// fallback, so it would not notice a table growing inside the walk. This
	// would. It costs one increment on a path that runs at most log2(history
	// size) times per store.
	[[nodiscard]] static std::size_t scratch_growths() noexcept;

private:
	// --- What a snapshot is made of (#350 stage 5) ----------------------------

	// The generation a row has not reached: not yet visible, not dead, not
	// archived.
	static constexpr std::uint64_t k_never = UINT64_MAX;

	// One item THIS SESSION recorded. The bytes are `_own_bytes`'s, which never
	// move and are never freed before the store, so a view a walk handed out
	// stays good for as long as the walk's caller holds it.
	//
	// A row is NEVER EDITED ONCE A VIEW CAN SEE IT - `born` is the first
	// generation that sees it, `dead` the first that no longer does (a merge or
	// an ephemeral item's next add), `archived` the first that ranks it in the
	// own archive (a vacuum moved it into the blob). A pending row has `born ==
	// k_never`, which is why `resolve_pending` and `replace_pending` may edit it
	// in place: no view has it.
	struct own_row {
		std::string_view cmd;
		// The LOGICAL `$PWD` at add time - the shell's variable, not `getcwd`, so
		// a path reached through a symlink reads back the way the user typed it.
		std::string_view cwd;
		std::uint64_t when = 0;
		std::uint64_t session_id = 0;
		std::uint64_t born = k_never;
		std::uint64_t dead = k_never;
		std::uint64_t archived = k_never;
		// Filled by `resolve_pending`, which is the only thing that knows it.
		std::int32_t exit_code = 0;
		// Likewise (ADR-0023 B8); -1 until then, and for an item never timed.
		std::int64_t duration_ms = -1;
		// The runs of it that no file holds (#473): one, plus those of the row it
		// replaced if they could not be written; zero once its frame is in the log
		// or a vacuum of ours has taken it. For the mutating side alone - no view reads it - so it may
		// change while a view has the row.
		std::uint32_t runs = 1;
		persist_mode mode = persist_mode::disk;
		// Added, running, not yet finished: EXCLUDED FROM READS until
		// `resolve_pending`. A session that dies holding one loses it, by design
		// - there is no sentinel write (ADR-0010 §Recording).
		bool pending = false;
	};

	// The other sessions' log frames since the last re-read, and Tier 1's
	// mapping: the two tiers that are REPLACED rather than edited (store.cpp).
	struct log_tier;
	struct blob_tier;

	// ONE SNAPSHOT (ADR-0011), by value. Built by `publish` on the mutating
	// side; a walk copies it and pins the two tiers.
	struct view {
		// Rows with `born <= generation < dead` are in it; of those, the ones
		// with `archived <= generation` rank in the own archive.
		std::uint64_t generation = 0;
		// Rows at or past this index were added after the view; a walk starts
		// below it.
		std::size_t own_end = 0;
		// Null when there were no other sessions' frames. Rows at or past
		// `logged_end` arrived after the view.
		log_tier* logged = nullptr;
		std::size_t logged_end = 0;
		// Null when there is no Tier 1.
		blob_tier* blob = nullptr;
	};

	// One step of the merge walk over one view (store.cpp), the pin a walk
	// holds, and the cursor that holds a view and a walker (#253). Declared here
	// because all three read the private types above.
	struct walker;
	class pinned_view;
	class held_cursor;
	class uses_cursor;
	class seen_commands;

	// Freezes the current state into a new view and makes it the current one.
	// LOOP THREAD. O(1): a generation, two sizes and three pointers.
	//
	// CONSUMES `_reload_needed` FIRST (ADR-0010: "`reload_needed` -> next view
	// build re-maps, re-verifies, re-caches the id"). Here rather than at the
	// three places that set the flag, so that every route to a stale mapping -
	// the watch, the append-path id check, and whatever #196 adds - is served by
	// one implementation and cannot forget.
	void publish();
	// The generation the next `publish` will create: what a mutation stamps
	// `born`, `dead` and `archived` with.
	[[nodiscard]] std::uint64_t next_generation() const noexcept { return _view.generation + 1; }
	// Appends a row and returns its index.
	std::uint32_t add_row(const own_row& row);
	// Writes resolved, unwritten `disk` items to the log, advancing the cursor.
	bool flush();
	// Re-opens the log's READ descriptor (adding it to the watch) and reads it
	// from byte zero into a fresh log tier: at `open`, after a vacuum (ours or a
	// sibling's), and when the log changed inode.
	void reread_log();
	// Reads `[_log_read_offset, end)` and appends the other sessions' frames
	// to the log tier. True when the log tier changed. A torn tail is left for
	// the next read: the offset only ever moves past whole frames.
	bool read_log_tail();
	// What a drain does about the log: nothing (no allocation) when it has not
	// grown, the tail when it has, a re-read when it shrank or was replaced.
	// True when the log tier changed.
	bool refresh_log();
	// The countdown (ADR-0010 §Vacuum), and what happens when it reaches zero.
	void maybe_vacuum();
	// A vacuum's two ends: the request, and the bookkeeping its answer earns.
	void begin_vacuum(std::span<const record> imported);
	vacuum_result finish_vacuum();
	void drop_vacuum() noexcept;
	// One line on stderr, once per process lifetime of this object.
	void warn_once(const char* what, const char* consequence);

	// --- Tier 1's mapping, and re-establishing it ----------------------------

	// Opens `history.data`, maps it (or READS it, when the directory is remote),
	// classifies the outcome, latches the two policy flags, warns at most once
	// and caches its `file_id_t`. `open`, the remap a vacuum earns and the
	// reload all go through here, which is what keeps `_tier1_untouchable`,
	// `_tier1_corrupt` and `_data_id` in step with `_blob` by construction.
	blob_status map_tier1();
	// `map_tier1` plus the bookkeeping a RE-map needs: the flag cleared and the
	// counter bumped. Called by `publish` and by nothing else.
	void reload_tier1();

	// The append path's descriptor (ADR-0010: "On every append: open, lock,
	// verify `file_id_for_path == file_id_for_fd`; retry up to 1024").
	//
	// -1 when it could not be had, which is when `flush` falls back to the
	// session's own `_log_fd`. `k_log_busy` when a sibling held the lock for the
	// whole wait budget (#366): `flush` then writes nothing and keeps its
	// cursor. The returned descriptor is LOCKED and the caller closes it, which
	// is also what releases the lock.
	static constexpr int k_log_busy = -2;
	[[nodiscard]] int open_locked_log();
	// One `stat` of `history.data`, compared with the cached id: the other half
	// of the append-path check, and the thing that makes an appending session
	// notice a sibling's vacuum without a watch.
	void note_tier1_identity();

	// --- This session's items --------------------------------------------------

	// Every row this session ever recorded, in the order it recorded them.
	// APPEND-ONLY: a walk keeps an INDEX, never a pointer, because the array may
	// grow under a walk suspended in a fiber.
	tl::vector<own_row> _rows;
	// The bytes those rows view.
	tl::stable_bytes _own_bytes;
	// THE MUTATING SIDE'S LIST, which ADR-0010 calls `new_items`: the indices of
	// the rows that are still this session's live items, oldest first - newest
	// at the BACK, which is where `add` merges and where the pending item sits.
	// A merge, an ephemeral item's removal and a vacuum change this list and
	// stamp the rows; no walk reads it.
	tl::vector<std::uint32_t> _new_items;
	// append's lines that wait for the pending one.
	struct waiting_line {
		tl::small_string cmd;
		tl::small_string cwd;
	};
	tl::vector<waiting_line> _after_pending;
	// The write cursor: everything in `_new_items` below it has been offered to
	// the log.
	std::size_t _first_unwritten = 0;
	// The `disk` rows below it have been vacuumed into `history.data`, by us or
	// by a sibling, whose records count their runs (#473).
	std::size_t _rows_in_blob = 0;

	// --- The tiers a walk shares with the mutating side --------------------------

	// The current log tier and mapping, each pinned by `_view` and by every
	// walk and cursor that copied a view naming it. Replaced tiers are retired
	// (store.cpp), not freed.
	log_tier* _logged = nullptr;
	blob_tier* _blob = nullptr;
	// The current snapshot. Its tiers are pinned for as long as it is current.
	view _view;
	// `revision_now`'s `layout` (#378): bumped wherever the order changes by
	// more than a recording on top.
	std::uint64_t _layout = 1;
	// The walks and cursors open on this store, for the destructor's assertion.
	mutable std::size_t _readers = 0;
	// The dedup table a callback walk borrows, and whether one is borrowing it
	// now: two walks can be in flight at once - a reactor fiber suspended mid-
	// walk while another reactor's slice starts one of its own - and the second
	// brings a table of its own rather than share scratch.
	mutable seen_commands* _seen = nullptr;
	mutable bool _seen_in_use = false;

	// --- The log's read side (#248) ----------------------------------------------

	// A descriptor of our own, `O_RDONLY`, which is also what the macOS watch is
	// registered on; the identity it had when it was opened; and how far into it
	// every frame has been taken.
	int _log_read_fd = -1;
	file_id_t _log_read_id = k_invalid_file_id;
	std::size_t _log_read_offset = 0;
	std::size_t _log_bytes_read = 0;
	std::size_t _log_rereads = 0;
	bool _log_watched = false;
	// The read counters, forwarded into the `open_report`.
	std::size_t _log_frames = 0;
	std::size_t _log_discarded_bytes = 0;
	// The tail read's scratch, kept so a sibling's append costs no allocation
	// once warm.
	tl::vector<std::byte> _log_scratch;
	log_appender _appender;

	tl::string _data_path;
	tl::string _log_path;
	// `O_WRONLY|O_APPEND|O_CREAT|O_CLOEXEC`, held for the session. CLOEXEC
	// because this is a shell and every command line forks: a child has no
	// business inheriting a writable descriptor onto the user's history.
	int _log_fd = -1;

	// --- Staleness, all loop-thread ------------------------------------------

	// The identity of the `history.data` whose bytes `_blob` holds, taken BEFORE
	// the open rather than after it. The order is deliberate: a vacuum landing
	// between the `stat` and the `open` then leaves a cached id that is one
	// generation OLD, so the next check says "changed" and re-maps a file that
	// was already current - a wasted remap. The other order would leave the id
	// one generation NEW against an old mapping, and the next check would say
	// "unchanged" forever. One of those failure modes is free and the other is
	// fish #3565 again.
	file_id_t _data_id = k_invalid_file_id;
	// Set by the watch drain, by the append path and by a successful vacuum;
	// consumed by `publish` (the vacuum's own remap clears it in the same call).
	bool _reload_needed = false;
	std::size_t _reloads = 0;
	// The data directory is on a network filesystem: no locks, no `mmap`.
	// Settled at `open` and never re-asked - a directory does not change
	// filesystems under a running shell.
	bool _remote = false;
	// THE DIRECTORY WATCH (#195, ADR-0010 §Locking and staleness): the data
	// directory's entries, because a vacuum `rename`s a new `history.data` over
	// the old one and the old inode never hears about it. The substrate's
	// `file_watch` since #217, which was this class's own kqueue/inotify code
	// made reusable; -1 when the directory would not give one.
	file_watch _watch;

	std::uint64_t _session_id = 0;
	bool _tier1_untouchable = false;
	bool _tier1_corrupt = false;
	bool _warned = false;
	std::size_t _warnings = 0;
	std::size_t _unwritable = 0;

	// --- The vacuum ----------------------------------------------------------

	// Appends left before the next rewrite. NEGATIVE MEANS UNCHOSEN: the first
	// append picks a random value in `[0, k_vacuum_frequency)`, so that a shell
	// closed after twenty commands still eventually vacuums (fish
	// `save_unless_disabled`).
	int _vacuum_countdown = -1;
	std::size_t _vacuums = 0;
	gate_fn _gate = nullptr;
	void* _gate_userdata = nullptr;
	bool _automatic_vacuum = true;
	bool _vacuum_in_steps = false;
	bool _vacuum_owed = false;
	// The one under way, or null.
	struct stepped_vacuum;
	stepped_vacuum* _vacuum = nullptr;
	// Test-only, and empty in every shipping build - see `set_vacuum_hook`.
	tl::function_ref<void(vacuum_step)> _vacuum_hook;
	// Test-only, and `k_history_save_max` in every shipping build - see
	// `set_vacuum_cap`.
	std::size_t _vacuum_cap = k_history_save_max;
	// `SAVEHIST=0` (#262): `add` records `memory` instead of `disk`.
	bool _memory_only = false;
};

// ---------------------------------------------------------------------------
// The clock, for tests only (#196)
// ---------------------------------------------------------------------------

// `locking.h` opens this namespace too; both halves of it are the same promise
// - nothing outside `tests/unit/` calls any of it.
namespace test_hooks {

// Makes `add` stamp `when` with `seconds` instead of reading the clock.
//
// THE PROPERTY TESTS NEED CONTROLLED TIME AND NOT FAST TIME. `when` is unix
// SECONDS (ADR-0010 §Tier 1), so a test that let the clock run would stamp
// every item in a run with the same value and could never tell "the tie-break
// is the tier order" from "nothing was ever compared"; one that could only
// advance the clock could never produce a tie at all. A number the test moves
// by nought or one per command gives it both, which is also what a real second
// of resolution gives a real user typing at a real prompt.
//
// PROCESS-WIDE, like every other hook in this namespace, and it stays set until
// `clear_now_override()`: a fixture's `TearDown` has to clear it or the next
// suite records its history in 1970.
void set_now_override(std::uint64_t seconds) noexcept;
void clear_now_override() noexcept;

} // namespace test_hooks

} // namespace lesh::ui::history
