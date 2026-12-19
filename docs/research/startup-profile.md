# #354 startup profile — lesh -c true and the first prompt

2026-12-19, main 574516f (leshtl stage 1, mimalloc 3.7.2). Measurement only: no source changed in the repo, nothing committed.
Machine: 12 cores, never quiet (load average 5.5–16.7 over the session; each table states its own). Release binaries built in
`scratchpad/startup/{mi,sys,syslua,sym}` with the release preset's flags (Homebrew clang, O3, ThinLTO, `LESH_TRACE_LOGGING=OFF`):

| build | `LESH_ALLOCATOR` | Lua heap |
|---|---|---|
| `mi` (default) | mimalloc | mimalloc (`lua_newstate` hook) |
| `sys` | system | LuaJIT's own lj_alloc |
| `syslua` | system | **system malloc** through the same hook (scratch patch, see §6) |
| `sym` | = `mi`, plus `-g -fno-omit-frame-pointer` | for profiling |

Load-independent counts come from `/usr/bin/time -l` (instructions retired, page reclaims, max RSS, peak footprint), min/p50 of
15–20 runs. Wall time comes from an interleaved `posix_spawn`+`wait4` harness (A B C A B C…, 300–400 runs each, 20 warm-up rounds).
Min and p10 are the estimate. Interactive start is measured under a python `pty`, from fork to the first visible prompt byte. The harness
answers DA1, and the "floor" row (a C program that prints one line) is the harness's own cost.

**Correction to the issue's premise:** lesh `-c true` does not take 12–16 ms here. Release takes **2.2–2.5 ms**, and an interactive
start takes **6.9 ms** including about 3 ms of harness floor.

## 1. `-c true` and a one-line script against other shells

Instructions (min of 20, load-independent) and wall time (ms, 300 interleaved runs, load 11.5 at start and 10.0 at end):

| shell | instr `-c true` | instr 1-line script | max RSS | wall min | p10 | p50 | script p10 |
|---|---|---|---|---|---|---|---|
| `/usr/bin/true` (process floor) | 9.39 M | – | 1.0 MB | 1.16 | 1.22 | 1.36 | – |
| dash | 10.15 M | 10.44 M | 1.2 MB | 1.46 | 1.59 | 1.76 | 1.63 |
| **lesh (mimalloc)** | **24.85 M** | 25.10 M | 2.2 MB | 2.38 | 2.52 | 2.69 | 2.62 |
| **lesh (system)** | **24.15 M** | 24.49 M | 2.2 MB | 2.29 | 2.43 | 2.66 | 2.47 |
| lesh (system, Lua on malloc) | 24.21 M | – | 2.2 MB | 2.12 | 2.26 | 2.41 | – |
| zsh -f | 19.78 M | 19.87 M | 2.7 MB | 3.22 | 3.36 | 3.63 | 3.36 |
| fish -N (Homebrew) | 38.25 M | 38.63 M | 4.6 MB | 4.41 | 4.57 | 4.87 | 4.59 |
| bash --norc (Homebrew 5.x) | 59.74 M | 60.07 M | 6.7 MB | 4.80 | 5.16 | 5.55 | 5.11 |

lesh is faster than zsh, fish and bash but takes about 1 ms longer than dash. A second interleaved round (load 9.5) put all
four lesh builds and two byte-copies at p10 2.24–2.28 ms. The differences between lesh builds in the first round are noise, about
±0.15 ms at this load. The mimalloc build costs +0.7 M instructions, which is its 19 extra libSystem imports (§2).

## 2. Where lesh's `-c true` goes

The process floor (`/usr/bin/true`, an OS binary that dyld loads from a prebuilt closure) is 9.4 M instructions. The rest:

