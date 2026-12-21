# Never fork: what lesh can take from fish, ksh93 and the platforms

Design study, 2026-12-21, for the owner goal of the same day: lesh never forks.
Shell code (functions, builtins, blocks, `( )`, `$( )`, every pipeline stage)
runs in the lesh process; external commands start with `posix_spawn`. The study
also covers the owner's follow-ups: fibers only (with a thread pool as a
measured escape hatch) against fish's threads, io_uring as a Linux backend,
a layered scope chain against ksh93's undo log for state
isolation, a frequency count over real scripts, and running common utilities
in-process so that their `exec` goes away as well.

**Scope of the chain** (owner, 2026-12-21): `( )`, `$( )`, pipelines
(including in-process stages), spawning externals, and exec in place (#306,
#420). **`&` jobs are a separate track** for later. What was found about them
is in section 10 and stays out of the phase order and the first ticket.

Nothing in lesh was built or changed. The probes and timings in section 4 used
`build/release/lesh` (never the debug binary) and system/Homebrew shells, with
`ulimit -u` set to the user's current process count plus 64. (A literal
`ulimit -u 64` fails every spawn on this machine: the limit counts all of the
user's ~410 processes.)

Pinned sources (all citations are `file:line` at these commits):

| Source | Commit / version | Base URL |
|---|---|---|
| fish 4.x | `c2fefc1f` (master after 4.10.0) | https://github.com/fish-shell/fish-shell/blob/c2fefc1f349dd0131b9f32b61dd6cc15dcbfe83c/ |
| ksh 93u+m | `09f79137` (dev) | https://github.com/ksh93/ksh/blob/09f7913735eef875bd8267c9a3121dc2022043bf/ |
| zsh | `9f2a94f1` | https://github.com/zsh-users/zsh/blob/9f2a94f1a97441a55382926b33c4ffc47bb68d7a/ |
| glibc | `glibc-2.40` | https://github.com/bminor/glibc/blob/glibc-2.40/ |
| Linux | `v6.12` | https://github.com/torvalds/linux/blob/v6.12/ |
| XNU | `f6217f89` (main) | https://github.com/apple-oss-distributions/xnu/blob/f6217f891ac0bb64f3d375211650a4c1ff8ca1ea/ |
| macOS man pages | installed SDK, `man posix_spawnattr_setflags`, `man posix_spawn_file_actions_addclose` | `MacOSX.sdk/usr/include/{spawn.h,sys/spawn.h}` |

The ksh93 mechanisms are already in
[ksh93-virtual-subshells.md](ksh93-virtual-subshells.md) and are only
summarised here.

---

## Summary

- **No other shell already does this, but every part has been built
  somewhere.** fish runs shell code in-process but never runs two pieces of
  shell code at once, and it has no `( )`. ksh93 runs `( )` and `$( )` in a
  layer but forks every pipeline stage except the last. zsh forks everything
  except the last stage. The design in section 7 combines them: posix_spawn
  with platform tricks for externals, ksh93's undo layer for sequential
  isolation, buffered pure-builtin stages from fish and #352, in-process
  utilities from ksh's libcmd, and lesh fibers for the rare case where
  stages really are concurrent. zsh's semantics stay on top.
- **What real scripts do** (section 3, 497 distinct scripts on this machine):
  the commonest forking shapes are `$(external)` (1131, already fork-free since
  #290), **a pipeline inside `$( )` (730) or at top level (621)**, and then
  `$( )` of shell code: functions (373 single calls, 499 bodies that call
  one), multi-command bodies (550), and `( )` (363, 156 of them with `cd`).
  Background jobs are rare (27, only 8 of them shell code). `sed` alone appears
  711 times as a pipeline stage or `$( )` command.
- **The first ticket is the pipeline lane** (section 8): a pipeline whose
  stages are externals and #291-pure builtins (`echo`, `printf`, ...) runs
  with no fork, both at top level and as the whole body of a `$( )`. External
  stages are spawned with their pipe ends in file actions. A pure builtin
  stage runs in the shell into an `output_sink`, and its bytes reach the next
  stage the way a #352 here-string does. This needs no layer, no fibers and no
  threads. In the bench, `x=$(echo a | grep a)` costs 5.5 ms in lesh today
  against 2.4 ms in fish, which already runs that shape this way.
- **Every interactive foreground command can be spawned.** On macOS:
  `POSIX_SPAWN_START_SUSPENDED` plus `POSIX_SPAWN_SETPGROUP`, consume the
  initial stop report, `tcsetpgrp`, then `SIGCONT`. Probed in a pty: the child
  is the foreground group before its first instruction. On Linux:
  `posix_spawn_file_actions_addtcsetpgrp_np` (glibc ≥ 2.35), or ksh93u+m's own
  `clone(CLONE_VM|CLONE_VFORK)`. fish forks for this case because of the race
  (`exec.rs:453-480`), and ksh93u+m forks for it on macOS
  (`spawnveg.c:363-376`).
- **State isolation: keep the undo log for sequential scopes, and use the
  owner's layered scope chain only for concurrent stages** (section 6.4).
  lesh's `local` (#285) already keeps the innermost binding in the one table
  and moves hidden bindings to an undo list. "A subshell is a frame where
  every write is local" is that same list with copy instead of move. Reads,
  the hot path, stay one hash lookup. A chain gives O(1) leave and free
  snapshots, but every read walks the layers. Its real advantage is the
  snapshot that concurrent stages need, so that is where it belongs.
  There, the owner's "every stage its own layer, commit the last" matches
  zsh in every probed edge case under three rules (6.4.1):
  - commit before `exit`/`return`/`break` propagates;
  - commit on an interrupt as well;
  - a trap that runs mid-pipeline runs in the last stage's layer.
- **Fibers only, with no thread on the main path** (6.3, 6.6). Every
  blocking point parks on the reactor: `O_NONBLOCK` pipes and ttys, kqueue
  `EVFILT_PROC` or pidfd/SIGCHLD for children, and timers. What cannot park
  falls back to a lazy fork of that stage, which is today's behaviour:
  regular files on network filesystems, a CPU-bound non-last stage over
  budget, and Lua blocking calls. Local regular-file I/O and `stat` are
  accepted as blocking, as zsh accepts them in its own process. A thread
  pool is only an escape hatch that measurement would have to justify.
  io_uring (6.7) is a later, Linux-only, lazily probed backend that removes
  most of the remaining blocking.
- **Pools are cheap, but they are not phases** (6.5). A pooled fiber stack
  saves ~2 µs (measured 4.3 µs fresh against 2.3 µs pooled). The environ
  cache already exists (#288). Each pool ships with the phase that needs it.
- **What stays a process no matter what**: a script run as a new shell
  (#330: `$$` is its own), and ksh93's process-level triggers (a trap on a
  real signal, `ulimit`, `exec -a`). For those, the choice is a lazy `fork`
  (which can carry a running fiber) or spawn-self (#132, which cannot). That
  choice belongs to the owner. Jobs (section 10) add their own residue.

---

## 1. Where lesh forks today

All in `src/runtime/executor.cpp` at `0dd3190`.

| Site | What forks | Already avoided when |
|---|---|---|
| `spawn` fork lane, `:5060-5080`; `spawn_lane_fits` `:5229-5250` | an external simple command | no tty (`:5239`), default fds, no `command_not_found_handler`, redirections fit (`:5320-`) - i.e. scripts, `-c`, `$( )`, `&` bodies (#290) |
| `run_pipeline`, `:8303-8450` (fork at `:8343`) | **every stage**, builtins included; an external stage then execs in the forked child | never |
| `capture`, `:9001-9050` | `$( )` | one external spawned onto the capture pipe, one pure builtin into an `output_sink` (`capture_without_fork` `:8752`, list `:8859-8875`), `$(<file)` (#296) |
| `run_subshell`, `:4752-4790` | `( )` | the last thing a child runs (#306, `:4753-4766`) |
| `run_async`, `:4694-4745` | `cmd &` / `{ } &` (a subshell, then exec in place) | `a \| b &` forks its stages directly (#307) |
| process substitution, `:9195-9240` | `<( )`, `>( )`, `=( )` | never |
| multios writers, `start_writers` `:1546-1585`; `fork_command_from_writers` `:1698` | one writer process per extra target | never (the comment at `:1546-1553` says why: a builtin's write blocks the whole process) |
| `script_host.h` (#330) | a lesh script runs in a forked child with no exec | n/a: it is the fork that #330 kept |

The spawn lane's attributes are already fish's: `SETSIGDEF | SETSIGMASK`,
plus `SETPGROUP` when groups form (`:5466-5477`).

---

## 2. How the other shells avoid processes

### 2.1 fish: shell code in-process, one piece at a time

- **A job is a loop over its processes**, started left to right with one pipe
  in flight (`exec.rs:131-196`). Functions and blocks (`:1054-1110`) and
  builtins (`:1187-1205`) **run to completion on the main thread** before the
  next stage starts. fish never runs two pieces of shell code concurrently.
- **Deadlock avoidance is buffering, not concurrency.** A shell-code stage that
  is not last writes into an `IoBufferfill` (`exec.rs:1318-1327`,
  `piped_output_needs_buffering = !p.is_last_in_job && !is_deferred_run`): a
  pipe whose read end is non-blocking and drained by the **fd monitor**
  (`io.rs:301-349`, `:472-503`). That is one background thread running
  `select` over every registered fd (`fd_monitor.rs:211-300`), started on
  first use and exiting after 256 ms with nothing to watch (`fd_monitor.rs`,
  in `run`, `Duration::from_millis(256)`). The buffer has no limit by
  default (`IoBufferfill::create` passes limit 0, `io.rs:317-319`).
- **The buffered bytes are then written out by a thread pool.**
  `run_internal_process` hands outdata/errdata to `exec_thread_pool()`
  (`exec.rs:536-643`), which is `ThreadPool::new(1, usize::MAX)`, "unbounded
  queue because otherwise we risk deadlock" (`exec.rs:71-80`). Idle workers
  leave after 500 ms (`threads/threads.rs:22-24`). When the stage completes,
  the thread calls `InternalProc::mark_exited`, which posts
  `Topic::InternalExit` (`proc.rs:239-270`). The reaper waits on that topic
  alongside SIGCHLD (`proc.rs:1214-1320`). The reader's separate iothread
  pool has at most 16 threads (`reader/iothreads.rs:11-32`).
- **The deferred process** (`exec.rs:1362-1387`). The last shell-code stage
  that pipes into an external is started *after* that external. It then
  writes straight into the pipe with no buffer, so
  `for i in 1 2 3; echo $i; sleep 1; end | cat` streams. Probed: the lines
  arrived at 0.0, 0.3 and 0.7 s.
- **Status.** `Job::statuses` builds `pipestatus` from per-process statuses
  (`proc.rs:896-916`). A shell-code stage's status is set when it returns
  (`exec.rs:1081-1089`). A stage killed by SIGINT/SIGQUIT cancels the job
  group (`exec.rs:1084-1088`, `job_group.rs:123`).
- **Signals and job control.** Externals get `SETSIGDEF` of
  `SIGNALS_TO_DEFAULT` and a computed mask (`fork_exec/spawn.rs:117-138`).
  posix_spawn is refused when the job wants the terminal: "To avoid the race
  between the caller calling tcsetpgrp() and the client checking the
  foreground process group, we don't use posix_spawn if we're going to
  foreground the process" (`exec.rs:453-480`). The forked child takes the
  terminal itself (`fork_exec/postfork.rs:134-188`). In a background job
  without job control, fish **blocks** SIGINT and SIGQUIT in the child's
  mask; it does not ignore them (`fork_exec/mod.rs:12-24`, fish #6828).
- **What fish does not have to do.** It has no `( )` and no subshell
  isolation. Its command substitution shares the parser's state (variables set
  inside `(...)` are visible after it). So fish never meets the question of
  whether two stages mutating state are isolated from each other.
- **The price, probed on fish 4.x from Homebrew:**
  - `function y; while true; echo y; end; end; y | read -l x` never returns,
    because the first stage must finish before the second starts. Killed by
    `alarm 3`.
  - `y | head -n1` prints `y` and then never returns, because the in-process
    stage ignores the dead pipe. Killed by `alarm 5`.

  lesh must do better on both: #233 already makes leshnici builtins end on a
  dead pipe the way externals do.

### 2.2 ksh93u+m: a layer, and lazy forks

From [ksh93-virtual-subshells.md](ksh93-virtual-subshells.md):

- `( )` and `$( )` run in-process over save-on-first-write records. cwd comes
  back with `fchdir`, fds with dup-to-≥10 saves (sections a.1, a.2).
- The body **forks lazily, mid-body**, on a short trigger list (section b):
  `( )` at an interactive prompt (for Ctrl-Z), `-m` scripts, a `cd` that
  cannot be undone, `trap` on a real signal, a trapped signal arriving,
  `ulimit`, `exec -a`, `builtin`, `alias`/`unalias`, some `typeset` attribute
  changes, `${ ...; }` inside a layer, and two fd-1 workarounds inside a
  comsub. Not triggers: `&`, `exec cmd`, EXIT traps, `cd`, `umask`, `set -o`,
  function definitions.
- **Pipelines**: every stage but the last forks, builtins included. The last
  stage runs in the shell (section a.6).
- **Spawning**: `spawnveg` (`src/lib/libast/comp/spawnveg.c`). On Linux it
  uses `clone(CLONE_VM|CLONE_VFORK|SIGCHLD)` on a 64 KB stack array
  (`:91-175`), and the child does `setpgid` and **`tcsetpgrp`** before
  `execve` (`setup_child`, `:41-62`). That is ksh's answer to fish's race.
  Without `clone`, any terminal handover goes to `spawnveg_slow`, which forks
  (`:363-376`). **So on macOS ksh93u+m forks for every interactive foreground
  command.**

### 2.2.1 What went wrong in ksh93 (att/ast#480, 2018)

The ksh maintainers debated removing virtual subshells because of the bugs.
They kept them, and the remedy they settled on was the one above: fork lazily
and conservatively whenever a layer changes something hard to undo. The bugs
in that thread are test cases for lesh's layer:

- **att/ast#73: `unset -f` and redefining a function in `( )` were silently
  ignored**, so the wrong code ran. `(unset -f ls; ls "$@")` recursed forever.
  Functions, traps and aliases changed inside a layer must be undone exactly,
  or trigger the fork.
- **SIGPIPE goes to the shell.** In `ksh -c '(echo foo); echo done >&2' | :`
  the in-process `echo` took SIGPIPE in the main shell, and `done` never
  printed. lesh prints `done` today, because `( )` forks. When `( )` becomes
  a layer, a builtin writing to a dead pipe must fail that layer, not kill
  the shell.
- **Resource limits leak.** In `ksh -c 'ulimit -t 1; (while :; do :; done);
  echo done'` the whole shell was killed. ksh forks on `ulimit` inside a
  layer; lesh's trigger list keeps it.
- **The subshell counter.** `${.sh.subshell}` counted virtual levels but reset
  to 0 in a forked child. lesh has neither `$ZSH_SUBSHELL` nor
  `$BASH_SUBSHELL` yet (both expand empty, 2026-12-22); when they land they
  must count the same in both lanes, and the equivalence suites check it.

The thread also has numbers and two ideas:

- **Benchmarks.** `for ((i=0;i<50000;i++)) { a=$(echo x); }`: ksh 0.94 s
  (virtual), ksh `${ echo x; }` 0.40 s, bash 50 s (fork), bash with
  `/bin/echo` 127 s (fork+exec). And the recursive `fib 20`, written with
  `$( )` (21,890 subshells): ksh 0.69 s, dash 15.7 s, zsh 18.9 s, bash 29.9 s.
  Both are extra yardstick cases on the release binary only, under
  `ulimit -u` (fib nests 20 deep; see CLAUDE.md on the debug binary).
- **Counters.** ksh exposes `${.sh.stats.subshell}`, `.forks` and `.spawns`.
  The same three counters in lesh would let a test assert "this ran with no
  fork" directly, without dtrace.
- **`${ cmd; }`**, a command substitution with no subshell at all, exists in
  ksh93, mksh and bash 5.3 (with `${| cmd; }`), and not in zsh. lesh answers
  `bad substitution` today. It is POSIX/bash parity, so it ranks after the
  zsh work.

### 2.3 zsh and bash, for contrast

- zsh forks a builtin or function that has an `output` (a non-last stage), and
  forks an external unless it is the last stage with no traps or files
  pending. The last stage of a pipeline runs in the current shell
  (`Src/exec.c:3776-3790`, `execpline2` `:2106-2133`). `$( )` always forks
  (`getoutput` → `zfork`, `:4881`).
- bash forks every stage. `shopt -s lastpipe` runs the last stage in the shell
  when job control is off (bash manual, "The Shopt Builtin").

---

## 3. What real scripts do

**Corpus.** Read-only, every file under `/usr/bin`, `/usr/sbin`,
`/usr/libexec`, `/opt/homebrew/{bin,sbin,Library,Cellar,share,etc}`,
`/Library/Developer/CommandLineTools/usr`, `/etc` and `/usr/share/zsh` whose
first line is a `sh`/`bash`/`zsh`/`ksh`/`dash` shebang, or that ends in
`.sh`/`.bash`/`.zsh`. Files were deduplicated by content, which left **497
scripts**. The 1191 zsh function files under `/usr/share/zsh/5.9/functions`
(nearly all completion functions) are counted separately. No home directory
was read.

**Method and error bars.** A regex scanner, not lesh's parser: lesh has `-n`
but no tree dump. It strips comments and here-doc bodies, matches `$( )` with
paren balancing and backquotes, splits on `; && || & |` and newlines, removes
case patterns, and classifies each first word against a builtin list and the
functions defined in the same file. Known errors are below. Read the counts
as ±25%; the ranking of the top rows holds within that margin.

- Over-count: case patterns it missed, and zsh glob qualifiers.
- Under-count: a `$( )` inside a here-doc.
- `$VAR` used as a command word is "dynamic", not external.

**Static counts are not run counts.** A `$( )` inside a loop runs many times.
The corpus is also biased towards autoconf scripts (`config.guess`,
`config.sub`, libtool) and git's completion and test scripts. The scanner and
corpus list are in the session scratchpad and are not kept.

### 3.1 Frequency table (497 scripts)

| Construct | Count | Files | Forks in lesh today |
|---|---:|---:|---|
| `$( )` total | 3169 | 335 | |
| - single external | 1131 | | 0 (spawn, #290) |
| - one pipeline | 730 | | 1 + one per stage |
| -- of which contains a builtin/function stage (mostly `echo "$x" \| sed`) | 580 | | |
| -- all external | 150 | | |
| - multi-command body | 550 | | 1+ |
| - body calls a function (any shape) | 499 | | 1+ |
| - single function call | 373 | | 1 |
| - single builtin | 219 | | 0 if on the #291 list, else 1 |
| - builtin-only body (any shape) | 280 | | 1 unless one #291 builtin |
| - `$(<file)` | 2 (zsh fns: 128) | | 0 (#296) |
| Pipeline at top level | 621 | 141 | one per stage |
| - all external | 290 | | |
| - builtin stage first / last / middle | 139 / 32 / 4 | | |
| - function stage first / last / middle | 21 / 5 / 7 | | |
| - 2 / 3 / 4+ stages | 411 / 99 / 111 | | |
| `( )` subshell | 363 (145 in one git test file) | 87 | 1 (0 if it is a child's last act, #306) |
| - contains `cd` | 156 | | |
| - no external inside | 48 | | |
| - piped into / backgrounded | 34 / 5 | | |
| - `exec` redirection inside | 1 | | |
| `&` job | 27 | 9 | 1 |
| - external / shell code | 19 / 8 | | |
| - files that read `$!` / `wait` / `kill` | 3 / 4 / 3 | | |
| `trap` | 122 | 55 | |
| `eval` present | | 55 | |

zsh function files (1191): `$( )` 1105, of which 434 are builtin-only and 128
are `$(<file)`. Their pipeline and `( )` counts are polluted by pattern syntax
and are left out.

### 3.2 External utilities as pipeline stages and in `$( )` (497 scripts)

| Utility | Total | In pipe / in `$( )` | Top flags |
|---|---:|---|---|
| sed | 711 | 109 / 602 | `-e` 516, `-n` 104, `-ne` 14, `-E` 5 |
| git | 281 | 8 / 273 | `--verify`, `-C`, `--count` (not replaceable) |
| grep | 234 | 115 / 119 | `-v` 26, `-e` 16, `-h` 16, `-q` 9, `-E` 6 |
| uname | 107 | 15 / 92 | `-p` 43, `-s` 14, `-m` 14, `-r` 6 |
| tr | 101 | 23 / 78 | `-d` 24, `-s` 2 |
| expr | 99 | 0 / 99 | |
| dirname | 92 | 0 / 92 | |
| cat | 78 | 25 / 53 | none |
| basename | 65 | 0 / 65 | |
| cut | 63 | 6 / 57 | `-d` + `-f1/-f2/-f3` |
| sort | 60 | 24 / 36 | `-k` 39, `-u` 7, `-t` 7 |
| mktemp | 55 | 1 / 54 | `-d` 28, `-t` 8 |
| awk | 46 | 3 / 43 | `-F` (too large to replace) |
| head | 40 | 5 / 35 | `-n` 28, `-1` 7 |
| egrep | 37 | 20 / 17 | `-v` 11 |
| ls | 36 | 0 / 36 | `-1`, `-ld` |
| tput | 35 | 0 / 35 | |
| id | 31 | 0 / 31 | `-u` 14, `-g` 7, `-un` 4 |
| wc | ~19 | | `-l`, `-c` |

Builtins used as pipeline stages: `echo` 97, `printf` 11, `[[` 11, `:` 9,
`.` 8, `eval` 6, `read` 6. **`echo`/`printf` are the non-last builtin stage
almost always.** These are exactly the #291 pure builtins.

---

## 4. Measured costs

### 4.1 Per-shell loop timings

Each loop body ran 300 times. The figure is per iteration in µs, wall clock,
best of two runs, with startup amortised. Subtract the `empty` row for the
body's own cost. **The machine was loaded by parallel agents**: absolute
values are about 1.5-2x those of ksh93-virtual-subshells.md section 7 on the
same machine. Compare within a row, not across studies.

| Body | lesh | zsh | bash | dash | ksh 93u+ | fish |
|---|---:|---:|---:|---:|---:|---:|
| empty loop | 69 | 82 | 89 | 82 | 77 | 160 |
| `x=$(echo a)` | 70 | 1181 | 1291 | 1567 | 129 | 239 |
| `x=$(echo a; echo b)` | 1582 | 1368 | 1256 | 919 | 136 | 239 |
| `x=$(f)` (f echoes) | 1204 | 1110 | 1553 | 1406 | 137 | 252 |
| `x=$(/usr/bin/true)` | 2896 | 4157 | 5573 | 3225 | 3792 | 2622 |
| `(cd /tmp; :)` | 1024 | 1097 | 1069 | 826 | 80 | n/a |
| `/usr/bin/true` | 1556 | 3006 | 3726 | 3093 | 3072 | 1836 |
| `/usr/bin/true & wait` | 2674 | 5164 | 3059 | 2857 | 2730 | 1806 |
| `/bin/echo a \| grep -q a` | 3771 | 4087 | 3981 | 3776 | 4280 | 2868 |
| `echo a \| grep -q a` | 4215 | 4238 | 4076 | 3909 | 4163 | 2789 |
| `f \| g` (both functions) | 1377 | 1028 | 1615 | 1347 | 982 | 150 |
| `x=$(echo a \| grep a)` | 5522 | 6128 | 7098 | 5697 | 4106 | 2443 |
| `x=$(echo a \| /usr/bin/head -n 1)` | 4806 | 4743 | 4120 | 4283 | 3565 | 3997 |
| same, leshnici `head` (`set -o leshnici`) | 2718 | | | | | |

How to read the table:

- **A fork of lesh costs about 1 ms here** (`(cd /tmp; :)` 1024 − 69). A
  spawn plus exec of a small binary costs about 1.5 ms (`/usr/bin/true` in
  lesh's spawn lane). A fork plus exec in the other shells costs about 3 ms.
- **In-process shell-code stages cost almost nothing**: fish's `f | g` is
  about 0 above its loop, against about 1.0-1.5 ms per fork everywhere else.
- **Avoiding a utility's exec saves about 2 ms per use** under this load:
  4806 against 2718 for `head`. In lesh the builtin stage still forks today,
  so after the pipeline lane the saving is the whole spawn.

### 4.2 Primitives, C probe

The probe was `cc -O2`, run sequentially. Its numbers are noisier than the
shell loops; two runs are shown.

| Primitive | Run 1 | Run 2 |
|---|---:|---:|
| `posix_spawn` + wait, `/usr/bin/true` | 1266 µs | 2079 µs |
| `fork` + `execve` + wait | 2099 µs | 2896 µs |
| `pthread_create` + `pthread_join` | 58 µs | 19 µs |
| `pipe` + 2 `close` | 1.0 µs | 0.7 µs |
| fiber switch (ADR-0011, `tick()` with one yielding fiber) | 17-21 ns | |

### 4.3 Behaviour probes on this machine

- **`POSIX_SPAWN_START_SUSPENDED | POSIX_SPAWN_SETPGROUP`** (run under
  `script`, so in a pty). The child's group exists at once. `waitpid(pid,
  WUNTRACED)` reports it as stopped **with `WSTOPSIG` 0**, so it cannot be
  mistaken for a real SIGSTOP. After `tcsetpgrp(tty, pid)` and
  `kill(pid, SIGCONT)`, the child saw `pgid == tpgid` and `stty size`
  succeeded, which means it owned the terminal from its first instruction.
  The shell then took the terminal back.
- **SIG_IGN survives `posix_spawn`**: a child `sh` spawned while the parent
  ignored SIGINT survived `kill -INT $$`. This matches the man page for
  `POSIX_SPAWN_SETSIGDEF`.
- **Blocked and ignored on macOS**: block SIGINT with `pthread_sigmask`, set
  SIG_IGN, `kill(getpid(), SIGINT)`, restore the handler, unblock. Result:
  `sigpending` showed nothing and the handler never ran. **The signal was
  discarded at generation.**

---

## 5. Externals with no fork, case by case

| Case | Today | macOS | Linux | Residue |
|---|---|---|---|---|
| Script / `-c` / `$( )` simple command | spawn (#290) | done | done | `command_not_found_handler` is shell code: runs in a layer once one exists |
| **Interactive foreground** (terminal handover, stop-signal reset) | fork (`spawn_lane_fits:5233-5240`) | `START_SUSPENDED + SETPGROUP`; consume the `WSTOPSIG==0` report; `tcsetpgrp`; `SIGCONT`. SETSIGDEF resets the ignored TSTP/TTIN/TTOU too (man page: caught *or ignored* signals in the sigdefault set). | glibc ≥ 2.35 `posix_spawn_file_actions_addtcsetpgrp_np`: the child runs `tcsetpgrp` with every signal blocked (`spawni.c:273-279`, mask restored at `:289`). Or a `clone(CLONE_VM\|CLONE_VFORK)` helper as in ksh (`spawnveg.c:137-175`). | `reap` (WUNTRACED) must swallow exactly the first stop; one extra SIGCHLD (CLD_STOPPED) per command. On musl or older glibc: the clone helper. |
| Interactive pipeline of externals | fork per stage | spawn the leader suspended, `tcsetpgrp`, spawn the rest with `SETPGROUP` joining it, then `SIGCONT` the leader | `addtcsetpgrp_np` on the leader only | fish's EPERM retry for joining a group (`postfork.rs:89-130`) applies |
| Pipeline stage (script) | fork, then exec in the child | `posix_spawn_file_actions_adddup2` of the pipe ends onto 0/1, `SETPGROUP` join | same | `spawn_lane_fits:5244` refuses moved fds today; with file actions the order "pipe first, then the command's own redirections" (fish `exec.rs:1231-1257`) has to be kept |
| Last command of `-c` or a script (#420) | spawn + wait | `execve` in place under #306's rules: nothing can run after it, no EXIT trap, not interactive | same | none: no process is created at all |
| `cmd` with `n<file` landing on fd n (self-dup) | refused (fish refuses too, `exec.rs:465-475`) | `posix_spawn_file_actions_addinherit_np` clears CLOEXEC | POSIX.1-2024 `adddup2(fd, fd)` clears FD_CLOEXEC; check the glibc version before relying on it | or keep the redirection in-process, as #290 already does |
| `(cd d; cmd)` from a layer | fork + exec in place (#306) | the layer did a real `chdir`, so the spawn inherits it; or `posix_spawn_file_actions_addfchdir` (macOS 10.15+, renamed in 26) | `addfchdir_np` (glibc 2.29) | none |
| Leaked fds | CLOEXEC discipline | `POSIX_SPAWN_CLOEXEC_DEFAULT` + `addinherit_np` (Apple) | `addclosefrom_np` (glibc 2.34) | #132's CLOEXEC audit is still needed |
| Process substitution `<(ext)` | fork | spawn the external onto a pipe; the shell keeps the other end | same | a shell-code body is an in-process stage (section 6) |
| multios writer | fork | an in-process copy loop on a fiber, parked on `await_writable` (section 6) | same | a writer to a regular file on NFS falls back to fork (6.3) |
| lesh script (#330) | fork, no exec | **not removable**: a script is a new process (`$$`, `ps`, `kill $$`). The alternative is spawning lesh itself (an exec, about 1 ms more) | same | irreducible |

**The irreducible fallback list** (jobs aside, section 10): a lesh script run
as a new shell, and ksh93's triggers that act on the process (`ulimit`, a trap
on a real signal, `exec -a`). Every case where a terminal is handed over is
solvable on both platforms.

---

## 6. In-process stages: fibers, with fork as the fallback

### 6.1 One fd table

The process has one fd 0 and one fd 1, so two in-process stages cannot each
own them. Every builtin that runs as a stage must read and write through
per-stage stream objects, never through raw 0/1. fish's `IoStreams` do this
(`exec.rs:1112-1184`), and so does ksh's sfio. lesh has half of it already:
`output_sink` (`src/runtime/output_sink.h:20`, #291) on the output side.
`read` (`read_byte`) and every leshnici builtin read fd 0 directly. Externals
spawned from a stage get the stage's ends through `adddup2`.

### 6.2 Fast path: pure stages need no concurrency

A #291-pure builtin (`echo`, `printf`, `print`, `pwd`, `test`, `true`,
`false`, `:`) has bounded output and no side effects. Run it into an
`output_sink`, then hand the bytes to the next stage the way #352 hands a
here-string. `input_holding` (`executor.cpp:1246-`) fills a pipe up to
64 KiB, or else an unlinked temp file, before the consumer starts. So
`echo "$x" | sed ...` becomes `sed ... <<< "$x"` and needs no writer, no
thread and no fiber.

This covers the dominant shapes in section 3: 580 `$( )` bodies and 139
pipelines whose first stage is a builtin.

The semantics change is narrow. The builtin finishes before the consumer
starts, and if the consumer exits early the builtin's pipestatus entry is 0
rather than 141.

### 6.3 Concurrent shell-code stages (`f | g`, `while read ... done` mid-pipe)

These are rare (33 function stages and 4 builtin middle stages in the corpus),
but they are where the model is decided.

- **Fibers** (ADR-0011's scheduler). One fiber per in-process stage. Two
  in-process stages talk through an in-memory bounded `fiber::queue` with no
  kernel pipe, so they cost no syscalls and a full queue parks the writer
  (backpressure). A kernel fd is used only where a stage meets an external.
  There it is non-blocking, and the stage parks on a new `await_writable`
  next to #209's `await_readable`.
  - **Deadlock rule**: no in-process stage may make a blocking syscall on an
    fd whose peer is another in-process stage. With channels this cannot
    happen.
  - `f | head -1`: when the reader ends, the writer's next put fails, and the
    stage ends as an external would on SIGPIPE (#233's seam). fish does not
    do this (2.1).
  - **Cost**: 17-21 ns per switch. A stack is 512 KB reserved and committed on
    touch, with a guard page (`src/fiber/stack.h:36`). Spawn cost is an
    `mmap` plus an `mprotect`, a few µs (an estimate, not measured).
- **Threads** (a fish-shaped variant where stages are threads). `shell_state`,
  the arena and the Lua state are single-threaded, so every stage would need
  locking or a copy. A thread costs 19-58 µs to create (4.2) and 512 KB of
  stack. **Rejected for shell code**: ADR-0011 removed exactly this machinery
  (about 2,100 lines).
- **Fibers only (owner direction, 2026-12-21).** Every blocking point becomes
  non-blocking and parks on lesh's reactor, which is the loop's `poll` today
  and could become kqueue/epoll. Threads cost creation, stacks, scheduling and
  signal-mask discipline (10.1 shows the mask problem is real). So there is
  **no thread on the main path**. What cannot be made to park falls back to
  **a lazy fork of that stage**, which is today's behaviour, not to a
  thread. The table lists every blocking point found, with its frequency in
  the 497-script corpus.

| Blocking point | Made to park how | Fallback when it cannot | Corpus frequency |
|---|---|---|---|
| pipe / tty / socket read or write | `O_NONBLOCK` + `await_readable` (#209) / a new `await_writable` | none needed | `read` 187 in 87 files; `\| while read` 28; every stage writing into a pipe |
| in-process ↔ in-process data | `fiber::queue` channel, no fd | none needed | every concurrent stage pair |
| a child exiting (`wait`, the foreground wait) | **macOS**: kqueue `EVFILT_PROC`/`NOTE_EXIT` per pid; **Linux**: `pidfd_open` (5.3+) polled for readable, or the SIGCHLD self-pipe lesh already has (ADR-0011: "the wake is the SIGCHLD byte") | none: the SIGCHLD path already works | `wait` 23 in 13 files, plus every foreground external |
| `sleep`, `read -t`, `TMOUT`, `tail -f` re-checks | reactor timer: `await_deadline` (#217) | none needed | `sleep N` 27 in 20 files |
| **regular-file read/write** (`done < file`, `cat file`, `>> log`, a leshnici builtin on a file) | **cannot**: `O_NONBLOCK` has no effect on regular files, and `poll`/kqueue always report them ready (ADR-0011, "Background threads"). Local disk with a warm page cache is effectively instant | **accept the block** when the file is local (it is what zsh does in its own process); for a file on a network filesystem (`fstatfs` → `nfs`/`smbfs`/`afpfs`/`fuse`), **fork the stage**. Measured cost of the check: one `fstatfs` per open | `done < file` 22 in 13 files; leshnici builtins on files; redirections everywhere (mostly `>/dev/null`) |
| `open` of a FIFO, a tty or a device | FIFO: `open(O_NONBLOCK)` for reading returns at once; for writing it fails with ENXIO until a reader exists, so retry on a timer | fork the stage if it opens a FIFO for writing with no reader | `mkfifo` 6 in 3 files |
| `flock`/`fcntl` locks | `F_SETLK` (non-blocking) plus a timer retry | fork the stage | `flock` 6 in 2 files (an external there, so never in-process) |
| directory and metadata calls: glob, `stat`, `cd`, `[ -f ]`, hashing PATH | cannot (no async `stat`/`readdir` on macOS; Linux io_uring only) | **accept**: instant on local disk; on NFS it blocks every shell the same way | glob in `for` 69 in 46 files; `[ ]` tests everywhere |
| user/host lookups: `~user`, `getpwnam` for prompts and completion, Open Directory/LDAP | cannot | accept; it is cached, and `~user` appeared 0 times in the corpus | 0 |
| **CPU-bound shell code** (`while :; do …; done \| g`, arithmetic loops) | cooperative yield at every command boundary (`on_command_boundary`, ADR-0011's ledger line); the 50 ms debug watchdog finds regressions | **fork the stage** when a stage runs more than a budget (say 50 ms) without blocking, if it is a *non-last* stage; parallelism then returns. A last stage keeps running in the shell, as in zsh | not countable statically; `$(( ))` loops are rare in the corpus |
| **blocking calls inside Lua or a C extension** (`io.read`, `os.execute`, `socket`, a builtin doing `system()`) | only through lesh's async Lua API, which parks the fiber | **declare the dormancy** (ADR-0011's accepted ledger line) or, for a stage known to call into Lua, fork it (the static scan sees a Lua builtin or function name) | not in the corpus (system scripts do not use lesh Lua) |
| `fsync`, history append | not on the execution path | ADR-0011's one admitted background thread, if it is ever built | n/a |
| huge `write` into a slow consumer | `await_writable` | none | |

  **A thread pool is an optional escape hatch, not a component.** It appears
  only if measurement shows a blocking class that is common and slow:
  regular-file I/O on network homes is the likely candidate. If it is ever
  built, it follows ADR-0011's admitted-thread rule: inputs by copy, no shell
  state, caught signals blocked, never forks, and Lua never on it. fish needs
  pools (1..∞ for output, `exec.rs:76-78`; 1..16 for the reader,
  `iothreads.rs:11-12`) because it writes buffered output with threads. lesh
  writes through a fiber that parks.
- **Signals.** In-process stages live in the shell's process group, not the
  job's. Ctrl-C reaches the job's externals from the tty, and the shell sees
  its own SIGINT through the self-pipe. It then cancels every stage fiber of
  the foreground job at its next cooperation point, as fish's
  `cancel_with_signal` does (`exec.rs:1084-1088`). Ctrl-Z stops only the
  externals: when `reap` reports any external of the job stopped, the job's
  fibers park, and `fg` unparks them. This is the same parking #331's owner
  decision (1) chose for an interactive `( )`.
- **Status.** Each stage has a status slot. `pipestatus` is the array of
  slots, `pipefail` takes the rightmost non-zero, and `$?` is the last
  stage's status, which is computed in the shell (zsh). Nothing changes
  relative to the fork lane except where the numbers come from.
- **Non-interactive shells have no scheduler** (ADR-0011: "A non-interactive
  shell constructs no scheduler, no stack and no channel"). Concurrent stages
  in scripts need one built lazily at the first concurrent stage. That is an
  ADR amendment.

### 6.4 State isolation: layered scope chain, undo log, or persistent maps

Three uses need isolation:

- `( )` and `$( )` run in-process; they nest in time.
- A function's `local`s; also nested.
- A non-last pipeline stage that runs **concurrently** with the last one. zsh's
  rule (#331 owner decision 3, #399) is that only the last stage runs in the
  current shell, so a non-last stage must see the state as it was at pipeline
  start while the last stage writes the shell.

**What lesh has today.** `local` is **shallow binding with an undo list**
(#285, `shell_state.h:414-452`, records `:2123-2141`). The one `_vars`
`name_table` always holds the innermost binding, so "a read is the one hash
lookup it always was and nothing on the lookup or assignment path knows scopes
exist". `make_local` *moves* the hidden binding onto `_shadowed`, and
`leave_function_scope` puts the records back and re-runs the write hooks
(PATH, OPTIND, FUNCNEST, history). This is ksh93's save-on-first-write in all
but name. The ksh study's d.1 table already plans the subshell layer as "a
subshell mark on the same list", with copy instead of move, an O(1)
already-saved stamp, and the 42 write sites funnelled.

**The owner's candidate: a layered scope chain** (JS prototype chain,
overlayfs). Entering `( )`, `$( )` or a stage pushes an empty layer. Reads walk
from the top to the base, writes and `unset` tombstones land in the top layer,
and leaving drops the layer.

Analysis of the chain:

- **Read cost.** A read walks every layer that may hold the name. Two remedies
  make it nearly free:
  - **Skip empty layers**: a per-layer count. Most `$( )` bodies write
    nothing, so most layers stay empty.
  - **A per-name override count in the base entry**: one 16-bit field in the
    `variable`'s padding, bumped when any layer first writes the name. A
    read whose base entry says 0 is the one lookup it is today. Only names a
    live layer wrote pay the walk.

  Depth is shallow in practice. Nesting deeper than 2 (`$( )` inside `( )`
  inside a function `$( )`) is rare, though the corpus scanner did not measure
  depth. FUNCNEST already bounds recursion.
- **Leave cost.** It is O(1) for the variables, but not for everything:
  - A layer that wrote PATH, IFS, OPTIND, FUNCNEST or a history setting must
    re-run that hook on leave, exactly as `leave_function_scope` does.
  - The `_ifs_entry` cache (`shell_state.h:2332-2337`) and every
    `variable*` held across a command point into the base, so they must be
    revalidated.

  So leave costs O(names with hooks that the layer wrote). With the undo log
  it costs O(names the layer wrote). For a `$( )` body that writes nothing,
  the two are the same, and that is the common case.
- **Write cost.** O(1) into the top layer, plus the override bump on the
  first write. An array or assoc element write copies the whole value into
  the layer on its first write. Element-level overlay (sparse index → value
  per layer) is possible, but it makes `${#a}`, `${a[@]}`, `${(k)h}` merge
  across layers on every read. ksh copies the whole array (study a.1/d.1), and
  so should lesh.
- **Iteration and listings** (`set`, `typeset -p`, `${(k)parameters}`,
  `export -p`, completion): each becomes a merge of the base and every layer,
  with tombstones hiding. Today it is one table walk.
- **The environ block for posix_spawn.** #288 caches the block per export
  generation, and `environment_block(prefix)` (`shell_state.h:706-716`)
  already builds "the block with an assignment prefix laid over it". A layer
  that wrote exported names is exactly such a prefix: cache one block per
  layer, keyed by (layer, export generation). A layer with no exported writes
  reuses its parent's block. The undo log needs nothing new here, because
  the table is the truth.
- **Functions, aliases, options, traps.** These are written rarely, so either
  model works.
  - Options are a few words: copy on entry, as #286 and ksh do.
  - Traps: snapshot plus the subshell reset as table state (study d.1).
  - Functions: in a chain, the function table gets the same layer treatment;
    in the undo log, a `function` record kind.
  - Aliases: ksh forks.
- **Kernel-side state does not care which model is used.** It needs a real
  save and restore in every case (study d.1):
  - cwd: a directory fd held lazily at the first `cd`, `fchdir` back on leave;
  - fds: dup to ≥10 into a layer-lifetime `saved_fd` list;
  - umask: save on first change;
  - signal dispositions: only `trap ''` (SIG_IGN) and resets reach the
    kernel, because lesh's handler is its own dispatcher, so save and
    restore those;
  - rlimits: `ulimit` cannot raise a lowered hard limit, so it is a fork
    trigger in a layer.

  For concurrent stages this state is **per process** and cannot be layered
  at all. A non-last stage that `cd`s or redirects with `exec` would move
  every other stage, which makes it a fallback case whatever the variable
  model.
- **The snapshot problem.** Concurrent stages need a non-last stage to read
  the state as of pipeline start while the last stage writes.
  - The undo log **cannot** provide this, because the one table is the truth
    and the last stage's writes land in it at once.
  - A chain can, with a **frozen base**: every stage, the last included,
    gets its own layer over the base. The base takes no writes while the
    stages run. At the end, non-last layers are dropped and the last stage's
    layer is **committed** into the base, at O(its writes) and with the hooks
    run once.
  - Persistent maps (HAMT, or a B-tree with path copying) give an O(1)
    snapshot: copy the root.

| | Undo log (ksh93; lesh #285 extended) | Layered scope chain | Persistent maps (HAMT) |
|---|---|---|---|
| Enter | O(1): push a mark | O(1): push an empty layer | O(1): copy the root |
| Leave | O(names written) + hooks | O(1) + hooks for written specials + commit (last stage only) | O(1): restore the root; hooks still run |
| Read | **1 lookup, unchanged** | 1 lookup when the override count is 0; else O(depth) | O(log32 n): ~2 node hops at ~130 vars, every read |
| First write in a scope | copy the old binding to the list + stamp | insert into the top layer + bump the count | path copy: ~2-3 nodes of 32 slots, allocations |
| Snapshot for concurrent stages | **no** | yes (frozen base + commit) | yes, free |
| Listings and environ | unchanged (one table) | merge; environ cached per layer via the prefix overlay | walk; environ per root |
| Memory | saved copies only | layer entries only | shared structure; garbage needs refcounts or an arena |
| Pointer stability (`variable*`, `_ifs_entry`) | kept: entries stay in `_vars` (#350 `name_table` addresses) | base pointers become shadowable; caches must check override counts | lost: every write moves the entry |
| Code touched | the write sites (42, funnelled; `local` already did its own) | every **read** site plus the write sites (`shell_state.cpp` alone has ~80 lookup calls) | the variable table, rewritten |
| leshtl / no-STL fit | uses `tl::vector` as today | small per-layer `name_table`s, fits | a new leshtl structure with refcounting; most work |
| Risk record | ksh: ~95 NEWS subshell fixes, most "state leaked out" | new; leaks are impossible by construction (writes never reach the base early), stale caches are the new risk | new; GC/refcount bugs |

**Recommendation.** The chain fixes the undo log's one real gap, which is
concurrency, but it charges the read path for the whole sequential case,
where that gap does not exist. So split the work by use:

1. **Sequential `( )`, `$( )`, function scopes: the undo log.** The owner's
   framing still holds: a subshell is "a frame where every write is local".
   Build it as a mark on `_shadowed` whose every first write saves a copy
   (the `make_local` path with copy semantics). Reads keep their one lookup,
   the hooks already re-run on restore, and `local` and the layer share one
   list, so `exit` from a function inside `( )` unwinds in order.
2. **Concurrent non-last stages: a chain layer over a frozen base**, built
   when phase 9 needs it and confined to stages. While stages run, the
   shell's table is the base and every stage, the last included, holds a
   layer. The per-name override count keeps reads one lookup for untouched
   names. Nested `( )` inside a stage pushes chain layers, not undo marks.
3. **Persistent maps: no.** They tax every read and every write to buy a
   snapshot that only the rare concurrent case needs, and they cost the most
   leshtl work.
4. **Until phase 9 exists**: a non-last shell-code stage that may write state
   (a static scan; anything beyond the pure list and read-only bodies) runs
   in the fork fallback, as ksh93 does for every non-last stage. The corpus
   says that is rare: `echo`/`printf` are 108 of 139 builtin-first stages.

If the owner prefers one mechanism, the chain with override counts is the one
that can do both. The price is that every read site goes through the
chain-aware lookup, and caches gain a validity check. Measure it before
choosing: a microbench of `x=$y` in a loop at depth 0/1/3 against today's
lookup, on the release binary.

#### 6.4.1 Every stage its own layer, then commit the last: checked against zsh

The owner's answer to the snapshot problem: every stage gets its own layer,
the last stage included. The base takes no writes during the pipeline, so
all stages see the pre-pipeline state. At the end, the last stage's layer is
committed into the base and the others are dropped. The fibers interleave on
one thread, so the stages need no locking. This is item 2 of the
recommendation above.

Probed on `/bin/zsh -f -c` (5.9), which forks the non-last stages and runs
the last in the shell:

| Case | zsh | Rule the layer model needs |
|---|---|---|
| `echo a \| exit 3; echo after` | exits 3, `after` not printed | `exit`/`return`/`break`/`continue` leaving the last stage **commit first, then propagate**. The EXIT trap and the caller must see the stage's writes |
| `f(){ echo a \| return 5; echo no; }; f` | `$?` 5, `no` not printed | same |
| `for i in 1 2; do echo \| break; echo no; done` | loop ends, `i=1` | same |
| `echo hi \| read v; echo $v` | `hi` | `read` writes into the last stage's layer, which is committed |
| `echo \| g(){ echo def; }; g` | `def` | functions live in the chain too: the definition is committed |
| `echo \| { x=1; echo in=$x; }; echo out=$x` | `in=1 out=1` | a stage reads its own layer first |
| `x=old; { sleep .2; echo $x; } \| { x=new; cat; }` | first stage prints `old`, then `after=new` | frozen base: a non-last stage never sees the last stage's writes |
| `{ echo a \| read y; echo y=$y; } \| cat; echo $y` | `y=a`, then empty | nested pipeline: the inner pipeline's base is the outer stage's view. The inner last stage commits into the **outer stage's layer**, which is dropped |
| `trap '…$x' USR1; sleep .3 \| { x=new; kill -USR1 $$; … }` | the trap sees `x=new` | **a trap that runs while the pipeline is active reads and writes through the last stage's layer**, not the base |
| `trap '…' INT; sleep 1 \| { x=new; kill -INT $$; sleep .2; y=late; }` | trap sees `x=new`; afterwards `x=new y=late` | with a trap, the stage continues and commits normally |
| SIGINT with no trap, interactive | the line is abandoned; writes already made in the last stage persist (they went to the shell) | **an abandoned pipeline commits the last stage's layer as it stands**, not drop it |
| `echo \| cd /usr; pwd` | `/usr` | cwd is the process's, not layered: the last stage's `cd` takes effect at once. With an in-process non-last stage still running, that stage's relative paths would move, so that combination falls back (6.4, kernel-side state) |
| `false \| true \| false; echo $pipestatus` | `1 0 1` | unchanged |

**Merge cost.** O(names the last stage wrote), plus re-running the hooks of
any written specials (PATH, IFS, ...). Each entry moves from the layer table
into `_vars`, with no copy because the layer owns the value, and the export
generation bumps once if any exported name was written. A `while read`
loop that sets two variables commits two entries. Measured in ns, not µs.

**An optimisation that skips the layers in the common case.** Layers are
needed only while **some non-last stage runs shell code concurrently**. When
every non-last stage is an external or a pure buffered builtin (phase 1, and
nearly every pipeline in section 3), the last stage writes the base directly,
which is what zsh does.

### 6.5 "Have it ready": pools and caches

fish keeps its pools warm: idle threads wait 500 ms for work
(`threads/threads.rs:22-24`), and the fd monitor waits 256 ms. The list below
covers what lesh can keep warm, and what each is worth against the ~1 ms fork
it accompanies.

| Pool / cache | Saves per use | Idle cost | Worth it? |
|---|---|---|---|
| **Environ block for posix_spawn**, rebuilt only when the export generation moves | a rebuild of ~100 `name=value` entries, a few µs (estimate) | one byte buffer + pointer vector, a few KB | **already done** (#288, `shell_state.h:689-724`). Extend to layers: a layer with no exported writes reuses its parent's block, and one that has them uses the prefix overlay (6.4) |
| **Reused undo records / layers**: enter `( )` allocates nothing | a malloc/free pair, tens of ns (estimate; the probe's loop was optimised away) | the high-water mark of records, a few KB | **yes, for the zero-allocation rule (#350), not for speed.** `_shadowed` and `_shadowed_names` are already reused vectors ("a warm `local` ... allocates nothing"). A chain layer's `name_table` goes back to a free list cleared, not freed |
| **Fiber-stack pool** for stages | measured: fresh `mmap` + guard + 3 touched pages + `munmap` **4.3 µs**; a pooled stack with `MADV_FREE` on return **2.3 µs**; without `MADV_FREE` it keeps its RSS | per pooled stack: 512 KB of address space, and with `MADV_FREE` no RSS once the kernel reclaims it | **small win (~2 µs per stage), only with phase 9.** Cap the pool at about 4. The execution fiber's 8 MB stack is already reused across commands |
| **Thread pool** (optional escape hatch only, 6.3) | measured: `pthread_create` + join **19-58 µs** | per idle thread: 512 KB of stack reservation (~16 KB RSS) | **not on the main path.** If measurement ever admits it: lazy, one thread kept ~500 ms idle as in fish, never at startup |
| **Reused pipe pairs** | measured: `pipe` + 2 `close` **0.7-1.0 µs** | 2 fds per pair | **no.** A pipe whose end went to a child cannot be reused (EOF needs every write end closed), and in-process stages use channels, not pipes |
| `posix_spawnattr_t` / file actions reuse | ns (estimate) | trivial | no: below noise |
| Command hash | a PATH walk per external | the table | already done |

Net effect: the fork that each phase removes costs about 1000 µs. Pools trim
single µs on top, so they ship inside the phase that needs them and are not
phases of their own.

### 6.6 The five models side by side

The per-stage cost is what one in-process stage, `( )` or `$( )` of shell
code costs above the work itself. It is measured in 4.1 where a shell exists
to measure, and estimated otherwise.

| Model | Per stage / subshell | Memory per stage | Complexity | Semantics risk |
|---|---|---|---|---|
| **fork** (lesh today, zsh, bash, dash) | ~1000 µs (lesh `(cd /tmp; :)` 1024 − 69) | copy-on-write pages + ~70 VM map entries on release | none new | none: it is the reference |
| **ksh93 layer** (sequential only; non-last stages still fork) | ~60 µs (ksh `x=$(echo a; echo b)` 136 − 77) | saved records | high: ~95 NEWS subshell fixes | state leaking out of a layer |
| **fish threads** (in-process, one at a time; buffers drained by an fd-monitor thread, written by a pool) | ~0-90 µs (fish `f \| g` 150 − 160; `x=$(f)` 252 − 160) | **unbounded buffer** per non-last stage | moderate | no streaming between shell-code stages; an endless producer never ends; a dead reader is ignored (2.1 probes) |
| **lesh fibers + thread pool** | fiber: 2-4 µs (stack, 4.2/6.5) + 17-21 ns per switch; plus 19-58 µs per thread created, or a pool handoff of a few µs (estimate) | 512 KB reserve per fiber (~16-48 KB touched); 512 KB per pool thread | high: fibers, plus mask discipline and a second concurrency model | thread-safety of anything a pool touches; signal routing (10.1) |
| **lesh fibers only + fork fallback** (recommended) | fiber: 2-4 µs + switches; **~1000 µs only for a stage that falls back** (regular file on NFS, CPU budget exceeded, Lua blocking) | 512 KB reserve per fiber; nothing idle once the stack pool trims | high, but one concurrency model | a local regular-file read or a `stat` blocks the process for its duration, as in zsh's own process; fallback stages behave exactly as today |

Read with 3.1: phase 1 (no concurrency at all) captures most of the gap
between the fork row and the fish row for real scripts. The fibers rows
matter for the 37 concurrent shell-code stages.

### 6.7 io_uring: an optional Linux reactor backend (experiment)

io_uring closes most of the fibers-only gap on Linux: regular-file I/O,
`openat` and `statx` become submissions that complete on the ring, and the
fiber parks on them. macOS has no equivalent, so kqueue plus the fork
fallback stays there.

| Operation a shell needs | io_uring op | Minimum kernel |
|---|---|---|
| regular-file read/write (`done < file`, `>> log`, leshnici `cat`) | `IORING_OP_READ` / `WRITE` (`READV`/`WRITEV` 5.1) | 5.6 |
| open / close | `IORING_OP_OPENAT`, `CLOSE` | 5.6 |
| `stat` for `[ -f ]`, glob, PATH hashing | `IORING_OP_STATX` | 5.6 |
| a child exiting | `IORING_OP_WAITID` | 6.7 |
| timers | `IORING_OP_TIMEOUT` | 5.4 |
| poll a pipe/tty | `IORING_OP_POLL_ADD` | 5.1 |
| `fsync` | `IORING_OP_FSYNC` | 5.1 |
| op discovery | `IORING_REGISTER_PROBE` | 5.6 |

Directory reads have no op: `getdents` was proposed and never merged, as far
as this study found. Glob over NFS therefore still blocks. Buffered reads
that miss the page cache complete on kernel io-wq workers. Those are kernel
threads, not lesh's, so lesh's signal masks are not involved.

**Availability is uneven, so probe once, lazily:**

- `sysctl kernel.io_uring_disabled` (since 6.6) can make `io_uring_setup`
  fail for everyone or for unprivileged users.
- Docker's default seccomp profile blocks the io_uring syscalls (moby, 2023).
- Google disabled it on ChromeOS and for Android apps, and limits it on its
  servers (Google security blog, 2023). Some enterprise kernels ship it off.

The first time a fiber would block on a regular file, lesh calls
`io_uring_setup`. On ENOSYS, EPERM or EACCES, or when `REGISTER_PROBE` lacks
an op, it uses epoll/poll plus the fork fallback for the rest of the session,
with identical behaviour.

**Zero cost when unused:**

- No ring exists until the first need.
- No liburing: three raw syscalls (`io_uring_setup`/`enter`/`register`) and
  two `mmap`s. That is at most one new libc import (`syscall`), to check
  against the import rule (#357's baseline is macOS-only, but the rule is
  the owner's).
- The ring fd is readable when completions are posted, so it joins the
  existing poll set as one more waker. The reactor stays poll/kqueue/epoll,
  and io_uring is a source of completions, not a replacement.

**Place in the plan:** a later, Linux-only phase (phase 10 in section 8), off
the critical path. It removes the "regular file on NFS" and the local
"accept the block" rows of 6.3's table on kernels that allow it.

---

## 7. One design, assembled from parts

| Part | Taken from | Why it beats the alternatives there |
|---|---|---|
| **A. Spawner**: posix_spawn for every external, `START_SUSPENDED` (macOS) / `addtcsetpgrp_np` or a clone-vfork helper (Linux) for the terminal; exec in place for the last command (#306, #420) | fish (spawn attrs), ksh93u+m (clone helper), Apple's extension, dash/bash/zsh (exec in place) | fish and ksh both fork on macOS for foreground commands. lesh's spawn lane is already the fastest external launch in 4.1 |
| **B. Buffered pure stages**: a pure builtin stage runs into `output_sink` and feeds the next stage as here-input | fish's `IoBufferfill` idea, lesh's #291 + #352 | no fd-monitor thread and no write pool, because the output is bounded and known before the consumer starts |
| **C. Undo layer** for `( )`, `$( )`, function bodies, on #285's list; lazy fork on ksh's trigger list | ksh93 (#331), lesh `local` | 15x on `( )`/`$( )` (ksh rows in 4.1); reads stay one lookup (6.4) |
| **C'. Scope-chain layers** for concurrent stages: one per stage over a frozen base, the last committed | the owner's chain (JS prototypes, overlayfs) | the only one of the three models that gives a snapshot without taxing every read (6.4, 6.4.1) |
| **D. In-process utilities** with exact fallback | ksh93 libcmd (PATH-bound builtins, study a.7), busybox | removes the exec as well as the fork: about 2 ms per use, and `sed` alone appears 711 times |
| **E. Fibers + channels** for concurrent shell-code stages | lesh ADR-0011 | streams with backpressure and ends on a dead reader, where fish buffers without bound and never ends (2.1). No data races, unlike threads |
| **F. The reactor for every blocking point**: `O_NONBLOCK` + `await_readable`/`await_writable`, kqueue `EVFILT_PROC`/pidfd/SIGCHLD for children, `await_deadline` timers; a **lazy fork of the stage** for what cannot park; io_uring later on Linux (6.7); a thread pool only as a measured escape hatch | lesh ADR-0011 (#209, #217), ksh93's lazy fork | no threads on the main path: no creation cost, no signal-mask discipline, one concurrency model (6.3, 6.6) |
| **G. zsh semantics on top**: last stage in the shell (#399), `pipestatus`, the presets (#329) keep sh/bash shapes where they differ | zsh | already lesh's priority order |
| **H. Fallback**: lazy fork (or spawn-self) for the irreducible list | ksh93's `sh_subfork` | the one place a process is semantically required |

### 7.1 Seams and their risks

- **A↔C (spawning from a layer).** The child must see the layer's state.
  - cwd and umask are real, because the layer performs them, so they are
    inherited.
  - The fd table is the current one.
  - The environment is built from the current variables; under C' it comes
    from the per-layer environ block.
  - Traps: a caught signal goes to default through `SETSIGDEF`, and an
    ignore is inherited, which is what a forked subshell gives.
  - Risk: a layer-local `exec 3>f` that is not CLOEXEC-correct leaks into
    every spawn. The #132 audit is a prerequisite.
- **B↔G (pure stage before the consumer).** Ordering changes:
  - stderr from `echo` comes before anything the consumer prints;
  - a consumer that exits early no longer turns the stage's pipestatus into
    141.

  Risk: low; a conformance per-file sweep decides it. Keep it off under
  `--emulate sh`/`bash` until the sweep says it is identical.
- **C↔C' (two isolation mechanisms).** Inside a concurrent stage, nested
  `( )`/`$( )`/`local` must push chain layers, not undo marks, because the
  undo log writes the shared table. Outside pipelines, only C exists.
  Risk: a code path that assumes one model. One `scope` interface with two
  implementations, chosen at stage entry, contains it.
- **C'↔kernel state.** cwd, fds, umask and rlimits are per process. A stage
  that changes them while another in-process stage runs is a fallback case
  (6.4, 6.4.1 `cd`).
- **D↔A (utility fallback).** The decision to run the real binary must be
  made from argv and the environment **before any byte is read or written**.
  After that, the builtin must reproduce the platform binary byte for byte,
  error messages included (BSD `sed: 1: "...": ...` on macOS, GNU text on
  Linux). Section 7.2 gives the rule.
- **E↔F (fibers and the reactor).** Every stage-level blocking call goes
  through the cooperation seam (`await_readable`, `await_deadline`, a new
  `await_writable`). A call that bypasses it (a builtin doing a raw `read`)
  freezes every stage, and the 50 ms debug watchdog is what finds it. The
  fallback fork must happen before the stage has produced output, or it must
  carry the stage's channel ends into the child as real pipes. If the
  optional pool is ever built, its threads, like the miniaudio threads today
  (`src/sound/engine.cpp:239,258`), must block the caught signals.
- **E↔signals.** In-process stages are in the shell's group. The tty never
  stops them, so the shell must park them when the job's externals stop.
  Without that, Ctrl-Z on `f | less` would leave `f` running. A trap that
  runs mid-pipeline runs in the last stage's layer (6.4.1).
- **E↔ADR-0011.** Scripts get a scheduler lazily. ADR-0011's conformance
  invariant ("byte-identical across every landing") then needs a scripts
  sweep on each such landing.
- **H↔everything.** A fork from a fiber stack is ADR-0011's "recorded way out"
  case. The child must restore the host's stack bounds (ASan) and drop every
  other fiber. This is already the #91/#208 discipline.

### 7.2 In-process utilities: rule and order

**The fallback rule.** A utility builtin runs only if all of the following
hold. Otherwise lesh spawns the real binary, so its output never differs.

1. The PATH search for the name resolves to the platform path it mirrors
   (`/usr/bin/sed`, `/bin/cat`, compared by inode as #330 compares lesh).
   This is ksh's PATH binding (study a.7). A Homebrew `gnubin` earlier in
   PATH, or a function or alias, gets the real thing.
2. Every flag and operand is in the implemented set: unknown means fallback.
3. The locale is C/POSIX, or UTF-8 for the utilities proven byte-transparent.
   Multibyte-sensitive modes (`tr` classes, `cut -c`, `sort` collation) fall
   back outside the C locale until each is proven.
4. Regexes are compiled with the platform's own `regcomp`/`regexec`, so BRE
   and ERE semantics match the binary that uses the same libc. On macOS the
   BSD `sed`/`grep` use libc's TRE-based regex. On Linux, GNU `grep` uses its
   own DFA, so there grep must fall back where `regexec` and the DFA can
   differ (back-references, ranges).
5. Errors: either they can be decided before I/O starts (missing file, bad
   regex), or the builtin reproduces the platform message. #233's dead-pipe
   rule applies.

**Order**, by count × exactness ÷ effort:

1. **Trivially exact**: `basename` (65), `dirname` (92), `uname` (107; one
   `uname(2)`, cacheable), `id -u/-g/-un` (31), `cat` (78; leshnici has it),
   `head -n` (40; leshnici), `wc -l/-c`.
2. **Small with platform regex**: `expr` (99; the `:` operator is an
   anchored BRE), `tr -d/-s` with byte sets (101), `cut -d -f` (63),
   `grep -v -e -E -q -h -c` (234 + egrep 37).
3. **The big one**: a `sed` subset: `-n`, `-e` (repeatable), `s///[gp]` with
   `&` and `\1`-`\9`, `d`, `p`, `q`, line and regex addresses, `;`. That is
   711 uses, most of them `-e 's/.../.../'`.
4. Later or never: `sort` (collation), `awk`, `tput`, `mktemp`.

---

---

## 8. Phases and the first ticket

`&` jobs are out of this order (section 10). Phases are ordered by
(frequency × saved cost) ÷ effort. Frequencies are from section 3 (static).
Savings are from section 4: about 1 ms per avoided fork and about 2 ms per
avoided exec.

| # | Phase | Corpus count | Saves per occurrence | Effort | Needs |
|---|---|---:|---|---|---|
| **1** | **Pipeline lane, no tty**: external stages spawned with pipe ends in file actions; pure builtin stages via `output_sink` + here-input; a `$( )` whose body is such a pipeline runs with no capture fork | 621 top-level + 730 in `$( )` | 1 fork per stage plus the `$( )` fork: about 3 ms on `$(echo "$x" \| sed …)` | M | nothing new |
| 2 | #420: exec the last command of `-c`/a script in place | every `sh -c 'cmd'` from make, git, npm, `system()` | a spawn + wait, about 1.5 ms | S | nothing new |
| 3 | Utilities, tier 1 (7.2) | about 450 | exec, about 1.5-2 ms | S each | owner Q1 |
| 4 | #331 Phase 2 (the layer on #285's undo list, 6.4), then 4 (lazy fork; functions, eval), then 5 (spawn from the layer) | 373 + 499 + 550 `$( )` | the `$( )` fork, about 1 ms | L | the CLOEXEC audit |
| 5 | #331 Phase 6: virtual `( )` in scripts | 363 (156 with `cd`) | 1 fork | M | 4 |
| 6 | #399: last stage in the shell (zsh/lesh presets); after phase 1 this is cheap whenever the other stages are external or pure, and the last stage writes the base directly (6.4.1) | 32 builtin-last + every `\| while read` | 1 fork | S-M | 1 |
| 7 | Utilities, tiers 2-3 (`grep`, `tr`, `cut`, `expr`, then `sed`) | about 1250 | exec | M-L | 3 |
| 8 | Interactive foreground spawn: `START_SUSPENDED` / `addtcsetpgrp_np`; interactive pipelines | every typed command | about 1 ms (not perceptible); removes the fork-from-fiber path | M | pty tests (`UiPty*`) |
| 9 | Concurrent shell-code stages: stream-ify builtin input, fibers + channels, scope-chain layer per stage with commit (6.4.1), a lazy scheduler in scripts, `await_writable`, kqueue `EVFILT_PROC` / pidfd child waits, the fork fallback for what cannot park (6.3), a small stack pool (6.5); no threads | 33 function stages + 4 middle | 1 fork per stage | XL | ADR-0011 amendment |
| 10 | io_uring reactor backend, Linux only, probed lazily (6.7) | `done < file` 22, file redirections, `[ ]`/glob `stat`s | the fork fallback for NFS files; blocking on cold local files | M | 9 |

How this reorders #331 and #132:

- Phase 1 is new and goes in front of #331 Phase 2. It covers much of what
  #331 Phase 3 (builtin-only `$( )` bodies) and Phase 5 (externals from the
  layer, for pipelines) were for, without a layer.
- #420 moves to position 2.
- #331 Phase 8 (utilities as builtins) moves up to positions 3 and 7.
- #331 Phase 7 is #399 and moves to 6.
- #132 leaves this chain: it is a jobs-track question (section 10) and covers
  the fork-trigger fallback. Its CLOEXEC audit (item 4) becomes a
  prerequisite of phase 4, and its tcsetpgrp-race measurement (item 3) is
  answered by 4.3 for macOS.

**First ticket (phase 1)**, as a brief:

> A pipeline with no terminal to hand over (script, `-c`, `$( )`), whose
> stages are each an external simple command fitting
> `redirections_fit_spawn` or a #291 pure builtin (`builtin_fits_capture`),
> runs with no fork. Externals: `posix_spawn` with
> `posix_spawn_file_actions_adddup2` for the stage's pipe ends, applied before
> the command's own redirections as in the fork lane, and `SETPGROUP` joining
> the first stage's group where groups form. Pure builtins run in the shell
> into an `output_sink`, and their bytes become the next stage's stdin
> through `input_holding`. A `$( )` whose whole body is such a pipeline
> spawns the last stage onto the capture pipe, extending
> `capture_without_fork`. `LESH_SPAWN=fork` turns all of it off.
> `pipestatus`, `pipefail` and the status of a stage that fails to start
> (#268) are unchanged. Background pipelines (`a | b &`, #307) keep their
> current path: they belong to the jobs track. Every case runs in both lanes
> in `ExecutorSpawnEquivalence`. Timing table: `x=$(echo a | grep a)`,
> `echo a | grep -q a`, `/bin/echo a | grep -q a` before and after, in the
> same environment.

---

## 9. Open questions for the owner

1. **Utilities in scripts.** Today leshnici builtins are on only when
   interactive (#165), so a script's command search is untouched. The
   options:
   - (a) on in every preset, behind 7.2's PATH binding and exact fallback;
   - (b) on under the lesh/zsh presets, off under `--emulate sh`/`bash`;
   - (c) opt-in (`set -o leshnici` or a new option for the exact set,
     separate from leshnici's deluxe `ls`).

   The risk is that any difference is a silent output change in someone's
   script. On the other side, ksh has shipped PATH-bound builtins for decades.
2. **Pure stage before its consumer (6.2).** Accept the ordering change (and
   pipestatus 0 instead of 141 on an early-exiting reader) under the lesh/zsh
   presets? Under sh/bash as well?
3. **Isolation model (6.4).** Two mechanisms (undo log for sequential scopes,
   chain layers only for concurrent stages), or the chain everywhere with
   override counts, at the price of a chain-aware read path? The microbench
   in 6.4 should decide it.
4. **Concurrent non-last stages that change per-process state** (`cd`,
   `exec` redirections, `umask`): fork them forever, or plan per-stage cwd
   (dir fd + `openat` + `addfchdir`)?
5. **Is `fork` acceptable as the irreducible fallback?** Lazy fork can carry
   a running fiber mid-body; spawn-self cannot. "Never forks" taken
   literally rules out lazy fallbacks everywhere: ksh's trigger list and the
   fallbacks in 6.4.
6. **A scheduler in scripts** (ADR-0011 amendment): build it lazily at the
   first concurrent stage, or always?
7. **The fallback for what cannot park** (6.3): accept local regular-file and
   `stat` blocking as zsh does, and fork only for network filesystems and
   over-budget CPU stages? What is the CPU budget (50 ms proposed)? And what
   measurement would admit the optional thread pool?
8. **Interactive `( )` and Ctrl-Z.** #331 decision 1 chose parking on a fiber.
   Should the same parking cover in-process pipeline stages when the job's
   externals stop (6.3)?

---

## 10. Separate track, later: `&` jobs

Out of the never-fork chain by owner decision (2026-12-21). Recorded here so
the findings are not lost. Corpus: 27 `&` jobs in 497 scripts, 19 external
and 8 shell code, in 9 files. Of those files, 3 read `$!`, 4 use `wait` and
3 use `kill`.

### 10.1 External `cmd &`

- **Interactive, job control on.** Spawn with `SETPGROUP` (new group). No
  ignore is owed, and `$!` is the spawned pid. Today it is a fork of a
  subshell that then execs in place (`run_async`, `executor.cpp:4694-4745`).
- **Scripts** (POSIX 2.11: SIGINT and SIGQUIT ignored). posix_spawn cannot set
  SIG_IGN, but an ignore *is* inherited (probe 4.3). The options:
  - **(a) The owner's trick**: block INT/QUIT with `pthread_sigmask` (not
    `sigprocmask`, since the process has threads), set SIG_IGN, spawn with
    `SETSIGMASK` set to the pre-block mask so the child starts unblocked,
    restore the handlers, unblock.
    - **Linux**: correct only if **every thread** blocks INT/QUIT for the
      window. `sig_ignored` returns false for a blocked signal
      (`kernel/signal.c:104-112`), so it stays pending, but a
      process-directed signal is completed on any thread that does not
      block it, and is dropped there while the disposition is SIG_IGN.
    - **macOS**: **a signal that arrives in the window is lost**. XNU
      discards a signal whose disposition is ignore at generation, even
      while it is blocked (`bsd/kern/kern_sig.c:2197-2205`). Probed: not
      pending and not delivered after the restore.
    - SIGCHLD is untouched by the trick and needs no care.
  - **(b) fish's substitute**: start the child with INT/QUIT *blocked*
    (`SETSIGMASK`, `fork_exec/mod.rs:12-24`, fish #6828). This deviates from
    POSIX: a child that clears its mask receives them, and an `sh` child can
    `trap` them.
  - **(c) Linux, race-free**: a `clone(CLONE_VM|CLONE_VFORK)` helper (ksh's
    `spawnveg_fast`) sets SIG_IGN in the child, which has its own handler
    table without `CLONE_SIGHAND`.
  - **(d) Keep the fork.**
- **Prerequisite for (a) on either OS**: the miniaudio threads
  (`src/sound/engine.cpp:239,258`) must be created with the caught set
  blocked, which ADR-0011's thread rule already requires.

### 10.2 Shell-code jobs: `{ ...; } &`, `f &`

- **(a) A virtual job on a fiber.** The job has a lesh job id, `%n`. `jobs`,
  `fg`, `bg`, `wait` and `kill %n` can all be emulated:
  - a terminating signal cancels the fiber;
  - TSTP/STOP park it and CONT resumes it;
  - a trapped signal runs the trap in the job's context;
  - `wait` returns the 128+n status.

  What scripts can observe:
  - `$!` has no pid;
  - `kill -0 $!`, `ps` and `/proc` see nothing;
  - the job dies with the shell;
  - it runs on the shell's core, not in parallel: `heavy & heavy2` loses
    multicore.
- **(b) spawn-self (#132)**: a real pid, and parallel. It costs a lesh exec
  (more than 1 ms) plus serialising the state, and it can only be decided
  **before** the job starts.
- **(c) lazy materialisation by `fork`**: start virtual and `fork` when a real
  pid is first needed. The forked child carries the running fiber, so it
  continues mid-body, as `sh_subfork` does.
  - "Needed" means: `$!` is read, `jobs -p` runs, `disown`/`nohup` is used,
    the shell is about to exit with the job alive, or the job runs long
    enough that parallelism matters.
  - spawn-self cannot do this.
- **Static decision**: scan the rest of the enclosing script or function for
  `$!`, `jobs -p`, `disown`, `kill` with a non-`%` operand, and `exec`. If
  any appears, use (b) or (c) from the start. Corpus: 8 shell-code jobs and
  3 files that read `$!`. **This is the lowest-value item found.**

Owner questions for this track: macOS `cmd &` in scripts, (a), (b) or (d)?
Virtual shell-code jobs at all, given the loss of parallelism and the missing
pid? If so, materialise lazily by fork, or decide statically and spawn-self?

---

## 11. Owner decisions (2026-12-21)

1. **Pure stages buffer, with a cap.** A pure builtin stage (`echo`, `printf`, ...) runs in the shell and is
   fed to the next stage here-string style, capped at 64 KiB; over the cap it takes today's path. The cap is
   temporary: phase 9's fibers stream such a stage through the pipe (park when full) with no ordering change.
2. **Two isolation mechanisms.** #285's undo list for `( )`, `$( )` and functions (a variable read stays one
   lookup); the layered scope chain only for stages that run concurrently (a layer per stage over a frozen
   base, the last stage's layer committed at the end).
3. **Stages that change per-process state fork - for now, not forever.** Fibers make workarounds ksh cannot
   use: a per-stage directory fd with `*at()` path resolution and `posix_spawn_file_actions_addfchdir_np` for
   its externals (`cd` never touches the process cwd); process-wide state (`umask`, the real cwd when needed)
   switched on fiber switch, since fibers share one thread; per-stage redirections remapped in the spawn's
   file actions. Planned for phase 9; until then such a stage forks.
4. **Fork is the accepted last-resort fallback.**
5. **In-process utilities (tiers 1-3) are low priority**; their scripts/preset question is deferred, and they
   move after phase 6 in the order.
6. Questions 6-8 (a fiber scheduler for scripts / ADR-0011, blocking and CPU budgets, Ctrl-Z for in-process
   stages) are decided at phases 8-9. `&` jobs stay a separate, later track (section 10).
