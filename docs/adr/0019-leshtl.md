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

**The allocator is a build parameter.**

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
default build (CLAUDE.md, "Measuring").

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
