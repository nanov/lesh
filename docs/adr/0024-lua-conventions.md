# ADR-0024: Lua conventions - one context, one handle shape, one dispatch path

**Status:** Accepted (owner, 2026-12-21)
**Date:** 2026-12-21

Issue #316, the cleanup the Fable review of the LuaJIT step asked for. Builds
on ADR-0012 (the runtime), ADR-0013 (the Lua API guide and its three-phase
binding rule, #361) and answers the four asks
[ADR-0023](0023-interaction-framework.md) section 5 makes of #316 for #381's
Lua door. The per-function contract is
[`docs/lua/reference.md`](../lua/reference.md).

## Context

The Lua layer grew one feature at a time, and each feature brought its own way
of answering the same questions:

- **What is running now?** Four predicates: a prompt-module flag, a scan of the
  reactors' threads, a scan of the task slots and a config depth counter. The
  thread scans compared the running `lua_State` with the one lesh created, so
  a coroutine the user made inside a reactor passed them:
  `coroutine.wrap(function() lesh.cmd('ls') end)()` ran the executor on the
  reactor's fiber.
- **How is it stopped?** A hook answered `:off()`, a timer `:stop()`, a job
  `:kill()` and `:running()`. `lesh.builtin` and `lesh.reactor` answered nothing
  and could not be removed. `lesh.on` answered a handle with a nil id when the
  shell refused the subscription.
- **How does a child process run?** Two ways. `lesh.run` from a key binding had
  the loop's own table of four runs, with poll entries, a deadline, reaping and
  a Ctrl-C path; `lesh.job` had the job table with all of the same again.
- **When does Lua's output reach the terminal?** Whenever the next writing
  builtin, fork or redirected command flushed stdio (#324).

#381 adds windows, panel callbacks and providers. Each of the questions above
would get a fifth answer unless one is fixed now.

## Decision

### 1. One current context

`key_bindings::current()` answers one value, `context { kind, loading, scope }`
(`src/lua/context.h`):

| `kind` | Set by | |
|---|---|---|
| `none` | nothing entered | |
| `config` | init.lua, a reload, a lazy module's load | `loading` is true |
| `hook` | a `lesh.on` handler | `scope` owns its jobs |
| `builtin` | a Lua builtin | `scope` owns its jobs |
| `prompt_module` | a Lua prompt module | |
| `task` | a key binding, timer, job callback, `lesh.async` | `scope` is the task |
| `reactor` | a reactor's `run`, on its fiber | |
| `panel` | #381: `view`, `init`, `update`, a Lua formatter | reserved |
| `provider` | #381: an async panel provider, on its fiber | reserved |

Every entry from C into Lua sets it for its extent with one RAII guard,
`entered`, which also restores the outer value and flushes Lua's stdout on the
way out (section 5). Nesting composes: a hook that runs inside a config load is
a hook, still `loading`. A coroutine the user creates inherits the value
because the value belongs to the entry, not to a thread. The reactor kind is
read from the runaway guard's own "a reactor slice is running" pointer, which
the guard already clears around every `req:superseded()` park, so a reactor
costs no extra write per slice.

What a kind may do is one table, `refusal(context, needs)`, with four needs:
`fork` (`lesh.cmd`, `lesh.source`, `lesh.run`, `lesh.job`), `wait` (`lesh.sleep`,
`lesh.async`, `job:wait`), `replace` (`lesh.prompt.set` inside the render it
would replace) and `reload`. A verb asks `refuse_unless_allowed(L, current,
need, "lesh.x")`, which raises `"lesh.x is not available in a reactor: it must
not fork or wait"` at the user's file:line, skipping the prelude's frames. The
table:

| | fork | wait | replace | reload |
|---|---|---|---|---|
| prompt module | refused | refused | refused | refused |
| reactor, provider | refused | refused | allowed | refused |
| panel | refused | refused (return an effect) | refused | refused |
| while loading | allowed | allowed | allowed | refused |
| everything else | allowed | allowed | allowed | allowed |

### 2. One handle shape

Everything a call starts that outlives the call answers a handle with
`:close()` and `:alive()`:

- `:close()` ends the thing. It is idempotent and never raises.
- `:alive()` answers a boolean and never raises.
- A verb on a closed handle answers `nil, "closed"` (`job:write`, `job:kill`;
  #381's `h:send`).
- A handle names **one registration and its generation**, never a bare name.
  A handle kept after the name was registered again, closed through another
  handle, ended by its owner or replaced by a reload answers `alive() ==
  false`, and closing it does nothing. This is the job handle's rule
  (ADR-0013), applied to every kind.
- **Dropping a handle closes nothing.** A handle is a name for the thing, not
  its owner. What ends the thing without a `:close()` is its owner's end
  (section 3) or the session's.
- A close during a reload is journalled like any other write, so a file that
  raises puts back what it closed.

| Handle | `:close()` | `:alive()` |
|---|---|---|
| `lesh.on` | unsubscribes | subscribed |
| `lesh.timer` | stops | armed |
| `lesh.builtin` | unregisters; a shipped builtin it replaced comes back | this registration |
| `lesh.reactor` | unregisters | this registration |
| `lesh.job` | `SIGTERM` to the group, `SIGKILL` after 2 s; `on_exit` runs | not over |
| #381 `lesh.ui.open` | closes the panel; its key layer pops | open |
| #280 `lesh.cmd.start` | as a job | as a job |

A job keeps its other verbs (`:wait`, `:write`, `:close_stdin`, `:kill(sig)`,
`.pid`); a window adds `:send(msg)`. `:off`, `:stop` and `:running` are gone,
and `lesh.version.api` is 9.

A function that answers a handle answers `nil, err` when it cannot start the
thing: `nil, "no line editor"` with no editor, `nil, "job limit (64)
reached"`, `nil, err` from the shell. A setter that has nothing to return
warns instead (`lesh.keymap.set` with no editor). Programming mistakes (a
wrong type, an unknown name) raise at the user's line in both.

### 3. Ownership and lifetime

The owner is the context's `scope` when the thing started: a task, a hook call
or a builtin call. When the owner ends, what it started without `detach` is
closed, exactly as `:close()` would. What starts at config time or with no
scope belongs to the session and lives until the shell exits.

#381's windows are **session-owned**: a window opened from a key binding stays
open after the binding returns, until `:close()`, its own `close` effect, or
the session's end. A panel's key layer is owned by the window and popped when
it closes. A reload does not close windows; it replaces the Lua functions a
panel calls on its next message, matched by the panel's name as reactors and
actions are.

### 4. One child-process path and one dispatch path

**Child processes.** Every child Lua starts is a `job_record`, with a
`job_source` saying which call made it: `job` (`lesh.job`), `run` (`lesh.run`
from a task, waited on by that task with no handle) and, for #280, `cmd`
(`lesh.cmd.start`, the same record and handle). The loop polls, reaps and
times out the job table only. Ctrl-C at the prompt interrupts the `run`
sources and drops the tasks waiting on them. `tty = true` and `lesh.cmd` from a
task remain the loop's own lane, because only the loop can hand the terminal
over: the task yields, the frame is erased, the command runs, the task resumes.

**Callbacks.** Lua runs from C on three lanes, and every #381 callback takes
one of them:

1. **A protected call** for code that may not wait: hooks, builtins, prompt
   modules. #381's `view`, `init`, `update` and Lua formatters run here under
   the `panel` kind, inside the keystroke's budget. `update` does not yield
   (ADR-0023 E2); waiting is an effect whose answer comes back as a message.
2. **A task** for code that may wait: a key binding, a timer, a job callback,
   `lesh.async`. A panel-layer key bound to a function runs here. A key bound to
   a message name becomes a `key` message on lane 1. `h:send` from a task
   queues the message, which is delivered at the prompt as a task's resume
   is, never while a command runs.
3. **A reactor fiber** for per-keystroke background work under the 25 ms
   runaway guard. #381's async providers run here under the `provider` kind,
   with the same guard and budget (#363). This is also #308's provider lane.

The rules are the same on every lane. Every call is `protected_call` or
`protected_resume`, and every binding follows the three-phase rule. An error is
reported once per origin (a key pressed again repeats nothing), except a
builtin's, which is printed each time because it is the command's error. A
callback that re-enters the same panel is rejected the way a nested
`lesh.prompt.set` in a module is: by the context table, never by a flag local
to one verb.

### 5. Output

What Lua writes to `io.stdout` reaches the terminal when the Lua code the shell
called returns. `entered`'s destructor flushes when a write happened since the
last flush (one flag, set by `io.write` and `print`). Hooks, builtins, tasks,
lazy loads and the config all leave through it. A reactor, a provider, a prompt
module and a panel callback run while the editor paints and do not write.

### 6. Reload: one token per registry

ADR-0023 asks that a reload use #316's "one save/restore token". The convention:
a C registry that Lua writes at config time offers
`save(name) -> token`, `restore(token)` and `discard(token)`, where the token is
opaque and holds what the entry was, the registrant's function and userdata
included, so the journal never reads another registrant's pointers. The prompt
engine already has this shape (`lesh_prompt_save_surface`, `_save_module`,
`_restore`, `_discard`). #381's panels get it from the start:
`lesh_panel_save`, `lesh_panel_restore`, `lesh_panel_discard`, rather than an
undefine and a redefine. A re-run init.lua then replaces a panel by name and
puts it back on a raise, so nothing doubles.

Moving the editor's existing undo idioms (lookup and re-register for actions,
the keymap copy-aside, `lookup_from` and `bind`) onto the token, folding the
overlapping verbs (`keymap_bind`/`_bind_from`, `keymap_lookup`/`_lookup_from`,
`style_check`/`style_parse`) and taking names as `(ptr, len)` are ABI changes
in `src/leshper/` and `src/ui/prompt/`. They are left to a follow-up so this
change does not collide with work in progress there.

## The answers to ADR-0023's asks

1. **Handle shape.** Section 2: a record plus a generation, idempotent
   `:close()`, `:alive()` that never raises, `nil, "closed"` from a verb on a
   closed handle. The same shape on hooks, timers, builtins, reactors and jobs
   today.
2. **Callback context.** Section 1: `panel` and `provider` kinds, reserved in
   the enum and the refusal table now. Both forbid the executor (`fork`) and
   waiting. `panel` is per-keystroke, `provider` runs under the reactor guard.
3. **Dispatch path.** Section 4: message-name keys go to `update` on the
   protected-call lane, function keys and `h:send` from tasks on the task lane,
   async providers on the reactor-fiber lane.
4. **Reload token.** Section 6: `save`/`restore`/`discard` per registry, which
   the panel verbs adopt from their first version.

## Owner decisions (2026-12-21)

- **The handle API is a clean break.** `:close()` and `:alive()` everywhere,
  with no aliases for `:off`, `:stop` or `:running`.
- **LuaJIT is built with `LUAJIT_ENABLE_LUA52COMPAT`.** `table.pack`,
  `table.unpack`, `__pairs`, `__ipairs` and `__len` on tables, the 5.2 `load`
  and `xpcall`, and `coroutine.running()` answering the main coroutine and
  `true` on the main thread. Measured on the release binary: hook, key and
  reactor rows within noise, 224 bytes, no new import.

## Consequences

- API level 9. `:off()`, `:stop()` and `:running()` raise "attempt to call a
  nil value" in a config written for level 8; each is `:close()` or `:alive()`.
  `lesh.builtin` and `lesh.reactor` answer handles where they answered nothing
  or `true`, which only breaks a config that compared the answer with `true`.
- A `lesh.run` from a key binding counts against the 64-job limit; the four
  concurrent runs the loop kept are gone.
- `lesh.cmd` from a task yields. Code that runs it in a place that cannot
  yield (a `table.sort` comparator) still runs it in place.
- A `lesh.async`, `lesh.sleep` or `lesh.reload` inside a reactor, or in a
  coroutine a reactor created, raises where it used to slip through.
- A forked subshell closes the shell's private descriptors
  (`shell_state::hold_parent_fd`) in `enter_subshell`, so a job's stdin sees
  EOF when `close_stdin` closes it, whatever the shell forked meanwhile.
- Rejected: a per-verb `in_reactor`-style predicate for each #381 callback,
  a handle whose garbage collection closes the thing (finalizers run at an
  unknown time and a dropped timer would stop at random), and a second job
  table for windows.
