# ADR-0019: leshtl, lesh's own template library

**Status:** Accepted
**Date:** 2026-12-19
**Supersedes:** nothing. Read with [ADR-0005](0005-no-runtime-shared-library-dependencies.md),
which allows the vendored allocator, and [ADR-0011](0011-one-thread-cooperative-fibers.md),
which makes the single-threaded containers safe.

Issue #350. The census is `docs/research/stl-census.md` (#335 phase 1); the
allocator numbers are #333's round 1 and round 2 comments; the owner's
decisions are #350's body and its comments of 2026-12-19.

## Context

src/ named `std::string` 1063 times and `std::vector` 437 times when #335
counted. The census found the hot paths narrower than that: the expander,
arithmetic, pattern matching, globbing and the lexer already run on the arena
with no std container. What is left are container shapes: node-based hash maps
for variables, functions and aliases; `vector<string>` for the positional
parameters; `shared_ptr` snapshots and `std::function` walks in the history
store. Each costs a malloc, a hash or an indirect call per variable, per
function call or per history entry.

The arena code that replaces them lived in `src/substrate/` beside the
logger, the unicode tables and the OS wrappers, and it took its overflow
blocks from `malloc`. #333 measured allocators behind lesh's own call sites.
mimalloc v3, reached only from lesh's entry points, took 24% of the
instructions off `set -- $(seq 100000)` and 5% off a 10k-entry glob, and cost
about 2% on `lesh -c true` with lazy initialisation.

## Decision

**lesh gets its own template library, `src/leshtl/`, namespace `lesh::tl`.**
It is the `lesh_leshtl` target: header-only, INTERFACE, linked by
`lesh_substrate` and therefore by everything above it. The substrate keeps
the OS, unicode and logging pieces. Stage 1 moves `arena.h` (`buffer_pool`,
`rewind_scope`, the allocation counters), `arena_array.h`, `arena_blocks.h`
and `inline_vector.h` there from the substrate and adds `heap.h`. Every user
was updated; `lesh::` keeps no alias.

**The ban, step 1.** In src/, these are on their way out:

- `std::string`, `std::vector`, `std::unordered_map`, `std::map`, `std::deque`;
- `std::function` and `std::shared_ptr`;
- iostreams, and `std::to_string`;
- raw `malloc`, `calloc`, `realloc`, `free` and `strdup` anywhere except the
  entry point.

**What stays, for now:** `std::string_view`, `std::span`, `std::array`,
`std::optional`, `<algorithm>`, `<bit>`, `<charconv>`, `<type_traits>` and
`<utility>`. They cost nothing at run time and own no heap. A later step may
revisit them; step 1 does not.

**Tests keep the STL.** The ban covers src/ only. A test that builds expected
values with `std::string` is clearer for it.

**One allocation entry point.** `lesh::tl::alloc`, `realloc` and `free`
(`src/leshtl/heap.h`) are where every raw block in src/ comes from and goes
back to: the arena's overflow blocks, the release paths of `arena_array` and
`arena_blocks`, and `inline_vector`'s spill, which used to be a
`std::vector`. A block from `tl::alloc` is never handed to `std::free`, nor a
`std::malloc` block to `tl::free`. Under the default build they are different
heaps.

**The allocator is a build parameter.** (Superseded: mimalloc and both
parameters were removed on 2026-12-20, see "Allocator decision" at the end.
The rest of this section records stage 1 as it shipped.)

