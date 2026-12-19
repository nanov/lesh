# How ksh93 avoids fork, and what lesh should take from it

Design study, 2026-12-19. Source: ksh 93u+m dev branch, shallow clone at
`0c52a86a1572603473066b9a3a286ef3ab331927` (committed 2026-12-19) of
https://github.com/ksh93/ksh. All `file:line` citations are to that commit; paths
are relative to `src/cmd/ksh93/` unless they start with `src/lib/` or are
`NEWS`. lesh citations are to `main` at `73f38af`.

Nothing in the clone was built or run. The timings in section 7 use the system
`/bin/ksh` (AT&T 93u+ 2012-08-01, the ancestor of 93u+m) and lesh's existing
`build/release/lesh`.

---

## Summary

- ksh93 runs `( )` and `$( )` **inside the parent process** by default (a
  "virtual subshell"). It saves state lazily on first write, runs the body,
  and puts the state back. It forks only when the body does something it cannot
  undo in-process; then it forks **at that point, mid-body** (`sh_subfork`).
- External commands inside a virtual subshell are never exec'd in place
  (`check_exec_optimization` refuses while `sh.subshell` is set,
  `sh/xec.c:825-847`). They are **spawned from the parent** (`posix_spawn` via
  `sh_ntfork`, `sh/xec.c:3512-3680`). `$(cmd)` therefore creates one process,
  and `$(a; b)` with builtins only creates none.
- Measured on this machine: a pure-shell `( )` or `$( )` costs **~45 µs** in
  ksh against **~650-700 µs** in lesh, dash, bash and zsh (all fork). That is
  a 15x gap on the commonest shape in real scripts.
- ksh restores the cwd with `fchdir` to a held directory fd and the fd table
  with dup-to-fd≥10 save records. **#132's premise ("in-process alternatives are
  ruled out: subshell semantics include an isolated cwd and fd table") is
  refuted by thirty years of ksh93.** The residue that really needs a process
  is short and listed in section (b).
- The price is correctness debt: 93u+m's NEWS has about 95 subshell entries,
  most of them crashes, leaks, or state that leaked out of a virtual subshell.
  Most come from ksh's pointer-shared variable nodes and longjmp unwinding,
  which lesh does not have. The rest (arrays, special variables, output
  ordering, signals) lesh would meet too.
- lesh already has about half of the layer: #285's undo list, #286's lazy
  option/trap snapshots, #291's `output_sink`, the redirection `saved_fd` list,
  and `_exit_requested`/`contain_abort`. Section (d) maps each piece.

---

## (a) ksh93's mechanisms

### a.1 Entering and leaving a virtual subshell: `sh_subshell`

`sh/subshell.c:1756-2314` is the whole lifecycle. A `struct subshell` lives on
the C stack of this call (`subshell.c:1758`) and is linked onto
`subshell_data` (`:1793-1794`), so nesting is a stack of frames. The body runs
under `sigsetjmp` (`:1890-1891`, `sh_exec` at `:1945`); every exit path,
including `exit`, errors and `sh_subfork`'s parent side, `siglongjmp`s back to
that checkpoint.

What is saved, and how:

| State | Save on entry | Restore on exit | Mechanism |
|---|---|---|---|
| Variables | nothing | `nv_restore` (`:1377-1600`, called at `:1977`) | **Copy on first write.** Every write path calls `sh_assignok(np, add)` (`:1159-1180`), which clones the node into a `struct Link` on `sp->svar` the first time that node is touched in this subshell (`assignok_impl`, `:1067-1149`; the "already saved?" test is a linear scan at `:1106-1110`). `add==0` (unset/move) moves the node; `add==1` copies. Restore walks the list and puts the saved node back. |
| Functions | nothing | `:2108-2145` | **A view layer.** First definition in the subshell opens a fresh dictionary viewed over the parent's (`sh_subfuntree`, `:1625-1638`, `dtview`). Exit detaches the view and frees every node in it. |
| Hash table (tracked aliases) | nothing | `:2088-2107` | Same view-layer trick (`sh_subtracktree`, `:1606-1619`). NEWS L3718. |
| PATH components | `path_dup` (`:1816`) | `:2061-2066` | Copy. |
| Aliases | **not scoped** | – | Defining or unsetting an alias in a virtual subshell **forks it** (`bltins/typeset.c:833-834`, `:1445-1446`, `:1571`). |
| Options | struct copy `sp->options = sh.options` (`:1777`) | `sh.options = sp->options` (`:2087`, `:2162`) | Copy (it is a bitset). |
| Scoped interpreter state (`sh.st`: positional params `dolc/dolv`, trap table pointers, `cmdname`, `lineno`, loop counters; `include/shell.h:202-234`) | `savst = sh.st` (`:1790`) | `sh.st = savst` (`:2157`) | Struct copy. Positional parameters additionally get a refcount (`sh_arguse` `:1795`, `sh_argfree` `:2234-2235`). |
| Traps | `memcpy` of `trapcom` to the stack (`:1862-1867`), then `sh_sigreset(0)` resets them for the subshell (`:1884`) | `sh_sigreset(1)` and copy back (`:2153-2161`) | Copy. The parent's trap table is also pushed on `sh.funtrap` (`:1871-1883`) so a signal the *parent* traps is deferred until the subshell exits (NEWS L333). |
| cwd | `sp->pwd = strdup(sh.pwd)`, `sp->pwdfd = sh.pwdfd` (`:1823-1824`) - the shell always holds an fd on its cwd when `openat` exists | only if it changed: `fchdir(sp->pwdfd)` (`:2163-2184`) | **Directory fd + `fchdir`.** Without `openat`, it opens `.` on entry (`:1836-1852`) and forks if it cannot (`:1924-1926`). `cd` inside the subshell checks it can come back and forks if not (`bltins/cd_pwd.c:160-170`). An `fchdir` failure on exit is a fatal panic (`:2173-2179`, `:2282-2285`). The 2025 change that stopped opening `.` on every entry is NEWS L1341 ("significantly improved" performance). |
| umask | `sp->mask = sh.mask` (`:1856`) | `umask()` only if changed (`:2204-2205`) | Copy. |
| `$?` | – | `sh.exitval &= SH_EXITMASK` (`:2225-2227`) | The body's last status is the subshell's, truncated to 8 bits so a virtual subshell looks like a real one. |
| `$!` | `sp->bckpid` (`:1809`) | `:2083` | Copy. |
| Jobs | `job_subsave` (`:1797`; `sh/jobs.c:1907-1918`) | `job_subrestore` (`:2067-2079`; `jobs.c:1920-1952`) | Background jobs started inside are tagged with `sh.curenv` and **unposted** on exit, so the parent's `wait`/`jobs` never see them. |
| `$RANDOM` | lazily on first use (`sh_save_rand_seed`, `:992-1005`) | `:2214-2220` | Reseeded in the subshell, parent's sequence untouched (NEWS L3222). |
| fds | nothing up front | `sh_iorestore(checkpoint.topfd|IOSUBSHELL)` (`:2236-2237`) | See a.2. |
| Coprocess pipes | `:1858-1861` | `:2206-2213` | Copy. |

