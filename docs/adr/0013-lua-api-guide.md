# ADR-0013: The Lua API guide

**Status:** Accepted
**Date:** 2026-12-17

Builds on [ADR-0006](0006-luajit-as-the-extension-runtime.md) (LuaJIT, `jit.off`,
lazy environment) and [ADR-0012](0012-init-lua-and-the-luajit-runtime.md)
(init.lua, the runtime, the first five bindings), and amends ADR-0012's rule for
unknown option names. Part of the LuaJIT epic #263. The user-facing text is
[`docs/lua/README.md`](../lua/README.md) and the per-function contract is
[`docs/lua/reference.md`](../lua/reference.md). Tickets that implement it: #276
(native primitives and table forms), #259 (keymaps, actions, theme), #260 (hooks,
builtins, prompt modules), #261 (reactors, async, completion) and #262 (settings).

## Context

#258 shipped a Lua runtime with five bindings and no rules for the ones after
them. Four tickets were queued with their own API sketches, and nothing said how
the sketches fit together, what each call may cost, or what happens when a call
fails.

**The benchmark that started this.** #276 measured the same 1,802-line setup two
ways: init.lua, cached, added 0.77 ms to an interactive start, and `.leshrc` added
1.42 ms. Most of the Lua cost was `lesh.cmd("alias ...")`, which sends every line
through the shell parser to reach a table the binding could write directly.
Config written as shell code inside Lua pays for both languages.

**The ABI already has a shape.** `src/leshper/abi.h` and `src/ui/prompt/abi.h`
are flat C: opaque handles, one `int32_t` status space, copy-in and copy-out,
lists as a pointer and a count, additive growth only. #259 decided that Lua
reaches them as a table of function pointers cast through the FFI, not `ffi.C`,
because the release binary exports 26 of the ~95 `lesh_*` symbols (facts doc
§1.1). (#276 measured that table against `lua_CFunction`s and chose the
latter; see "Two layers".) Neovim splits its Lua surface the same way: `vim.api.nvim_*` is the thin,
stable binding and `vim.*` is the convenient layer written over it.

**Rex.** Rex is a terminal multiplexer whose Lua API was reviewed for this
guide. Several of its ideas are adopted below: first-class actions, events
named and delivered as one table, jobs that take an argv, a dry-run of the
config, reload that keeps the last good config, and provenance on every
registration. Rex has no way to unsubscribe a handler, sandboxes `io.popen` and
`os.execute`, and offers blocking `wait` and `sleep`. lesh does not copy those
three.

**The owner's decisions of 2026-12-17**, recorded here and not reopened:

1. Errors split by cause. A programmer mistake raises a Lua error with file:line.
   An environment failure returns `nil, err`.
2. An unknown option or setting name warns in one line and loading continues. A
   wrong type still raises.
3. Config is primitives plus table forms. There is no `setup()`.
4. This guide lands before #259.

## Decision

### Config is data

A setter writes into the shell's own native table: the option table `set -o`
reads, the alias table `alias` reads, the variable table, the keymap registry
`bind` edits. There is no Lua-side config store and nothing re-reads Lua later.
After init.lua returns, the shell runs exactly as it would had the same state
come from builtins, and **no Lua runs per keystroke unless the user bound a Lua
function to a key.** This is spec §8's "no config store", kept.

### One crossing per table

A **crossing** is one transition from Lua into lesh's native code. Every setter
has a single form (`lesh.opt.noclobber = true`) and a table form
(`lesh.opt{ noclobber = true, pipefail = true }`), and the table form is one
crossing, whatever its size. Types are checked in Lua before the crossing, so a
wrong type raises with nothing applied. Unknown names are reported per entry by
the crossing and the known ones apply.

The reason is the interpreter. With `jit.off()`, every call from Lua into C
goes through the interpreter's call path and the work around it (argument
checks, the metamethod that reached it), which is the reason a 1,800-line config
must not make 1,800 of them. #276 asserts it with a counter test: every
shell-state verb increments `lesh::runtime::abi_crossings()`, and each table form
moves it by exactly one.

### Two layers