| parameter | values | default |
|---|---|---|
| `LESH_ALLOCATOR` | `mimalloc`, `system` | `mimalloc` on every platform |
| `LESH_LUA_ALLOCATOR` | `mimalloc`, `luajit` | `mimalloc` on macOS, `luajit` (LuaJIT's lj_alloc) elsewhere |

Debug builds force `system` and `luajit`, so AddressSanitizer sees every
block; Debug's LuaJIT keeps `LUAJIT_USE_SYSMALLOC` as before. The CMake
summary and `lesh --version` print both choices, so a bug report names the
heap that ran.

mimalloc is v3.7.2, vendored under `third_party/mimalloc/` as an unmodified
source drop and built by its own CMake as a separate project, with:

- `MI_OVERRIDE=OFF`: malloc, `operator new`, libc++ and every system library
  keep the system allocator. lesh does not replace `new`/`delete`, so the STL
  code that remains still allocates from the system heap;
- static only, with `-fvisibility=hidden`: the lesh binary exports no `mi_*`
  symbol (`nm -gU`);
- `-DMI_PRIM_HAS_PROCESS_ATTACH=1`: no load-time constructor. The heap
  initialises on its first allocation, so a process that never overflows the
  arena pays nothing for it. The same flag drops mimalloc's exit-time
  destructor.

**The Lua heap moves to mimalloc on macOS only.** GC64 needs every Lua object
below 2^47 and checks only the state's first block. The hook in
`src/lua/runtime.cpp` checks every block and reports one past the line as out
of memory. The highest Lua block #333 saw on macOS ended at 5.9 TiB, far below
the 128 TiB line. x86-64 Linux has a 47-bit user space and is safe by
construction, but no Linux machine has run it. aarch64 Linux can map above
2^47. Linux keeps lj_alloc until a Linux machine verifies the hook.

**Enforcement ratchets.** The `LeshtlGuard` tests fail the gate when:

- a banned header or name appears in a MIGRATED path;
- a raw allocator call appears anywhere in src/ outside `heap.h`;
- a migrated path no longer exists;
- a file outside the migrated set is already clean, because the commit that
  cleans a file also adds it to the set.

The guard also prints what each directory still holds. Stage 1 migrated
`src/leshtl/` and the 82 files that were already clean, the expander,
arithmetic, pattern, glob and lexer among them.

**The merge gate grows by one run.** The sanitized gate never executes
mimalloc or the Lua hook, so a merge also runs the release `lesh_tests` on the
default build (CLAUDE.md, "Measuring"). The run outlived mimalloc for other
reasons; see "Allocator decision".

**Stages.** Each is measured on the release binary in instructions, on the
#322 loops plus its own bench, and each is its own commit series with the gate
green between commits.

1. Foundation: this ADR, `src/leshtl/`, the moves, the entry point, mimalloc,
   the guard.
2. `name_table`: a flat name-to-slot index over stable chunked slots with a
   free list, for `_vars` first. The slots must not move: the cached IFS entry,
   the `string_view`s `lookup()` returns and `array_target`'s `variable*` all
   depend on stable addresses. `ankerl::unordered_dense` is the comparator.
3. Positional parameters as a packed frame stack: no allocation per function
   call, `set -- $(seq 100000)` in about two buffers, `getopts` O(n).
4. Functions, aliases and the command hash on `name_table`; one function
   lookup per command.
5. The history store without `shared_ptr`, atomics or `std::function`
   (ADR-0011: one thread), with an 8-byte hash. ADR-0010's snapshot semantics
   are kept.
6. The census's smaller items, then the guard ratcheted over the remaining
   directories, with a list of what is left.

## Consequences

- The system build cannot catch a block that crosses heaps, because there both
  names reach the same `free`. The release `lesh_tests` on the default build is
  the check that can, which is why it joined the merge gate.
- ADR-0007's leak audit still runs, under Debug, on the system heap. A release
  process leaves mimalloc's pages to the kernel at exit, because lazy
  initialisation registers no destructor.
- ADR-0005 is satisfied: mimalloc is vendored, built from source and linked
  statically, and adds no runtime shared library.
- ADR-0011 keeps lesh on one thread, so mimalloc serves it from one
  thread-local heap.
- `lesh --version` exists now, and prints the build type and both allocators.

## Performance

Stage 1, release, `/usr/bin/time -l` instructions retired, median of 5,
the default build against `-DLESH_ALLOCATOR=system -DLESH_LUA_ALLOCATOR=luajit`
of the same tree:

| case | system | mimalloc | instructions | wall |
|---|---:|---:|---:|---:|
| `lesh -c true` | 24.7 M | 25.3 M | +2.2% | 12-16 ms both, noise |
| glob of 10k entries, ten times | 898 M | 874 M | -2.7% | 56 ms both |
| `set -- $(seq 100000)` | 141 M | 119 M | -15.6% | 25 ms both |
| #322 `while` loop, 1M iterations | 7.059 G | 7.062 G | +0.05% | 0.29 s both |
| #322 function loop, 1M calls | 8.472 G | 8.482 G | +0.1% | 0.35 s both |
| interactive start with the owner's init.lua | 68.5 M | 69.4 M | +1.4% (median of 7; the runs spread 69.1-80.3 M) | 0.92 s both, mostly the harness's quiet wait |

At the prompt: 334-337 VM regions on the system build and 336-340 on the
default build, a physical footprint of 2.2 MB against 2.7 MB. The binary grows
by 139 KB (2,765,560 to 2,907,672 bytes), and `nm -gU` lists 646 symbols in
both, none of them mimalloc's. Peak RSS rises where mimalloc serves the
overflow: 14.4 to 16.8 MB on `set -- $(seq 100000)`, 9.5 to 10.7 MB on the
glob.

The signs match #333 round 2 and the sizes do not all: round 2 measured
-24.2% on `$@`, -5.0% on the glob and -2.9% on the interactive start on an
older tree (1bbb6b0). The interactive case is within its own noise. The
smaller `$@` and glob gains are the ones stage 3 and later stages should
re-measure against.

## Stage 2: `name_table`

`lesh::tl::name_table<T, InlineChunks>` (`src/leshtl/name_table.h`) holds
`_vars` and `_attribute_extras`. The index is an array of 8-byte buckets (a
32-bit hash and a slot id), linear probing at half load, deletion by backward
shift. The slots sit in 64-slot chunks that never move; a freed slot goes on a
free list and the next insert takes it back. Names up to 24 bytes live in the
slot, longer ones in a bump pool the table frees with itself. The hash is
`tl::hash_bytes` (`src/leshtl/hash.h`), wyhash/rapidhash-shaped. Variable
values are still `std::string`; converting them is later work.

Two findings shaped it:

- **The first `tl::alloc` of a process initialises mimalloc**, about 230k
  instructions. Before this stage `lesh -c true` never called it. A heap-only
  table made startup 0.6% slower on the default build and 0.4% faster on the
  system build. So `_vars` keeps two chunks, their index and a 1 KB name block
  inline (about 15 KB): an environment of up to about 115 names starts without
  touching mimalloc.
- **Those 15 KB go last in `shell_state`.** In the middle of the class they
  pushed later members past the 4 KB an arm64 byte load reaches in one
  instruction, and the `while` loop paid 30-40 instructions an iteration for it.

The environment block now follows table order, which is the order names were
first set; the node map's was its hash order. `set`, `export -p` and
`typeset -p` sort, as before. `local` of a fresh name allocates nothing once
warm (`AllocationTest.AWarmLocalOfAFreshNameAllocatesNothing`); the `local`
undo list keeps its names on a byte stack for that reason.

Release, instructions retired, median of 5, against 574516f:

| case | before | after | change |
|---|---:|---:|---:|
| `lesh -c true` | 24.88 M | 24.81 M | -0.3% |
| #322 `while` loop, 1M iterations | 7.054 G | 6.962 G | -1.3% |
| #322 function loop, 1M calls | 8.480 G | 8.391 G | -1.0% |
| `f() { local x=1; }`, 200k calls | 2.184 G | 2.071 G | -5.2% |
| 20 variables read per iteration, 100k | 2.221 G | 2.157 G | -2.9% |

The census estimated 3-5% of the `while` loop. The table was a smaller share
of the loop than that: three lookups an iteration, each about 20 instructions
cheaper. `lesh_name_table_bench` compares the index with
`ankerl::unordered_dense` (a test-time copy under `tests/third_party/`): a hit
3.4 ns against 4.6, a miss 2.2 against 2.3, an insert and erase 8.4 against
15.3, on a 120-name table.

## Stage 3: the positional parameters

`lesh::tl::argument_stack` (`src/leshtl/argument_stack.h`) holds them. Each
frame is its arguments' bytes, NUL-terminated and back to back, plus `n+1`
32-bit offsets. A function call pushes a frame and its return pops it, `set --`
replaces the top frame, and `shift` moves a counter in the frame. A pop only
rewinds, so the next call writes over the same bytes.

**The bytes live in blocks that never move.** A frame that does not fit in the
rest of the current block starts the next block, and each block is at least
twice the size of the one before it. That gives the contract the census asked
for:

- a view into a frame survives pushes and pops above it, and `shift`;
- `set --` and a pop invalidate views into the frame they replace or pop;
- `set -- "$@" x`, with arguments that point into the frame being replaced, is
  built above the old frame and then moved down over it.

Only one reader held views across code that could run `set --`: `for x do`
with no word list. It now copies the list into the arena when the loop starts.
Under the vector this replaced, `for x do set -- z; echo "$x"; done` read freed
strings. `getopts` reads the one or two words it needs by index instead of
collecting every positional parameter on every call, so a `while getopts` loop
is O(n).

The first 256 bytes, 32 offsets and 4 frames live in the object, so a start
with short arguments and a shallow call allocate nothing under either
allocator. `lesh -c true a bb ccc` never reaches `mi_malloc` (checked with an
lldb breakpoint). The stack sits beside `_vars` at the end of `shell_state`
for the reason stage 2 gave.

`"$@"` passed on as arguments is still copied twice before the callee's frame
copies it a third time: once into the expander's field buffer, then out to the
NUL-terminated block that `build_argv` points at. A field that points straight
into the frame would skip both copies, but it would leave a builtin's argv
pointing into a frame that the builtin may replace.

Release, instructions retired, median of 5, base 196693b. All binaries ran
from the same directory, because the binary's path changes `lesh -c true` by
about 0.3 M:

| case | system: before | after | change | default: before | after | change |
|---|---:|---:|---:|---:|---:|---:|
| `lesh -c true` (median of 25) | 24.23 M | 24.29 M | +0.3% (noise is ±0.2%) | 24.87 M | 24.82 M | -0.2% |
| #322 `while` loop, 1M | 6.960 G | 6.961 G | 0.0% | 6.963 G | 6.964 G | 0.0% |
| `f a b`, 1M calls | 9.661 G | 9.033 G | **-6.5%** | 9.667 G | 9.039 G | **-6.5%** |
| `f`, 1M calls | 8.382 G | 8.400 G | +0.2% | 8.392 G | 8.410 G | +0.2% |
| `f() { g "$@"; }; f a bb ccc`, 200k | 2.965 G | 2.561 G | **-13.6%** | 2.966 G | 2.561 G | **-13.6%** |
| `set -- $(seq 100000)` | 141.1 M | 138.9 M | -1.5% | 118.4 M | 115.5 M | -2.5% |
| `getopts` over 1000 options | 80.8 M | 33.4 M | **-58.6%** | 81.3 M | 33.9 M | **-58.3%** |
| `shift` in a loop over 100k | 677.6 M | 671.9 M | -0.8% | 655.4 M | 649.0 M | -1.0% |

Peak RSS on `set -- $(seq 100000)` falls from 15.1 to 11.3 MB on the system
build and from 16.7 to 11.2 MB on the default one: one byte block and one
offsets array instead of 100k strings. A call with arguments costs about 630
fewer instructions. A call with none costs about 18 more, because a push writes
a frame and an offset where the vector code moved three pointers.

## Stage 4: functions, aliases and the command hash

Every remaining map in `src/runtime` keyed by a name is a `name_table` now:
`_functions`, `_aliases` (regular and global alike; lesh has no suffix
aliases), `_user_homes` (the `~user` cache) and the command hash's entries.
None keeps inline chunks: a shell that defines no function or alias never
allocates for them. `seen_commands`, the history walk's dedup set, hashes
with `tl::hash_bytes` instead of FNV-1a.

Each table keeps the contract it had, and each contract has a test:

- **A function body may unset or redefine itself.** The call runs from its own
  reference to the body (`try_run_function`), so an `unset -f`, a
  redefinition or 200 new definitions during the call leave the body alive
  (`ExecutorTest.AFunction*`). A pipeline stage now looks the function up once
  and carries the result to the call, as `run_simple_command` already did.
- **An alias may be redefined while a tree that substituted it runs.** This one
  was broken. A tree's alias regions viewed the table's bytes, so `for i in 1
  2; do a; alias a='...'; done` read a rewritten string on the second pass and
  `unalias a` in the loop read a freed one (ASan: heap-use-after-free). The
  parser now copies each region's text, and each name not already in the
  source, into a block the tree owns as it hands the tree over
  (`tree::own_region_text`). A parse that substituted no alias copies nothing
  (`ExecutorTest.ALoopKeepsTheAliasBodiesItWasParsedWith`). #359 replaced the
  copy; see "Alias bodies: retire and sweep" below.
- **A remembered pathname stays put** while other names are remembered, and
  goes with `hash -r`, `hash -d` of its name, a reassignment that does not fit
  its block, or a `$PATH` change (`HashTable`). No caller holds one across a
  command. `hash -r NAME` empties the table and then remembers NAME
  (`UtilityHash.DashRWithANameEmptiesThenRemembersIt`).

`command_hash.h` and `command_hash.cpp` name no banned type and joined the
guard's migrated list. A pathname and the remembered `$PATH` are bytes the
table owns through `tl::alloc`. `for_each_on_path` is a template over a
`PATH_MAX` buffer, where it was a `std::function` over a `std::string`. A
candidate of `PATH_MAX` bytes or more is skipped, which is what `access`
answered for it with ENAMETOOLONG.

**Order.** `alias`, `typeset -f`, `functions` and the `hash` listing sort, as
before, so their output is byte-identical. The tables themselves iterate in
insertion order. `function_storage_bytes` sums over the table and does not
care about order. No listing printed hash order before this stage, and none
does now.

**An empty table answers before it hashes.** The parser asks the alias table
about every command word. Hashing the word first made a script of 100k `:`
lines 1.9% slower than the node map; `name_table::find` now tests for an empty
table first.

Release, instructions retired, median of 5 (`lesh -c true`: of 25), base
90c05e7, all binaries in one directory:

| case | system: before | after | change | default: before | after | change |
|---|---:|---:|---:|---:|---:|---:|
| `lesh -c true` | 23.84 M | 23.79 M | -0.2% | 24.40 M | 24.37 M | -0.1% |
| #322 `while` loop, 1M | 7.291 G | 7.263 G | -0.4% | 6.969 G | 6.942 G | -0.4% |
| #322 function loop, 1M calls | 8.730 G | 8.691 G | -0.5% | 8.416 G | 8.376 G | -0.5% |
| a script defining 1000 functions | 38.98 M | 38.46 M | -1.3% | 39.63 M | 39.37 M | -0.7% |
| 100 aliases, then 100k lines that each use one | 579.9 M | 583.5 M | +0.6% | 583.1 M | 586.8 M | +0.6% |
| 100k lines of `:` | 407.5 M | 408.4 M | +0.2% | 411.0 M | 411.8 M | +0.2% |
| `hash` of 50 externals, 2000 times (hits) | 154.0 M | 150.8 M | -2.1% | 154.0 M | 150.9 M | -2.0% |
| `hash -r` and the same 50 again, 2000 times | 20.17 G | 20.00 G | -0.8% | 20.17 G | 19.99 G | -0.9% |

The alias case is two changes pulling against each other. The table alone
took 0.8% off it; the copy that fixes the use-after-free costs about 1.4%,
some 60 instructions for each line that substitutes an alias. The 0.2% on
plain lines is the tree's extra block member, constructed, moved and destroyed
once per parse. `hash -r` is mostly `access` calls, so the table moves it
less than it moves the hits.

## Stage 5: the history store

`src/ui/history/store` no longer uses `shared_ptr`. Until this stage every
`add` and every `resolve_pending` built a new view: one `make_shared` for the
item, one for the view, and a vector holding a pointer per session item,
published through the atomic `shared_ptr` accessors. A command cost O(session)
and at least three heap blocks, and those accessors were what imported
libc++'s `__get_sp_mut` and `__sp_mut::lock`/`unlock`.

The model that replaces it:

- **Rows.** The session's own items are rows in an append-only `tl::vector`,
  their bytes in `tl::stable_bytes`, whose blocks never move. A row carries
  three generation stamps: `born`, `dead` (a merge replaced it, or it was an
  ephemeral item and the next command removed it) and `archived` (a vacuum
  moved it into Tier 1). A row a view can see is never edited. A pending row
  has no `born` stamp and is outside every view, so `resolve_pending` and
  `replace_pending` edit it in place.
- **Views are values.** A view is a generation, the row count at that
  generation, and pointers to the log tier and the blob tier it reads.
  Publishing copies it; nothing is allocated.
- **Tiers are pinned.** The rows read from the log and the mapped
  `history.data` are heap objects with a pin count and a `retired` flag. A
  walk or a held cursor pins its view's tiers. A reload, a vacuum or a re-`open`
  retires the old tiers; the second of the last release and the retirement
  frees one.
- **Walks read rows by index.** The row array can grow while a fiber is
  suspended in the middle of a walk, so the walker holds indices, not
  pointers, and re-reads the row on every step.
- **The dedup table belongs to the store.** One walk at a time borrows it; a
  walk that starts while another holds it builds its own. It was
  `thread_local`.
- **The store outlives its walks.** `~store` asserts that no walk or cursor is
  open.

`store.h` states the lifetime contract and `UiHistorySnapshot*` tests it under
ASan: a held cursor yields exactly its snapshot, and every view it already
returned stays valid, through appends that move the row array, an adjacent
merge, an ephemeral item's removal, a pending command's resolve, a vacuum that
reloads both tiers, and a re-`open` in another directory (`$LESH_HISTDIR`
changed). A search that records commands from inside its own callback matches
the view it started with. `UiHistoryView`'s two tests that walked from a
second thread now interleave on one, which is how lesh walks (ADR-0011).
`AllocationTest.RecordingACommandOnAWarmStoreNeverReachesTheHeap` asserts that
recording ten commands into a store of 200 makes no heap call.

Three behaviours change, none of them ADR-0010's: the constructor no longer
allocates, `set_vacuum_hook` borrows its callable (a `tl::function_ref`, so
the caller keeps it alive), and `history_source` walks take a
`tl::function_ref`.

leshtl gained four types for this: `tl::vector`, `tl::string` (no small-string
buffer), `tl::function_ref` and `tl::stable_bytes`. `blob`, `locking`, `log`,
`store` and `vacuum.h` joined the guard's migrated list; the directory went from
265 banned uses in 17 files to 127 in 8. `directories`, `sqlite_reader`,
`import` and `vacuum.cpp`'s index map are left for stage 6.

`dyld_info -imports build/release/lesh`: 53 libc++ imports before, 50 after
(the three `__sp_mut` symbols); libc++abi stays at 25. `__shared_weak_count`
stays, because `leshper/state.h` still holds a `shared_ptr<editing_context>`.

Release, system allocator, `tools/history_share_bench` in µs (append in ms),
median of 5, base fdcc941, all binaries in one directory. The machine's load
average was about 10 during the run, so small differences are noise:

| case | before | after | change |
|---|---:|---:|---:|
| append 10k, in memory (ms) | 318.8 | 1.6 | -99.5% |
| append 10k, on disk (ms) | 561.4 | 208.7 | -63% |
| 100k history: open | 802 | 875 | +9% |
| 100k history: first full walk | 3667 | 3211 | -12% |
| 100k history: peak RSS after load (MB) | 24.3 | 20.3 | -16% |
| owner's history: open | 66.8 | 66.6 | 0% |
| prefix search, miss over 100k | 1543 | 1227 | -20% |
| prefix search, sibling hit deep in the blob | 1511 | 1213 | -20% |
| Ctrl-R, first character | 422 | 420 | 0% |
| Ctrl-R, open | 4095 | 4256 | +4% |
| re-walk to depth 1000 | 9.0 | 6.4 | -29% |

`lesh -c true` is 23.49 M instructions before and 23.37 M after (-0.5%, median
of 25). The time from start to the first prompt byte under a pty measured 4.2
to 6.0 ms for both binaries across runs, so no change can be seen at that load.
The default (mimalloc) build moves the same way. One case got slower: ten
fresh stores walked one after another in a single process take 2480 µs per
first walk against 1511. The base reused one `thread_local` dedup table across
stores; each store now grows its own once. A shell holds one store, so the
first walk of a cold process (the row above) is the case that matters.

## Stage 6a: the lower layers

`src/substrate/`, `src/syntax/`, `src/main.cpp` and every file in
`src/runtime/` except `builtins.cpp` and `builtins.h` name no banned type.
The guard holds `src/substrate/` and `src/syntax/` as whole directories.

**A variable's value is a `tl::small_string`** (`leshtl/small_string.h`). It
is 24 bytes, the same as libc++'s `std::string`, so `variable` keeps its
size. Up to 23 bytes live inline. The last byte holds `23 - size`, so a full
inline value ends in a zero that is also its NUL. A longer value is a
`tl::alloc` block whose capacity word carries a tag bit. A write that fits
reuses the bytes the value already has, inline or on the heap, and a value
that grows takes a block at least twice the old one. libc++'s string already
had a 22-byte buffer and reused its capacity, which is why the #322 loops do
not move: the gain is that the value goes through `tl::alloc` and that the
type is lesh's.

Also new in leshtl: `tl::decimal` (an integer's digits on the stack, for
`std::to_string`), `tl::nul_terminated` (a C string for a system call, on the
stack up to 255 bytes), and `erase`, `insert`, `erase_if` on `tl::vector`.
`tl::free` tests for null inline, because an empty container's destructor
calling into the allocator cost the while loop 0.8%.

What else changed on the hot path:

- A command's prefix assignments (`IFS= read -r line`) are saved on one stack
  the executor keeps, with a mark per command, instead of a vector per
  command. `read` keeps its line, flags and fields between calls.
- Here-documents strip tabs and expand into the arena.
- The `PATH` search builds candidates in a `PATH_MAX` buffer.
- `expander::append` copies a run of bytes with one `memcpy`. It pushed one
  byte at a time with a capacity check each, which made `s=$s.x` cost about
  15 instructions per byte of `s`.
- `cd` calls `chdir(2)`, not `std::filesystem::current_path`. `main` reads a
  script or stdin with `read(2)`, not an `ifstream` or `std::cin`.

`history_console::for_each_event_newest_first` takes a `tl::function_ref`;
its one override is in `ui/session.cpp`. The console interfaces in
`builtins.h` (bind, prompt, lua, zoxide, atuin) still pass `std::string` and
`std::vector`, because their implementations are in `ui/`, `leshper/`, `lua/`
and `leshnici/`. They move with those layers.

`dyld_info -imports` on the release system-allocator build: libc++ 50 before,
43 after (`cin`, `cout`, `cerr`, `filesystem::__current_path`,
`error_code::message`, `system_category`, one `basic_string::insert`);
libc++abi stays at 25. Every remaining libc++ name is pulled in by `ui/`,
`lua/`, `leshper/` or `leshnici/`, except `logic_error`, `length_error` and
`out_of_range`, which `std::string_view::substr` and the containers' size
checks pull in from every layer.

Release, system allocator, instructions retired, median of 5, base e143781,
all binaries in one directory:

| case | before | after | change |
|---|---:|---:|---:|
| `lesh -c true` | 23.88 M | 23.99 M | +0.5% |
| #322 while loop | 6932 M | 6902 M | -0.4% |
| #322 function loop | 8361 M | 8324 M | -0.4% |
| `f(){ local x=1; }` 200k times | 2063 M | 2042 M | -1.0% |
| 20 variables read per iteration | 1647 M | 1649 M | +0.1% |
| `s=$s.x` 10k times | 1475 M | 184 M | -87.5% |
| `set -- $(seq 100000)` | 139.2 M | 139.1 M | -0.1% |
| alias bench | 573.2 M | 540.7 M | -5.7% |

Peak RSS: `set -- $(seq 100000)` 11.6 MB before, 11.1 MB after (it varies by
about 1 MB between runs); the others stay between 2.2 and 3.3 MB.

## Alias bodies: retire and sweep (#359)

zsh, bash (`expand_aliases`) and dash agree on what a tree runs: the alias
bodies it was parsed with. `alias a='echo one'`, then `for i in 1 2; do a;
alias a='echo two'; done; a` prints `one one two` in all three, and the same
loop with `unalias a` prints `one one` and then a not-found error. Stage 4 got
that answer by copying every substituted body into the tree. This stage gets
it without the copy: the table never rewrites or frees a body a tree may view.

- **A body is its own block.** `alias_entry` holds an `alias_text`: a header
  that chains it onto the retired list or a free list, so retiring one
  allocates nothing, then the bytes. A body of up to 48 bytes is a block of a
  64-block slab (two classes, 16 and 48 bytes), so 64 rc-file aliases still
  cost one chunk and not an allocation apiece, as the `std::string`'s inline
  bytes made them before (`AllocationTest.AWarmAliasTableForm...`). A longer
  body is a `tl::alloc` block of its own. Under ASan a free slab block's
  bytes are poisoned, so a tree that read a swept body is still a report:
  with the `lent` test removed, `ALoopKeepsTheAliasBodiesItWasParsedWith`
  fails with use-after-poison.
- **A lookup marks the body lent.** `lookup_alias`, `lookup_global_alias` and
  `aliases()` set the entry's `lent` flag. A redefinition, `unalias` or
  `unalias -a` moves a lent body to the retired list untouched. A body nobody
  looked up since it was written is rewritten in place when the new value
  fits (a batch re-set still allocates nothing, #276), or freed.
- **The sweep runs when the last hold goes.** `shell_state::alias_hold` is a
  count. Every tree parsed against the table lives inside one: the read loops
  of `run_input` and `run_source` take one per command, the `$( )` check
  parse and `autoload`'s check parse take one each, and `run(tree)` takes one
  for the caller's tree. When the count returns to zero, no tree that could
  view a retired body is left, and the list is freed. In a script or at the
  prompt that is between two top-level commands. A count rather than a
  per-level scheme because holds on the execution fiber and on the host's
  stack can interleave, and only "none at all" is safe for both.
- **What outlives a hold copies once, when stored.** A function body is an
  `owned_subtree`, which already held its alias text (#234), so
  `f() { a; }`, a redefinition of `a` and a call still run the old body.

The inventory behind the choice, each holder of a parsed tree that can
outlive a top-level command:

| holder | parsed with aliases? | own copy? |
|---|---|---|
| function bodies (`define_function`) | yes | yes, `owned_subtree` copies region text |
| traps | stored as text, parsed when run by `run_source` | not needed |
| `eval`, `.`, `fc -s`, Lua's `lesh.cmd` | `run_source`, one hold per command | not needed |
| `$( )` bodies | check parse under a hold; the child re-parses | not needed |
| `autoload` | check parse under a hold, then `run_source` | not needed |
| highlighter, autosuggest, completion (reactor fibers) | no: they pass no alias table | not needed |
| the session's own parse (`session.cpp`) | no alias table | not needed |
| UI knowledge (`classify`, alias names) | reads the table, keeps nothing | not needed |
| C ABI `lesh_alias_get` | copies out | not needed |
| a job's command text, a trap's text | `std::string`s of their own | not needed |

Every parse runs on the shell's one thread; reactors share it as fibers and
never parse with the table. With functions the only long-lived holder, and
already copying, the per-body use count the issue held in reserve was not
needed.

A loop that redefines an alias it uses retires one body, the one its tree was
handed; each later redefinition is of a body no parse saw. A loop that
re-parses the alias every pass (`eval a`) retires one body per pass until the
command ends. Both lists are empty after the command
(`ExecutorTest.ALoopRedefiningAnAliasRetiresOnlyTheBodyItWasParsedWith`,
`ExecutorTest.TheRetiredListIsEmptyAfterTheCommandThatFilledIt`).

Release, system allocator, instructions retired, median of 5 (`lesh -c true`:
of 25), base fdcc941, both binaries in one directory:

| case | before | after | change |
|---|---:|---:|---:|
| 100 aliases, then 100k lines that each use one | 642.8 M | 632.2 M | -1.6% |
| 100k lines of `:` | 409.0 M | 405.2 M | -0.9% |
| `lesh -c true` | 23.90 M | 23.91 M | flat |

The alias case loses the copy and the tree's block member; the `:` case loses
the member. Stage 4 measured the table alone at -0.8% against fdcc941's parent
and the merged stage at +0.6%, so the alias case is now below the table-only
number. Two interleaved runs of `-c true` gave medians of 23.90 M and 23.93 M
before, 23.96 M and 23.91 M after, with equal minimums.

## Exported symbols (#356)

The `lesh` executable exports no symbols. On macOS it links with
`-exported_symbols_list src/lesh.exports`, and that file lists nothing.
Before this, the binary exported 646 symbols by accident: about 120 from
LuaJIT (`lua_*`, `luaL_*`, `luaopen_*`, `luaJIT_*`) and the rest lesh's own
C++, including 14 inline variables that marked the image `WEAK_DEFINES`, so
dyld coalesced weak definitions at every launch. `lesh -c true` went from
24.88 M to 24.31 M instructions (min of 21). `nm -gU` now prints nothing,
`__mh_execute_header` included, and the binary still launches.

The list is empty because nothing loads native code into lesh. `package.cpath`
is already `""` (`src/lua/runtime.cpp`; gone altogether since #362), `lesh.api` is `lua_CFunction`s and
needs no export (ADR-0013), and lesh's Lua never reaches its own C ABI through
`ffi.C`. `require` of a Lua module, `ffi.C` on libSystem functions, `ffi.new`
and JIT-compiled traces were checked on the relinked binary.

The cost is that a user's `ffi.C.lesh_*` call no longer resolves. ADR-0013
already rejected `ffi.C` as the ABI's door.

If native Lua C plugins are allowed later (the owner's call, 2026-12-19: not
for now), the list gains exactly three patterns, `_lua_*`, `_luaL_*` and
`_luaJIT_*`, and `require` gets a C searcher back, with `package.cpath` and
`package.loadlib` (see "LuaJIT's imports (#362)" for what that costs). A plugin is built with
`-undefined dynamic_lookup` and never links a libluajit of its own, so there is
one Lua VM in the process. Do not "fix" the empty list back to an export-all
default.

On Linux the target links with `-Wl,--exclude-libs,ALL`. An ELF executable
exports nothing without `-rdynamic`; the flag keeps the static archives'
symbols out of the dynamic table if anything ever adds one. It is untested: the
owner's machine is macOS.

### LuaJIT's imports (#362)

Every libSystem import costs every launch of `lesh`, whether Lua runs or not.
22 of the release binary's imports came only from LuaJIT code lesh blocks or
does not use: `lib_os` (`system`, `mktime`, `gmtime_r`, `difftime`, `clock`,
`setlocale`, `remove`), `lib_io` (`popen`, `pclose`, `tmpfile`, `fscanf`,
`fseeko`, `ftello`, `getc`, `ungetc`, `setvbuf`), the profiler
(`setitimer`), `lib_package` and the FFI's `lj_clib` (`dlopen`, `dlsym`,
`dlclose`, `dlerror`, and `strstr` through `luaL_gsub`).

The vendored tree is unmodified. LuaJIT is built with
`LUAJIT_DISABLE_PROFILE` and `LUAJIT_DISABLE_FFI`, and `luaL_openlibs` is
replaced by `lua::open_libraries` (`src/lua/stdlib.cpp`). It opens LuaJIT's
base, table, string, math, debug, bit and jit, and gives lesh's own `os`,
`io`, `package` and `require` over calls the shell already imports:
`clock_gettime` for `os.clock`, `localtime_r` plus calendar arithmetic for
`os.time` and `os.date("!...")`, `unlink` for `os.remove`, and `fgets` and
`fread` for file reads. `require` keeps LuaJIT's behaviour (`package.loaded`,
the loop sentinel, `package.loaders` in order, with `package.preload` first
and lesh's config searcher second). What is gone is listed in
docs/lua/reference.md, "Standard libraries". Nothing init.lua or the docs
used is among it, and the FFI was not used anywhere: ADR-0013 chose
`lua_CFunction`s over it.

Release, `lesh -c true`, base 2eb387c, both binaries in one directory,
interleaved:

| | 2eb387c | #362 |
|---|---:|---:|
| libSystem imports | 231 | 209 |
| instructions, min of 21 | 22.84 M | 22.14 M |
| wall p10 of 500 | 5.18 ms | 4.98 ms |

That is about 32k instructions an import. `lesh_bench lua`'s startup row and
`lesh_bench reload` on the owner's init.lua are the same within the noise.

## Stage 6b: the line editor

`src/leshper/` uses none of the banned STL, and the guard holds the directory
whole. Before this stage it had 293 banned uses in 28 files; nine smaller files
were already clean and listed one by one.

The replacements:

- **`tl::small_string`** (`small_string.h`) for every
  `std::string`. The editor makes and drops short strings on the keystroke path
  (a keymap layer's name, a held key prefix, an action name), and libc++'s
  22-byte small-string buffer is what kept them off the heap; `tl::string` has
  none on purpose. A spilled block is kept across `clear`. `replace`, `insert`
  and `erase` work in place, which is what `text_buffer` and the undo arena
  need. It converts to and from `std::string_view` implicitly, so the editor's
  aggregates keep their initialisers.
- **`tl::vector`** for every `std::vector`, with stage 6a's `insert`, `erase`
  and `erase_if`, and an `assign(count, value)` member. `assign` grows to at least twice the old capacity, as
  `std::vector::assign` does in practice: `surface::resize` calls it every
  frame, and with an exact reserve a terminal resized back and forth
  reallocated on a size it had already held.
- **`tl::ordered_name_table<T>`** for the three `std::map<std::string, T,
  std::less<>>`s (actions, reactors, keymaps). It is a `name_table` plus a
  vector of pointers sorted by name, so lookups stay hashed, addresses stay
  stable, and `lesh_action_name(index)`, the keymap listing and the reactor run
  order keep their name order. A `name_table` name is not NUL-terminated, and
  `lesh_invocation::action_name` is a C string, so `action_entry` carries its
  own copy of the name.

**The last `shared_ptr` in src/.** `state::context` was a
`std::shared_ptr<editing_context>`, so that copying a state (the replay
tests, the loop's `zi` save and restore) shared the user's bindings instead of
forking them (#118). It is a `context_handle` now, and `state.h` states the
lifetime: the state that built the context owns it and frees it; every copy
borrows it and frees nothing, so a copy must not outlive its owner; assignment
between two handles of the same context leaves ownership where it was, so the
`zi` restore (`_state = std::move(saved)`) never frees the context the owner is
about to use. No copy lesh makes outlives its owner; the `Leshper*` and `Ui*`
suites exercise every copy under ASan.

The input decoder's private paths take a `tl::function_ref<void(event&&)>`
sink; `feed` and `expire` stay templates over whatever list the caller keeps.
`cluster_pool` keeps non-ASCII grapheme clusters in a `name_table` and hands out
the table's own bytes as views, and ASCII clusters as views into a static
array. `surface` reserves 64 hard-row flags on its first resize: the
`std::vector<bool>` it replaces held that many bits in one word, so a frame
growing from one row to a few never reallocated, and
`AResizeAllocatesOnlyForASizeLargerThanAnySeen` caught the difference.

`AllocationTest.EditingALineOnAWarmEditorCostsNoHeap` types a line into a warm
editor and then deletes back a character and a word, kills to either end,
yanks, undoes and moves to the start, and asserts no malloc. The insert alone
was already `ATypedCharacterCostsTheEditorNoHeap`'s.

Callers outside the editor changed where they named its containers:
`src/ui/loop.{h,cpp}`, `src/ui/reactor_call.h` (now clean),
`src/ui/completion.{h,cpp}` (a `quote_into` overload for the editor's
string), `src/ui/consoles.cpp`, `tools/bench.cpp` and the tests.
`tests/unit/leshtl_print.h` streams a `small_string` into a gtest message.

`dyld_info -imports` on the system-allocator release build: 50 libc++ imports
before, 44 after. The four `__shared_weak_count` symbols are gone, and so are
`basic_string::erase` and `basic_string::insert(const_iterator, char)`.
libc++abi stays at 25 and libSystem at 229.

Release, system allocator, `lesh_bench editor` in ns per operation, median of
7 interleaved runs of each binary (each run itself a median of 5), base e143781
plus the bench commit. The load average was 10 to 12, so a few percent either
way is noise:

| case | before | after |
|---|---:|---:|
| keystroke (type `x`, backspace) | 209.1 | 215.1 |
| edit + render, 60-byte line | 2454.5 | 2454.9 |
| edit + render, 2000-byte line | 19044.1 | 19213.8 |
| paste a 100 KB line, then clear | 4140.4 | 4100.8 |

The first conversion made the 2000-byte redraw 4% slower, consistently.
`surface::resize` runs twice per layout (to zero, then to the frame), and
`tl::vector::resize` value-initialises each new cell before the fill writes it
again, where `std::vector::assign` wrote it once. Since a value-initialised
`cell` is `blank_cell`, `surface::resize` now fills only the cells it keeps and
lets `resize` blank the rest.

### One `small_string` (stage 6 merge)

Stages 6a and 6b ran in parallel and each wrote a `tl::small_string`: 6a's a
24-byte class for variable values, 6b's a `template <size_t N = 23>` of about
48 bytes (inline buffer, pointer, size, capacity) with the `std::string`-shaped
API the editor uses. The merge keeps one non-template class: 6a's layout (23
bytes inline, the last byte `23 - size`, a tagged capacity word on the heap,
`static_assert(sizeof == 24)`) carrying 6b's operations. `replace`, `insert`,
`erase`, `resize`, `reserve`, `find`, `substr` (a view), `swap` and the
comparison and `+` operators all work on the compact layout. A source that
points into the string is still copied out first, and `clear` and a
move-assignment from an inline value keep the block. `swap` exchanges the
three words, because nothing in the representation points into the object.
The construction from a `string_view` is implicit, as 6b's was: the editor's
aggregates (`pager_candidate{"bin", kind}`) need it, and the runtime's
overloads compiled unchanged with it. Only the tests used an N other than 23;
they now test the fixed inline capacity of 23.

6b's `vector_edit.h` overlapped 6a's additions to `tl::vector`: both had an
`erase_if`, and `insert_at`/`erase_at` did what the `insert`/`erase` members
do. The members stayed, the editor's call sites use them, and `assign` moved
into `tl::vector` as a member. The header is gone.

## Stage 6d: no exceptions, no RTTI, no libc++

lesh's own code builds with `-fno-exceptions -fno-rtti
-fno-threadsafe-statics` (`lesh_options`, so the tests too), and the release
`lesh` binary links with `-nostdlib++`. Vendored code keeps its own flags:
LuaJIT and mimalloc are C.

**The rule for new code.** No `throw`, no `try`/`catch`, no `dynamic_cast`
or `typeid`, and no `operator new` or `delete` in src/. In their place:

- allocation failure is `tl::out_of_memory()`, which writes one line with
  write(2) and aborts; `tl::alloc_or_die` is `tl::alloc` that cannot return
  null;
- one object on the heap is `tl::make<T>(args...)`, placement new over
  `tl::alloc`, and `tl::destroy(p)`; `tl::unique<T>` owns one, as
  `std::unique_ptr<T>` did. A private constructor takes
  `::new (tl::alloc_or_die(sizeof(T))) T(...)` directly (`owned_subtree`,
  `fiber`);
- a polymorphic root names `LESH_TL_CLASS_HEAP` in its body. A virtual
  destructor puts a deleting destructor in the vtable, and that one calls
  `operator delete` whether or not anything ever deletes the object. The macro
  gives the root class-scope `new` and `delete` over `tl::alloc` and
  `tl::free`, and lookup finds them for every class derived from it. A class
  with two such roots names it once more to settle which (`shell_state`).
  These are class members, not a replacement of the global operators;
- a consteval check that must fail the build calls a function declared and
  never defined, as `args.h` already did;
- the clock is `tl::steady_clock` (`leshtl/clock.h`). Its `time_point` is
  `std::chrono::steady_clock::time_point`, and `now()` reads
  `CLOCK_MONOTONIC_RAW`, the source Apple's libc++ reads, through the
  `clock_gettime` lesh already imported. Tests still pass
  `std::chrono::steady_clock::now()` into lesh, and
  `LeshtlClock.AgreesWithTheLibraryClock` holds the two together;
- `std::get` on a variant is `std::get_if`.

A libc++ header that would have thrown (`string_view::substr` past the end,
`optional::value()` on nothing) calls `std::__libcpp_verbose_abort` under
`-fno-exceptions`, and that function is in libc++.dylib. Outside Debug,
`src/leshtl/libcpp_config.h` is force-included and defines
`_LIBCPP_VERBOSE_ABORT(...)` as `__builtin_abort()`, libc++'s documented
customisation point. Nothing ever caught those exceptions, so the process ends
as an uncaught `out_of_range` ended it, without the message. Debug keeps the
library's handler, whose message names the hardening check that fired, and
links libc++ for it. The 336 `substr` call sites stay as they are.

**Lua errors still unwind through C++.** On macOS LuaJIT always raises with
the system unwinder (`LUAJIT_UNWIND_EXTERNAL`), and the frames between a
`luaL_error` and its `pcall` include lesh's `lua_CFunction`s. Under
`-fno-exceptions` clang emits no unwind info for them, the unwinder stops at
the first one, and LuaJIT panics with "unprotected error"
(`LuaRuntime.LeshJitIsTheIdentityAndRefusesACFunction` did). `lesh_options`
therefore passes `-funwind-tables`. Those frames get no landing pads, so a C++
local in a frame that a Lua error crosses is not destroyed. Code that can raise
must hold nothing that needs destroying when it does: the section below gives
the rule, from #361. The `Lua*` suites run clean
under LeakSanitizer. Errors from the C++ API through `pcall`, `require`, the
FFI (`ffi.cdef`, `ffi.C.getpid`, `ffi.new`) and a `lesh.jit` loop were also
checked by hand on the system and the default release builds.

### Lua errors and C++ frames (#361)

`LuaUnwind.AnErrorSkipsTheDestructorsOfTheCFrameItCrosses` shows it: a
`lua_CFunction` that holds an object with a counting destructor and calls
`luaL_error` is popped by `lua_pcall`, or by Lua's own `pcall`, with the count
still at zero. A binding that raises leaks whatever it holds on the heap. A
scope guard it crosses (`alias_hold`, `loop_scope`, the prompt's
`rendering_mark`) is never undone, so the shell state stays wrong after the
error is gone.

The audit covered every `lua_CFunction` in src/lua, the C++ they call, and the
entries the shell, the editor and the prompt engine make into Lua (hooks,
builtins, prompt modules, key bindings, timers, lazy triggers, reactors).
src/ui and src/leshnici call no Lua API of their own. The bindings already
raised before they built anything. The defects were raises nobody wrote:
`lua_getfield`, `lua_setfield` and `lua_getglobal` run `__index` and
`__newindex`, which are Lua code, on tables the user can reach.

| Where | What was alive, or what it crossed | Fix |
|---|---|---|
| `lesh.api.run` (`read_run_spec`) | the blocking run's `run_spec` and `run_outcome`: argv, options and output on the heap | options read raw; the blocking run is phase 2, `key_bindings::run_now`, into a buffer the bindings keep |
| `lesh.api.job` (`jobs::start`) | a child already started; its record then had no handle, and `dispatch` raised outside any pcall when it settled | options read raw; split into `jobs::start` (phase 2, a status) and `push_handle` (phase 3) |
| hook dispatch (`callbacks::on_event`) | the event table refreshed outside the pcall, from the shell's dispatch, on the callbacks' thread | written raw |
| prompt modules (`callbacks::on_render`) | the context's `status` and `arg`, written inside a render (`rendering_mark`) | written raw |
| Lua builtins (`callbacks::on_builtin`) | the builtin table, read inside a command | read raw |
| key bindings (`key_bindings::run_action`) | the invocation's `key` and `count`, from the editor's dispatch | written raw |
| timers (`timers::fire`) | the event's `missed` | written raw |
| lazy loads (`lazy::load`) | `require` via `lua_getglobal` and `package.loaded[module]`, both outside the pcall and inside a command or a hook: the executor's guards, `alias_hold` among them | `require` looked up inside the pcall (a strict-globals error is reported as the load's); `package.loaded` read and written raw |
| `lesh.reload` and `leshper lua reload` (`prelude_undo_begin`, `prelude_undo_end`) | `lesh.api.reload_undo` written with `runtime::reload`'s `journal` on the stack; the journal stayed attached to the key bindings after its frame was gone | read and written raw; the field is gone since #540 |
| job results (`jobs::dispatch`, `push_wait_answer`, `job:wait`) | the handle's environment table, reachable through `debug.getfenv` | read and written raw |
| `push_result`, `register_action` | a `tl::small_string` across a store that can raise | scoped to end before it |
| `lesh.reload` (`reload`), `require`'s searcher (`search_module`) | a `tl::small_string` scoped inside the binding, pushed from inside its scope | phase 2 in `runtime::reload_for_lua` and `runtime::find_module`, which keep the text; phase 3 pushes it from there |
| `lesh.api.lazy_register`, `lesh.api.reactor_register` | `luaL_check*` inside `lazy::add` and `reactors::add` | the checks moved to the binding; both helpers return a status and push nothing |

Raw reads skip an option a metatable would have supplied. That is what the
prelude already checked: it validates options with `next`, which sees raw
fields only.

**The rule for new bindings: three phases.** The bindings take the C ABI's
shape (`src/runtime/abi.h`, the prompt ABI in `src/ui/prompt/abi.h`): a verb
does its C++ work inside, returns a status and never raises. A
`lua_CFunction` is three phases around one such call:

1. **Read and check.** Every `luaL_check*`, `luaL_opt*`, type test and
   refusal (`luaL_error`) runs here, while no C++ object with a destructor
   exists. Arguments are plain values and `lua_tolstring` views.
2. **Call something that cannot raise.** A C ABI verb where one fits, called
   directly (these are internal calls: the binary exports nothing, #356), or a
   `noexcept` C++ helper with the verb's contract: it returns a status, never
   reaches the Lua error path, and every C++ object it makes lives and dies
   inside it. Its first statement is `const no_raise phase_two;`
   (`lua/protected.h`). Where it reads a Lua table it reads raw.
3. **Answer.** Push the results, or raise from the status, with nothing alive
   in the frame. Text the answer needs comes from a buffer the helper's owner
   keeps (`runtime::reload_error`, `key_bindings::run_now`'s outcome), not from
   a local.

Calls that can raise are `lua_error`, `luaL_error`, every `luaL_check*` and
`luaL_opt*`, `lua_call`, every API call that can run a metamethod
(`lua_getfield`, `lua_setfield`, `lua_gettable`, `lua_settable`,
`lua_getglobal`, `lua_setglobal`, `lua_concat`, `lua_equal`, `lua_lessthan`),
and the reactor guard's count hook, which can fire in any Lua code a C
function calls. Phase 2 uses none of them. It reads and writes a table the user
can reach with `raw_get_field`, `raw_set_field`, `lua_rawget` or `lua_rawset`:
every table handed to a handler (an event, a context, an invocation), every
options table, `lesh.api`, `package.loaded` and the globals.

A C++ entry into Lua (the shell, the editor or the prompt engine calling a
handler) follows the same rule around its pcall. Anything outside the pcall is
phase 2: a raise there has no catch frame of its own, and it unwinds to
whatever pcall is further up the C stack, across every shell frame in between,
or ends the process. Every `lua_pcall` and `lua_resume` goes through
`protected_call` and `protected_resume` (`lua/protected.h`).

A pcall and a raise after the cleanup is for the case that cannot be split.
There is one: `lazy::load` runs `require` under its pcall, because looking the
global up is Lua's to do (a strict-globals `__index` is the user's), and its
error is then reported as the load's.

Memory errors are outside the rule. LuaJIT raises them from any call that
allocates, phase 2's `luaL_ref` and phase 3's pushes among them, and lesh
treats running out of memory as fatal (`tl::out_of_memory`).

**What the bindings are now.** Thin wrappers over existing C ABI verbs:
`option_get`, `option_set`, `option_name`, `var_get`, `var_set`, `env_get`,
`env_set`, `alias_get`, `alias_set`, `report` (the `lesh_*` shell verbs);
`key_lookup`, `key_name`, `action_id`, `action_name`, `keymap_id`,
`keymap_name`, `keymap_create`, `keymap_bind`, `keymap_list`, `style_check`,
`style_parse`, `hook_event_id`, `hook_event_name` (the editor's); `prompt_set`
(the prompt ABI's `set_surfaces`); the buffer view's methods (`lesh_buffer_*`,
`lesh_cursor_*`) and the reactor request's (`lesh_request_*`, `lesh_emit_*`).
Phase 2 in an internal `noexcept` helper, no verb fitting: `run`
(`key_bindings::run_now`), `job` (`jobs::start`), `lazy_register`
(`lazy::add`), `reactor_register` (`reactors::add`), `hook_add`,
`builtin_register` and `prompt_module_register` (`callbacks::add_hook`,
`add_builtin`, `add_module`), `timer_start` (`timers::start`),
`action_register` (`key_bindings::register_action`), `async`
(`key_bindings::async`), `lesh.reload` (`runtime::reload_for_lua`), `require`'s
searcher (`runtime::find_module`), and `lesh.cmd`, whose phase 2 is the
executor's `run_eval` under a `no_raise`.

**The mechanical check.** Every state-restoring scope guard in src/ derives
from `unwind_canary::guard` (`substrate/unwind_canary.h`), and so does
`no_raise`. The base counts the guards alive on the current stack. Each fiber
keeps its own count, and `scheduler::run_one_slice` switches to it for the
slice. `protected_call` and `protected_resume` check that the count after the
call equals the count before it. A raise that skipped a guard, or came out of a
phase 2, leaves the count higher, and the process aborts at that pcall with a
message naming #361 (`LuaUnwind.APhaseTwoThatRaisesAborts`). The check is live
wherever `LESH_ASSERT` is (Debug and RelWithDebInfo). In Release the base is
empty and the check compiles to nothing. A new scope guard that restores state
derives from the base, and a new phase-2 helper names a `no_raise`. Heap leaks
are LeakSanitizer's to find: every `LuaUnwind*` case runs clean under
`ctest --preset debug`.

**Thread-safe statics.** src/ starts no thread (ADR-0011). Eleven
translation units had a function-local static with a dynamic initialiser:
`collate.cpp`, `file_palette.cpp`, `signals.cpp`, `builtins.cpp`,
`builtin_printf.cpp`, `executor.cpp`, `fiber/stack.cpp`, `tty.cpp`,
`loop.cpp`, `lua/cache.cpp` and `git_head.cpp` (`prompt_git_cache`). The tests
that start threads drive the history and directory stores, which hold none.
A static that a second thread could reach must be constant-initialised or a
namespace-scope global.

**FlatBuffers' three operators.** `third_party/flatbuffers` is unmodified. Its
`DefaultAllocator` says `new uint8_t[]` and `delete[]`, and `vector_downward`
says `delete allocator_`. A `FlatBufferBuilder` given an allocator of its own
keeps those branches, because the null test is made at run time. So the binary
names `operator new[]`, `operator delete[]` and the sized `operator delete`.
Of the three ways out (patch the vendored header, write the history blob
without the builder, or define the three in lesh), the owner chose the third
(2026-12-19): `src/flatbuffers_operators.cpp` defines exactly those three over
`tl::alloc`, in release only - Debug keeps libc++abi's, which ASan intercepts
to catch `new[]`/`delete` mismatches. They are not exported, so no other image
binds to them and dyld patches nothing. Any other global operator a future
change names (scalar `new`, an aligned form) is a release link error by design:
use `tl::make`. `-lc++abi` left CMAKE_EXE_LINKER_FLAGS on Apple, where
libc++.dylib re-exports it anyway; an explicit `-l` survives
`-dead_strip_dylibs`, so it had kept a load command nothing used. Measured on
the side before the change: `lesh -c true` 22.81 to 22.67 M instructions (min
of 21).

`otool -L` on the release binary:

```
/usr/lib/libSystem.B.dylib
```

`dyld_info -imports` on the system-allocator release build:

| | before (1a4871f) | after |
|---|---:|---:|
| libSystem | 230 | 229 (`_Unwind_Resume` gone, nothing added) |
| libc++ | 4 | 0 |
| libc++abi | 20 | 0 |
| weak-def | 9 | 3 (`__Znam`, `__ZdaPv`, `__ZdlPvm`) |

`nm -gU` still prints nothing.

### Measured

Release, system allocator, base 1a4871f against the stage, both binaries in
one directory, interleaved in random order:

| case | before | after | change |
|---|---:|---:|---:|
| `lesh -c true`, instructions (min of 21) | 23.197 M | 22.796 M | -1.7% |
| `lesh -c true`, wall p10 of 400 | 2.065 ms | 2.052 ms | noise (load 6-12) |
| first prompt on a pty, p10 of 60 | 5.32 ms | 5.31 ms | noise |
| #322 `while` loop, 1M iterations, instructions | 6.9005 G | 6.9254 G | +0.36% |
| #322 function loop, 1M calls, instructions | 8.3214 G | 8.3302 G | +0.11% |
| binary size | 2,464,824 B | 2,355,416 B | -109 KB (-4.4%) |

The binary loses its 25 KB `__gcc_except_tab`, 7.7 KB of `__text` and 5.5 KB
of `__unwind_info`. `__eh_frame` stays the same size; it holds LuaJIT's
interpreter frames.

The `while` loop's extra 25 instructions per iteration come from the source
changes, not the flags: the stage's sources built with the old flags
(exceptions on) measured 6.921 G, and the flags then moved it by 0.1% either
way. The cause is not pinned down.

## Allocator decision

The owner's rule (2026-12-19) was to settle mimalloc against the system
allocator once the containers had moved, on `lesh -c true`: keep mimalloc
only if it cost nothing there. Measured on 2026-12-20, same tree 5352f90, the
default build against `-DLESH_ALLOCATOR=system -DLESH_LUA_ALLOCATOR=luajit`,
interleaved, load about 20-30:

| build | `lesh -c true` instructions (min of 31) | wall p10 of 500 |
|---|---:|---:|
| pre-leshtl (6868121) | 24.16 M | 3.169 ms |
| mimalloc | 23.58 M | 3.173 ms |
| system | 22.76 M | 3.054 ms |

`-c true` never allocates through `tl::alloc`, so the 0.8 M instructions are
the cost of linking mimalloc at all. The two builds were not the same, so
mimalloc was dropped (owner, 2026-12-20).

**What replaced it.**

- `tl::alloc`, `realloc` and `free` are the C library's malloc family in
  every build. The entry point stays, so the heap is still one seam.
  `LESH_ALLOCATOR`, `LESH_TL_MIMALLOC`, `third_party/mimalloc/`, its
  ExternalProject and the `MI_*` flags are gone.
- **The Lua heap is the system malloc behind lesh's hook** (owner,
  2026-12-20). `src/lua/runtime.cpp` creates the state with `lua_newstate`
  and its own `lua_Alloc` over `tl::realloc`/`tl::free`, with the per-block
  2^47 check kept. LuaJIT's lj_alloc keeps what it has mapped, which is the
  memory the hook wins back (the table below and
  `docs/research/startup-profile.md` §6). A new block above 2^47 is released
  and reported as out of memory. A resized block above it is fatal
  (`tl::out_of_memory`), because realloc has already released the old block
  and there is nothing valid to return to Lua. Neither branch is expected to
  run where the hook runs.
- **One Lua heap in every build type.** Debug uses the hook too, so ASan sees
  the same heap release runs, and Debug's `LUAJIT_USE_SYSMALLOC` is gone: no
  state the shell creates goes through `luaL_newstate` any more (only the
  build-time `lesh_embed_bytecode` does). The exception is a
  platform, not a build: aarch64 Linux keeps `luaL_newstate` and lj_alloc,
  because malloc's mmap'd blocks, and ASan's whole heap, sit above 2^47 there.
  `LESH_LUA_ALLOCATOR` is gone.
- `lesh --version` prints the build type only.
- The hook adds no libSystem import: `realloc` and `free` were already
  imported. `malloc_size`, which an in-place rule like mimalloc's would need,
  is not used. `otool -L` still lists libSystem alone.

**The release `lesh_tests` stays in the merge gate.** It was added because
the sanitized gate never ran mimalloc. That reason is gone, but the release
binary still differs from Debug where the gate cannot see: `-nostdlib++`,
the FlatBuffers `operator new[]`/`delete` in `src/flatbuffers_operators.cpp`
(release only), libc++'s verbose abort turned into `__builtin_abort`, and
ThinLTO at O3.

### Measured

Release, three binaries in one directory, interleaved: the base 5352f90's
default (mimalloc) build, its system build (`-DLESH_ALLOCATOR=system
-DLESH_LUA_ALLOCATOR=luajit`), and this stage on top of 5352f90. Load 10-27.
`/usr/bin/time -l` for instructions, maximum RSS and peak footprint (min of
each); the bench's own timings from one run each.

| case | mimalloc | system + lj_alloc | this stage |
|---|---:|---:|---:|
| `lesh -c true`, instructions (min of 21) | 23.559 M | 22.782 M | 22.692 M |
| `lesh -c true`, wall p10 of 500 | 2.190 ms | 2.103 ms | 2.086 ms |
| `lesh_bench reload`: max RSS / peak footprint | 4.41 / 2.77 MB | 14.71 / 13.24 MB | 4.83 / 3.33 MB |
| `lesh_bench reload`: instructions | 321.7 M | 340.9 M | 360.0 M |
| `lesh_bench reload`: reload min / median of 500 | 22.1 / 24.2 µs | 22.8 / 24.0 µs | 22.4 / 25.5 µs |
| `lesh_bench lua`: max RSS / peak footprint | 5.26 / 3.92 MB | 155.2 / 153.6 MB | 5.83 / 4.42 MB |
| `lesh_bench lua`: Lua startup row | 153.2 µs | 183.2 µs | 173.2 µs |
| `lesh_bench lua`: wall (min of 5) | 4.97 s | 4.95 s | 4.95 s |
| #322 `while` loop, 1M iterations, instructions | 6.9254 G | 6.9184 G | 6.9177 G |
| binary size | 2,531,256 B | 2,355,256 B | 2,355,400 B |

The Lua heap keeps the memory win of the startup profile: a reload peaks at
4.8 MB against lj_alloc's 14.7 MB, `lesh_bench lua` at 5.8 MB against
155 MB. What it gives up is instructions on allocation-heavy Lua: the reload
bench runs 5.6% more than lj_alloc and 12% more than mimalloc, within the
noise of its own timings. The shell side is the system build plus the hook's
144 bytes.

## Lazy libSystem (#435)

dyld binds every function a binary names before `main` runs, called or not, at
about 47k instructions each: libSystem re-exports some forty libraries, and
dyld asks them in turn. The release lesh named 209 and `lesh -c true` calls
about 25. Binding was 9.8 of its 21.1 M instructions; everything `main` does
was 0.6 M.

`src/lazy_libsystem.c` defines those functions inside the binary, as stubs. A
stub jumps through a slot in zero-filled memory. An empty slot is filled with
`dlsym(RTLD_NEXT, name)`, and the call goes on with its arguments and `errno` as
they were. The linker prefers an object file's definition to a dylib's, so no
caller changes, and LuaJIT and FlatBuffers are covered too. A filled stub is the
linker's own stub plus one untaken branch. `dlsym` costs about 18k instructions,
less than half of the bind, so functions every run calls are in the list too.

- **What stays imported:** `dlsym` and data: the three `FILE*`s, the stack guard
  and `_tlv_bootstrap`. `environ`, `sys_signame` and the ctype table were data
  too, and lesh reaches them through functions now
  (`src/substrate/environ.h`). `dlsym` replaces #416's walk through
  libdyld's export trie. The whole shell depends on the lookup now, not only
  sound, so it uses the public call.
- **Signal handlers and forked children do not call `dlsym`.** What they call
  is filled ahead of them: resolving `fork` also fills the child's way to its
  exec, `sigaction` what `die_of_sigpipe` calls, and `tcgetattr` or `pipe` what
  the prompt's handlers call. Filling in the parent also keeps each forked
  child from repeating the lookup in its own copy.
- **A name libSystem lacks** used to fail the launch and now fails the first
  call, with a message. `LazyLibsystem.EveryNameIsInLibSystem` looks up the
  whole list.
- **Release on arm64 macOS only.** Debug keeps dyld's binding because the
  sanitizers interpose it. The release `lesh_tests` carries the stubs, so that
  run covers them.
- **A new import** fails `tools/dynamic_surface.py` until its name is added to
  the list.

Rejected: linking libSystem's sub-libraries directly. It saves about as much,
but the binary would name private dylibs, and a symbol Apple moves between them
would stop lesh from launching.

### Function order

`src/lesh.order` lists the functions that a few ordinary scripts and a prompt
reach, and the release link lays them side by side. A page of code first touched is a page
fault of about 6k instructions, and by source file a ten-line script touched 59
pages of code. The linker ignores a name that is gone, so a stale list costs page
faults and nothing else.

`tools/order_file.py` mends the list from the `order` preset's build, a release
build in which each function reports its first call. It used lldb before, which
needs macOS's Developer Mode. The report goes in after inlining, so the two
builds have the same functions, all 7,273 of them. Assembly and thunks report
nothing and keep their places. A thunk's name has its offset in the class: a pointer
added to one base of `shell_state` renamed three that every start calls, and each cost a
page.

Since #418 the constants of a start are laid the same way. `lesh -c true` read
strings from nine pages and tables from eight, and how many of them it hit
changed with the size of anything before them: relinked with 0 to 14 KB of code
that never runs, one source gave 212.6 to 215.9 page faults a start. The tables
are in `src/lesh.order` too. The linker cannot order string literals, so
`src/start_strings.cpp`, written by the same script and first in the link, says
them once more and the linker keeps those copies; a string that ThinLTO shares
between files has a name and stays where it was. Both sections begin a page. The
same relinks give 209.6 to 210.3 faults, and a start 0.5 to 0.9% fewer
instructions.

### Measured

Release, one directory, instructions and maximum RSS, min and median of 300. The
floor is an empty C program.

| | base 262d654 | lazy functions | and data | and order | and preset constant |
|---|---:|---:|---:|---:|---:|
| libSystem imports | 209 | 10 | 6 | 6 | 6 |
| `lesh -c true`, instructions (floor 9.86 M) | 21.09 M | 11.87 M | 11.76 M | 11.60 M | 11.52 M |
| a ten-line script, instructions | 21.96 M | 12.90 M | 12.79 M | 12.56 M | 12.47 M |
| `lesh -c true`, max RSS | 2.50 MB | 2.55 MB | 2.56 MB | 2.12 MB | 2.12 MB |

The last column is `zsh_opt::kLeshPresetFlags`: the lesh preset's option word was
worked out by name, 62 string searches, for each `options` made at startup.