| step | instructions | wall (p10 delta) | how it was established |
|---|---|---|---|
| a non-OS executable (JustInTimeLoader) linking libc++ | +2.3 M | +0.33 ms | empty C / empty C++ (iostream) binaries: 11.3 M / 11.7 M |
| **dyld binding lesh's 237 libSystem imports** | **+11.2 M** | **+0.56 ms** | a C program that imports exactly lesh's 237 libSystem symbols: 22.5 M, 1.99 ms p10 |
| libc++ (53) and libc++abi (25) imports | +1.3 M | ~0.06 ms | the same test per library: +0.8 M, +0.5 M |
| weak-def coalescing (14 exported C++ inline variables make lesh `WEAK_DEFINES`) | +0.6 M | ~0.03 ms | relinked with `-exported_symbols_list /dev/null`: 24.45 → 23.76 M |
| static initialisers (`__init_offsets`: **2 entries**, the LTO-merged `_GLOBAL__sub_I_file_palette.cpp` and `_GLOBAL__sub_I_loop.cpp`) | ~0.1 M | <0.01 ms | `DYLD_INSERT` shim: rusage instructions at the shim's constructor and at main's first `printf` |
| TLV (`__thread_bss` is 165 KB: coreutils `format_buffer` 64 K, `io_buffer` ~64 K, log `t_record` 32 K) | ~0.2 M | – | not instantiated on `-c true` (lldb: only `_tlv_exit` fires) |
| **main → exit** (parse, `shell_state`, parse/run `true`, teardown) | **~0.5 M** | **<0.1 ms** | `lesh -c true` minus `lesh --version` (24.35 M) |

**The headline:** about 98% of lesh's `-c true` happens before `main`. Half of the total, about 11 M instructions and 0.56 ms, is
dyld resolving lesh's libSystem imports at about **47 k instructions each**, linear in their number (1/30/100/237 imports measured:
11.5/13.0/15.8/22.5 M). Every libSystem symbol is resolved through libSystem's ~45 re-exported sub-libraries, and dyld4 binds all of
them eagerly. `-no_fixup_chains` (classic lazy binding) did not help (22.3 M). dash and zsh avoid the cost because they are OS
binaries with prebuilt loaders. Homebrew bash and fish pay it too.

Who imports the 237: LuaJIT alone imports 80 (libm, stdio, dlopen, unwinder), mimalloc alone 19 plus 13 shared with LuaJIT, and lesh
itself about 125. So `-c true` pays about 3.8 M instructions (≈0.2 ms) to bind LuaJIT even though it never creates a Lua state.

**Fixups:** 3,856 rebases and 567 binds (chained). 339 distinct targets: 25 weak-def-coalesce, 277 libSystem, 200 libc++abi and 65 libc++
fixup sites. Rebases cost little. **Binary:** 2.8 MB (`__TEXT` 2.16 MB, `__DATA_CONST` 96 KB, `__DATA` 192 KB, `__LINKEDIT` 576 KB).
`strip -x` (−0.5 MB) changed nothing, and padding a test binary with 2.2 MB of `__TEXT` cost +0.2 M. Size does not matter here.
**Page faults:** 320 reclaims, 4 faults (dash 234/1, true 224/0). **dyld statistics:** `DYLD_PRINT_STATISTICS(_DETAILS)` prints nothing on
this macOS (Darwin 27). `DYLD_PRINT_LOADERS` works and confirms "using JustInTimeLoader" for lesh.

**main → first command** (lldb breakpoints from `main` on, the `sym` build):
- **No Lua state.** `luaL_newstate`/`lua_newstate` are never hit. `-c` reads no rc, no init.lua and no history file: there are no `open` calls at all.
  `lua_check_console` still calls `locations::from_environment()` (getenv, XDG strings), about 1.7% of the post-constructor samples.
- **mimalloc is not reached.** A regex breakpoint over all 194 `mi_*` locations got 0 hits, and `MIMALLOC_SHOW_STATS=1 MIMALLOC_VERBOSE=1`
  prints nothing. The arena's first block is not a `tl::alloc` call on this path, so the "arena first block not heap-allocated" candidate has
  nothing to save on `-c true`. The `-DMI_PRIM_HAS_PROCESS_ATTACH=1` lazy init works as intended.
- 173 `malloc` / 170 `free` calls, of which ~165 are in `shell_state::shell_state()`, which imports the 68-variable environment into an
  `unordered_map<string, variable>`. Also 31 `sigaction` queries (`signal_state` asks every signal its disposition), 2 `stat` (`names_current_directory`)
  and 6 `getenv`. Together about 0.5 M instructions.

## 3. Instructions by function (sampling, 2000× `lesh -c true`)

`xctrace` needs a full Xcode (not installed), and `dtrace`/`dtruss` need root (no sudo). `sample` attaches too late for a 2 ms process,
and when attached to a suspended spawn its dyld notifications distort the result. **What worked:** a `DYLD_INSERT_LIBRARIES` sampler
(`scratchpad/tools/prof_shim.c`). `ITIMER_PROF` runs at 20 µs, and the handler records PC+LR plus a frame-pointer walk. Each process dumps
its samples at exit. lesh frames are symbolicated with `atos`, and dyld frames with `atos -o /usr/lib/dyld`.
Limitation: the timer starts at the shim's constructor, so kernel exec and dyld's mapping/binding before it are invisible. Those are
covered by the instruction counts in §2.

