# #354 startup profile: `lesh -c true` and the first prompt

2026-12-25, main 5fe22133 and the three fixes of #354 on top of it. This replaces the profile of 2026-12-19
(main 574516f); its numbers are the "19 Dec" rows below, measured again today with the same harness.

Release builds (Homebrew clang, O3, ThinLTO), all run from paths of the same length. 12 cores, never quiet: the load
average is given with each table. Instructions, system calls and page faults come from `proc_pid_rusage` and
`proc_pidinfo` and do not depend on the load. Wall time is interleaved (A B C A B C) in milliseconds, p10 and p50.
Every shell ran under `env -i` with an empty HOME, in a git worktree.

## 1. `-c true` and a one-line script

200 runs, load 25. The fixes of 25 December do not change this path.

| shell | instructions | system calls | page faults | wall p10 | p50 | script, instructions | script p10 |
|---|---|---|---|---|---|---|---|
| dash | 8.7 M | 140 | 140 | 1.28 | 1.41 | 9.0 M | 1.24 |
| **lesh** | **11.4 M** | **157** | **218** | **1.70** | **1.90** | **12.1 M** | **1.74** |
| lesh, 19 Dec | 23.2 M | 162 | 227 | 2.29 | 2.46 | 23.5 M | 2.27 |
| zsh -f | 17.9 M | 252 | 260 | 2.84 | 3.04 | 18.1 M | 2.87 |
| fish -N | 36.1 M | 278 | 419 | 4.03 | 4.27 | 36.5 M | 4.06 |
| bash --norc | 60.7 M | 380 | 577 | 5.67 | 5.98 | 61.1 M | 5.76 |

System calls are counted at a `read` that waits on a pipe. The script column is `x=1; echo "hello $x"`, which fish
refuses, so its row times an error message.

Where the 11.4 M go (200 runs, load 8):

| step | instructions | wall p10 |
|---|---|---|
| an empty C program that Homebrew or a user built | 9.5 M | 1.30 |
| to `main` and back, `lesh --version` | +0.9 M | +0.12 |
| `main` to the end of `true` | +1.0 M | +0.08 |

An empty program costs 9.5 M, so lesh's own share is 1.9 M. macOS starts its own dash faster than any program it did
not ship.

## 2. The first prompt

From the start of the process to the first visible byte, on a pty, 150 runs, load 12 to 8. "Key" is when a key typed at
that moment is on the screen. dash is close to the floor of the harness.

| shell | instructions | system calls | page faults | prompt p10 | p50 | key p10 |
|---|---|---|---|---|---|---|
| dash -i | 11.1 M | 166 | 248 | 2.55 | 3.09 | 2.57 |
| **lesh, no config** | **16.0 M** | **260** | **387** | **3.25** | **3.73** | **3.82** |
| lesh, main before the fixes | 17.9 M | 292 | 431 | 4.39 | 5.06 | 4.99 |
| lesh, 19 Dec | 52.7 M | 727 | 400 | 6.01 | 6.62 | 6.07 |
| zsh -f -i | 28.5 M | 697 | 374 | 5.46 | 5.97 | 5.47 |
| bash --norc -i | 64.6 M | 470 | 716 | 7.74 | 8.39 | 7.77 |
| fish -N -i | 103.5 M | 1707 | 723 | 31.7 | 36.7 | 31.7 |
| **lesh, the owner's init.lua** | **21.2 M** | **321** | **483** | **3.69** | **4.16** | **4.25** |
| the same, before the fixes | 26.7 M | 431 | 530 | 5.18 | 5.61 | 5.75 |
| **lesh, a small init.lua that both read** | **20.3 M** | **308** | **472** | **3.49** | **3.87** | **4.05** |
| the same, before the fixes | 25.8 M | 419 | 525 | 4.91 | 5.28 | 5.47 |
| the same, 19 Dec | 57.9 M | 818 | 476 | 6.18 | 6.59 | 6.26 |

The two modules that init.lua requires (`directories`, `fun`) were empty stand-ins, so the owner's own start costs what
they cost on top. The lesh of 19 December stops with an error in that init.lua, so it has no row for it.

fish took 6.7 ms with the harness of 19 December. Something in this one makes it wait, and nobody has looked at what, so
do not compare its row.

CPU time between `main` and the prompt, from a sampler (600 runs of each, 200 us timer with a random first tick):

| step | no config | the owner's init.lua |
|---|---|---|
| parse the arguments, build the shell state, import the environment | 95 us | 178 us |
| the editor: 326 actions, 11 keymaps, the panels | 126 us | 148 us |
| Lua state, lesh's own Lua part, `init.lua` and its two modules from the cache | - | 539 us |
| the prompt text, git's HEAD included | 12 us | 213 us |
| job control, raw mode, terminal questions, the first frame | 63 us | 128 us |

The two columns come from two runs, and the second had the higher load, so compare within a column.

After the prompt, before the first key can be read: opening the history, 0.14 ms. Then one directory of `$PATH` at a
time, with a look at the keyboard after each one. The largest here, `/opt/homebrew/bin`, takes 0.4 ms, and that is
what "key" waits for in the table. All of it is over 1.4 ms of CPU time after the prompt.

## 3. What moved startup since 19 December

Builds in between, prompt without a config, 60 runs, load 18 to 14:

