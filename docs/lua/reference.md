# Lua API reference

Every function in the `lesh` table, with its cost class, its error behaviour and
its status. The rules behind the columns are in [README.md](README.md) and
[ADR-0013](../adr/0013-lua-api-guide.md).

**Status.** `available` means it exists in lesh today. A ticket number means it
is planned and that ticket ships it: [#276], [#259], [#260], [#261], [#262].
`no ticket` means the guide calls for it and no ticket covers it yet. Planned
signatures can change until their ticket lands. Only `available` rows describe
working code.

**Cost classes.** `config` runs while init.lua loads, and lesh allocates only
what it stores (at most one allocation per stored value); `command` once per
command line; `prompt` once per prompt render; `key` once per key or buffer
change. `command`, `prompt` and `key` allocate nothing on lesh's side once warm. See [Cost classes](README.md#cost-classes).

**Errors.** `raises` means a programmer mistake raises a Lua error carrying your
file:line. `nil, err` means an environment failure is returned. `warns` means an
unknown name prints one warning line, the statement is skipped, and loading
continues.

**Conventions for `lesh.*`.** Indices into the buffer are 1-based byte indices,
like `string.sub`. A range `i, j` is inclusive, and `j = i - 1` is the empty
range at `i`. Names that reach the C ABI (actions, reactors, timers' actions,
prompt modules) are snake_case: a lowercase letter, then lowercase letters,
digits and underscores.

[#276]: https://github.com/nanov/lesh/issues/276
[#259]: https://github.com/nanov/lesh/issues/259
[#260]: https://github.com/nanov/lesh/issues/260
[#261]: https://github.com/nanov/lesh/issues/261
[#262]: https://github.com/nanov/lesh/issues/262

## `lesh` (root)

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `lesh.cmd` | `lesh.cmd(source) -> status` | command | raises on a non-string `source`. A failing command is not an error: its status is returned and set as `$?`. Counts against the 500-deep nesting limit `eval` and `.` share. | available |
| `lesh.version` | `{ lesh = string, luajit = string, api = integer }` | config | none | available (`api = 2` since #276) |
| `lesh.lazy` | `lesh.lazy{ module = name, keys = {...}, commands = {...}, events = {...} }` | config | raises on a bad spec, or when called after config time (config-only) | no ticket |
| `lesh.reload` | `lesh.reload() -> true` or `nil, err` | config | `nil, err` when the new config failed; the previous config stays in force. Raises when called while a config is loading. | no ticket |

`lesh.cmd` runs its text through the shell parser. To set many aliases or
options, the table forms below cost one crossing; `lesh.cmd` costs a parse per
call.

## `lesh.opt` — `set -o` options

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| read | `lesh.opt.NAME -> boolean` or `nil` | config | warns for an unknown name and returns nil | available |
| write | `lesh.opt.NAME = boolean` | config, one crossing | raises for a non-boolean; warns for an unknown name and skips it | available |
| table form | `lesh.opt{ NAME = boolean, ... }` | config, one crossing | raises for any non-boolean before anything applies; warns per unknown name and applies the rest | available |

Names are `set -o` long names (`noclobber`, `pipefail`, `errexit`, `leshnici`,
...). Writes go through the same table `set -o` uses, so the two always agree.
The warning is one line, with a guess only when a name is close:

```
lesh: init.lua:9: unknown option 'noclober' (did you mean 'noclobber'?)
```

## `lesh.var` — shell variables

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| read | `lesh.var.NAME -> string` or `nil` | config | raises on a non-string key | available |
| write | `lesh.var.NAME = string \| number \| false \| nil` | config, one crossing | raises for a bad name, a readonly variable, or another type. The export flag is left alone; `false` or nil unsets. | available |
| table form | `lesh.var{ NAME = value, ... }` | config, one crossing | raises for a bad type or name before anything applies; a readonly variable raises after the crossing, with the other entries applied | available |

A Lua table cannot hold nil, so a table form unsets with `false`. The single
form accepts `false` too, so both forms read the same.

## `lesh.env` — the environment

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| read | `lesh.env.NAME -> string` or `nil` | config | as `lesh.var`. Returns nil for a variable that exists but is not exported. | available |
| write | `lesh.env.NAME = string \| number \| false \| nil` | config, one crossing | as `lesh.var`. Writing is `export NAME=value`. | available |
| table form | `lesh.env{ NAME = value, ... }` | config, one crossing | as `lesh.var{}` | available |

## `lesh.alias`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| read | `lesh.alias.NAME -> string` or `nil` | config | raises on a non-string key | available |
| write | `lesh.alias.NAME = string \| false \| nil` | config, one crossing | raises for a bad alias name or a non-string value. `false` or nil removes; removing an alias that does not exist warns. | available |
| table form | `lesh.alias{ NAME = string \| false, ... }` | config, one crossing | raises for a bad name or value before anything applies; warns per removed alias that did not exist | available |

Writes go straight into the alias table `alias` uses, without the parser. A
bad alias name is empty or holds `=`, a blank, a quote, `$`, a backquote, a
backslash or one of `|&;<>()`.

Every write from `lesh.opt`, `lesh.var`, `lesh.env` and `lesh.alias` records the
file:line of the statement that made it, on the option, variable or alias it
wrote. #277 lists them.

## Settings that are not options yet

#262 makes these real settings reachable from both the shell and Lua, under
zsh or fish names where they exist. Unknown setting names warn, as options do.

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| history size | `lesh.var.HISTSIZE`, `lesh.var.SAVEHIST` | config | raises for a non-number | #262 |
| history file | `lesh.var.HISTFILE` | config | as `lesh.var`; #262 decides how a path that cannot be opened is reported | #262 |
| autosuggest, highlight on or off | names chosen by #262 | config | raises for a non-boolean; warns for an unknown name | #262 |
| vi or emacs editing | `lesh.opt.vi`, `lesh.opt.emacs` (`set -o vi` switches the keymap) | config | as `lesh.opt` | #262 |

## `lesh.keys` and `lesh.actions` — key codes and action ids

A key is **one integer**: the codepoint or named-key id in the low bits and the
modifier flags above it. `lesh.keys` holds only the base keys (letters, digits,
punctuation, `enter`, `tab`, `escape`, `backspace`, arrows, `home`, `end`,
`pageup`, `pagedown`, `f1`..`f24`) and four modifiers (`ctrl`, `alt`, `shift`,
`super`). It stores no combinations: they are computed.

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| compose | `K(m1, ..., key) -> integer` (`lesh.keys` is callable) | config, no allocation | raises if an argument is not a key code | #259 |
| base keys | `K.g`, `K.enter`, `K.f5`, ... `-> integer` | config, no allocation | an unknown name warns with did-you-mean and returns nil | #259 |
| capitals | `K.G == K(K.shift, K.g)` | config, no allocation | as above | #259 |
| key classes | `K.any_digit`, `K.any_letter`, composable: `K(K.alt, K.any_digit)` | config | as above | #259 |
| action ids | `lesh.actions.kill_line -> integer` | config, no allocation | an unknown name warns with did-you-mean and returns nil | #259 |

```lua
local K, A = lesh.keys, lesh.actions
lesh.keymap.set("emacs", K(K.ctrl, K.g), A.kill_line)
lesh.keymap.set("emacs", A.edit_in_editor, K(K.ctrl, K.x), K(K.ctrl, K.e))
```

- `K(...)` ORs its arguments, so modifier order does not matter and repeating a
  modifier is harmless. `K.ctrl + K.g` also works, since keys are numbers; each
  modifier carries a guard bit, so adding the same modifier twice is caught at
  bind time instead of silently becoming another modifier.
- An uppercase letter is shift plus the letter; input is normalised the same
  way, so there is one code per key.
- Strings (`"ctrl+g"`) are accepted as sugar and parsed once, at config time,
  into the same integer.
- **Ctrl+Shift+letter** is distinguishable only when the terminal reports full
  key events (the kitty keyboard protocol, #278); in the legacy encoding Ctrl+g
  and Ctrl+Shift+g are the same byte. Binding one on a terminal that did not
  report support warns at bind time.

## `lesh.keymap`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `set` | `lesh.keymap.set(keymap, key, action)` | config; zero on lesh's side per keypress | raises for an unknown keymap or a bad argument type; an unknown action name warns | #259 |
| `set`, sequence | `lesh.keymap.set(keymap, action, k1, k2, ...)` (varargs, no table) | config | as above | #259 |
| table form | `lesh.keymap{ emacs = { [key] = action, [key2] = false, ... } }` | config, one crossing for every map and entry | type errors raise before anything applies; bad keys or actions warn per entry and the rest bind | #259 |
| `del` | `lesh.keymap.set(keymap, key, false)` | config | as `set` | #259 |
| `new` | `lesh.keymap.new(name, copy_of)` | config | raises for a bad name or an unknown `copy_of` | #259 |
| `list` | `lesh.keymap.list(keymap) -> { { key, action, file, line }, ... }` | config | raises for an unknown keymap | #277 |

`action` is an action id (`lesh.actions.x`), an action name, or a Lua function.
The keymap stores only key codes and action ids, never strings: a keypress is an
integer lookup in a flat table, and a key bound to a named action runs no Lua and
allocates nothing. A function is registered once as an action; only its key
enters Lua, with a borrowed buffer view. The registry is the one `bind` edits, so
`bind -l` shows Lua's keys too.

## `lesh.action`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| register | `lesh.action{ name = string, desc = string, run = function(buf, inv) }` | config to register; `run` is key | raises for a bad name (not snake_case, or dot-prefixed) or a missing `run` | #259 |
| `list` | `lesh.action.list() -> { { name, desc, file, line }, ... }` | config | none | no ticket |

Built-in and Lua actions share one namespace. Registering a name that exists
replaces it; the first definition stays reachable as `.name`, so a wrapper can
call what it replaced. `run` returns nothing or an integer status. Its edits are
staged and committed when it returns, as one undo step.

## The buffer view (`buf`)

What `run` and Lua-bound keys receive. Valid only until the callback returns;
using it later raises.

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `len` | `buf:len() -> integer` | key, no allocation | raises after expiry | #259 |
| `cursor` | `buf:cursor() -> integer` (1-based) | key, no allocation | as above | #259 |
| `byte` | `buf:byte(i) -> integer` or `nil` | key, no allocation | as above | #259 |
| `has_prefix` | `buf:has_prefix(s) -> boolean` | key, no allocation | as above | #259 |
| `text` | `buf:text() -> string` | key, **copies the whole buffer** into a Lua string | as above | #259 |
| `sub` | `buf:sub(i, j) -> string` | key, **copies bytes `i..j`** | as above | #259 |
| `insert` | `buf:insert(s)` at the cursor | key, staged | raises for a non-string | #259 |
| `replace` | `buf:replace(i, j, s)` | key, staged | as above | #259 |
| `set` | `buf:set(s)` | key, staged | as above | #259 |
| `set_cursor` | `buf:set_cursor(i)` | key, staged | raises for a non-integer | #259 |

Positions clamp into range and snap to grapheme cluster boundaries, so a write
cannot split a character.

## `lesh.theme`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `set` | `lesh.theme.set(slot, style)` | config | raises for a style the style grammar rejects (`"cyan.bold"`, `"#89dceb"`, `"#fff+#333"`) | #259 |
| table form | `lesh.theme.set{ [slot] = style, ... }` | config, one crossing | raises before anything applies | #259 |

Slots are the theme's names: `command.unknown`, `keyword`, `string.double`,
`suggestion`, and any name a plugin interns. Today the same effect is
`lesh.var.LESH_COLOR_COMMAND_UNKNOWN = "red.bold"`, which works now.

## `lesh.on` — events

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `on` | `lesh.on(event, fn) -> handle` | config to subscribe; `fn` runs at the event's class | raises for an unknown event name or a non-function | #260 |
| `:off` | `handle:off()` | config | none; a second `off` is a no-op | #260 |
| `list` | `lesh.hooks.list() -> { { event, file, line, errors }, ... }` | config | none | no ticket |

| Event | When | Class | Event table |
|---|---|---|---|
| `preexec` | before an accepted line runs | command | `{ line }` |
| `precmd` | after it finishes, before the prompt | command | `{ status, duration_ms }` |
| `chpwd` | after the working directory changes | command | `{ old, new }` |
| `exit` | before the shell tears down | command | `{ status }` |

The event-table fields are this guide's proposal; #260 confirms them. The same
events exist as shell functions (`precmd() { ...; }`) from #260. A handler that
errors is reported once; later errors are counted in `lesh.hooks.list()`.

## `lesh.builtin`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `builtin` | `lesh.builtin(name, fn(argv) -> status)` | config to register; `fn` is command | raises for a name that collides with a core builtin or a non-function | #260 |

Interactive shells only. `argv[1]` is the builtin's name. Output goes through
the builtin's file descriptors, so it works in pipelines and `$( )`. In a
pipeline stage or `$( )` the builtin runs in a forked child, and what it changes
in Lua does not reach the parent.

## `lesh.prompt`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `module` | `lesh.prompt.module(name, fn(ctx) -> string)` | config to register; `fn` is prompt | raises for a bad name. An error inside `fn` is reported once and the module renders empty. | #260 |

The module's result is cached for the render, like the git module's. It cannot
wait: no fork, no blocking I/O. Use a job and a variable for slow data.

## Async: `lesh.timer`, `lesh.job`, `lesh.sleep`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `timer` | `lesh.timer(ms, fn(ev)) -> handle` or `nil, err` | config or command to start; `fn` is key | raises for a non-positive `ms`; `nil, "timer limit (256) reached"` at the cap | #261 |
| `:stop` | `handle:stop()` | key | none; stopping twice is a no-op | #261 |
| `job` | `lesh.job(argv, opts) -> job` or `nil, err` | command to start; callbacks are key | raises for a non-list `argv` or a bad option; `nil, err` when the process cannot start | #261 |
| `:wait` | `job:wait() -> result` or `nil, err` | yields the coroutine | raises outside a coroutine; `nil, "timeout"` past `timeout_ms` | #261 |
| `:kill` | `job:kill(signal?)` | key | none | #261 |
| `sleep` | `lesh.sleep(ms)` | yields the coroutine | raises outside a coroutine | #261 |
| `async` | `lesh.async(fn)` runs `fn` as a coroutine | key | errors in `fn` are reported once | #261 |

`lesh.job` options:

| Option | Meaning |
|---|---|
| `timeout_ms` | Kill the job after this long. The result's `err` is `"timeout"`. |
| `max_output` | Bytes of output kept. Past it, output is dropped and the result says `truncated = true`. |
| `on_line` | `fn(line)`, per output line, on a coroutine. |
| `on_exit` | `fn(result)`, on a coroutine. `result` is `{ status, stdout, stderr, truncated, err }`. |
| `cwd`, `env` | The working directory and extra environment for the child. |

`argv` is a list: `{ "git", "status" }`. It is never a shell string. To run
shell code, pass `{ "sh", "-c", code }` and accept what that means.

A timer's event table is `{ missed }`: the ticks it skipped while it could not
fire. Timers do not fire while a command runs.

## `lesh.reactor` and `lesh.complete`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `reactor` | `lesh.reactor{ name, events = { "buffer_changed", ... }, run = function(req) }` | config to register; `run` is key, on the reactor's own fiber | raises for a bad name or event | #261 |
| `complete.provider` | `lesh.complete.provider(name, fn(req))` | config to register; `fn` is key | raises for a bad name | #261 |

A reactor receives a request view like `buf` (read-only) and returns early when
`req:superseded()` is true. It runs on its own fiber with its own Lua thread.

## `lesh.api` — the C ABI, one function per verb

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `lesh.api.<verb>` | the verb in `src/leshper/abi.h`, `src/ui/prompt/abi.h` or `src/runtime/abi.h`, `lesh_` dropped, arguments in the verb's order | the class of its caller | `LESH_ERR_INVAL` raises. Other negatives return `nil, name` (`"notfound"`, `"refused"`, `"superseded"`, `"recursion"`). `LESH_ERR_TOOSMALL` is retried inside and never returned. | available for the shell-state verbs below (#276); the editor and prompt verbs with #259 |
| `option_get` | `lesh.api.option_get(name) -> boolean` or `nil, "notfound"` | config | raises for a non-string name | available |
| `option_name` | `lesh.api.option_name(index) -> string` or `nil, "notfound"`, 0-based, in `set -o` order | config | raises for a negative or non-number index | available |
| `option_set` | `lesh.api.option_set({ NAME = boolean, ... }, file, line) -> failed[, failures]` | config, one crossing | raises for a wrong type before the crossing | available |
| `var_get`, `env_get`, `alias_get` | `lesh.api.var_get(name) -> string` or `nil, "notfound"` | config | raises for a non-string name | available |
| `var_set`, `env_set` | `lesh.api.var_set({ NAME = string \| number \| false, ... }, file, line) -> failed[, failures]` | config, one crossing | raises for a wrong type before the crossing; per entry `"inval"` (bad name) or `"refused"` (readonly) | available |
| `alias_set` | `lesh.api.alias_set({ NAME = string \| false, ... }, file, line) -> failed[, failures]` | config, one crossing | raises for a wrong type before the crossing; per entry `"inval"` (empty or `=`) or `"notfound"` (removing what is not there) | available |
| `report` | `lesh.api.report(text)` writes `lesh: text` to stderr | config | raises for a non-string | available |

Offsets are 0-based bytes, as in the ABI. Out-parameters become return values:
`lesh.api.buffer_length(editor)` returns the length. A batch verb's per-entry
status array becomes `failed`, the count of entries that did not apply, and,
when it is not zero, a table from each such name to its status name. `file` and
`line` are the origin the shell records; leave them out for none. The layer
grows only by new verbs and never changes an existing one.

Each function is a `lua_CFunction` that calls its verb once. Strings reach the
verb as views of the Lua strings' own bytes, and the shell copies each one once,
into the entry that keeps it. With the JIT off, as lesh ships, this measured
7-8 times faster than an FFI call for a small verb (ADR-0013, "Two layers").

## Commands

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `leshper lua check` | `leshper lua check [file]` | runs once | Prints counts and warnings, applies nothing, runs no `lesh.cmd`. Exit 0 when clean, 1 with warnings, 2 on an error. | no ticket |