10,957 samples over 2000 runs. Inclusive time, of the part after the shim's constructor:

| % | function |
|---|---|
| 61.6 | `main` |
| 38.3 | dyld `prepare` tail: `ExternallyViewableState::generateAtlas` (34%, dyld's own bookkeeping) |
| 22.6 | `shell_state::shell_state()`: env import into `unordered_map` (12.3% `__hash_table::emplace` + `operator new` 12.6%), `getenv` 7.4%, `names_current_directory` → `stat` 3.8%, `signal_state` → `sigaction` 1.4% |
| 17.2 | `parse_invocation` → `zsh_opt::row` (16.2% self): `preset_flags(emulation)` evaluated at run time, 20 binary searches by string over the 191-row table |
| 11.4 | `run_input` (lexer 3.2%, parser 1.6%, `build_argv`, executor) |
| 4.9 | `zsh_opt::emulation_named` (main, `started_as(argv[0])`) |
| 3.8 | the 2 static initialisers (`file_palette` 1.3%, `loop` 0.6%) |
| 1.7 | `lua::locations::from_environment` |
| 1.2 | `regex_cache::~regex_cache` (teardown) |

These shares describe a slice worth about 1–1.5 M instructions. Taken together, lesh's own code is ≈ 2–5% of `-c true`.

## 4. Interactive start to the first prompt

The same pty harness, 150 interleaved runs, the owner's environment (27 `PATH` directories, 2,868 entries), and `XDG_DATA/STATE/CACHE_HOME`
pointed at scratch (with a copy of the owner's 10 KB history). The owner's `init.lua` came from a **read-only copy** in a temp
`XDG_CONFIG_HOME`; the original was never touched. No `~/.leshrc` exists.

| ms to first prompt byte (load 8.6→10.5) | min | p10 | p50 | p90 |
|---|---|---|---|---|
| floor: C printf (harness cost) | 2.96 | 3.67 | 4.41 | 8.94 |
| lesh mimalloc, no init.lua | 6.63 | 7.21 | 8.76 | 18.0 |
| lesh mimalloc, init.lua | 6.73 | 7.18 | 8.64 | 18.6 |
| lesh system (lj_alloc), no init.lua | 6.24 | 6.84 | 8.43 | 17.5 |
| lesh system (lj_alloc), init.lua | 6.57 | 6.91 | 8.75 | 19.0 |
| zsh -f -i | 5.31 | 5.65 | 6.99 | 15.5 |
| fish -N -i | 6.20 | 6.65 | 8.31 | 18.5 |

A second round at lower load (6.2) gave: floor 2.92 p10, lesh with init.lua 6.93, **the same with `PATH=/usr/bin:/bin` 5.74, with
`PATH=/nonexistent` 5.15**, `TZ=UTC` 6.80, and zsh -f 5.40. init.lua adds ≈0.1 ms (noise level). Instructions, start → `exit`: lesh 63.5 M
without init.lua and 68.2 M with it, against zsh -f 113 M. lesh retires fewer instructions than zsh but waits on more syscalls.

Profile (400 runs × 2 configurations with the sampler, `scratchpad/startup/prof_i_xdg_*.txt`), inclusive CPU after the constructor:

| % | where |
|---|---|
| **47.7** | `session::refresh_prompt` → **`directory_cache::warm_path`** (session.cpp:1107). Runs **before the first render**: for each of the 27 `PATH` dirs it does `opendir`/`readdir` (`__getdirentries64` 18%), `file_watch::add_directory` (`open` per dir, 15.8%) and `settle` → `lstat` (14%). |
| **14.0** | **`ttyname(STDIN_FILENO)`** in `run_interactive` (`logging.tty`). macOS's `ttyname` → `devname_r` scans `/dev` (367 entries), measured at **0.55 ms**. `fcntl(fd, F_GETPATH)` returns the same `/dev/ttysNNN` in <1 µs. |
| 8.3 | `apply_history_settings` → first `localtime_r` → `tzset`/`tzload` + `notify_register_tz`: **0.23 ms** measured |
| 5.3 | `history::store::open` (+ `directory_store::open` 2.4%, `map_tier1` 1.8%) |
| ~4 | `~session` / `~directory_cache` / `store::flush` (exit, after the prompt) |
| 1.7 | `terminal::enter_raw`, `tcsetattr`, `tcgetpgrp` |

Estimated split of lesh's ≈4.0 ms above the floor (owner's `PATH`, p10): `PATH` warm **≈1.8 ms**, `ttyname` **≈0.55 ms**, the `-c` path
common to every start ≈1.1 ms (of which binding ≈0.6), tz ≈0.2 ms, and the rest (history, terminal, Lua state ≈0.15 ms per
`lesh_bench lua` "startup") ≈0.35 ms. Without the first two, lesh would reach its prompt in ≈4.6 ms, ahead of zsh -f (5.4).

## 5. Ranked fix list

| # | fix | saves (`-c true`) | saves (interactive) | notes |
|---|---|---|---|---|
| 1 | **Warm `PATH` after the first prompt is written** (move `_directories.warm_path` out of `refresh_prompt`'s first call: run it on the next loop turn or idle, or listing-on-demand as `path_has_command` already does for uncached dirs) | 0 | **≈1.8 ms** (≈26% of the start; scales with `PATH`) | measured directly: 27 dirs → `/usr/bin:/bin` −1.2 ms, → none −1.8 ms |
| 2 | **Replace `ttyname()` with `fcntl(fd, F_GETPATH)`**, or compute it only when the log file actually opens | 0 | **≈0.55 ms** | microbenchmark under a pty: 538–849 µs vs <1 µs |
| 3 | **Cut dyld's bind cost.** (a) Link the libSystem sub-libraries directly (`$SDK/usr/lib/system/*.tbd` + `-dead_strip_dylibs`): measured **−6.0 M**, and with (c) **−9.7 M (−39%) and 2.30 → 1.82 ms p10**. (b) Fewer imported symbols: ~47 k instr each, so each one removed saves ~2.5 µs. (c) `-Wl,-exported_symbols_list,/dev/null` drops `WEAK_DEFINES` and the 649 exports | (a+c) **≈0.48 ms, 9.7 M instr**; (b) ≈2.5 µs/symbol; (c) 0.6 M / ~0.03 ms | same | (a) binds to private dylib install names. If Apple ever moves a symbol between sub-libraries, lesh **fails to launch** ("symbol not found"), so it needs an owner decision and a CI check. (c) is risk-free. |
| 4 | **LuaJIT as a dlopen'ed dylib**, loaded on first Lua use | ≈3.8 M, ≈0.2 ms (its 80 private imports, plus 13 shared) | ≈0 (paid at load instead) | structural; interactive always creates Lua today |
| 5 | Defer the first `localtime_r` / tz load (history settings) until a timestamp is needed | 0 | ≈0.2 ms | |
| 6 | Defer `history::store::open` (+ directory store) to after the first prompt | 0 | ≈0.1–0.2 ms (5–8% of samples) | |
| 7 | Static tables: `preset_flags(emulation)` as a `constexpr std::array` indexed by emulation (kills the 20 run-time `row()` lookups), `emulation_named` once | ≈0.1–0.2 M, <0.01 ms | same | largest lesh-code hot spot on `-c`, but small |
| 8 | Environment import without per-variable `std::string` + node (arena or views into `environ`) | ≈0.1–0.2 M (~150 mallocs) | same | |
| 9 | mimalloc features: lesh already uses lazy init, and `-c` never reaches it. Its only startup cost is its 19 private libSystem imports and 16 KB more `__DATA` | 0.7 M measured (mi vs sys), ~0.04 ms | same | `MI_STAT=0`/no-OS-tag builds would not change the import list much; nothing to gain |
| 10 | Static initialisers: 2 entries, ~0.1 M | <0.01 ms | | not worth touching |
| 11 | `-dead_strip`: already done by LTO (24.45 → 24.47 M, no change) | 0 | 0 | |
| 12 | Lazy `signal_state` query (31 `sigaction`) | ~2 µs | | not worth it |
| – | "arena's first block not heap-allocated so mimalloc never initialises" | **0**: `-c true` never reaches `tl::alloc`/`mi_*` | | already true |
| – | "lazy Lua state for `-c`/scripts" | **0**: `-c` and scripts create no Lua state | | already true; the remaining cost is fix 4 |

## 6. Lua heap: LuaJIT lj_alloc vs mimalloc vs system malloc (owner's addition)

`LESH_LUA_ALLOCATOR` cannot express "system malloc" today: it offers mimalloc (hook) or luajit (no hook). The scratch copy
`scratchpad/startup/src-syslua` (a `git archive` of HEAD, never touching the repo) patches `src/lua/runtime.cpp`. `lua_mimalloc` keeps
its exact shape and its per-block 2^47 check, with `mi_malloc`/`mi_free`/`mi_usable_size` → `malloc`/`free`/`malloc_size`. CMake
defines `LESH_LUA_MIMALLOC` unconditionally, and the build uses `-DLESH_ALLOCATOR=system -DLESH_LUA_ALLOCATOR=luajit`. `nm` confirms
`_malloc_size` imported and no `_mi_malloc`.

| | mimalloc Lua (`mi`) | lj_alloc (`sys`) | **system malloc (`syslua`)** |
|---|---|---|---|
| `lesh -c true` instr / wall p10 | 24.85 M / 2.26 ms | 24.15 M / 2.24 ms | 24.21 M / 2.24 ms (no Lua on this path) |
| interactive + init.lua: wall p10 | 7.18 ms | 6.91 ms | 7.04 ms (noise ±0.15) |
| interactive + init.lua: instr start→exit | 67.9 M | 67.2 M | 68.5–72.6 M |
| interactive + init.lua: max RSS / footprint at prompt | 4.95 MB / 2.73 MB | 4.38 MB / 2.26 MB | 4.54 MB / 2.41 MB |
| `lesh_bench reload`: reload min/median | 23.2 / 28.2–29.8 µs | 24.3 / 28.7 µs | 24.2 / 29.2 µs |
| `lesh_bench reload`: warm startup load | 101 µs | 111–115 µs | 113 µs |
| `lesh_bench reload`: **max RSS / peak** | 4.7 / 3.1 MB | **13.7 / 12.3 MB** | **4.2 / 2.7 MB** |
| `lesh_bench reload`: instructions | 347–351 M | 356–360 M | 374–377 M |
| `lesh_bench lua`: Lua startup row | 147–148 µs | 176–179 µs | 162–167 µs |
| `lesh_bench lua`: **max RSS / peak** | 6.2 / 4.3 MB | **148.0 / 146.4 MB** | **6.0 / 4.3 MB** |
| Lua-heavy start (init.lua + 20× 20k-table churn): wall p10 | **30.5 ms** | 33.8 ms | 34.5 ms |
| Lua-heavy start: instructions | 430–450 M | 459–485 M | 548–572 M |
| Lua-heavy start: max RSS | 12.3–13.2 MB | 11.1–12.6 MB | 13.0–14.4 MB |
| Lua-heavy start: **footprint at prompt** | 10.7–12.0 MB (8.6 MB mimalloc arena) | 10.4–10.7 MB (6.8 MB lj_alloc) | 10.8–12.2 MB (9.4 MB malloc small) |

**Answer: yes.** System malloc behind the existing hook keeps all of mimalloc's memory win, and vendors nothing. Reload max RSS is
4.2 MB (mimalloc 4.7, lj_alloc 13.7), and `lesh_bench lua` is 6.0 MB (mimalloc 6.2, lj_alloc 148). The win comes from routing Lua's
heap through a general allocator that returns freed blocks, not from mimalloc itself. What system malloc gives up is speed on
allocation-heavy Lua. The 20×20k churn takes +13% wall over mimalloc (about the same as lj_alloc) and +25–30% instructions. A plain
small init.lua and reload show no difference beyond noise. After the heavy churn, none of the three heaps hands memory back by the time
the prompt appears (10–12 MB footprint for all three).

## Method notes and artefacts

Everything is under `scratchpad/startup/`: the builds, `exp/` (relinked variants `lesh_noexp`, `lesh_dstrip`, `lesh_direct`,
`lesh_direct2`, `lesh_strip`), `prof_report.txt` (the `-c` profile) and `prof_i_xdg_{empty,init}.txt` (interactive). The harnesses are in
`scratchpad/tools/`: `counts.py` (time -l), `wall.py` (interleaved spawn), `pty_bench.py`, `pty_exit.py`, `pty_fp.py`, `prof_shim.c`,
`agg.py`, `mark_shim.c`/`mark2.c` (rusage at constructor/main), and the bind-cost test programs `n{1,30,100,237}.c` and `b_*.c`.
Every loop ran under `ulimit -u (procs+64)` on release binaries only. No `run-test.sh` was run, `./build/*` was not touched, and
no background job was left running.