| build | instructions | system calls | p10 | what it was |
|---|---|---|---|---|
| 574516f, 19 Dec | 52.0 M | 729 | 5.65 | |
| 90c05e7d, 19 Dec | 26.2 M | 250 | 3.66 | #356: `$PATH` read after the prompt, no `ttyname`, time zone and history later |
| 20300b04, 23 Dec | 16.0 M | 248 | 3.00 | #435: libSystem bound on first call, no mimalloc |
| a033c110, 24 Dec | 16.1 M | 248 | 3.06 | |
| **ea9d3feb, 24 Dec** | 17.9 M | 280 | **4.27** | **#467: `$USERNAME` became a computed parameter** |
| 7c1ab7ee, 24 Dec | 17.9 M | 292 | 4.21 | 12 calls more, 26 with the git prompt; no difference in time |
| 5fe22133, 25 Dec | 18.0 M | 292 | 4.17 | |
| with the fixes | 16.0 M | 260 | 3.15 | |

ea9d3feb is the one regression. `lesh -c true` did not move in it, or in anything after 20300b04 (11.3 to 11.4 M).
In 7c1ab7ee some of the 12 calls fill the lazy stubs a signal handler needs (#472), and with the git prompt the rest
is the mount table and the walk that keep the prompt off a dead network disk (#474).

## 4. What was fixed on 25 December

| fix | before | after |
|---|---|---|
| **`$USERNAME` is asked once, and only for a prompt with an `n` in it.** Every prompt drawn asked `getpwuid`, which asks another process and waits. | 4.81 ms, 17.9 M, 292 calls | 3.63 ms, 16.2 M, 260 calls |
| **The git prompt sets its watch from the second prompt in a directory.** The first read HEAD, set a watch on each file and directory, and read it all again. | 4.06 ms, 24.7 M, 399 calls | 3.87 ms, 21.0 M, 321 calls |
| **The order file covers the prompt.** `tools/order_file.py` runs lesh at a pty too. | 524 faults, 25.0 M | 486 faults, 24.7 M; no difference in time |

The first pair is without a config and the other two are with the owner's init.lua. 200 runs each (150 for the first),
p10, load 9 to 19. The second prompt in a git directory pays for the watch the first one no longer sets, about 0.5 ms
of CPU time in a linked worktree, once per `cd`.

`%n` was also wrong: it printed `0 name`, because `$SECONDS` was written over the first bytes of the name.

Tried and dropped, because nothing could be measured: room for the keymaps and the action table reserved at once, and
the Lua collector stopped while init.lua runs.

## 5. What is left

| what | about | why it is still there |
|---|---|---|
| lesh's own Lua part, `prelude.lua`, loads whole at the first `lesh.` in a config | 0.1 ms | 101 KB of source now, 57 KB on 19 December. Loading it in parts means splitting the file |
| 326 actions and 11 keymaps built at each start, the vi ones too | 0.12 ms | they could be constant tables, or built on first use; `bindkey -l` and Lua read them |
| three files read for init.lua and its two modules | 0.14 ms | one cache file for the whole config would do; a design question |
| git's HEAD, 4 files in a linked worktree | 0.18 ms | the prompt shows it; drawing first and filling it in would repaint |
| a key typed in the first 1.4 ms waits for one `$PATH` directory | up to 0.4 ms | nobody types that fast, and a key typed before the prompt waits for the history only |
| binding libSystem | 0 | 6 imports are left |

### Looked at again on 26 December

Main aad0a4bf, 400 runs each, load 4 to 6, in a linked worktree. The owner's init.lua now has its two real modules.

| prompt | instructions | system calls | page faults | p10 | p50 | CPU time |
|---|---|---|---|---|---|---|
| no config, main | 16.18 M | 259 | 395 | 2.74 | 2.97 | 1.66 |
| no config, with the changes below | 15.13 M | 259 | 387 | 2.62 | 2.89 | 1.54 |
| the owner's init.lua, main | 21.74 M | 312 | 494 | 3.40 | 3.68 | 2.31 |
| the owner's init.lua, with the changes below | 20.75 M | 312 | 480 | 3.28 | 3.55 | 2.18 |

What changed: lesh's own actions are constant tables, and a default keymap is filled when it is first asked for.
Together they save 1.0 M instructions and about 0.1 ms. The order file now covers `require`, `lesh.action`,
`lesh.builtin`, `lesh.lazy` and `lesh.reactor`: 7 to 10 page faults fewer with a config, no difference in time.
`-c true` did not move. Main had not grown since 49d2145b by more than 0.1 M instructions and 5 to 8 page faults.

The rest of the list above, measured with throwaway builds and not built:

| what | the most it could save | why not |
|---|---|---|
| `prelude.lua` in parts | with the owner's init.lua 0.04 ms, 0.6 M, 14 page faults; a config of one alias pays 0.18 ms for the whole file | the owner's config uses most of it, and the sections share their local helpers |
| one cache file for init.lua and its modules | 0.07 ms, 12 system calls (the two modules pasted into init.lua) | a design question |
| a private heap for Lua, never freed | 0.05 ms, 0.6 M | it keeps what a config throws away |
| git's HEAD in a linked worktree | 0.06 to 0.08 ms over a plain repository | it is opening and reading the files git keeps there |
| the built-in panels | under 0.01 ms | |

## 6. Lua heap, measured 2026-12-19

mimalloc has been removed since (ADR-0019). This is the measurement the decision rests on.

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

## 7. Method

The harness is one C program with three modes: `run` (spawn, wait, `proc_pid_rusage` on the process before it is
reaped), `hold` (the same counters while the shell waits in `read`) and `pty` (`forkpty`, 40 by 120, answers DA1 and the
cursor question, and looks for the first byte that is not part of an escape sequence). The sampler is an inserted
library with `ITIMER_PROF`. It writes to a shared file, so a killed shell keeps its samples, and only samples from before the
prompt's own time are counted. A fixed first tick hits the same places in every run and names the wrong functions,
which is why it is random. A timer under 100 us slows the shell tenfold.