Interactive and job-control exceptions, both on entry: in an **interactive**
main shell a non-comsub `( )` forks immediately, because a virtual subshell
cannot be suspended with Ctrl-Z; a comsub stays virtual with SIGTSTP blocked
(`:1928-1937`). In a script running with `-m`, `( )` forks so it can lead its
own process group (`:1938-1941`). The man page states the same contract:
"a subshell of a non-interactive shell may share the process of its parent"
(`sh.1:865-881`).

### a.2 File descriptors: `sh_iosave` / `sh_iorestore`

`sh/io.c:2127-2195` saves an fd by `F_DUPFD_CLOEXEC` to ≥10 and records
`{orig_fd, save_fd, subshell flag}` in `filemap`. `sh_iorestore`
(`io.c:2227-2305`) unwinds records above a mark in reverse. A redirection that
must outlive its command (`exec 3>f`, `redirect`) inside a virtual subshell is
saved with the `IOSUBSHELL` flag (`io.c:1960-1970`, gated by `sh_subsavefd`,
`subshell.c:1661-1671`): the per-command restore skips it (`io.c:2241-2242`)
and the subshell's exit restores it. `sh_subsavefd` keeps a bitmask in an
`int`, so it only works for fds 0-31.

This is the same shape as lesh's `save_fd`/`restore_fds`
(`src/runtime/executor.cpp:374-395`, `:885-901`), which also saves at fd≥10
with CLOEXEC. lesh lacks only the second, subshell-lifetime list.

### a.3 Lazy fork: `sh_subfork`

`subshell.c:793-879`. Called from wherever the body hits something that cannot
be undone (section b). It:

1. if inside `$( )`, makes the output a real file and a pipe (`sh_subtmpfile`,
   `sh_comsubpipe`, `:804-809`);
2. `sh_fork(F_SUBFORK)` (`:811`);
3. **parent**: registers the child's output pipe, records `sp->subpid`, and
   `siglongjmp`s to the subshell checkpoint (`:812-822`), abandoning the rest of
   the body. `sh_subshell` then restores state as usual and `job_wait`s for
   `subpid` (`:2256-2257`), taking the child's status;
4. **child**: drops every saved record without restoring it
   (`subshell_discard(1)`, `:864`; free logic `:550-594`), sets `sh.subshell=0`,
   restores the EXIT trap, undoes the `.sh.subshell` bump (`:877`), and
   **continues executing the body from the trigger point**. When the body ends
   the child sees `sh.subshell==0` and exits (`:1964-1976`).

`_sh_fork`'s child side for `F_SUBFORK` discards queued signals so a signal
meant for the parent does not kill the forked subshell (`xec.c:2928-2937`).

### a.4 Command substitution output

- **Start in memory.** `sftmp(PIPE_BUF)` is swapped in as `sfstdout`
  (`subshell.c:1903-1916`). Builtins write into it through sfio; nothing has an
  fd 1 yet.
- **Become a real file when something needs fd 1.** `sh_subtmpfile`
  (`subshell.c:115-178`) pops the string discipline, which forces a temp file,
  moves it to fd 1, and sets `O_APPEND` so concurrent writers do not overwrite
  each other (`:151-156`). Callers: every fork (`xec.c:1492-1493`), every
  pipeline (`xec.c:1885-1886`), a builtin flagged `BLT_NOSFIO` that writes with
  `write(2)` (`xec.c:1295-1299`), a `>&1` dup (`io.c:1709-1713`), a process
  substitution (`io.c:1642-1643`).