- **`lesh.api.*`** is a 1:1 binding over the C ABI, one thin `lua_CFunction` per
  verb (amended by #276, see below). Each function is named after the verb with the `lesh_` prefix dropped
  (`lesh_buffer_read` is `lesh.api.buffer_read`), takes the verb's arguments in
  the verb's order, and uses its units: 0-based byte offsets. It is stable for as
  long as the verb is, which by the ABI's additive rule is for ever.
  `LESH_ERR_INVAL` raises; any other negative status returns `nil` and the
  status's name (`"notfound"`, `"refused"`, `"superseded"`, `"recursion"`).
  `LESH_ERR_TOOSMALL` never reaches Lua: the binding grows its scratch buffer and
  retries.
- **`lesh.*`** is the ergonomic layer, written in Lua on top of `lesh.api`. It
  takes tables, uses Lua's 1-based indices, adds the table forms, the warnings
  and the provenance, and may change shape between API levels
  (`lesh.version.api`).

A capability that has no ABI verb gets one, added under the ABI's additive rule,
before it gets a `lesh.*` function. Nothing in `lesh.*` reaches C++ by another
door. The five bindings #258 shipped were `lua_CFunction`s over `shell_state`
and predated this rule. #276 moved `lesh.var`, `lesh.env` and `lesh.opt` onto
`lesh.api` over the shell-state verbs (`src/runtime/abi.h`). `lesh.cmd` stays a
`lua_CFunction` of its own: it runs shell code through the executor, which no
shell-state verb reaches.

**The mechanism is `lua_CFunction`, measured (#276, amending the FFI function
table #259 had planned).** We ship with the JIT off (ADR-0006; since #261, every
chunk lesh loads interpreted), and with the JIT
off LuaJIT runs an FFI call through the interpreter's generic C-call path. #276
measured both mechanisms on the release build, in a state set up as the shell
sets it up (`luaL_openlibs`, `jit.off`), arm64 macOS, calling the same verb
either way:

| Call | FFI, `ffi.cast` function table | `lua_CFunction` |
|---|---|---|
| `option_get`, JIT off | 75-88 ns | 10 ns |
| 100-entry `alias_set`, JIT off | 10.5 µs | 2.9 µs |
| `option_get`, JIT on | 1.6 ns | 9 ns |
| 100-entry `alias_set`, JIT on | 2.0 µs | 2.9 µs |

Neither allocated on the Lua heap per call. The FFI wins only with the JIT
on, which lesh does not ship, so `lesh.api` is `lua_CFunction`s. Strings still
cross as borrowed `(pointer, length)` views: `lua_tolstring` returns the Lua
string's own bytes, and the verb copies each one once, into its final storage.
The two-layer rule is unchanged; only the mechanism moved. A `lua_CFunction`
also needs no symbol export, so the `ffi.C` problem (facts doc §1.1) does not
arise.

**`lesh.*` is bytecode in the binary.** `src/lua/prelude.lua` is compiled at
build time by a host tool linked against the same `libluajit.a`, and loaded on
the first touch of `lesh.opt`, `lesh.var`, `lesh.env`, `lesh.alias` or
`lesh.api`. Parsing the source on every start cost ~0.14 ms; loading the
bytecode is below the start-time noise.

### Cost classes

Every function documents one of four **cost classes**: when lesh calls it or
when it is meant to be called, and what it may therefore spend.

| Class | Runs | Rule |
|---|---|---|
| config-time | while init.lua and its modules load, or during a reload | lesh's side allocates only what it stores: at most one allocation per stored value, none for the crossing. One crossing per table. Counts against startup. |
| per-command | once per accepted line: hooks, Lua builtins, `lesh.cmd`, job starts | lesh's side allocates nothing in the warm state beyond what the command itself stores. Must not block the loop. |
| per-prompt | once per prompt render or prompt tick | lesh's side allocates nothing in the warm state. No fork and no blocking I/O. Its result is cached for the render. |
| per-keystroke | once per key or buffer change: Lua-bound keys, buffer views, reactors, completion providers, timer and job callbacks | lesh's side of the call allocates nothing on the warm path. Arguments are borrowed views. |

**Allocations are minimised in every class, not only per keystroke** (owner,
2026-12-17). The rules bind lesh's side: the crossing, the arguments and the
event table. What the user's own function allocates is the user's.

- **Strings cross as borrowed `(pointer, length)` views** of the Lua string. lesh
  copies a string once, into the place that keeps it, and never into a
  temporary first.
- **A batch is sized once.** A table form passes its entry count, so the target
  table reserves for all entries in one step instead of growing per entry.
- **No per-call scratch on the heap.** Decoding a batch uses a fixed scratch
  buffer owned by the binding, or the arena, reset after the crossing; no
  `std::vector` or `std::string` is built per call.
- **Event tables are reused.** Each hook owns one event table, refreshed in place
  before every call. Its fields are valid during the call; a handler that keeps a
  value copies the field, as with borrowed views. Building a fresh table per
  call would allocate on every command and every prompt.
- **Enforced by tests.** Each class has an `AllocationTest` case on lesh's side: a
  table form of N entries performs at most N allocations (one per stored
  value) and zero for the crossing itself; a warm hook dispatch, prompt module
  call and key callback perform zero.

**Borrowed views.** A per-keystroke callback receives a view of the buffer, not
a string. The binding owns one scratch buffer, fills it with
`lesh_buffer_read` (the ABI still lends no pointer), and hands Lua a view over
it that is valid only until the callback returns. `buf:len()`,
`buf:cursor()`, `buf:byte(i)` and `buf:has_prefix(s)` read it without
allocating. `buf:text()` and `buf:sub(i, j)` copy into a Lua string, and the
reference says so on each. A view used after its callback returned raises.

### Nothing subscribed costs nothing

Each event site tests one flag, set while at least one handler is subscribed,
before it builds an event table or enters Lua. `lesh.*` namespaces stay lazy, as
#258 built them. A plugin may load lazily: `lesh.lazy{}` names a module and the
keys, commands or events that trigger its `require` (lazy.nvim's idea). Until a
trigger fires, each trigger costs a placeholder of the shell's own kind: an
action bound to the key, a builtin, a hook. The trigger that loads the module
then runs against what the module set up, so the first key press is not lost
(#277).

### Async is coroutines on the shell's fibers

A key binding, a timer or job callback, and a function given to `lesh.async`
each run as a Lua coroutine, a *task*, on the machinery #259 built for key
bindings; #261 added no second one. Inside a task, `lesh.run`, `job:wait()` and
`lesh.sleep(ms)` yield the coroutine back to the loop; outside one they raise,
because there is no blocking wait. The loop resumes the task when its job,
timer or sleep has news, on the host stack and only at the prompt: no task
resumes while a command runs. A Lua reactor runs on its own fiber with its own
`lua_newthread`, per the facts doc §4.2 and ADR-0011, and never shares that
thread with another fiber. It enters its function with `lua_pcall` on the
fiber's stack, and `req:superseded()`, a fiber yield since #202, parks the fiber
inside that pcall while the host runs Lua on other threads (the Tarantool
model).

**Timers coalesce.** A repeating timer that missed ticks, because a command was
running (ADR-0011 takes the timer topic out of the poll set while one runs),
because the loop was busy, or because its previous call is still waiting, fires
once on its next chance, with the missed count in its event table. It does not
replay the backlog.

**At most 256 live timers.** `lesh.timer` past the cap returns
`nil, "timer limit (256) reached"` and creates nothing. Rex chose 1024 for a
multiplexer, where many panes may each own timers. A shell has one buffer and
one prompt, and its real uses are a handful: a prompt clock, a status poll, a
job watcher. The cap exists to catch the leak, a timer started per prompt and
never stopped, and at 256 that leak shows within a few hundred prompts instead
of growing quietly. It also bounds a worst-case tick to 256 protected calls on
the host stack. #261 measured that tick in release: 23.5 µs, 92 ns a timer,
for 256 callbacks that each increment a counter.

**At most 64 live jobs.** Each job is up to three descriptors in the loop's
fixed poll set. Past the cap `lesh.job` returns `nil, "job limit (64) reached"`.

**A job belongs to the code that started it** (Rex's rule), unless started with
`detach = true`. A job a task started is stopped when the task ends, and one a
hook or a Lua builtin started when that call returns. "Ends" for init.lua: a job
started at config time, outside any task, hook or builtin, belongs to the
session, as a detached job does, and is killed and reaped when the shell exits
(ADR-0007). Stopping is `SIGTERM` to the job's process group and `SIGKILL` two
seconds later, and `on_exit` still runs. A job's pipes are read in every phase;
its callbacks run at the prompt, one at a time per job, so a callback that waits
holds that job's later output behind it. The handle names a record and a
generation, and the result is left on the handle, so a handle kept after its
record was reused still answers; `lesh.cmd.start` (#280) can hand out the same
handle. A warm job-callback dispatch measured 317-333 ns in release.

**The JIT engine is on; a config load is interpreted, and what it leaves behind
is compiled** (#261, #423, refining ADR-0006). lesh's loader marks each chunk
`jit.off(chunk, true)` as it loads it: the prelude, init.lua, every required
module, `run_string`, and what a script loads itself with `load`, `loadstring`,
`loadfile` or `dofile`. A load runs once, so its traces would be thrown away
(#284). When the outermost load returns, the marks are lifted, and LuaJIT
compiles what is hot in builtins, hooks, reactors, completion providers, prompt
modules, key bindings, timers and job callbacks.

The marks are lifted for whole chunks, not only for the functions handed to
lesh. A trace ends at a call to a function that is marked interpreted, so a
callback whose loop calls a local helper or a module's function would not
compile. After the load, all of the config's Lua runs in callbacks anyway. A
chunk that a callback loads is not marked at all. A `jit.off(fn)` made while the
config loads still holds after it, and `jit.off()` turns the compiler off, so
#423's `lesh.interpret` and global switch were not built. `lesh.jit(fn)` compiles
`fn` during the load itself.

#261's acceptance rule was that the engine on with everything marked must cost
nothing against the global off, or the global off stays and `lesh.jit` goes.
Measured in release on Apple Silicon with `lesh_bench lua`, four runs of each:

| Row | Global off | Engine on, everything marked |
|---|---|---|
| startup (state, prelude, a small init) | 165-176 µs | 164-177 µs |
| hook dispatch (`precmd`, one handler) | 30.5-31.3 ns | 30.6-31.2 ns |
| key callback (Ctrl-G, Lua-bound) | 185-191 ns | 181-196 ns |

The ranges overlap on every row, so the engine stays on. What it buys: a fuzzy
scorer over 5,000 candidates took 5.05 ms interpreted and 0.30 ms under
`lesh.jit`, 17 times faster.

`S(a, b)` in a reactor's `run` was slow because it was interpreted (#311): 226 ns
for a run that emits one span, against 62 with a style kept outside. Compiled it is
64 against 58, and 79 with three arguments, so no path of its own was built for one
to three arguments. The typed prompt set went from 2.9 to 0.9 µs.

**A compiled function may wait.** #261 asked whether `lesh.jit` must refuse a
function that yields or parks a fiber, or whether the waits must raise inside a
trace. Neither is needed. Every wait (`lesh.sleep`, `job:wait`, `lesh.run`,
`req:superseded()`) is a `lua_CFunction`, and LuaJIT's recorder never puts a
call to one in a trace: the loop leaves its trace by a side exit and the call
runs in the interpreter. Two tests prove it, a `lesh.jit` task sleeping inside
a compiled loop and a `lesh.jit` reactor polling inside one. 

What #423 changed, in instructions per call, release, arm64 macOS:

| Callback | Interpreted | Compiled, once hot |
|---|---|---|
| hook: count, one C call | 429 | 499 |
| prompt module: one `string.format` | 1,308 | 1,204 |
| key: walk back over a word | 4,939 | 995 |
| timer: a table and a closure | 1,860 | 1,864 |
| provider: 30 candidates | 32,209 | 24,512 |
| provider: `gmatch` over 40 lines | 106,851 | 108,478 |
| reactor: `find` over words | 9,034 | 9,256 |
| reactor: `string.byte` scan of a line | 14,058 | 2,471 |
| builtin: 1,000 lines built | 746,450 | 524,086 |
| builtin: 100,000 nested iterations | 7,269,854 | 2,839,445 |

The first call costs the same. Compiling costs 80,000 to 250,000 instructions
once per callback (15 to 50 µs), after some 60 loop iterations or 110 calls, and
64 to 96 KB of memory for the first one. The worst steady loss is 70
instructions a call. Startup did not change (`tools/vitals.py`).

**The collector and a config load** (#279, #282). Collecting took 6 to 10 % of the
instructions of init.lua's load and 11 to 14 % of its time (20 µs of 174 for 70
lines, 65 to 95 of 460 to 630 for 1,800). So the collector waits until the load is over
or has allocated 8 MB, whichever is first; from there it runs as usual, and a load
that builds garbage without end stays bounded. A reload gains next to nothing.

LuaJIT collects only while Lua allocates, so in a shell without Lua keys or hooks a
config's tables would stay for the session. The session collects them as idle work
behind the prompt, one `LUA_GCSTEP` of 16 KB at a time, and is idle again when the
cycle is over. 1,800 lines: 644 KB before, 276 after, in 7 slices of at most
60 µs (0.2 ms with 14 MB alive), 1.3 M instructions in all. Below 384 KB nothing is
collected: a small config leaves 40 KB, and a cycle costs 0.3 M instructions, 1.5 %
of such a shell's start.

**Ctrl-C and the reactors' deadline stop Lua, compiled or not** (#423). LuaJIT is
built with `LUAJIT_ENABLE_CHECKHOOK`: every compiled loop reads the hook mask
once an iteration, about 3 instructions, and leaves its trace when a hook is
set. The read happens when the trace runs, not when it is recorded, and the error
is raised by the interpreter after the exit, never on the trace. A hook that is
always set would leave nothing compiled (a sum loop took 61 ns an iteration with
one, 5.6 interpreted, 0.9 compiled), so the hook is set only when Lua is to stop:

- Ctrl-C: SIGINT's handler sets it. Before #423 only `lesh.run`, `lesh.cmd` and
  reads noticed Ctrl-C; a Lua loop of any other kind ran on, interpreted ones
  too. Lua gets 100,000 more instructions, so that a short callback finishes, and
  then every instruction raises until the callback returns. A `pcall` cannot keep
  it. A builtin's status is 130 and the rest of the line is dropped; a key binding
  is abandoned and the line stays; a `preexec` hook takes the command with it.
  Shell code that took the Ctrl-C (`lesh.cmd`) counts too, and once it has come
  no more shell code starts: a loop around `lesh.cmd('sleep 30')` would sleep on.
- A deadline: a one-shot CPU timer (`ITIMER_PROF`, 5 ms) looks at the slice's
  budget, so a slice is stopped at the first tick past it. It is armed only while
  a slice runs, never in an idle shell, and is stopped before an `exec` in place,
  which would hand it on. Where the user traps SIGPROF, a count hook every 10,000
  instructions does the work for the length of the slice.
- Under the kitty keyboard protocol Ctrl-C is a key, which nobody reads while Lua
  holds the loop. After 20 ms of CPU time in one entry lesh turns the protocol
  off until the next turn of the loop, and Ctrl-C is a signal again.

Two things stay out of reach, as they were in the interpreter: one long call into
C, such as `string.find` with a pattern that backtracks, and a `__gc` function,
where LuaJIT calls no hook.

**A reactor's 25 ms budget is the thread's CPU time, not wall time** (#363,
amending #309). The guard is a spin detector: it stops a reactor whose Lua runs
25 ms without calling `req:superseded()`. Measured on the wall clock, it also
stopped reactors that polled every half millisecond whenever a loaded machine
kept the thread off the core for 25 ms between two polls; at load 20-30 that
failed two merge gates, and under 48 busy processes on 12 cores the polling test
failed 8 runs in 30. A reactor is not to blame for being descheduled. The
budget now reads `clock_gettime(CLOCK_THREAD_CPUTIME_ID)`, which counts user
and system time. A reactor that really spins burns 25 ms of CPU and is still
stopped (30 of 30 under the same load). Every slice runs on the host thread,
and the budget is the difference from the slice's own start, or from the first
tick when one was already on its way, so a fiber parked in `req:superseded()` accrues nothing from
the work done while it is parked. Time a reactor spends blocked in a call such as
a read is not counted, but the wall clock never stopped those either: the hook
fires between Lua instructions, not inside a call.

The read is a syscall, not a commpage load: 87 ns against `CLOCK_MONOTONIC_RAW`'s
14 ns, and `thread_info` costs 630 ns. It happens once a tick, every 5 ms of CPU
time. The other clocks in `src/lua/` stay on wall
time: the per-binding duration warning reports what the user waited, and timers
and `lesh.run` deadlines are wall-clock by definition.

**`lesh.complete.provider` is not built.** It opens the #94 provider door for
Lua, and the C side of that door does not exist yet: `lesh_complete` reads one
completer that the host wires up. Whether a provider replaces or adds to the
built-in sources, whether it is keyed by name or by command, what its request
carries and how it returns candidates are open, and belong to the ticket that
builds it.

### Errors split by cause

- **A programmer mistake raises a Lua error** carrying the caller's file:line: a
  wrong type, a bad name (not snake_case where the ABI requires it), a borrowed
  view used after its callback, a wait outside a coroutine, a config-only
  function (`lesh.lazy`) called after config time. The protected call reports
  it as one `lesh: file:line: msg` line (ADR-0012).
- **An environment failure returns `nil, err`**: a job that could not start or
  timed out, a missing file, the timer cap, a `lesh.api` verb answering
  `notfound` or `refused`. The caller decides.
- **An unknown option or setting name warns and the load continues.** One line,
  `init.lua:N: unknown option 'x' (did you mean 'y'?)`, after the `lesh: `
  prefix every Lua diagnostic carries, with the parenthesis left out when no
  name is close. The statement is skipped and the rest of the file runs, so one
  init.lua works across lesh versions. Reading an unknown option warns the same
  way and returns nil.
- **A binding's raise crosses C++ frames without destructors** (#361). Since
  #350 stage 6d lesh builds without exceptions, so the C++ side of a binding
  is ADR-0019's three phases ("Lua errors and C++ frames"): read and check the
  arguments, call a C ABI verb or a `noexcept` helper that returns a status,
  then push the answer or raise from the status, with nothing alive.
- **A handler error is reported once per handler.** Later errors from the same
  handler are counted, not printed, and the handler stays subscribed. A handler
  never stops the shell or the other handlers for its event.

### Keys are integers, composed, never stored as combinations

(Owner, 2026-12-17.) A key is one integer: the codepoint or named-key id in the
low bits, modifier flags above. `lesh.keys` exposes the base keys and four
modifiers; `K(K.ctrl, K.g)` composes by bitwise OR, with no allocation. No table
of combinations exists, and the keymap stores key codes and action ids only, so
a keypress is an integer lookup that allocates nothing and runs no Lua for a
named action. Sequences are varargs rather than tables, key classes
(`K.any_digit`) match by mask after the exact lookup, and an uppercase letter is
shift plus the letter. Strings remain as sugar parsed once at config time.

Rex and kitty write keys as strings (`"ctrl+shift+g"`); Hammerspoon and
AwesomeWM pass a modifier list and a key. `K(...)` is the second shape without
the table. Ctrl+Shift+letter needs the kitty keyboard protocol (#278); without
it the terminal sends the same byte for both, so such a binding warns at bind
time on a terminal that did not report support.

### Prompts are typed values

(Owner, 2026-12-17, #260; revised in #284.) A prompt can be set from values,
the way a key is, as well as from a format string; `set` takes either, and the
docs show both side by side and recommend neither (below). Styles first: a **style value** is one integer from
`lesh.styles` (`S`). `S.cyan`, `S.bold`, `S.fg(n)`, `S.hex(0x89dceb)` and
`S.bg(style)` are styles, and `S(...)` merges its arguments (a later colour
wins, attributes OR), as `K(...)` does for keys. A style is the bits themselves
wherever they fit (#284): `attrs + fg * 2^7 + bg * 2^32`, seven attribute bits,
a 25-bit foreground code (0 the default, 1-256 the palette, 257 + rgb a
truecolour) and a 9-bit background code (the default or the palette). That is
41 bits, exact in a Lua number, and 0 is `S.none`. Every number in range is a
style, so checking one is a few comparisons. Merging is arithmetic on the parts
with no table read. Only a truecolour background does not fit; that style alone
is an interned id, `2^41 + a row` of three numbers kept in the prelude. Named
styles resolve on first touch from a constant map; nothing is built at load. A
style string (`"cyan.bold"`) is sugar, parsed once by the style grammar and
kept, and `lesh.theme.set` takes either.

Segments are values too. `P.path(style)`, `P.git(style)`, `P.char(normal,
root, style)`, `P.literal(text, style)`, `P.text(text)`, `P.group(...)`, any
other module by name, and a Lua module's constructor (what
`P.module(name, fn)` answers) each return one value. A module with options takes
them as a table after the style (`type`, `prefix`, `postfix`). `lesh.prompt(...)`
takes segments as varargs and returns one prompt value; a string among them is
plain text.

No value is a table (owner, 2026-12-17, #284). The #260 design made one table
per segment and per list, 18 Lua allocations for the worked example, all garbage
after `set`. Now:

- **A leaf is a number computed in Lua.** A module with no options
  (`P.path(s)`, `P.git(s)`, a Lua module's constructor) is a tag, the module's
  code and the style id packed into one integer. A plain string, `P.text(s)`
  and `P.space` are the string itself. A leaf never expires: `local branch =
  P.git(s)` can be used in any number of later sets.
- **An aggregate is a record on the scratch stack.** `P.literal`, `P.char`,
  `P.env`, a module given options, `P.group(...)` and `P(...)` write one record
  and return a handle: a tag, a generation and the record's position packed into
  one integer. Lua evaluates arguments before the call, so a parent's children
  are always below it. Writing a record is pure Lua and calls nothing in C.
- **`P.set` is the only C call.** It walks the records from the two handles,
  lays them out into one array of `lesh_prompt_segment` held by the binding and
  reused, and calls `lesh_prompt_set_surfaces`. That function feeds the engine's
  builder directly, the same builder a template's scanner feeds, so no template
  string is written and re-parsed. Then it releases the records it read.

Composing the worked example and setting it costs no allocation on either side
once the stack has reached its high-water mark; with an engine attached, `set`
also compiles the program the engine stores.

**The scratch stack's contract.** The stack is one Lua array, made once on first
use and never replaced, and any builder API may share it. It grows only past its
high-water mark, and keeps that size.

1. **A set releases its coroutine's build.** `P.set` releases every record
   its coroutine wrote, passed to it or not, and moves the generation on. A
   value built and never set is cleaned up rather than left to pin the stack.
   A set from another coroutine releases nothing.
2. **Generation check.** A handle whose records were released raises
   `prompt value used after P.set; build it again` at the user's file:line,
   whether it is passed to `set` or placed in a new value. It never renders as
   something else.
3. **One owner coroutine, while records are unconsumed.** A build opened in
   one coroutine and continued from another raises until the owner's next
   `set`. Once it is released, the next build may start anywhere.

A bad segment (an unknown module, a type slot the module refuses) raises at
`set` with your file:line, and neither surface changes. An omitted continuation
is left as it is. A string passed to `set` is the `prompt` builtin's template
language, compiled once, so `P.set("{path:cyan.bold} ")` still works. A render
of a typed prompt allocates nothing on lesh's side, with a Lua module in it or
not, and costs what the same prompt compiled from its template costs.

**Both forms, neither recommended** (owner, 2026-12-17, #284). The README and
the reference show the template and the typed form side by side, with what each
costs: the render is the same; a set differs. Measured on the release binary
for the README's prompt: about 0.6 µs a set from a template and 3.1 µs typed
in-process, 1.1 and 3.6 µs at shell start; with an engine attached a set costs
lesh 11 allocations from a template (the scan and the stored program) and 6
typed (the program), and neither costs the Lua heap anything. The typed form
reports a mistake at the constructor's line; the template at `set`.

### No blocking primitives

(Owner, 2026-12-17.) Lua's standard library can freeze the line: `os.execute`
and `io.popen` wait for a child, and a key binding or hook that calls them stops
key reading and repainting until it returns. lesh's own waits (`lesh.run`,
`job:wait`) yield the coroutine instead, so the loop stays live. Rather than
warn after the fact, lesh's Lua state does not offer the blocking forms:

| Standard Lua | In lesh | Reason |
|---|---|---|
| `os.execute` | raises: use `lesh.run{...}` | blocks; runs through `/bin/sh` |
| `io.popen` | raises: use `lesh.run{...}` | blocks |
| `os.exit` | raises: use `lesh.cmd("exit")` | would end the shell without saving history or restoring the terminal |
| `io.read`, reading `io.stdin` | raises, except while a `lesh.builtin` runs (#388) | stdin is the terminal the editor owns; a builtin runs as a command does, and has its own fd 0 |
| `io.open`, `io.lines(path)` | kept | reading the user's own files is ordinary and quick |

A removed function keeps its name and raises a message naming the replacement,
rather than leaving `nil` behind. This is not a security sandbox: `lesh.run` and
`lesh.cmd` run anything. The only way left to block the line is a long pure-Lua
loop; the per-binding duration warning and Ctrl-C cover it.

### Ideas adopted from Rex

- **`lesh.action{ name, desc, run }`** registers a first-class action through
  `lesh_action_register`. Keymaps, `bind` and a future command palette all name
  it the same way. Built-in and Lua actions share one namespace, so a Lua action
  named like a built-in replaces it, and the built-in's unshadowable `.name`
  original stays reachable (ADR-0008).
- **`lesh.on(event, fn)` returns a handle** with `:off()`.
- **Event names follow zsh** where zsh has one: `precmd`, `preexec`, `chpwd`,
  `exit`. Each handler receives one event table.
- **`lesh.job(argv, opts)`** takes an argv list, never a shell string, plus
  `timeout_ms` and `max_output`. Its callbacks run on a coroutine.
- **`lesh.run(argv, opts)` is Rex's `rex.exec`** (#259): the same options
  (`cwd`, `env` with `false` to remove, `clear_env`, `stdin`, `stdout`/`stderr`
  `= false`, `timeout` in seconds with SIGTERM then SIGKILL, `max_bytes`, `tty`)
  and the same result (`code`, `signal`, `stdout`, `stderr`, `timed_out`,
  `truncated`, `ok`), `nil, err` only when the program could not start. What
  lesh adds is where it waits: from a key binding it suspends the binding and
  the loop keeps reading keys, rather than blocking the loop as Rex's does.
- **`leshper lua check`** runs init.lua against a scratch shell, editor and
  prompt engine, so every setter applies and is checked there and the live shell
  is untouched. What reaches outside the process is counted and stubbed:
  `lesh.cmd`, `lesh.run`, `lesh.job` and timers (#277).
- **Reload keeps the last good config** (#277). `lesh.reload()` and
  `leshper lua reload` run init.lua again and commit only when the file
  finishes; if it raises, every table stays as it was before the reload began,
  and the error carries file:line. At startup there is no earlier config, so
  what ran before an error stays applied (ADR-0012's rule). The owner's
  decisions of 2026-12-18:
  1. **Overlay, as Neovim re-sourcing its config.** A commit applies the new
     file's writes on top. What the old config set and the new one does not
     stays until a restart. No journal of startup writes is kept.
  2. **The same Lua state.** `require` returns cached modules; an edited module
     takes effect when the config clears `package.loaded` for it, as in Neovim.
  3. **`lesh.cmd` runs live**, as at startup, and its effects are not rolled
     back. It is the one exception (`lesh.run` and `lesh.job`, which reach
     outside the process, are not undone either).
  4. **Staged, committed whole.** Every write the file makes is staged and
     kept only if the file runs to its end.

  Staging is an undo journal (`src/lua/reload.h`). The file runs live, so it
  reads its own writes and `lesh.cmd` sees what it has built, as at startup.
  Each setter first records how to put back what it replaces, keyed by the name
  it writes: an option's value, a variable's value and export flag, a key's
  action and origin, the registration an action, builtin, reactor or prompt
  module name held, a prompt surface's compiled program, a keymap's contents.
  A commit drops the journal; a rollback replays it newest first. Keying by
  name rather than copying whole tables is what leaves `lesh.cmd`'s own
  changes alone. The ABI grew the verbs a binder needs to put a registration
  back: `lesh_action_lookup`, `lesh_action_unregister`, `lesh_reactor_lookup`,
  `lesh_keymap_lookup_from`, `lesh_keymap_delete`, `lesh_builtin_lookup`, and
  the prompt's `lesh_prompt_save_surface`, `lesh_prompt_save_module`,
  `lesh_prompt_restore` and `lesh_prompt_discard`. A reload allocates its
  journal on top of what a config-time write costs.

  Under overlay, re-running a file would double what it subscribes, Neovim's
  duplicate-autocmd problem. So a few kinds are matched across loads
  (orchestrator, #277): a hook is replaced by one with the same event and
  file:line; actions, reactors and key bindings replace by name or key, and a
  function bound to a key reuses the `lua_key_<n>` its statement had; a
  timer the previous load started outside any task is stopped on a commit
  when the new load started one from the same file, and kept on a rollback.
  init.lua always counts as started again, so its timers go even when its
  lines moved; a module `require` cached did not run again, so its timers
  stay (#315). A `lesh.lazy` spec for a module an earlier load declared is
  skipped, because `require` would not run the module again. A lazy module
  that a trigger loads during a reload that then fails is rolled back with
  it: the spec waits again, every placeholder is armed again, and
  `package.loaded` forgets the module (#312). A rollback puts an Array back
  as an Array and a reactor back at its old registration priority, through
  `lesh_reactor_priority` and `lesh_reactor_restore` (#312). Jobs are left
  alone (#261).
- **Provenance.** Every binding, action, hook and timer records the file:line
  that created it. `lesh.keymap.list()`, `lesh.action.list()` and
  `lesh.hooks.list()` return it.

### Completion settings are typed fields (#371)

(Owner, 2026-12-20.) The settings zsh users write with `zstyle ':completion:*'`
are typed fields of one struct, `completion_settings`
(`src/leshper/completion_settings.h`), held on the editor's registry.
`lesh.complete{ case = "smart", menu = "select" }` is the door, in the shape of
Neovim's `setup{}`: one table literal, merged over what is set, plus
`lesh.complete.case = "smart"` and `lesh.complete.case` for one field, as
`lesh.opt` has. The binding checks every entry, copies the values into the
struct, and keeps no reference to the table. The completer reads the struct
through its query and the pager copies the menu mode when it opens, so a Tab
costs a field load per setting and runs no Lua. `zstyle` comes later (#372), at
low priority, as a second door to the same struct.

The binding follows the three phases (#361). Phase 1 walks the table raw and
checks each pair with the pure `lesh_complete_setting_check`. Phase 2 writes
each through `lesh_complete_setting_set`, after a reload's rollback has saved
the old values. Phase 3 pushes nil. On the first bad entry the binding applies
nothing and answers the key and the reason, and the prelude raises with the
caller's file:line.

Two rules above do not hold here, and both are the owner's choice:

- **An unknown setting raises**, where an unknown option warns. The rejection
  of raising below protects an init.lua shared with an older lesh. These
  settings have no older spelling, so a name lesh does not know is a typo.
- **The table is a `setup{}`**, which "Rejected" turns down for the whole shell.
  It is one namespace's table form, the same single crossing `lesh.opt{}` makes,
  and its schema is six fields.

The settings never become fields of `lesh.complete`, so its metatable sees
every read and write of them. A function the namespace gains later
(`lesh.complete.provider`, #308) is a plain field and never reaches the
metatable. The names do not overlap.

## Consequences

- **ADR-0012's error rule changes for one case.** It said an unknown option
  raises. From #276 it warns and the load continues. A wrong type, a readonly
  variable and an invalid name still raise. ADR-0012 carries an "Amended by"
  line.
- **The ABI grows.** `lesh.alias`, `lesh.opt`, `lesh.var` and `lesh.env` on the
  `lesh.api` layer need shell-state verbs that take a list (pointer and count)
  and report a status per entry, and none exist today: `shell_state` is C++.
  #259 already planned additive verbs for keymaps and the theme.
- **Every `lesh.*` function carries a cost class and an error behaviour** in
  `docs/lua/reference.md`, and a ticket that adds one adds its row.
- **`lesh.version.api` is bumped** by #276, the first change to the table's
  shape, so an init.lua can test for a binding before using it.
- **The guide gets ahead of the code on purpose.** The reference marks each row
  `available` or with the ticket that ships it. A row is not documented as
  available until it is.
- **The shell language keeps every door it has.** `bind`, `prompt`, `set -o` and
  `alias` stay, and #260 gives shell functions the same hooks. Lua is an
  additional way in (ADR-0006).

## Rejected

- **A monolithic `setup{}` table.** It would build one large Lua table, validate
  it all at once, and make partial configs and per-plugin files awkward. Table
  forms per namespace give the same single crossing without a schema for the
  whole shell (owner decision 3).
- **Raising on unknown names.** One init.lua shared between a newer and an
  older lesh would stop at the first option the older one lacks.
- **`ffi.C` as the ABI's door.** It depends on the dynamic symbol table, which
  ThinLTO and static linking empty (facts doc §1.1; #259).
- **FFI calls through a function-pointer table as `lesh.api`'s mechanism**
  (#276). It avoids `ffi.C`, but with the JIT off each call takes the
  interpreter's generic C-call path: 7-8 times slower than a `lua_CFunction` for
  a small verb and 3.6 times for a 100-entry batch (the table under "Two
  layers"). It would win only with the JIT on.
- **Sandboxing `io.popen` and `os.execute` for security** (Rex's reason). A
  shell runs arbitrary commands by design, and init.lua is the user's own file.
  A sandbox would block nothing the user cannot already type at the prompt.
  These functions ARE removed, but for a different reason; see "No blocking
  primitives" above.
- **Blocking `wait` and `sleep` on the loop** (Rex has them). A blocked loop is
  a frozen terminal: no keys, no repaint, no Ctrl-C. Waits exist only inside a
  coroutine, where they yield.
- **Stopping the garbage collector while init.lua loads.** It would save the
  collector's work during startup, but init.lua is arbitrary code: a loop that
  builds strings, a plugin that parses a large file or a config that never
  returns would keep every piece of garbage alive until loading ends, so the
  shell's memory would depend on what the user wrote (owner, 2026-12-17).
  Amended on 2026-12-20: it may wait within a budget, see "The collector and a
  config load".
- **`lesh.defer(fn)`**, a function run behind the first prompt (#282). Measured
  with a module of 1,000 lines, in release: the first prompt comes as early with
  `lesh.lazy` (2.47 ms against 2.55, and 2.72 with a plain `require`; with five
  such modules 2.58, 2.57 and 3.25). `lesh.defer` would spend 2.0 M instructions a
  module in every shell, `lesh.lazy` 0.07 M until the module is wanted and then
  0.2 ms on that key. What has no trigger can wait in
  `lesh.async(function() lesh.sleep(0) ... end)`, which does the same.
- **`lesh.exec` as the name for running a program** (Rex's `rex.exec`, Go's
  `os/exec`, Node's `exec`). In a shell, `exec` already means replacing the
  shell (`exec zsh`) or redirecting its own descriptors (`exec 2>log`), so
  `lesh.exec{...}` would read as the opposite of what it does. `system` was also
  rejected: in C, Ruby and Perl it means running a shell string, which is
  `lesh.cmd`. The name is `lesh.run` (Python, Julia, Zig, WezTerm), paired with
  `lesh.job` for the handle (owner, 2026-12-17).
- **Unlimited timers.** A leaked repeating timer would grow without a signal.
- **Lua on the keystroke path by default.** Highlight, autosuggest and keymaps
  stay native and are configured as data. Lua runs per key only for what the
  user bound to Lua.
