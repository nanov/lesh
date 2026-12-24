# ADR-0010: Two-tier history — an mmap'd FlatBuffers blob under an append log

**Status:** Accepted
**Date:** 2026-08-27

This is the spec index for the history tickets. It is the owner's design prompt
(fish 3.7.1's `history.cpp` protocol, two known holes fixed) as amended in the
2026-08-27 grilling; where this document and the original prompt disagree, this
document wins. Task agents read this and their ticket and nothing else.

## Context

`runtime::history_store` (#113) is an escaped-line file at `~/.lesh_history`
with two verbs, no cache, no timestamps, no dedup, no lock: every autosuggest
miss re-opens and re-reads the whole file on a worker thread. It lives in
`src/runtime/` for no reason the runtime has — nothing non-interactive calls it
(#101); its callers are `main.cpp` and `ui/session.cpp`. CONTEXT.md classifies
history as KNOWLEDGE, which is `src/ui/`.

fish's design is the reference because it is battle-tested: append-only file,
periodic vacuum rewritten to a temp and `rename()`d in, mmap under a transient
lock, flock with a 0.25 s give-up. Two of its weaknesses are fixed here: the
O(n) startup scan that builds an offset index (an index baked into the file
replaces it), and read-only sessions never noticing a vacuum (fish #3565; a
directory watch replaces the `loaded_old` latch). Its text-delimiter scanner's
fragility class (#1581, #10483, #10782) is designed out by binary framing.

## Decision

### Placement

- New code in **`src/ui/history/`**, target `lesh_ui`. `src/runtime/history_store.*`
  and `tests/unit/history_store_tests.cpp` stay in the tree, compiling, as the
  historical implementation; `main.cpp` wires only the new store; nothing
  writes `~/.lesh_history` any more and nothing imports it. No runtime switch.
- `leshper` stays blind: history reaches the editor only as
  `LESH_PROPOSAL_HISTORY_MATCH` / `LESH_PROPOSAL_AUTOSUGGESTION` bytes. `lesh_leshper`
  still links `lesh_substrate` and nothing else.
- Files: `$XDG_DATA_HOME/lesh/` (default `~/.local/share/lesh/`):
  `history.data` (Tier 1) and `history.new.log` (Tier 2). `0700` dir, `0600` files.
- FlatBuffers is a **header-only vendored runtime** under `third_party/flatbuffers/`
  plus the `flatc`-generated `history_generated.h` **committed** next to
  `history.fbs`. No build-time codegen (ADR-0005 holds: no runtime shared
  libraries, and no new toolchain dependency). A test regenerates and diffs
  when `flatc` is on `PATH`, and skips otherwise.

### Tier 1 — `history.data`

One FlatBuffers blob, `file_identifier "SHH1"`, records **newest-first**
(`records[0]` is the most recent). Opened read-only, `mmap`'d, verified with the
flatbuffers Verifier **once per (re)map**. Reads are pointer arithmetic over the
mapping; records are never copied out — views/spans go upward.

```fbs
file_identifier "SHH1";
table Record {
  cmd:        [ubyte] (required);  // raw bytes, not string: command lines are not UTF-8
  when:       uint64;              // unix seconds
  cwd:        [ubyte];             // logical $PWD bytes at add time
  exit_code:  int32;
  session_id: uint64;              // low 64 bits of the session's uuidv7
  duration_ms: int64 = -1;         // appended by ADR-0023 B8
  runs:       uint32 = 1;          // appended by #473, see "Vacuum"
}
table HistoryFile { records: [Record]; }
root_type HistoryFile;
```

`table` not `struct` (schema evolution beats one vtable hop at 10^4–10^5
records); `[ubyte]` not `string`; newest-first because the dominant query is
"scan recent, prefix match, stop at first hit". Decided; revisit only with a
profile.

**Unknown `file_identifier`** (a future format, or garbage): never destroy it.
Refuse to vacuum, run the session on Tier 2 + memory, warn once on stderr.

### Tier 2 — `history.new.log`

```
repeated: [u32 payload_len LE] [u32 crc32(payload)] [u8 format_version] [payload]
payload = one Record as a standalone finished FlatBuffer
```

- Each frame is written with **one** `write(2)` (or `writev`) — header and payload
  together — so concurrent unlocked appenders interleave whole frames, not bytes.
- Reader: `offset + 9 + len > size` → torn tail, stop, keep what parsed. CRC
  mismatch → **resync**: advance one byte at a time until a header whose
  `len` fits the file and whose `crc` validates the bytes it frames, then
  continue. Payload bytes are never interpreted as delimiters — the resync is
  framing-only. Unknown `format_version` → skip that frame (its length is
  known). CRC32 is a hand-rolled table; no zlib.
- Amended by #192: a length that does not fit the file is treated as a failed
  header and resynced, not an unconditional stop — a flipped length byte in the
  middle of the log must not hide the frames behind it; on a real truncation the
  resync finds nothing and the outcome is the ADR's stop. The 9-byte header makes
  every payload unaligned and FlatBuffers refuses an unaligned root (UBSan
  agrees), so the reader copies each payload into aligned scratch before parsing
  and rebases the yielded spans onto the caller's bytes. Accepted: the log is
  read at startup and vacuum only and holds ~25 frames; the per-keystroke path is
  the page-aligned mmap. Not worth a padded header.

### In memory

- `std::deque<HistoryItem> new_items`, newest at the back, this session's items;
  never discarded on save (they are how own items are told from foreign ones).
  `first_unwritten_new_item_index` is the write cursor.
- `HistoryItem { cmd bytes, when, cwd bytes, exit_code, session_id, persist_mode,
  pending }`. `persist_mode` ∈ `disk`, `memory`, `ephemeral`. **Leading space =
  ephemeral**, unconditionally (fish's rule): retrievable until the next add,
  never written. An option to switch this off is phase 2.
- Empty and whitespace-only commands are never added (fish #6032). Adjacent
  duplicate adds merge: keep the max timestamp.

### Recording a command (Q2/Q17)

`session::execute` calls `add(item, pending=true)` before running, with `cmd`
and the logical `$PWD`; after the wait returns it calls
`resolve_pending(exit_code)`, which is the point that **appends the frame**.
Pending items are excluded from reads. A session that dies with an unresolved
pending item loses it — no sentinel write.

### Read path — the `history_source` seam (Q13/Q14)

The class is `lesh::ui::history::store` (`src/ui/history/store.{h,cpp}`; it was
`history::history` until the namespace/class double was renamed). `store` **implements the existing `lesh::ui::history_source`**
(`for_each_newest_first(bool-returning callback)`, `ui/history_search.h`). The
prompt's `HistorySearch` class is **not built**: `lesh::ui::history_search`
(line/prefix/token, ranges, cancel poll, zero-alloc scratch) is the searcher
and is untouched. The walk merges `new_items` (resolved, newest first) then the
mapped vector, deduplicating across the seam with a per-walk seen-set of `cmd`
bytes. Same-`cmd` items: the newest wins; on equal `when`, own `session_id` wins.

**Threading (ADR-0011):** `add`/`resolve_pending`/vacuum/reload are the loop's;
the walk runs inside a reactor's slice, on the same thread, and yields at every
entry. `History` hands each compute an
**immutable snapshot view** — since #350 stage 5 a value: {generation, own row
count, pinned log tier, pinned mmap tier} over append-only own rows stamped
born/dead/archived (ADR-0019 §Stage 5); mutation stamps rows and publishes a
new value. A walk never sees a mutation, a stale view keeps its old mapping alive,
and the compute path stays heap-free per `UiAutosuggest`'s zero-heap tests.
`new_items` is bounded by the vacuum cadence.

Amended by #196: the walk is a CONCATENATION of the three tiers (own → log →
blob), each sorted within itself, not a three-way merge sort. `when` may
therefore rise at a tier boundary (an idle terminal's own items precede a
sibling's newer vacuumed ones — fish behaves the same) and inside the log tier
(append order). The property suite asserts exactly that and that it rises
nowhere else. A true merge would be an ADR change.

Never re-check file identity per read: the watch and the write-path check make
it redundant, and a `stat` per keystroke is a syscall on the autosuggest path.

### Locking and staleness

- Appends and vacuums take `flock(LOCK_EX)`; mapping Tier 1 takes `LOCK_SH`
  only long enough to get a consistent size. ~~If any lock takes > 0.25 s, set
  `abandoned_locking` and never lock again this process (fish
  `maybe_lock_file`).~~ Amended by #366: no lock blocks and none is ever
  switched off. Each call polls `LOCK_NB` within a budget (0.25 s on the
  commit path, one try on the read path) and answers `busy` past it; a writer
  that gets `busy` keeps its items for the next flush rather than writing
  unlocked, because an unlocked append can land in a log a sibling's
  compaction has just replaced. Never lock and never mmap when the data dir is remote
  (`statfs`: `f_fstypename` on macOS, `f_type` magic list on Linux, fish's
  `path_remoteness`); read Tier 1 into a heap buffer instead (fish PR #5097).
- `file_id_t = {dev, inode, size}` cached per opened file. On every append:
  open, lock, verify `file_id_for_path == file_id_for_fd` (TOCTOU; retry up to
  1024). If the fd's id differs from the *cached* id, another session vacuumed →
  `reload_needed`.
- **Directory watch** on the data dir — inotify `IN_MOVED_TO|IN_CREATE` (Linux),
  kqueue `EVFILT_VNODE NOTE_WRITE` on the directory (macOS; a rename-over never
  fires on the *new* file, so the file itself cannot be watched). The watch fd
  is **one more topic in the ui loop's `poll`** (`ui/loop.h` §8's fd hook) —
  no thread, no atomic: the drain re-`stat`s `history.data` and sets
  `reload_needed` on the loop thread. The next mutation or the next request
  builds a fresh view.
- `boundary_timestamp` and fish's `timestamp_now` +1 s hack are **not ported**;
  there is no `history merge` command. Foreign items appear as soon as a reload
  produces a new view. `session_id` exists only for the dedup tie-break.

Amended by #248 (owner decision, 2026-12-16: own session first). The log is
in the watch too, and a drain reads its TAIL past the last whole frame; a
shrunk or replaced log, or a reload of Tier 1, re-reads it from zero, so "the
log is read at open and vacuum only" no longer holds. The walk is now FOUR
tiers: own items since the last vacuum, the own archive (what this session's
vacuums moved into the blob, kept so it still ranks first), other sessions'
log frames (this session's own frames are skipped on read), then the blob.
`session_id` now also decides which tier an item ranks in, not only the
dedup tie-break.

### Vacuum (fish `save_internal_via_rewrite`)

Countdown starts random in `[0, 25)`, then every 25 appends (`kVacuumFrequency`,
one named constant with the cost arithmetic in a comment — at the 256 Ki cap it
rewrites ~25 MB, accepted for now).

1. Open target `O_RDONLY|O_CREAT`, snapshot its `file_id`.
2. Build the new blob into a `mkstemp` temp **in the same directory**: re-read
   the old blob via the fd (not the cached mmap), merge all log frames and
   unwritten `new_items`, dedup in an LRU map keyed on `cmd` bytes keeping the
   max timestamp (`history_lru_cache_t::add_item`), cap at
   `HISTORY_SAVE_MAX = 256 * 1024`, sort newest-first, serialize, `fsync`
   (`F_FULLFSYNC` on macOS).
3. Reopen target, `LOCK_EX`, re-stat the **path**: if its `file_id` changed since
   step 1 → `ftruncate(tmp, 0)`, retry from 1, bounded by 1024. On give-up, do
   not drop data: fall back to plain append of unwritten items.
4. `fstat` the original; `fchown`/`fchmod` the temp to match (fish #2355).
5. `rename(tmp, target)`, then sync the directory the same way (#476). Only
   after the rename: advance the write cursor, drop the mmap state
   (`reload_needed`). Only after both: truncate the log. A power cut that undid
   the rename and kept the truncation would lose what the log held; a log left
   alone is merged again and adds nothing. A filesystem that cannot sync a
   directory at all counts as synced; any other error keeps the log. These two are
   the only syncs in the subsystem: an append has none.
6. `unlink` the temp on every exit path.

Writers never truncate or modify `history.data` in place — so a stale mapping
goes stale, never invalid, and cannot SIGBUS on a local fs.

Amended by #193: a SUCCESSFUL vacuum clears `new_items` in the same `publish()`
that maps the new blob — legal here because `session_id`, not `new_items`,
tells own items from foreign ones (fish keeps them only for its boundary
check, which this design dropped). Without it `publish()` is O(items this
session) per command.

Amended by #194, five points, all in `src/ui/history/vacuum.{h,cpp}`:

- **The corrupt-file policy, decided.** A `corrupt` Tier 1 — identifier ours,
  Verifier says no — **is rebuilt**, after being `rename`d aside to
  `history.data.corrupt-<unix seconds>` under the step 3 lock, so nothing is
  destroyed. `may_rewrite_tier1()` is therefore true for it. Refusing forever
  would let one flipped byte permanently disable Tier 1: the log grows without
  bound, startup goes back to scanning it whole, and nothing ever clears the
  condition because nothing but a vacuum writes `history.data`.
  `unknown_identifier` keeps the unqualified rule — never touched, not even
  renamed aside, because we cannot say what moving somebody else's file costs
  them. Both answers are re-derived from the bytes the vacuum just read off the
  fd, not trusted from `open`: the file can change in between.
- **The merge takes every resolved item, not just the unwritten ones.** #193's
  `flush` advances the cursor past an item the log refused (fish's never does),
  so "unwritten" would exclude exactly the items with the most to lose. The
  superset is free — the LRU collapses the overlap.
- **The old blob is fed to the LRU oldest-first.** Tier 1 is stored
  newest-first and the cap evicts least-recently-seen; feeding the file in the
  order it is written would make the cap evict the newest records.
- **The log is truncated only if it is still exactly the length the rewrite
  merged.** A sibling appending between the read and the truncation would
  otherwise have its frame deleted without it ever reaching the blob — the one
  path in this design that could lose a resolved command. Unequal → leave the
  log alone; the duplicates are the next vacuum's problem.
- **The periodic rewrite can be switched off** — `set_automatic_vacuum`,
  fish's `disable_automatic_saving`. The countdown starting random in
  `[0, 25)` is a correctness property (a shell used for twenty commands and
  closed must still eventually vacuum) and a menace to every other suite: one
  command in twenty-five moves the frames those tests assert about out of the
  log and into `history.data`. `UiHistoryVacuum*` drives `vacuum_now()`
  directly; every other suite that opens a real directory turns the periodic
  rewrite off. `vacuum_request::cap` and `::max_tries` are knobs for the same
  reason — reaching the 256 Ki cap or 1024 retries honestly is a benchmark,
  not a unit test.

Amended by #473, two holes in the rewrite, both of which lost commands:

- **A `history.data` that is there and cannot be read stops the vacuum** (a
  root-owned file after `sudo -E`, no descriptor left). It was read as empty,
  and the rename, which needs only the directory, replaced it.
- **The log is truncated only if it still holds the bytes that were merged**,
  not merely as many: a sibling's vacuum between the read and the truncation
  empties the log, and new frames can add up to the old length.

Locking is `src/ui/history/locking.{h,cpp}`, the seam #194 and #195 share.
#194 was written against a stub of it and #195 landed first, so the merge takes
#195's bodies: `file_id_t` with `k_invalid_file_id` for a failed `stat`, the
0.25 s give-up, the process-wide `abandoned_locking` latch (removed by #366
for the per-call budget above) and the remote-filesystem refusal. One behaviour changed hands — `file_id_equal` says
**two failed `stat`s are NOT a match**, where the stub called them equal. The
vacuum's step 3 is unaffected: "the target is gone" was always its own
disjunct, and it, not the comparison, is what lets a first vacuum on a fresh
machine proceed.

Amended after #476: at the prompt **the countdown only notes that a vacuum is owed**,
and idle work does it once the prompt is drawn, last of all and a step at a time
(`store::step_vacuum`, `vacuum_run`). A key waits for one step, of which the drive's
two flushes are the longest. The steps and their order are those above, and the lock
is held within one. A store without idle work (`vared`, an import) vacuums where the
countdown ends, as before. A command ends a vacuum that is under way: before the
rename it is dropped and still owed; after it the new file is taken and the log left
as it is. A shell that goes with one owed loses nothing, for the frames are in the
log, and the next shell draws a countdown of its own. A command owes one before the
prompt that follows it, so a shell of `n` commands has `n - 1` chances in 25: only
one whose single command is `exit` never vacuums.

`save()` on interactive exit flushes unwritten items to the log and does not
vacuum. `~History` munmaps and closes everything (ADR-0007: the gate is "count
zero at exit", not "no long-lived descriptors").

Amended by #473 (owner decision, 2026-12-24): how often a command was run
survives the dedup. `Record` ends in `runs: uint32 = 1`.

- **A run costs what it did**: its frame in the log. The vacuum folds repeats
  into one record, as before, and adds their runs up. A command run once stores
  nothing more; `runs` is 4 bytes in a record that has another value.
- **No run is added twice.** A log frame counts only when it is newer than the
  record `history.data` already has for that command, because a crash, a busy
  lock or a sibling's append can leave merged frames in the log. An item of this
  session counts only while no file holds it. The price is a missed run when two
  terminals run the same command line and the one that started first ends after
  a vacuum has seen the other, or when it repeats in the second of the vacuum.
- **Status 127 is not a run** (#461). A command that was never found has 0.
- **An import takes the larger count**, atuin's or lesh's, so importing again
  adds nothing.
- **An older lesh** verifies and reads the file as it is. Its vacuum keeps every
  record and writes it without the field, so the counts start again at 1.

### Phase 2 (not this feature)

`remove`, `clear`, `clear_session` and the vacuum's deletion set; a
`history` builtin; an option to disable leading-space privacy; cross-machine
sync.

Host-owned builtins (`history`, and `fc`, which operates on history only an
interactive shell has) are defined in `src/ui/`, not the runtime, and reach
the executor through the `extension_builtin` table with two additions: a
per-entry `always_on` flag (not gated by `set -o leshnici`) and a typed host
slot on `shell_state` — `set_host(host_context*)` + `template <class T> T&
host()` — so the runtime compiles once and names no ui type, while the builtin
body gets a typed handle. Templating `shell_state` itself on a host context was
considered and rejected: it doubles the runtime's codegen and breaks the
"non-interactive is the same object code" property the sweeps rely on.
Deferred until the fiber move, after which a builtin mutating the store runs on
the one thread the store lives on and needs no further argument. No SQL-style queries ever — filtering by cwd/exit code is a linear scan.

## Consequences

- Autosuggest stops doing file I/O per keystroke: a walk is pointer arithmetic
  over a mapping plus a small deque.
- Startup is `open`+`mmap`+one Verifier pass; no scan.
- A vacuum in another terminal is visible here at the next request without any
  write on our side.
- `src/ui/` changes, so the sweep exemption does not apply: every ticket runs
  `--gtest_filter='UiHistory*:UiAutosuggest*:UiHistorySearch*:UiSession*'`, then
  the sanitized gate, then the conformance sweeps (the corpus is non-interactive
  and should not move; the measurement is the proof).
- Two files instead of one, and a vendored header-only dependency.

## Tickets

Milestones in dependency order, each an Opus-class task: schema + round-trip;
log framing + torn-tail/resync; `History` + merge read path + session wiring;
vacuum + crash injection; staleness (file_id, watch topic, remote fallback);
property tests on merge/dedup.

## References

fish 3.7.1 `src/history.h`, `src/history.cpp`, `src/history_file.{h,cpp}`:
`history_impl_t` state, `maybe_lock_file`, `save_internal_via_appending`,
`save_internal_via_rewrite`, `rewrite_to_temporary_file`, `history_lru_cache_t`,
`item_at_index`. fish issues #3565, #5097, #1581, #10483, #4931, #2355, #6032.