- **Per-child pipe (new in 93u+m, NEWS L412, L300).** A child started from
  inside a comsub gets its own pipe on fd 1 (`sh_comsubpipe`,
  `subshell.c:269-279`; child side `:350-369`; spawn side in `sh_ntfork`,
  `xec.c:3542-3555`, applied *after* the command's own redirections). The
  parent drains it into the capture after the child finishes
  (`sh_comsubpipedrain`, `:412-437`, poll at `:382-403`) and, at the end of
  the comsub, blocks until every pipe, including background writers, is closed
  (`:1999`). This fixed output that came out of order, was truncated, or was
  lost when a background child outlived the comsub.
- **Result.** `macro.c:2362-` (`comsubst`) reads the stream back, trims
  trailing newlines, splits.

Since the shell never execs in place inside a virtual subshell
(`xec.c:825-847`, the `sh.subshell` test), **`$(date)` is one `posix_spawn`
from the parent, with no shell fork.** dash/bash's "exec the last command in
the forked child" (#289's idea) is the *fallback* in ksh, used when the
subshell has already forked or in a script's last command
(`xec.c:1833-1861` for `( )` as the last command of a forked child).

### a.5 `${ cmd; }` and `$(<file)`

- `${ cmd; }` (type 2 in `comsubst`, `macro.c:391`, `:2308`) runs with
  `sh.subshare` set: no variable, function, option, trap, cwd or umask scope at
  all (`sh_subshell` skips every `!sh.subshare` block; `sh_assignok` returns
  early, `subshell.c:1169`). Only stdout is captured. It is a brace group with
  captured output. Inside a virtual subshell it is "broken", so ksh forks the
  outer subshell first (`macro.c:2484-2485`). Redirecting stdout inside one
  with `exec`/`redirect` is an error (`io.c:1588-1592`). NEWS L3586, L3252,
  L3627, L1685 and L625 are all subshare bugs.
- `$(<file)`: when the parsed body is a command with no words and no
  assignments, only a redirection (`macro.c:2450`), ksh runs `sh_redirect(ip,3)`
  in the parent and reads the fd directly (`macro.c:2450-2482`). There is no
  subshell, not even a virtual one. NEWS L7 (today's entry) fixed such a body
  disturbing fds when run inside a virtual subshell.

### a.6 Pipelines

The parser wraps every stage but the last in `TFORK|FPOU`
(`sh/parse.c:704`). The last stage is `TFORK|FPIN` if it already forks,
otherwise `TSETIO|FPIN` (`parse.c:706-717`). At run time (`xec.c:1870-1977`)
the non-last stages always fork, **builtins included**, and the forked child
execs its command in place (`SH_NOFORK|SH_FORKED`, `xec.c:1715`). The **last
stage runs in the current shell** (`xec.c:1929-1937`; `TSETIO|FPIN` renumbers
the pipe onto fd 0 and waits for the rest, `xec.c:1766-1824`), so
`echo x | read v` sets `v`, the same as zsh. lesh forks every stage
(`executor.cpp:4591-`).

### a.7 Builtins replacing utilities (libcmd)

- `src/lib/libcmd/` holds ~45 utilities written as builtins (`cat.c`, `head.c`,
  `tail.c`, `wc.c`, `cut.c`, `mkdir.c`, ...).
- **PATH-bound builtins.** They are registered under the full pathname
  `/opt/ast/bin/<name>` (`data/builtins.c:46`, `:138-146`; `SH_CMDLIB_DIR` at
  `include/defs.h:74-75`). The directory need not exist. When PATH contains
  `/opt/ast/bin`, `path_addcomp` marks that component as a builtin library
  (`sh/path.c:1507-1512`), and the PATH search returns the builtin wherever it
  would have found that directory (`path.c:828`, `:892`, `:928`). So
  `PATH=/opt/ast/bin:$PATH` turns them on, in PATH order. A static build
  compiles in only `basename cat cp cut dirname getconf ln mktemp mv`
  (`data/builtins.c:136-146`).
- **`builtin` command** (`bltins/typeset.c:1196-`): `builtin cat` binds the
  short name; `builtin -f lib` loads a shared library's `b_*` functions
  (`:1262-1275`). Running it with arguments inside a virtual subshell forks
  (`:1259-1260`).
- **Errors** are reported through `error()` with `ERROR_system(0)` and
  `error_info.errors` becomes the status (`src/lib/libcmd/cat.c:436`, `:453`,
  `:460-461`); a usage error is `ERROR_usage(2)`. The shell runs the builtin
  under its own `sigsetjmp` (`xec.c:1225-1332`) so `error(ERROR_exit)`
  longjmps back instead of exiting.
- **SIGPIPE.** In-process, the builtin cannot die of SIGPIPE. Write errors with
  `EPIPE/EIO/ECONNRESET` are swallowed and not reported: `ERROR_PIPE`
  (`sh/io.c:66-71`); `outexcept` ignores `EPIPE` on stdout (`io.c:488-503`);
  `pipeexcept` purges the buffer and fails the write on pipes "to prevent
  SIGPIPE from causing an infinite loop" (`io.c:2778-2791`); `cat` skips its
  read-error report when `ERROR_PIPE(errno)` (`cat.c:450`) and stops at the
  first stdout error (`cat.c:457-458`). Interrupts are polled with
  `sh_checksig(context)` (`src/lib/libast/include/shcmd.h:65-79`).
- Builtin stages that are not last still fork (a.6), so the in-process win is
  for the last stage and for comsubs.

---

## (b) When ksh93 forks after all

Every `sh_subfork()` call site, plus the up-front forks in `sh_subshell`:

| Trigger | Site |
|---|---|
| Interactive main shell, non-comsub `( )` (Ctrl-Z) | `subshell.c:1929-1936` |
| Script with `-m` on, non-comsub `( )` (own process group) | `subshell.c:1940-1941` |
| No cwd fd obtainable on entry (non-`openat` systems) | `subshell.c:1924-1926` |
| `cd` when the parent's cwd fd is missing or no longer matches `.` | `bltins/cd_pwd.c:164-169` |
| `trap` on a real signal (not EXIT, not pseudosignals); needs a stable PID and real delivery (NEWS L2553) | `bltins/trap.c:166-173` |
| A trapped signal (other than INT, QUIT, WINCH, CONT) arriving during the subshell | `sh/fault.c:294-303` |
| SIGTSTP stopping a script or child while in a subshell | `sh/fault.c:866-867` |
| `ulimit` setting a limit | `bltins/ulimit.c:138-139` |
| `exec -a name cmd` (argv[0] change) | `bltins/misc.c:121-123` |
| `builtin` with arguments (adds or deletes builtins) | `bltins/typeset.c:1259-1260` |
| Alias definition `alias x=...`, `unalias` | `typeset.c:833-834`, `:1445-1446`, `:1571` |
| `typeset` attribute changes on an existing non-null variable without assignment, typeset on a non-null array (issue #409 workaround), unset of a static variable | `typeset.c:798-799`, `:918-919`, `:1549-1550` |
| `typeset -T` type definition, `enum` | `xec.c:1046-1047`, `nvtype.c:1359-1360`, `enum.c:248-249` |
| `${ ...; }` inside a virtual subshell | `macro.c:2484-2485` |
| Redirection `>&-`/`<&-` on a compound command, or of fd 1 inside a comsub (issues #161, #784, "TODO: find the elusive real fix") | `xec.c:1747-1764` |
| `exec`/`redirect` or a forking builtin redirecting fd 1 inside a comsub (hang workaround, "TODO: actually fix the bug") | `io.c:1569-1587` |

**Not** triggers, which is just as informative:

- **`&`.** A background job inside a virtual subshell is forked from the
  parent and tagged with the subshell's env id; `job_subrestore` drops it at
  exit (`jobs.c:1940-1948`). (The man page lists "asynchronous execution",
  `sh.1:868-869`; the code only forks the job itself.)
- **`exec cmd` without `-a`.** It runs `cmd` as an ordinary child and then
  `siglongjmp(SH_JMPEXIT)` ends the subshell (`bltins/misc.c:152-163`).
  `exec` with only redirections becomes a subshell-lifetime fd save (a.2).
- **`trap ... EXIT`.** The EXIT action runs at the end of the virtual subshell
  (`subshell.c:1950-1963`; NEWS L1016 fixed a regression that forked here).
- **`cd`, `umask`, `set -o`, function definitions, `hash`, `$RANDOM`.**
  All are scoped.
- **External commands.** They are spawned (a.4).

---

## (c) Pitfalls 93u+m found and fixed

`NEWS` has ~95 entries mentioning subshells. Grouped by cause; "L" is the NEWS
line. **[lesh]** marks the ones a C++ shell with value-semantic tables,
an arena, fibers and flag-based unwinding would still meet; **[ksh-only]** the
ones caused by ksh's design that lesh does not share.

**Variables, by far the largest group**

- Arrays and compound/associative elements saved or restored wrong: L257,
  L269, L273, L277, L282, L286, L1658, L2548, L4045. **[lesh]** for the
  general case: an element write must save the whole array binding first.
  lesh's arrays live in `_arrays` slots (#283); saving per element would repeat
  ksh's mess.
- Special variables with side effects lost or leaked: PATH/LANG/LC_* after
  unset (L4406), IFS (L4406, L625), TMOUT (L1445), LINENO (L3266), readonly on
  `$_`/`RANDOM`/`LINENO` (L4259), special-variable leaks (L635). **[lesh]**:
  every variable with a write hook, every cache (`_ifs_entry`,
  `_export_gen`/env block, `command_hash` vs PATH, OPTIND/`_getopts_offset`,
  FUNCNEST, history settings) must be re-derived on restore. lesh's
  `run_rebinding_hooks` (`shell_state.h:1457`) is that mechanism already.
- Functions that set variables leaked them (L4300), `typeset` attributes
  leaked (L4045). **[lesh]**: the save hook has to sit on *every* write path,
  including attribute-only changes (`typeset -x`, `-r`, `-i`, `export`,
  `readonly`, `unset`), not only value writes.
- Use-after-free and leaks on restore, discipline functions, `typeset -T`
  types: L423, L529, L617, L620, L802, L1334, L1413, L1719, L2063, L3957,
  L3962. **[ksh-only]** mostly: ksh clones `Namval_t` nodes whose values are
  shared pointers with `NV_NOFREE` bookkeeping (`subshell.c:1141-1147`,
  `:841-863`). lesh's `variable` owns a `std::string`; a saved record that
  owns a copy cannot dangle. Still **[lesh]** in one place: `function_definition`
  references source text that `forget_source` frees on its last reference, so
  a function defined and dropped inside the layer must release its source.

**Output capture**

- Output out of order, truncated or lost with several writers, background
  writers, `2>&1` through pipes, `/dev/fd/N`: L300, L412, L676, L97, L304,
  L1455, L1001, L1865, L3826. **[lesh]**: as soon as a buffer-backed capture
  shares writers with real fds, ordering is the problem. ksh's answer after 30
  years is one pipe per child, drained in program order (a.4).
- `test -t 1` true inside a comsub (L4494). **[lesh]**: #291 already refuses
  `-t`; the general rule is "fd 1 is not a terminal inside `$( )`".

**Signals and traps**

- Parent's signal interrupting a virtual subshell, losing its output (L333),
  signal during restore crashing (L664), SIGPIPE in a subshell pipeline
  breaking the parent (L1516), traps ignored when the subshell is the script's
  last command (L2508), DEBUG trap corruption (L3684, L3697), signals ignored
  after an external command in a subshell (L4029). **[lesh]**: lesh's traps run
  at command boundaries from a pending flag, so the rule "a trap the parent set
  fires after the layer exits, not inside it" has to be written. The
  restore-time crash is **[ksh-only]** (async longjmp during cleanup).
- PID instability: a virtual subshell that later forks changes `${.sh.pid}`;
  this is why `trap` forks (L2553, L3998). **[lesh]** if lesh ever exposes
  `BASHPID`/`sysparams[pid]`.

**cwd**

- Security: if the parent's cwd becomes unreachable mid-subshell the shell
  must not continue in the wrong directory (L3747), so restore failure is
  fatal. **[lesh]**.
- Performance: opening `.` on every entry was a measurable cost (L1341).
  **[lesh]**: open the cwd fd lazily, at the first `cd` inside a layer.
- `cd` with PWD unset, or cwd undeterminable (L2702, L3706). **[lesh]**.

**fds**

- `exec`/`redirect` fds surviving the subshell (L4065), `>&-` persisting
  (L2746, plus the still-open workaround forks in `xec.c:1747-1764` and
  `io.c:1569-1587`). **[lesh]**: needs the subshell-lifetime save list.
- fd leak when forking nested subshells (L1069), `pwdfd` leaked into children
  (`sh_clear_subshell_pwdfd`, `subshell.c:1722-1748`). **[lesh]**: every fd the
  layer holds must be CLOEXEC and closed in a lazily forked child.

**Jobs and process groups**

- Background jobs in nested subshells corrupting program flow (L3228),
  jobs lost after `${ }` (L3627), `-m` subshells not leading groups (L877,
  L3630), Ctrl-Z of `(vi)` (L2960), job-control output from a subshell after
  `eval` (L2953), hangs with `set -m` in a subshell (L211). **[lesh]**: anything
  that touches the terminal or process groups while a layer is active. ksh's
  answer is to fork interactive `( )` up front.

**Exit status**

- Signal-terminated last command not giving 256+n (L2504); 8-bit truncation
  (`subshell.c:2223-2227`). **[lesh]**.

**Specific to lesh's runtime**

- **Arena.** A body run in-process allocates from the executor's `_pool`. The
  forked child's arena died with it; an in-process body's does not. `capture`
  already parses into a local `buffer_pool` (`executor.cpp:5086`) and
  `eval`/`.` rewind a nested pool per command (`substrate/arena_blocks.h:37-41`);
  the virtual body must do the same, or `while :; do x=$(f); done` grows the
  pool for the life of the loop.
- **Fibers.** The execution fiber has an 8 MB reserve stack (ADR-0011). Nested
  virtual subshells recurse on that stack instead of in new processes. This is
  *good* for the ASan VM-map-entries panic (CLAUDE.md): no forks, no panic.
  But it needs a depth cap (ksh has none specific; it relies on
  `sh.lim`/recursion limits). Separately, ADR-0011 keeps the emitter fibers
  parked while executing, so a temporary `chdir` inside a layer is invisible to
  them today. If the "turn on the command-boundary yield" door
  (ADR-0011, the "accepted ledger line" paragraph) is ever opened, every emitter that reads relative paths
  (git prompt module, completion) would see the subshell's cwd.
- **Extensions.** LuaJIT state (ADR-0006/0012), `lesh_hook` C callbacks
  (#260) and extension builtins (`_extension_builtins`) hold state the layer
  cannot roll back. ksh has the same hole in principle for `builtin -f`
  libraries, and forks for `builtin` itself (`typeset.c:1259`).
- **Unwinding.** ksh's restore runs after `siglongjmp` from any depth, which is
  where most of its "crash during cleanup" bugs come from (`subshell.c:2067-2078`
  documents one). lesh unwinds with `_exit_requested`/`_aborting` flags and
  ordinary returns, so the restore runs on a normal stack. That removes a class
  of bugs but means every construct must keep honoring the unwind flag.

---

## (d) A design for lesh

### d.1 What lesh has, and what each piece of subshell state needs

The owner's framing: a **layer above the state**, not a clone. ksh93 is
exactly that, so the map below names the existing lesh piece to generalise,
what is missing, and what ksh does for it.

| State | lesh piece today | Missing | ksh93's answer |
|---|---|---|---|
| **Variables** (scalars, arrays, attributes, export) | #285's undo list: `_shadowed` records (`shell_state.h:1442-1450`) with `_scope_marks`; `make_local` moves the hidden binding out (`shell_state.cpp:1953-2003`); `leave_function_scope` puts records back and re-runs hooks (`:2004-`). | (1) A **subshell mark** on the same list. (2) A **save-on-first-write** call on every write path: `set_variable` (`:744`), `unset` (`:929`), the array writers (`array_target`, `element_target`), attribute changes, `make_local` itself, `export`/`readonly`. 42 sites touch `_vars` in `shell_state.cpp`; funnel them. (3) **Copy, not move**: `make_local` moves because the call gets a fresh empty binding; a subshell write keeps the old value visible until overwritten, so the record copies the binding (including the Array storage and `attribute_extra`). (4) An O(1) "already saved in this layer" test; ksh's linear scan (`subshell.c:1106`) is quadratic. A per-layer generation stamp in the variable's padding, or a small set keyed by name. (5) On leave, restore through the same path as `leave_function_scope`, which already re-runs `run_rebinding_hooks` and bumps `note_write`. `_ifs_entry` is cleared by `erase_variable` but a restore that *assigns* must clear it too. | Copy-on-first-write per node, linear-scan dedupe, restore walk (`assignok_impl`, `nv_restore`). Arrays: save the whole array on first element write (`subshell.c:1095-1105`). |
| **`local` inside a layer** | `_scope_marks` per call | A function called inside a layer pushes its own marks above the layer mark; leaving the layer must first unwind any calls still open (an `exit` from inside a function inside `( )`). The undo list order already guarantees this if the layer leave pops to its mark. | `sh_subscopeclose` re-homes saved records when a function scope inside the subshell closes (`subshell.c:739-786`). Unneeded in lesh if records are name-keyed rather than pointer-keyed. |
| **Functions** | `_functions` map, `drop_function`/`forget_source` | Same undo list with a record kind `function`: save `function_definition` (or "absent") on first define/unset. Restore must `drop_function` what the layer defined. `_hook_functions` bits (`shell_state.h:1369`) must be recomputed. | View dictionary layered over the parent's (`sh_subfuntree`). |
| **Aliases** | `_aliases` map | Either an undo record (`alias` kind) or **fork on `alias`/`unalias`**, as ksh does. Aliases inside `$( )` are rare; forking is the safe first cut. | Fork (`typeset.c:833`, `:1445`). |
| **Options** | #286's lazy snapshot: `note_option_write` → `save_options_for_calls` (`shell_state.h:1694-1696`, `shell_state.cpp:2141-2147`); `put_option_state` | A layer snapshot. `option_state` is a few words, so **copy on entry, restore on exit** unconditionally, like ksh. (Or extend the lazy test to `_scope_marks.size() + layer depth`.) | Struct copy (`subshell.c:1777`, `:2087`). |
| **Traps** | `signal_state _signals`; `enter_subshell` resets handlers (`shell_state.h:1052-1053`); #286's `_saved_traps` per call level (`note_trap_change`, `shell_state.cpp:2190-2200`) | Snapshot the trap table on entry, apply the subshell reset as *table state* (so `trap` lists what a subshell shows), restore on exit. **Setting a real-signal trap inside the layer forks** (ksh's rule; the OS disposition and PID must be real). EXIT trap: run at layer exit (lesh's `run_exit_trap` with `_exit_trap_ran` cleared, as the fork paths do). Signals the parent traps that arrive during the layer: leave them pending and let the boundary after the layer run them. | Copy + reset + `funtrap` deferral; fork for real-signal traps. |
| **cwd** | Kernel cwd plus `PWD`/`OLDPWD` variables; `cd` in `builtins.cpp` (`:358-450`) | **Lazy directory fd.** At the first `cd` inside a layer (not on entry; NEWS L1341), `open(".", O_RDONLY|O_DIRECTORY|O_CLOEXEC)`; if that fails (unreadable dir, EMFILE), fork instead. On layer exit, `fchdir` back if a `cd` happened; failure is fatal (NEWS L3747). `PWD`/`OLDPWD` come back through the variable layer. `chpwd` hooks and `directory_console` must not record a directory the user never visited (see f.5). | `pwdfd` + `fchdir`, fork if not obtainable, panic if not restorable. |
| **umask** | `umask` builtin calls `umask(2)` | Save the value on first `umask` in a layer, restore on exit. | Copy, restore if changed. |
| **Resource limits** | `ulimit` builtin | Fork on `ulimit` with a limit operand. | Fork. |
| **Positional parameters** | `_positional` + `_positional_offset` (#273) | Save on first `set --`/`shift`/`getopts` (which moves `_getopts_offset`) in the layer; restore on exit. A move-out and copy-in on first write, like the variable records. | Struct copy of `sh.st` plus refcount. |
| **`$?`** | `_last_status` | Nothing: the layer's status is the body's last status, set by the caller. Truncate to 8 bits, and map a signal death the way `status_from_wait` does. `_trap_entry_status` reset as `enter_subshell` already does. | `exitval &= SH_EXITMASK`. |
| **`$!` and jobs** | `$!` is variable `!` (`executor.cpp:2256`, `:4761`; covered by the variable layer); `_background` vector in the executor | Save `_background`'s size on entry; on exit, move jobs started inside to a "detached" list the parent reaps silently, and do not let the parent's `wait` see them. `cmd &` inside a layer forks only `cmd`, from the shell, as ksh does. | `job_subsave`/`job_subrestore`, env tagging. |
| **Command hash** | `command_hash _commands` (`shell_state.h:1606`). `capture_by_spawn` already declines to remember (`executor.cpp:5035-5037`) | Same rule for any layer: no remembering while a layer is active, and `hash` with operands inside a layer gets an undo record or forks. PATH restore re-runs the PATH hook, which already resets the table. | View layer (`sh_subtracktree`). |
| **fds** | `saved_fd` list per command (`executor.cpp:374-395`, `:885-901`); `exec`'s redirections are applied for the shell's lifetime by `run_exec` (`executor.cpp:3855-3861`) | A **layer-lifetime `saved_fd` list**: when a layer is active, `exec`'s redirections save into it instead of applying permanently; restore on exit. A layer may hold several entries for the same fd (nested `exec`s); restore order already handles that. | `IOSUBSHELL` filemap entries. |
| **Output (`$( )`)** | #291's `output_sink` with `set_captured_output(&_capture_text)` (`capture_in_process`, `executor.cpp:4998-5010`), builtins that write through it | (1) Builtins that write to fd 1 directly (leshnici's `cat`/`head`/`ls`, `byte_stream.h`) must write through the sink or force a real fd. (2) **A real fd when a process is involved**: each external command or forked stage started from a virtual `$( )` gets its own pipe on fd 1; the shell drains it into the capture string while it waits (the foreground wait on the execution fiber already parks; it can poll the pipe and the pid together). Background writers' pipes are drained at layer exit, blocking until closed (ksh's `sh_comsubpipedrain(0)`). (3) `>&1` dups, `/dev/stdout`, process substitution, `test -t 1`: either give fd 1 a pipe for that command or fork. | Memory → temp file → per-child pipe (a.4). |
| **Exit and errors** | `_exit_requested`/`_aborting`, `contain_abort` (`executor.h:382-411`); eval and dot scripts contain | A **`contain_subshell_exit`** at the layer boundary: any `_exit_requested` reaching it (from `exit`, `set -e`, `${x?}`, a special-builtin error, `abort_to_eval`) ends the layer with the requested status and is cleared. This is what `_exit` in the forked child does today. | `siglongjmp` to the `SH_JMPSUB` checkpoint. |
| **Process identity** | `$$` stays the parent's (POSIX); no `BASHPID` | Nothing, unless lesh adds a "current pid" parameter; then it must be the parent's pid in a layer and must make `trap` fork (ksh's reason). | `.sh.pid` unchanged in a virtual subshell. |
| **Lua, C hooks, extension builtins** | `lua_console`, `_hooks`, `_extension_builtins` | No rollback is possible. Either fork when the layer calls into them, or declare that hooks observe the layer (see f.5). | `builtin` forks; loaded builtins are on their own. |

### d.2 Lazy fork for lesh

`fork_out_of_layer()` is the general fallback, so every trigger in (b)
becomes one call:

1. If the layer captures, move the capture string so far into the output
   pipe's buffer, or write it to the pipe after the fork.
2. `fork()` from the execution fiber (the existing fork sites already do this).
3. **Parent:** record the child's pid on the layer, raise an unwind flag that
   stops at the layer boundary (a third flag beside `_exit_requested` and
   `_aborting`, or `_exit_requested` with a "layer" target), return. At the
   boundary, restore state, wait for the child, take its status, drain its
   output.
4. **Child:** drop every layer record **without** restoring (the child's
   current state *is* the subshell's), close the layer's cwd fd, clear the
   layer stack, `enter_subshell()` as the fork paths do, continue the body, and
   `_exit` at the boundary.

The parent's flag unwind runs through ordinary returns, so unlike ksh no C++
destructor or arena mark is skipped.

### d.3 Phases, cheapest and safest first

Each phase keeps a bisect switch (f.1) and ships with ports from
`src/cmd/ksh93/tests/subshell.sh` (1,565 lines) for the state it touches.

**Phase 0, done.** #290 `posix_spawn`, #291 no-fork `$( )` for one command or
one pure builtin, #303 operand rules, #306/#307 exec in place for `&`/`( )`.

**Phase 1: `$(<file)` in the parent (#296).** Independent of everything below.
ksh's test is `macro.c:2450`: no words, no assignments, only a redirection.

**Phase 2: the layer, with no caller.** In `shell_state`: a layer mark on the
undo list, save-on-first-write for variables (all write paths), functions,
positional parameters, umask, options and traps; restore on leave; the
"already saved" test; the layer-lifetime fd list in the executor; the
contain-at-boundary unwind. Tested directly in unit tests (enter, mutate, leave,
compare a full state dump), including arrays, attributes, special variables and
`local` inside a layer. No behaviour change.

**Phase 3: virtual `$( )` for builtin-only bodies.** Extend #291 from "one
pure builtin" to "any body whose commands are builtins, functions and
control flow", inside a layer, output through `output_sink`. Fork *up front*
(no lazy fork yet) when a static scan of the body sees an external command, a
pipeline, `&`, `exec`, `trap` on a signal, `ulimit`, `alias`/`unalias`, `cd`
to a path that cannot be checked, a redirection of fd 1, or a call into
Lua/extension builtins. Functions, `eval` and `.` are dynamic: at the first
cut, a call to one forks up front. That leaves the commonest helper shape,
`x=$(f)`, still forking, so admitting functions is Phase 4's first job.

**Phase 4: lazy fork.** `fork_out_of_layer()` (d.2) replaces the static scan:
the layer runs anything and forks at the first trigger. Functions, `eval` and
`.` are admitted.

**Phase 5: children inside the layer.** External commands and pipelines
inside a virtual `$( )` or `( )` are spawned from the shell (reusing
`spawn_without_fork` and the #290 rules), each with its own capture pipe when
capturing. Now `$(a | b)` and `(cd d && make)` cost only their commands.

**Phase 6: virtual `( )`.** Non-interactive first: scripts and `-c`, where
`( )` has no terminal role. Interactive foreground `( )` is f.2.

**Phase 7 (separate decision): last pipeline stage in the shell.** ksh and
zsh do it; it changes `echo x | read v`. It needs the layer only if the last
stage is itself a `( )`.

**Phase 8 (separate decision): utilities as builtins in `$( )`.** leshnici
already has `cat`, `head`, `tail`, `ls` as builtins behind `set -o leshnici`.
ksh's PATH-binding (`/opt/ast/bin` as a PATH entry that resolves to builtins)
is an alternative switch that keeps PATH semantics visible. Either way they
must write through `output_sink` and follow ksh's EPIPE rule (a.7).

---

## (e) The three tickets

**#289 (exec the last external command in `$( )`/`( )`).** Mostly overtaken.
`( )` got it from #306/#307. For `$( )`, ksh never execs in a virtual
subshell; it spawns from the parent, which lesh already does for one-command
bodies (`capture_by_spawn`). Rewrite #289 as: *"In the forked `$( )` fallback,
claim the last command (as #306 does for `( )`), so a body that had to fork
does not fork twice."* Keep it small. It stays useful for Phase 4's forked
child and costs one `claim_last_command` call, but `capture` runs the body
through `run_source` line by line (`executor.cpp:5168`), so the claim must be
taken on the last command of the last line. Not a prerequisite for anything
below.

**#296 (`$(<file)`).** Keep. Add ksh's evidence: `macro.c:2450-2482` reads in
the parent with no subshell; and NEWS L7, today's fix: the redirection must
not disturb any fd of an enclosing virtual subshell, so open with CLOEXEC on a
fresh fd ≥10 and never touch fd 0. `$(<#pattern)` and `$(<#((expr)))`
(IOLSEEK, `macro.c:2456-2475`) are ksh-only and out of scope.

**#132 (spawn-self subshells).** The premise sentence is wrong and should be
struck: ksh93 restores cwd with `fchdir` to a held directory fd
(`subshell.c:2163-2184`) and the fd table with dup-to-≥10 save records
(`io.c:2127-2305`), in-process, and has done so since 1993. Replace #132 with
two tickets:

1. **"Virtual subshells" epic**, built from (d.3) Phases 2-6, each a ticket.
   Acceptance per phase: the targeted gtest filter, the sanitized gate, and the
   per-file conformance sweep (CLAUDE.md "Measuring"), plus a timing table for
   `x=$(f)`, `(cd d; :)` and `(cd d; cmd)` on the release binary.
2. **Spawn-self, re-scoped to the residue**: what still forks after the
   layer exists. That is shell code in a background job (`{ ...; } &`,
   `f &`), non-last shell-code pipeline stages, interactive foreground `( )`
   if f.2 decides to keep forking it, and each fork trigger in (b). The
   measurement items in #132 (spawn latency, the state surface, the tcsetpgrp
   race, the CLOEXEC audit) still apply, against a much smaller surface. The
   CLOEXEC audit is needed by the layer anyway: the layer's cwd fd and capture
   pipes must not leak into spawned commands. Park this until the epic's
   numbers are in.

#132's motivation (no fork to continue running shell code → no parking or
quiesce) is only partly met by the layer: background and pipeline shell code
still forks. Say so in the rewrite.

---

## (f) Open questions for the owner

1. **Bisect switch.** Extend `LESH_SPAWN=fork` to also disable the layer
   (one "give me the old process model" switch, as #291 did), or add
   `LESH_SUBSHELL=fork`? The layer's failure modes (state leaking out) differ
   from spawn's (signals, fds), so a separate switch bisects better.
2. **Interactive `( )`.** ksh forks a foreground `( )` at an interactive
   prompt so Ctrl-Z works (`subshell.c:1928-1936`). lesh could virtualise it
   and run the body on its own fiber, which *can* be suspended: park the fiber
   on Ctrl-Z and resume it on `fg`. That is new ground (no shell does it).
   Fork (ksh's answer), or fiber (lesh-only)?
3. **What may run in a layer without forking.** `alias`, `hash`, `builtin`,
   `bind`, `history`/`fc`, `leshper ...`, `emulate`, `setopt` of a terminal
   option: each needs either an undo record or a fork trigger. Proposal: fork
   by default; add undo records only where measurement shows the shape in real
   scripts.
4. **Extension state.** Lua functions, `lesh_hook` subscribers and extension
   builtins cannot be rolled back. Fork at the first call into them, or run
   them in the layer and document that their own state is not scoped (zsh
   modules have the same issue)? A per-builtin "pure" flag (as #291's list
   is, informally) is a middle way.
5. **Hooks with outside effects in a layer.** `chpwd` runs on `cd`. In a forked
   subshell its effects die with the child; in a layer, shell-state effects are
   rolled back but a zoxide-style directory record or a Lua write is not.
   Suppress `chpwd` and directory recording inside a layer, or run them?
6. **Pipeline last stage in the shell** (Phase 7). zsh parity says yes;
   POSIX allows either; dash and bash (without `lastpipe`) fork it. Adopt, and
   under which emulation?
7. **Output ordering contract.** Adopt ksh's per-child pipe design for
   children inside a virtual `$( )` (correct ordering, blocks on background
   writers, NEWS L412), or the simpler "the first child switches the whole
   capture to one pipe the shell drains while it waits"? The second deadlocks
   if a builtin then writes more than a pipe buffer before the shell next
   drains, which is why ksh did not do it.
8. **Depth cap.** Nested layers recurse on the 8 MB execution-fiber stack.
   Reuse `FUNCNEST`'s limit, add a separate one, or fall back to forking past
   a depth?
9. **Is #289 still worth a ticket of its own**, or folded into Phase 4's
   forked-child path?

---

## 7. Measured and claimed gains

**Claims in ksh's own documentation.** "Creating processes is expensive, so as
a performance optimization, a subshell of a non-interactive shell may share
the process of its parent environment" (`sh.1:865-867`). "The performance of
virtual subshells has been significantly improved by avoiding unnecessary
syscalls to save and restore the working directory" (NEWS L1341). No numbers
are published in the tree.

**Measured here**, 2026-12-19, this machine, idle, 2000 iterations of each loop
body, wall clock per iteration including loop overhead, two runs each (second
run in brackets where taken). ksh is the system 93u+ 2012; lesh is
`build/release/lesh` built 2026-12-19 12:21. The loop scripts were
throwaway and are not kept.

| Body | ksh 93u+ | dash | bash | zsh | lesh |
|---|---|---|---|---|---|
| `x=$(echo hi)` | 42 µs | 639 | 677 | 678 | 47 (#291 lane) |
| `x=$(echo a; echo b)` | 40 [43] | 624 | 667 | 722 | 658 [699] |
| `(cd /tmp; :)` | 46 [45] | 649 | 704 | 683 | 691 [702] |
| `x=$(/usr/bin/true)` | 2156 [2254] | 1859 | 1823 | 1826 | 1041 [1297] (#290 spawn) |
| `(cd /tmp; /usr/bin/true)` | 1724 [2025] | 1920 | 3409 | 2040 | 2025 [1985] (#306 exec in place) |

Reading:

- A fork on this machine costs ~600-650 µs (not the ~100 µs #132 assumed).
  The virtual subshell removes all of it: **~15x** for any shell-code `( )` or
  `$( )` beyond #291's one-builtin lane.
- With an external command, the 2012 ksh gains little: it still forks for the
  external. lesh's `posix_spawn` lane is already faster than every shell
  measured. Phase 5 (layer + spawn) should bring `(cd /tmp; /usr/bin/true)`
  from ~2000 µs to about the `$(/usr/bin/true)` figure, ~1000-1300 µs.
- 93u+m spawns externals with `posix_spawn` (`SHOPT_SPAWN` defaults on,
  `include/path.h:30-34`), so its external-command rows would be closer to
  lesh's than the 2012 binary's are. It was not built here.
