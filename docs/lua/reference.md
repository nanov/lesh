# Lua API reference

Every function in the `lesh` table, with its cost class, its error behaviour and
its status. The rules behind the columns are in [README.md](README.md) and
[ADR-0013](../adr/0013-lua-api-guide.md).

**Status.** `available` means it exists in lesh today. A ticket number means it
is planned and that ticket ships it: [#276], [#259], [#260], [#261], [#262], [#277].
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
[#277]: https://github.com/nanov/lesh/issues/277

## `lesh` (root)

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `lesh.cmd` | `lesh.cmd(source) -> status` | command | raises on a non-string `source`, and inside a prompt module. A failing command is not an error: its status is returned and set as `$?`. Counts against the 500-deep nesting limit `eval` and `.` share. | available |
| `lesh.source` | `lesh.source(path) -> true` or `false, reason` | command | raises on a non-string `path`, and inside a prompt module or a reactor. A file that is missing or cannot be read prints one line and answers `false` with the reason. So does a file an error stopped, such as a syntax error. The code after the call still runs. | available (since `api = 10`) |
| `lesh.version` | `{ lesh = string, luajit = string, api = integer }` | config | none | available (`api = 2` since #276, `3` since #259, `4` since #260, `5` since #261, `6` since #262, `7` and `8` since #277, `9` since #316, `10` since #486, `11` since #519, `12` since #383, `13` since #540) |
| `lesh.run` | `lesh.run(argv[, opts]) -> result` or `nil, err` | config waits; from a key binding it suspends the binding and the line stays live | raises for a non-list `argv`, an empty one, a non-string element, or an option of the wrong type; an unknown option warns with did-you-mean. `nil, err` only when the program could not start. A non-zero exit is a result with `ok = false`. | available |
| `lesh.lazy` | `lesh.lazy{ module = name, keys = {...}, commands = {...}, events = {...}, opts = {...} }` | config; each trigger costs what one binding, builtin or hook of its kind costs until it fires | raises on a bad spec (no trigger, a bad key, an unknown event with did-you-mean, a core builtin's name as a command), or when called after config time; an unknown field warns | available |
| `lesh.abbr` | `lesh.abbr{ gco = "git checkout" }` | config; the table is read twice, and nothing stays in Lua | raises on a bad name, field or value before anything applies | available. See [`lesh.abbr`](#leshabbr-abbreviations) |
| `lesh.plugins` | `lesh.plugins{ "git", docker = { except = { "dr" } }, mine = { keys = { "ctrl+t" } } }` | config, one crossing; no alias is made. A plugin of your own costs what `lesh.lazy` does | raises on an unknown pack, an unknown alias in `except` (both with did-you-mean, else with what there is) and a value of the wrong type, before anything applies | available (since `api = 11`; your own since `13`). See [alias packs](#leshplugins-alias-packs) and [your own](#leshplugins-your-own). |
| `lesh.reload` | `lesh.reload() -> true` or `nil, err` | config | `nil, err` (`"init.lua:12: msg"`) when the file raised or is missing; every table is then as it was before the reload. Raises while a config is loading, in a prompt module and in a reactor. | available |
| `lesh.banner` | `lesh.banner()` prints the banner; `lesh.banner.text() -> string` returns the same bytes | one write to stdout; `text()` builds one Lua string | none | available. The function `lesh --banner` calls: truecolor where `COLORTERM` says so, the nearest 256 colours otherwise, plain under `NO_COLOR`, a dumb or unset `TERM`, or when stdout is not a terminal. Call `lesh.banner()` in init.lua to show it at startup. |

**`lesh.lazy`** waits for the module's first trigger, then `require`s it as
config code, so `lesh.lazy` and the other config-time calls work inside it.
`keys` entries are a key (`"ctrl+t"`, a key code) bound in `emacs`, or
`{ keymap, key }`. `commands` are command names and `events` are `lesh.on`
event names. Each trigger gets a placeholder until it fires: an action named
`lazy_key_<n>` bound to the key, a builtin of the command's name (visible under
`set -o leshnici`, as every Lua builtin is), or a hook. The trigger that loads
the module is not lost:

- A key runs again after the load, in the same dispatch: whatever the module
  bound to it, with the same numeric argument and as the same undo step. If the
  module did not bind it, the key's binding from before `lesh.lazy` comes back
  and runs, and lesh prints one warning.
- A command runs again with its arguments once the placeholder is gone, and
  finds whatever the module made of the name: a `lesh.builtin`, a shell
  function, or a program on `$PATH`.
- An event is delivered to the handlers the module subscribed while it loaded.

One load settles every trigger of the spec, whichever fired.

When the module returns a table with a function `setup`, lesh calls it after the
`require`, with the `opts` of the `lesh.lazy` line or with an empty table. It is the very
table you wrote and no copy.

**A module that raises while it loads leaves nothing behind.** What it wrote through
`lesh.*` is undone, `package.loaded` forgets it and what it was the first to require, and
its triggers wait again, so the next use after you corrected the file loads it. lesh
prints the error in one line. Meanwhile:

- A key does nothing, and what you typed stays. Enter, Ctrl-J, Ctrl-C, Ctrl-D, Backspace, Ctrl-H
  and keys that type a character run what they ran before, so that you keep your prompt.
- A command ends with status 1. A program of the same name does not run instead.
- An event stops waiting until the next reload. Otherwise every `cd` or prompt would
  print the error again.

Not undone are `lesh.cmd`, `lesh.source` and `lesh.run`, jobs, `lesh.async` tasks and Lua's
own globals. If something the load started wrote over one of its values, such as another
plugin whose command it ran, the newer value stays.

A module with nothing to wait for, such as one that only registers a reactor,
can load behind the first prompt instead:

```lua
lesh.async(function() lesh.sleep(0); require("rainbow") end)
```

This is a task and not config time, so `lesh.lazy` raises in the module. Keys
typed before the prompt was up may be answered before the module is there. Where
a module has a trigger, `lesh.lazy` is better: the first prompt is as early, and a
module that is never used is never loaded.

**Memory.** Lua's garbage collector waits while init.lua loads, until the load
has allocated 8 MB. When a load (init.lua, a reload, a lazy module) leaves a heap
of 384 KB or more, lesh collects what it left as garbage behind the prompt, in
pieces short enough that typing does not wait for them. A config that calls
`collectgarbage("stop")` keeps the collector stopped.

**`lesh.reload`** runs init.lua again in the same Lua state, as Neovim
re-sources its config. It does not read the
[env file](README.md#the-env-file) again. Every write the file makes through `lesh.*` is
journalled first, and the reload commits only if the file runs to its end. If
it raises, each write is undone and every table is as it was: options,
variables and the environment (export flags included), aliases, the theme,
keymaps and bindings, actions, hooks, builtins, prompt modules and surfaces,
reactors, timers and `lesh.lazy` specs.

- **It overlays.** A commit applies the new file's writes on top of what is
  there. Something the old config set and the new one does not stays until a
  restart.
- **`require` is cached.** A module the config already required is not run
  again, so an edit to it takes effect only if the config clears it first:
  `package.loaded["mine"] = nil` before `require("mine")`. Globals and module
  state also carry over.
- **What is matched across loads**, so that a reload does not double it: a
  hook from the same event and file:line replaces the old one (hooks one line
  subscribes in a loop are all kept); a reactor, an action or a key binding
  replaces by its name or key; a function bound to a key keeps its
  `lua_key_<n>` action; and the timers the previous load started outside any
  task are stopped, since the new file starts the ones it wants. A failed
  reload leaves those timers running. A `lesh.lazy` spec for a module an
  earlier load already declared is skipped: the first spec stands until a
  restart. [Your own plugins](#leshplugins-your-own) start afresh.
- **What is not rolled back.** `lesh.cmd` runs live, as at startup, and its
  effects stay when a later line raises: a variable it set, an alias it
  defined, a directory it changed to. `lesh.run` and `lesh.job` reach outside
  the process and are not undone either; jobs started at config time belong to
  the session (#261).
- **When it applies.** From `leshper lua reload` the settings that take effect
  at a command boundary (`vi`, `highlight`, `autosuggest`) apply when the
  command ends. From a key binding they apply at the next command.

`lesh.cmd` runs its text through the shell parser. To set many aliases or
options, the table forms below cost one crossing; `lesh.cmd` costs a parse per
call.

From a task at the prompt (a key binding, a timer or job callback, `lesh.async`)
`lesh.cmd` yields. The frame is erased and the terminal handed to the command
as for a `bind -x` function, and the task resumes with the status on a
repainted line. Anywhere else (config time, a hook, a Lua builtin) it runs in
place and waits. Either way it holds the line while it runs; to run a program
without holding it, use `lesh.run` or `lesh.job`.

`lesh.source(path)` runs a shell file as `. path` does at the top level, so its
aliases, functions, options and variables stay. A `~` or `~name` at the start is
expanded. The rest of the path is taken as written: blanks need no quotes, and
`$HOME` is not expanded. Unlike `.`, it never searches `$PATH`: a bare name is a
file in the current directory. It yields from a task as `lesh.cmd` does.

```lua
lesh.source("~/.zshrc")
if not lesh.source("~/work/env.sh") then
  -- the reason is already printed
end
```

## `lesh.run` — run a program

Its shape is Rex's `rex.exec`. `argv` is a list and is never a shell string: to
run shell code, pass `{ "sh", "-c", code }`. The program is found on the
shell's `$PATH` (or `opts.env.PATH`) and gets the shell's exported environment.

| Option | Type | Meaning |
|---|---|---|
| `cwd` | string | The child's working directory. |
| `env` | table | Variables to set; `NAME = false` removes one. |
| `clear_env` | boolean | Start from an empty environment; `env` still applies. |
| `stdin` | string | Written to the child's stdin, which is then closed. Without it stdin is `/dev/null`. |
| `stdout`, `stderr` | boolean | `false` discards that stream. |
| `timeout` | number, seconds | SIGTERM to the child's process group when it expires, SIGKILL 2 seconds later. |
| `max_bytes` | number | Bytes kept per stream, 16 MiB by default. Past it the rest is read and dropped and `truncated` is set. |
| `tty` | boolean | Give the child the terminal. See below. |

The result:

| Field | Meaning |
|---|---|
| `code` | The exit status; `-1` when a signal ended it. |
| `signal` | The signal's name (`"SIGTERM"`) when one ended it, else nil. |
| `stdout`, `stderr` | What it wrote, `""` when nothing. |
| `timed_out` | The timeout expired. |
| `truncated` | A stream passed `max_bytes`. |
| `ok` | `code == 0` and not `timed_out`. |

Each run gets a process group of its own, so a timeout or a Ctrl-C takes
anything it started with it.

**From a key binding** `lesh.run` suspends the binding. The program runs as a
job the binding waits on, so it counts against the 64-job limit and is stopped
when the binding's task ends. The editor keeps reading
keys and painting while the program runs, and when it ends the binding resumes
with the result and a fresh buffer view; `buf:changed()` says whether the line
moved meanwhile. Ctrl-C while a program runs interrupts its process group and
abandons the binding; the line stays as it was typed. At config time, or
anywhere else that is not a binding, it waits. Ctrl-C during that wait sends
SIGINT to the program's process group, and `lesh.run` returns its result as it
does after a timeout: it does not raise. A program killed by the Ctrl-C has
`signal = "SIGINT"`, and the shell then treats the Ctrl-C as it would for a
foreground command: the rest of the line is abandoned and an INT trap runs. A
program that catches SIGINT and exits returns its own code, and the shell
carries on.

A timeout ends the run even when the program has exited and something it
started still holds its output open from outside its process group (`setsid`,
a daemon). That process is not killed; the pipes are closed at the SIGKILL
deadline and the result is returned.

**`tty = true`** is for an interactive program: `$EDITOR`, `fzf`. The frame is
erased and the terminal handed over as for a `bind -x` function. The child's
stdin and stderr are the terminal; stdout is captured into `result.stdout`
unless `stdout = false` gives it the terminal too. The child stays in the
shell's process group, which owns the terminal, so `timeout` and Ctrl-C reach it
the terminal's way. The editor waits for it and repaints after.

## No blocking primitives

Anything that waits for a child or reads the terminal would freeze the line
from a key binding, so lesh's Lua state does not offer it. Each name stays a
function that raises with its replacement, so a library that probes for it
finds a function and not nil:

| Name | Raises with |
|---|---|
| `os.execute`, `io.popen` | use `lesh.run{...}` |
| `os.exit` | use `lesh.cmd('exit')` |
| `io.read`, `io.lines()`, `io.stdin:read()`, outside a `lesh.builtin` | reading stdin is not available: it is the terminal the editor owns |

`io.open` and `io.lines(path)` still read and write files. While a
`lesh.builtin` runs, the three names in the last row read
[its standard input](#a-builtins-standard-input-388).

## Standard libraries

LuaJIT's `string`, `table`, `math`, `coroutine`, `debug`, `bit` and `jit`
are there as LuaJIT ships them, with the base functions, built with Lua 5.2
compatibility (#316): `table.pack`, `table.unpack`, `__pairs`, `__ipairs` and
`__len` on tables, the 5.2 `load` and `xpcall`, and `coroutine.running()`
answering the main coroutine and `true` on the main thread. `os`, `io`,
`package` and `require` are lesh's own (#362): LuaJIT's versions import C
functions lesh has no other use for, such as `popen`, `system`, `mktime` and
`dlopen`, and every import costs every `lesh` launch, whether Lua runs or not.

| Library | What is there |
|---|---|
| `os` | `getenv`, `time` (no argument, or a date table), `date` (a format, `!` for UTC, `*t`), `clock`, `difftime`, `rename`, `remove` (files only, not directories) |
| `io` | `open`, `lines(path)`, `write`, `flush`, `close`, `type`, `stdout`, `stderr`; in a `lesh.builtin` also `read`, `lines()` and `stdin` |
| file handles | `read`, `write`, `lines`, `flush`, `close` |
| `package` | `loaded`, `preload`, `loaders`, `path` |
| `require` | `package.preload`, then the config directory's `lua/` through the bytecode cache, in `package.loaders` order |

**`os.getenv(NAME)` answers what `lesh.env.NAME` does** (#446): the shell's
exported variables as they are now, so an `export` or an `unset` since startup
is seen, and nil for a variable that is not exported. It is there for libraries
that call it; in a config, write `lesh.env.NAME`.

**Output reaches the terminal when Lua returns to the shell** (#316). What
`print` and `io.write` put on `io.stdout` is buffered, and flushed when the Lua
code the shell called returns: a hook, a Lua builtin, a key binding or other
task's slice, a lazy module's load, the config. So a hook's output is on the
terminal before the next command's, with no `io.stdout:flush()`. A reactor and
a prompt module run while the editor paints and must not write at all.
`io.stderr` is unbuffered.

`file:read` takes `"l"` (the default), `"L"`, `"a"` and a byte count, with or
without LuaJIT's `*`. `os.time` with a date table ignores `isdst`: in the hour
a daylight-saving change repeats, it answers the first of the two times.

Not there: `os.setlocale` (the shell owns the locale), `os.tmpname`,
`io.input`, `io.output`, `io.tmpfile`, `file:seek`, `file:setvbuf`, the
`"n"` read format, formats in `lines`, `package.cpath`, `package.loadlib`,
`package.searchpath`, `package.seeall`, `module`, and the `ffi` module, since
lesh loads no native code (ADR-0019, "Exported symbols"). `jit.profile` is
compiled out.

## `lesh.opt` — shell options

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| read | `lesh.opt.NAME -> boolean` or `nil` | config | warns for an unknown name and returns nil | available |
| write | `lesh.opt.NAME = boolean` | config, one crossing | raises for a non-boolean; warns for an unknown name, or one zsh will not change, and skips it | available |
| table form | `lesh.opt{ NAME = boolean, ... }` | config, one crossing | raises for any non-boolean before anything applies; warns per unknown or unchangeable name and applies the rest | available |
| word characters | `lesh.opt.wordchars = string`, `lesh.opt{ wordchars = string }`, `lesh.opt.wordchars -> string` | config, one crossing; nothing per keystroke | raises for a non-string or a NUL byte before anything applies | available |

Every option `set -o` or `setopt` names is a `lesh.opt` name: the `set -o`
long names (`noclobber`, `pipefail`, `errexit`, `leshnici`, ...) and every zsh
option (`autocd`, `extendedglob`, `pushdminus`, ...). Writes go through the
same tables `set -o` and `setopt` use, so a write through one door is what
the others read. Two `set -o` names mean something else to `setopt`, and
`lesh.opt` takes `set -o`'s: `monitor` is POSIX's inert `-m` flag (`setopt`
reports whether lesh does job control), and `nolog` is POSIX's inert flag
(`setopt` reads it as zsh's alias for `histnofunctions`).

Names follow zsh's rules. Case and underscores do not count, so `auto_cd`,
`AUTO_CD` and `autocd` are one option. A `no` in front turns the option
around: `lesh.opt.noautocd = true` turns `autocd` off, and
`lesh.opt.noautocd` reads `true` when it is off. A word that is itself an
option keeps its meaning, as in zsh: `nomatch` and `notify` are options, and
`nonomatch = true` turns `nomatch` off. zsh's alternative names resolve too
(`dot_glob` is `globdots`). A `set -o` name spelled exactly is looked up
first, so `noclobber` is `set -o noclobber`, the same option as zsh's
`clobber` turned around.

zsh refuses to change the options that describe the shell (`interactive`,
`shinstdin`, `singlecommand`, `zle`), and so does `lesh.opt`; reading them
works.

The warning is one line, with a guess only when a name is close. The guess
comes from every name above, compared with case and underscores ignored:

```
lesh: init.lua:9: unknown option 'noclober' (did you mean 'noclobber'?)
lesh: init.lua:10: can't change option 'interactive'
```

```lua
lesh.opt{ extended_glob = true, auto_cd = false }   -- zsh's spellings
lesh.opt.nopushdminus = true                         -- pushdminus off
```

### The interactive defaults

An interactive shell in the lesh preset starts with four of zsh's directory
options on, the lines most `.zshrc` files have:

| Option | Effect |
|---|---|
| `autocd` | A command that is only a directory name is `cd` to it. |
| `autopushd` | `cd` pushes the directory it leaves onto the directory stack. |
| `pushdignoredups` | After a `cd`, `pushd` or `popd`, the first stack entry naming the new directory leaves the stack, so moving back and forth does not pile up copies. |
| `pushdminus` | `+N` and `-N` trade meanings in `cd`, `pushd` and `popd`: `cd -1` is the most recent directory. |

They are set before the rc and init.lua run, so either can turn one off
(`lesh.opt.autocd = false`, or `unsetopt autocd` in `.leshrc`), and the later
write wins. One named on the command line (`lesh +o autocd`) is left as given.
A script, `lesh -c`, and the zsh, sh, ksh, csh and bash presets keep zsh's
defaults, all four off. `setopt` with no operand lists them while they are
on. `emulate lesh` (or `emulate zsh`) at the prompt resets `autocd`,
`pushdignoredups` and `pushdminus` to zsh's off, as zsh's `emulate` does.

### The editor's settings

Four options configure the line editor. They are rows of the same table, so
`set -o vi` and `lesh.opt.vi = true` write the same field, and each door reads
what the other wrote. An interactive session applies them at every command
boundary: after the rc, after init.lua, and after each command line. A change
made from a key binding applies once the next command finishes.

| Option | Default | Effect |
|---|---|---|
| `vi` | off | Edit in vi: each line starts in `vi_insert`, and Escape goes to `vi_command`. Turning it on turns `emacs` off. |
| `emacs` | on in an interactive shell, off in a script | Edit in emacs. Turning it on turns `vi` off. With both off the editor stays on emacs, as zsh's does. |
| `autosuggest` | on | Fish's history suggestion. Off unregisters the `autosuggester` reactor. |
| `highlight` | on | Syntax highlighting. Off unregisters the `highlighter` reactor. |

`vi` and `emacs` are the bash and zsh names, and they behave as they do there:
turning one on turns the other off, and turning one off leaves the other as it
was. zsh and bash have no option for autosuggest or highlight (both come from
plugins there), and fish has only `fish_autosuggestion_enabled`, a variable for
the first. So these two use lesh's own option style: one lowercase word, like
`pipefail` and `leshnici`. They default on even in a script, so `set -o` there
shows what an interactive shell would do.

Turning `autosuggest` or `highlight` off unregisters its reactor
(`lesh_reactor_unregister`). A keystroke then notifies nothing for it and runs
none of its code, and its decorations leave the line. Turning it on registers
the reactor again. The keystroke path never checks the setting; it only sees
which reactors are registered.

```lua
lesh.opt{ vi = true, autosuggest = false }   -- one crossing
```

```sh
set -o vi +o autosuggest                     # the same two writes
```

### Word characters

`wordchars` is zsh's `$WORDCHARS`: the characters the shell-word motions
(`backward-word`, `emacs-forward-word`, `kill-word` and the rest) count as part
of a word, besides letters, digits and non-ASCII characters, which always count.
It is not a `set -o` option and takes a string. zsh's default is
`*?_-.[]~=/&;!#$%^(){}<>`; an empty string leaves only the characters that
always count.

```lua
lesh.opt.wordchars = "*?_-."                 -- `/` now ends a word
lesh.opt{ wordchars = "", vi = true }        -- one crossing for both
```

A write goes straight into the editor's table, through the same setter the
shell uses when it pushes `$WORDCHARS`. Reading it back gives the current set
in byte order, without the letters and digits: after the first line above,
`lesh.opt.wordchars` is `*-.?_`. Assigning what you read back builds the same
table. A script has no editor: there a write is checked and changes nothing,
and a read gives the default.

The two doors write the same table, and the later write wins. A `$WORDCHARS`
assignment or `unset` takes effect at the next command boundary. A
`lesh.opt.wordchars` write takes effect at once and cancels a `$WORDCHARS`
write that is still waiting for its boundary. So `WORDCHARS=''; setwc /`, where
`setwc` is a `lesh.builtin` that writes `lesh.opt.wordchars`, leaves `/`, and
`setwc /; WORDCHARS=''` leaves the empty set. init.lua runs after the rc, so it
wins over a `WORDCHARS=` in `.leshrc` and over a value inherited from the
environment. The Lua door does not change the variable:
`echo $WORDCHARS` still shows whatever the shell last assigned.

## `lesh.complete` — completion settings

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| table form | `lesh.complete{ NAME = value, ... }` | config, one crossing | raises for an unknown name (with did-you-mean), a value of the wrong type, or a value the setting does not take, naming the key; nothing applies unless every entry checks | available |
| write | `lesh.complete.NAME = value` | config, one crossing | as the table form; assigning nil raises | available |
| read | `lesh.complete.NAME -> value` | config | raises for an unknown name | available |

These are the settings zsh users write as `zstyle ':completion:*' ...`, as
typed fields. A call copies the values into the editor's settings struct and
keeps no reference to the table. A later call changes only the fields it names,
as Neovim's `setup{}` merges over defaults. Tab reads the struct with a field
load: no Lua runs and no variable is looked up while completing.

| Setting | Values | Default | Effect |
|---|---|---|---|
| `case` | `"sensitive"`, `"insensitive"`, `"smart"` | `"smart"` | How typed letters match names. `smart` ignores case until the typed text holds an uppercase letter, zsh's `matcher-list 'm:{a-z}={A-Z}'`. Only ASCII letters fold. When a match ignored case, a Tab that inserts the candidates' agreement writes it in their case: `cd do` Tab over `Documents` and `Downloads` gives `cd Do`. |
| `fuzzy` | `true`, `false` | `true` | When no name starts with the typed text, offer names that contain it, and when none do, names that contain its letters in order (`gco` finds `git-checkout`). fish's fallback order. A Tab whose prefix matches never runs the fallbacks. |
| `menu` | `"select"` (or `"below"`), `"cycle"`, `"list"`, `"popup"` | `"select"` | What an ambiguous Tab opens. `select` is a navigable menu on the first entry (zsh's `menu select`). `cycle` does the same. Both write the entry you are on into the line; see "The name in the line" below. `list` shows the candidates with nothing selected; the next key closes the list and then does what it does on the line, so Enter runs the line and Tab lists again (bash). These three draw the menu below the line. `popup` draws a small list at the start of the word being completed instead: by default a kind glyph (`lesh.theme.kinds`; the letters `c` command, `v` variable, `d` directory, `f` file, `x` executable, `l` link), the name with the matched letters highlighted, and a dim description (until a source supplies descriptions, the table a command came from: `builtin`, `function`, `alias`). `popup` below sets its columns, size and placement. See `preselect` and `enter` for what is highlighted on open and what Enter does. Up and Down move (from nothing highlighted, Down or Tab picks the first entry and Up or Shift-Tab the last), Tab and Shift-Tab move to the next and previous entry, wrapping, and count as a move for `enter = "moved"`, and Ctrl-Y keeps the highlighted entry whatever `enter` says. The highlighted entry stands in the line, see "The name in the line" below. With nothing highlighted, typing narrows the list. Esc closes it and gives back the line exactly as you typed it. In every menu, a key the list has no use for closes it and then does what it does without one: Ctrl-U clears the line, and a key you bound runs your function. After an entry was inserted, one undo restores the text from before it. It opens below the word, shrunk to the free rows under it when it does not fit, but never under three rows; only the rows it still lacks scroll the screen. `popup = { placement = "above" }` keeps the older rule. To know how many rows are free, lesh asks the terminal for the cursor's row (`CSI ? 6 n`) once per prompt while `menu = "popup"` or `auto` is on, and at the first paint of a popup opened by `complete_popup` otherwise. A terminal that does not answer gets the whole popup below, which may scroll the screen by all of it. |
| `auto` | `true`, `false` | `false` | Open the popup by itself while you type a word. It is the popup whatever `menu` says. Tab opens it too when it fills in a common part (see below), and otherwise opens what `menu` says. See "Opening it as you type" below. |
| `colors` | `"ls"`, `"none"` | `"ls"` | `ls` paints file names from `LS_COLORS` or `LSCOLORS`, or from the defaults `ls` uses when neither is set, the same palette lesh's `ls` builtin resolves and caches. `none` paints nothing. |
| `groups` | `true`, `false` | `false` | A header row above each kind: `commands`, `builtins`, `functions`, `aliases`, `variables`, `directories`, `files`, in that order (zsh's `group-name ''` with a `format`). Directories therefore come before files. |
| `dirs_first` | `true`, `false` | `false` | Directories before everything else, each half sorted (zsh's `list-dirs-first`). With `groups` on, the groups already order them. |
| `preselect` | `true`, `false` | `true` | Only for `menu = "popup"`. Whether Tab or `complete_popup` opens the popup on its first row, with that name in the line. The key that opened it counts as the move into it, so Enter keeps the name. `false` opens on nothing (nvim-cmp's `select = false`): Down or Tab highlights the first entry, Up the last. |
| `popup` | a table, below | | The popup's look. A call changes only the fields it names. |
| `enter` | `"moved"`, `"accept"`, `"line"` | `"moved"` | Only for `menu = "popup"`. What Enter does. `moved` keeps the highlighted row when Tab or `complete_popup` opened the popup on it or you moved to it, closes the popup, and does not run the line. Otherwise it runs the line. `accept` does the same for any highlighted row. `line` always closes the popup and runs the line as it stands, with the name in it. |

**What you use most comes first** (#461). Up to five candidates you have used
move to the top, and the others keep their order. `cd pr` starts with the
directories you visit most, and a visit to `projects/lesh` counts for `projects`
too. `gi` starts with the commands you run most, `git c` with the subcommands of
`git`. Recent use counts more, and so does use in the current directory. An alias
counts for its own name and for the command it stands for. A command that was not
found does not count. The history file keeps the number of runs of each command
line, so a new shell knows them (#473); a line's runs count half for every month
since its last one. With `groups` on, a row moves to the top of its own group.
The rows of a Lua function stay in place, and an open list keeps its order while
you type. In a new shell with more than about 4000 history entries, the first
command list still has the plain order: lesh counts the rest after it is drawn.
Git's branches have an order of their own (#407): as you last used them, then
remote branches and tags. The one you are on comes first, but last of the local
ones after `switch`, `checkout`, `merge`, `rebase` and `branch -d`. Stash entries keep
git's order.

**The popup** (`lesh.complete{ popup = { ... } }`, #381). Its layout is
configuration, as in blink.cmp and nvim-cmp:

| Field | Values | Default | Effect |
|---|---|---|---|
| `row` | a preset name or a row template (below) | `"medium"` | What each row shows, written in the prompt's template language. `columns` is the older spelling of the same setting: writing one replaces the other, and a table that gives both raises. Reading it back gives the template; with columns set, it gives the template they draw. |
| `columns` | a list of groups, each a list of column names with an optional `gap` | `{ {"kind"}, {"label", "description", gap = 1} }` | What each row shows, left to right. The names are `kind` (the theme's kind glyph), `label` (the name, matched letters highlighted), `description` (dim, right-aligned), `source` (`command`, `variable`, `directory` or `file`) and `origin` (`builtin`, `function` or `alias`). Each name at most once, and `label` must be there. Columns in a group are `gap` cells apart (0 to 8); groups are one cell apart. Every column lines up across rows. A column no candidate fills is left out. A bare string is a group of one: `{ "kind", "label" }`. |
| `max_width` | a fraction in (0, 1], or cells from 2 to 1000 | `0.6` | The popup's width cap. It is as wide as its widest row up to the cap. Past the cap the `description` column narrows first, then `source`, then `origin`, each dropped when it would be under three cells, and the label last. A cut cell ends in `…`. |
| `max_height` | 1 to 100 | `10` | The most rows the list shows; past it the list scrolls. |
| `placement` | `"below"`, `"above"` | `"below"` | `below` is described under `menu`. `above` is the rule from before: below when the rows under the word hold the popup, else above when the rows above do, scrolling the output up so the prompt keeps its screen row, else the side with more room. |
| `scrollbar` | `true`, `false` | `true` | A one-cell scrollbar on the popup's right edge when the list is longer than the popup, in the theme's `panel.scrollbar` and `panel.scrollbar.thumb` roles. It takes the right padding's cell, so the popup is as wide with it as without. |
| `doc` | `{ enabled, max_width, max_height }`, or a boolean for `enabled` | `{ enabled = false, max_width = 60, max_height = 12 }` | A box beside the popup with the selected candidate's whole description, word-wrapped, in `panel.doc`. It goes right of the popup when it fits there, else left. Nothing is drawn while no row is selected or the row has no description. |

```lua
lesh.complete{ menu = "popup", popup = {
  columns = { {"label", "description", gap = 2}, {"kind"} },
  max_width = 50, max_height = 8,
  doc = { enabled = true, max_width = 40 },
} }
print(lesh.complete.popup.max_height)   -- 8
```

The table crosses as dotted settings (`popup.max_height`, `popup.doc.enabled`;
`columns` as `kind;label,description`, groups split by `;`), so a bad field
raises with its dotted name and nothing applies.

### Row templates (#414)

The completion popup, the history panel and the directories panel each draw
their rows from a **row template**: `popup.row` for the popup, the `row` option
for a panel. The language is the prompt's (`lesh.prompt`): literal text and
placements `{name:style:type:prefix:postfix}`, with the same escapes (`\{`,
`\}`, `\(`, `\)`, `\:`, `\\`, `\n`, `\t`). Lesh compiles a template once, when
it is set; drawing a row reads the compiled form and allocates nothing.

```lua
lesh.complete{ popup = { row = "{kind} │ {label:match::‹:›} {source:cyan.italic::(:)}" } }
lesh.panels.history{ actions = {
  history_up = { row = "{duration} {age:extra::(:)} · {command:match} {exit:extra::exit }" },
} }
lesh.panels.directories{ row = "{literal:extra::cd} {path:match}" }
```

**Fields.** Each panel has its own. A field appears at most once, and a
template needs at least one.

| Panel | Fields |
|---|---|
| popup | `kind` (the theme's kind glyph), `label` (required), `description`, `source`, `origin` |
| history | `command`, `duration`, `age`, `exit`, `cwd` (the names `columns` uses) |
| directories | `path` |

Each field is a column, aligned across rows. In the popup, `description`,
`source` and `origin` are right-aligned, and a column no candidate fills is
left out. In the history panel, `duration` (at most 7 cells), `age` (8) and
`exit` (4) are right-aligned, `cwd` takes at most 30% of the width, and
`command` takes the rest.

**Spaces and literals.** Blanks between two placements are the gap between
their columns: `{kind}  {label}` puts two cells between them, and `{kind}{label}`
none. Any other text is a column of its own, the same on every row, as is
`{literal:style::text}` (the text in the prefix slot) when it needs a style.

**The style slot** names a role or gives an inline style:

| Style | Meaning |
|---|---|
| `match` | the field's text with the matched letters highlighted (`label`, `command`, `path` only) |
| `text`, `extra`, `kind` | the panel's text, detail and kind-glyph roles (`ui.menu`, `ui.menu.extra`, `ui.menu.kind` work too) |
| a role suffix (`number`, `scale.3`, `kind.directory`), with or without `panel.`, `popup.`, `history.` or `dirs.` before it | that role of the panel the row is drawn in |
| anything else | an inline style, as in `lesh.styles` (`cyan.italic`, `red.bold`) |

With the slot empty, a field wears its own role: the popup's `kind` the
candidate's kind role, the history's `duration` the theme's duration scale, a
non-zero `exit` `scale.5`, everything else the panel's text. A named role
replaces the scale. The selected row's `text` and `extra` still become
`selection.text` and `selection.extra`, and an inline style is laid over
whatever role the cell wears.

**Prefix and postfix** are drawn only when the field has a value:
`{origin:extra::(:)}` shows `(builtin)` on a builtin's row and nothing on a
file's. The matched letters stay on the label's own letters.

**The type slot is the column's width rule** (#431): words separated by
blanks, each at most once.

| Word | Meaning |
|---|---|
| `N`, `N%` | a fixed width: cells (1 to 999), or a percentage of the screen (the popup) or of the panel's width (a panel) |
| `min=N`, `min=N%` | at least this wide; a minimum wins over a maximum |
| `max=N`, `max=N%` | at most this wide |
| `fill` | takes the room the other columns leave: the popup grows to its `max_width`, a panel column drops its built-in bounds |
| `ellipsis`, `cut` | how a value too wide for its column ends: with `…`, or cut. The popup's default is `…`, a panel's is the cut. |
| `shrink=N` | 1 to 9: when the row is too wide, columns give width in this order, lowest first |

A fixed width excludes `min`, `max` and `fill`. Widths count the prefix and
postfix. `{label:match:max=30%}`, `{cwd:extra:min=10 max=40% ellipsis}`,
`{command:match:fill shrink=1}`.

When the popup is wider than its room, columns give width in `shrink` order.
A column without a `shrink` keeps its field's place: `description` 1,
`source` 2, `origin` 3, `label` 4, ties left to right. A column that would be
under three cells is left out; the label and a column with a `min` narrow to
it (the label to one cell) and stay. A fixed width, the kind and a literal
never give. In a panel the ranked columns give first, in order, then the rest
from the last column back, as before.

**Groups** `( )` work as in the prompt: a group shows on a row when a field
inside it has a value there. On a row where it does not, its literals and
affixes are blank, and the columns stay so the rows still line up. In the
popup, a group shown on no row takes its literal columns out. Groups nest, and
each must hold a field.

```lua
-- " · builtin" on a builtin's row, nothing on a file's
lesh.complete{ popup = { row = "{kind} {label:match}( · {origin:extra})" } }
-- the separator only on rows that have a duration
lesh.panels.history{ row = "{command:match}( · {duration})" }
```

**Typed values.** `lesh.complete.row(...)` spells a template from parts and
returns the string that `popup.row` and a panel's `row` take. A bare string is
literal text, escaped for you, and its blanks are still gaps.
`R.<field>(style, opts)` is a placement, with `opts = { type, prefix, postfix }`.
`R.literal(text, style)` is styled text, and `R.group(...)` a group. A field
name or width rule is checked when the template is set.

```lua
local R = lesh.complete.row
lesh.complete{ popup = { row = R(R.kind(), " ", R.label("match", { type = "max=30" }),
                                 R.group(" · ", R.origin("extra"))) } }
```

**Presets.** A value that is a preset's name is that preset's template:

| Preset | popup | history | directories |
|---|---|---|---|
| `minimal` | `{label:match}` | `{command:match}` | `{path:match}` |
| `short` | `{kind} {label:match}` | `{command:match}` | `{path:match}` |
| `medium` | `{kind} {label:match} {description:extra}` | `{duration} {age:extra} {command:match}` | `{path:match}` |
| `long` | `{kind} {label:match} {description:extra} {source:extra} {origin:extra}` | `{command:match} {duration} {exit:extra} {age:extra} {cwd:extra}` | `{path:match}` |

The popup's default is `medium`. Ctrl-R's built-in look is history's `short`,
and `history_up`'s is `medium`. Each preset draws exactly what the built-in
look draws. Until a source supplies one, a command's description is its
origin, except in a row that shows `origin` itself (`long`), where the
description is left empty so the origin does not show twice.

**`columns` is sugar.** A `columns` value is compiled to the template it
spells (`kind;label,description` is `medium`), so both draw through one
renderer. On a panel, `row` and `columns` are one option: an action's set
that names either replaces the panel default's.

**Refused**, with the byte offset of the mistake: an unknown field or one
given twice, a popup template without `label`, a bad style, a word the type
slot does not take, a type slot on a literal, a `(` not closed or a `)` that
closes nothing, a group without a field, more than 8 columns or groups, or 64
bytes of literal text. Not built yet: Lua components, the `LESH_POPUP_ROW`
variable and templates for the menu below the line.

**Opening it from any key.** The `complete_popup` action is `complete_word`
opened as the popup, whatever `menu` says. Tab keeps the menu below, and the
popup is on another key:

```lua
lesh.keymap.set("vi_insert", "ctrl+k", "complete_popup")
```

With `menu = "popup"`, Tab opens the same popup.

**The name in the line.** When Tab opens the list, the first name goes into the
line right away. The next Tab swaps it for the next name. zsh's menu and fish
do the same one Tab later: their first Tab only shows the list. A name comes with what lesh adds behind it, a space or a folder's `/`, and
with its special characters escaped. In the middle of a line, where a space
stands behind the word already, no second one is added. While a name can still be swapped, no grey
suggestion is shown behind it.

| Key | With a name from the list in the line |
|---|---|
| Tab, Down | the next name |
| Shift-Tab, Up | the name before |
| Enter, Ctrl-Y | keeps the name and closes the list; the next Enter runs the line |
| Esc, Ctrl-G | closes the list and gives back exactly what you typed |
| a letter | keeps the name and closes the list; the letter starts the next word, or the next part of the path |
| space | keeps the name and closes the list; no second space |
| `/` behind a folder | no second slash; the list shows what the folder holds, with nothing selected |
| `;`, `&`, `\|` | keeps the name and closes the list; takes the place of the added space |
| Backspace | takes away the added space or `/`, and closes the list |
| Ctrl-E | keeps the name, closes the list and goes to the end of the line |

One undo takes back the whole completion, however many names went by. Swapping
does not ask the sources again. In the menus below the line, Down and Up go by
rows, and Right and Left by names.

With `menu = "list"` or `preselect = false` nothing is selected when the list
opens, and nothing is written. The first move writes a name. With
`preselect = false` a popup first fills in the letters all names share, Enter
runs the line, and Up is still history.

Without the popup, `select`, `cycle` and `list` keep zsh's two steps when all
names share more letters than you typed: the first Tab fills in those letters,
and the second opens the list.

When only one name is left, Tab inserts it and closes the list. If it is a
folder, the list shows what the folder holds, with nothing selected, and Enter
runs the line.

**Opening it as you type.** `lesh.complete{ auto = true }` opens the popup 100 ms
after the last key, when the cursor is at the end of a word. It is the popup
`complete_popup` opens, with the same rows, `popup` settings and sources.

```lua
lesh.complete{ auto = true }
```

It opens with nothing selected and writes nothing into the line. Until you move
into it, the keys work on the line:

| Key | While the popup is open and not entered |
|---|---|
| Enter | runs the line as typed, whatever `enter` says |
| Tab, Down, `complete_popup` | move into it and write the first name into the line; no second popup opens |
| Shift-Tab | moves into it and writes the last name |
| Up | history, as without the popup |
| Right | accepts the grey suggestion, unless the popup hides part of it |
| Esc | closes it until the next word or the next Tab; in vi insert mode it also leaves insert mode |
| a typed character, Backspace | edits the line and narrows or widens the list |
| anything else | does what it does on the line, and closes the popup; Ctrl-E goes to the end of the line, and takes the grey suggestion if the popup did not hide part of it |

Once you have moved into it, the keys are those of a popup Tab opened. After a
letter the popup may open again for the new word. A key typed before the popup was on the screen
always goes to the line. The keys above are in the `pager_auto` keymap.

While the popup is open, each letter and each Backspace updates the list at
once. The new list appears together with the typed character. The popup stays on
its side of the line, and it does not get narrower while the word grows.

Some keys change what is asked for, not only the word. Then the old rows stay
until the new list arrives, 50 ms after the last key:

- `/`, `=`, `:`, `@`, a quote, a backslash or another special character
- a letter in an option with one dash, such as `-l`
- any key, when a Lua function was asked for this word
- a Backspace that needs a directory lesh has not read, or one that has changed

A file created while the popup is open appears when lesh asks again.

With the popup closed, Backspace leaves it closed, and the next letter opens it.
There are two exceptions. Backspace brings the list back right after you accepted
a candidate, and after the last letter closed the list because nothing else
matched.

The popup closes at once when nothing matches, or when the only match is the word
as typed. It does not open on an empty line, inside quotes, in a comment, in a
here-document, in vi command mode, after a paste, or while a history search or
another panel is open.

Some answers are left to Tab. Only sources that answer inside lesh are asked:
nothing is started, and a directory on a network file system is not listed. A
`lesh.complete.provider` function is asked too, and stopped after 10 ms of CPU
time. A function that was stopped, or that took more than 50 ms in all, is not
asked again until Tab has run it and it was quick.

`auto` can change at any time, and turning it off closes an open popup. This key
turns it on and off:

```lua
lesh.keymap.set("emacs", "alt+p", function()
  lesh.complete.auto = not lesh.complete.auto
end)
```

While `auto` is off it costs one check per key, and no timer runs.

The defaults follow fish, which matches case smartly, falls back to fuzzy
matching and opens a navigable menu. Before #371 lesh matched case-sensitively
and had no fallback; `lesh.complete{ case = "sensitive", fuzzy = false }`
restores that.

```lua
lesh.complete{ case = "smart", menu = "select", colors = "ls", groups = true }
lesh.complete.dirs_first = true          -- one field, the same check
print(lesh.complete.menu)                -- "select"
```

```
lesh: init.lua:3: lesh.complete: menu: expected 'select', 'cycle', 'list', 'below' or 'popup', not 'grid'
lesh: init.lua:4: lesh.complete: unknown setting 'cse' (did you mean 'case'?)
```

An unknown name raises here, where `lesh.opt` warns. The settings are new and
have no older spelling a shared init.lua could carry, so a misspelt one is a
mistake to report rather than a version difference to skip.

**The namespace.** The settings are never stored as fields of the
`lesh.complete` table, so every read and write of one goes through its
metatable. A function added to `lesh.complete` later, such as `provider`
(#308), is an ordinary field and does not pass through the metatable. The two
sets of names are disjoint.

**The C door.** `lesh_complete_setting_check`, `lesh_complete_setting_set`,
`lesh_complete_setting_get` and `lesh_complete_setting_default`
(`src/leshper/abi.h`) take a setting as two strings, a boolean spelled `true` or
`false`. `lesh.api.complete_set(map)` and `lesh.api.complete_get(name)` bind
them. The shell's `zstyle` (#372) keeps `:completion:*` styles in a store of
its own and does not write these settings yet.

### Providers

`lesh.complete.provider(name, fn_or_table) -> handle` (#308) answers Tab for
the words after command `name`. `"*"` registers the fallback, asked for a
command nothing else answers. A user provider comes first, then lesh's own
(cd, kill, git, ssh, make, npm and the rest), then the command's fish completion file,
then the fallback. Registering a name again replaces the first registration,
whose handle then reports `alive() == false`. `handle:close()` removes it,
and a config reload undoes it like any other registration. Without a line
editor the call returns `nil, "no line editor"`.

A function receives `ctx` with `words` (the command's words, unquoted),
`current` (1-based index of the word being completed), `prefix` (that word),
`context` (`"argument"`, `"option"`, `"option_value"`) and `command`. It
returns one of:

- a list whose items are strings or `{label, description, kind = "option"}`
  rows (`label` and `description` also work as named fields), plus
  `files = true`, `dirs = true` or `commands = true` to add those;
- the string `"files"`, `"dirs"` or `"commands"`;
- nil, which passes the question to the next tier.

```lua
lesh.complete.provider("deploy", function(ctx)
  if ctx.current == 2 then
    return { { "staging" }, { "production", "the real one" } }
  end
  return "files"
end)

lesh.complete.provider("mytask", {
  options = { ["--force"] = "overwrite", { "-v", "verbose" }, "--quiet" },
  args = { "build", { "test", "run the tests" } },   -- or "files", "dirs", a function
})
```

The table form offers `options` when the prefix starts with `-`, and `args`
otherwise. A provider runs in the provider context: it may not run a command
(`lesh.run` raises there), and an error is reported once and then passes.

### Spec tables

A table passed to `lesh.complete.provider` is a spec (#407, ADR-0026). It
describes what a command accepts: its options, the values they take, its
operands and its subcommands. lesh compiles it into its command spec model on
the command's first Tab. The shipped `kill` and `git` completions use the same
model.

```lua
lesh.complete.provider("mytool", {
  options = {
    { "-v", "--verbose", "say more", repeatable = true, persistent = true },
    { "-q", "--quiet", "say nothing", excludes = { "-v" } },
    { "-o", "--output", "write to a file", arg = "file" },
    { "--color", "when to colour",
      arg = { "always", "never", { "auto", "on a terminal" } } },
  },
  commands = {
    build = {
      desc = "build a target",
      options = { { "-j", "--jobs", "in parallel", arg = { placeholder = "N" } } },
      positional = { { "all", "lib", "docs" } },   -- the first operand
      args = "file",                               -- every operand after it
    },
    deploy = {
      desc = "ship it",
      positional = { { staging = "the rehearsal", production = "the real one" } },
      commands = {
        rollback = { desc = "undo the last deploy" },
      },
    },
  },
})
```

With this spec, `mytool -v -` offers `-v` again but not `-q`, and
`mytool --color=a` offers `always` and `auto`. `mytool build ` offers the
three targets, and `mytool build all ` offers files. `mytool build -` offers
`-j`, `--jobs` and the persistent `-v`, `--verbose`. `mytool deploy ` offers
`rollback` beside the two targets.

**A node** is the table itself or a subcommand's table:

| Field | Form | Meaning |
|---|---|---|
| `options` | a list of option entries | offered when the word starts with `-` |
| `positional` | a list of values | one value per operand, in order |
| `args` | a value | every operand after the `positional` ones |
| `commands` | `{ name = { ... }, ... }` | subcommands, each a node, nested to any depth |
| `desc` | a string | a subcommand's description, shown in the popup (not on the top-level table) |

**An option entry** is one of these:

- `"--quiet"`: a flag with no description.
- `["--force"] = "overwrite"`: a flag and its description.
- `{ "-v", "--verbose", "say more", field = ... }`: the leading strings are its
  spellings (the first one always is, and each later one that starts with
  `-`), and the next string is its description. The description can also be
  given as `desc = "..."`. `{ "-v", "verbose" }` and `{ "-v", description =
  "verbose" }` from the first form of this table still work.

| Option field | Form | Meaning |
|---|---|---|
| `arg` | a value | the option takes one: `-o FILE`, `--output=FILE`, `-oFILE` |
| `repeatable` | `true` | offered again after it was used |
| `persistent` | `true` | valid in every subcommand below the node that declares it |
| `excludes` | `{ "-q", ... }` | spellings of options it cannot be used with, in either order. Each must name an option of the same node or a persistent one above it. |

**A value** says what an option's argument or an operand can be:

| Form | Meaning |
|---|---|
| `{ "always", { "auto", "on a terminal" }, never = "not once" }` | these words, with optional descriptions (`{ word, desc = "..." }` also works) |
| `"file"` | a named source, listed when Tab is pressed (see below) |
| a function | called at Tab as a provider function is, with the same `ctx` and return values, plus `ctx.path` and `ctx.option` |
| `{ type = "branch", choices = { ... }, placeholder = "REF" }` | a source (or a list of them: `type = { "branch", "file" }`), extra words, and the name help shows for it. Any of the three may be left out. |

The sources are `file` (`files`), `dir` (`dirs`, `directory`,
`directories`), `command` (`commands`), `signal`, `job`, `variable`, `alias`,
`function`, `shell_option`, `host`, `branch` (local and remote-tracking),
`local_branch`, `remote_branch`, `remote`, `tag`, `widget` and `keymap`. A word list
spelled as a map cannot use the keys `type`, `choices` or `placeholder`,
because a table with one of them is read as the last form. Use the list form
`{ "type", "..." }` for such a word.

**The function form.** A function used as a value gets two more fields in
`ctx`. `ctx.path` lists the subcommands named on the line (`{ "remote", "add" }`,
or `{}` at the top). `ctx.option` is the first spelling of the option whose
value is being completed, or nil for an operand. One function can then serve
several places:

```lua
local function refs(ctx)
  if ctx.option == "--onto" then return { "main" } end
  return { "HEAD", "HEAD~1" }
end
lesh.complete.provider("rebase-helper", {
  options = { { "--onto", arg = refs } },
  args = refs,
})
```

**How the line is read.** The completion follows the whole command line, not
only the word under the cursor:

- An option already on the line is not offered again unless it is
  `repeatable`, and an option that something on the line `excludes` is not
  offered.
- An option's value is skipped as an operand. Short flags cluster (`-vo FILE`).
- The first operand that names a subcommand moves into it. While no operand
  has been given, the subcommands are offered, beside the first `positional`
  value if there is one.
- `--` ends the options, and a later word that starts with `-` is an operand.

Whatever the spec does not cover passes to the next tier (fish's files, then
plain paths): an operand with no `positional` or `args` value, an option word
at a node that declares no options (and inherits no persistent ones), and
`--name=` for an option the spec does not know.

**Errors.** Registering a table checks only its top-level fields: an unknown
field (with a did-you-mean), `options`, `commands` or `positional` that is not
a table, and `args` that is not a value. Everything deeper is checked at the
first Tab. A mistake there is reported once on stderr, with the registration's
file and line and the path to the entry, and the question passes to the next
tier:

```
lesh: completion provider mytool (init.lua:12): commands.build.options[1]: unknown field 'repeat' (expected desc, arg, repeatable, persistent, excludes)
```

Unknown keys are errors at every level, so a misspelled field does not
silently do nothing.

**Cost.** Nothing is compiled when init.lua loads. The first Tab compiles the
table in one walk, about 4 us for the example above. A `commands` table of
more than 16 entries compiles each entry's subtree on the first Tab that
descends into it, and is names and descriptions until then. A spec of 150
subcommands with 20 options each costs about 46 us on its first Tab and
about 30 us on each later first descent. A mistake inside such a subtree is
reported at that descent. Every later Tab reads the
compiled spec, allocates nothing, and calls no Lua unless the value under the
cursor is a function. A warm Tab on the example costs about 200 to 270 ns.

## `lesh.panels` — the history and directories panels

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `history`, `directories` | `lesh.panels.history{ OPTION = value, ... }` | config, one crossing | raises for an unknown option, action or role, or a value the option does not take, and nothing applies | available |
| `get` | `lesh.panels.get(panel, action, option) -> string`; `""` or nil for `action` reads the panel's defaults | config | raises for an unknown panel, action or option | available |

Any other name raises, with did-you-mean: `lesh.panels.histroy` is `unknown panel
'histroy' (did you mean 'history'?)`. The two panels can be configured, not
replaced, and there is no way to add one.

| Option | Values |
|---|---|
| `height` | a number of cells |
| `max_height` | a number of cells, or a fraction of the screen |
| `placement` | `"below"` or `"above"` |
| `input` | where the query is typed: `"line"` or `"panel"` |
| `filter` | `"global"`, `"session"` or `"directory"` |
| `query` | what the query starts as: `"empty"`, `"line"` or `"prefix"` |
| `row` | a preset or a [row template](#row-templates-414) |
| `columns` | a list of `"duration"`, `"age"`, `"exit"`, `"cwd"` and `"command"`; `row` or `columns`, not both |
| `reverse` | a boolean: the newest entry at the bottom |
| `numbers`, `hints`, `tabs` | booleans |
| `actions` | the options above for one action that opens the panel: `{ history_up = { height = 6 } }`. They win over the panel's own. |
| `styles` | `{ ["panel.scale.5"] = style }`, theme roles for this panel only |
| `chrome` | as in [Chrome](#chrome) |

```lua
lesh.panels.history{ height = 20, actions = { history_up = { height = 6, tabs = false } } }
assert(lesh.panels.get("history", "history_up", "height") == "6")
```

## `lesh.terminal` — shell integration

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| table form | `lesh.terminal{ NAME = bool, ... }` | config, one crossing | raises for an unknown name (with did-you-mean) or a value that is not a boolean (for `notify`: not a number of seconds from 0 to 4294967 or a boolean), naming the key; nothing applies unless every entry checks | available |
| write | `lesh.terminal.NAME = bool` | config, one crossing | as the table form; assigning nil raises, except to `notify`, where nil is off | available |
| read | `lesh.terminal.NAME -> bool` | config | raises for an unknown name; `notify` reads its seconds, or `false` when off | available |

The sequences Ghostty's zsh integration writes, written by the line editor
itself (#405). Ghostty, Rex and Nex (which embed libghostty), kitty and WezTerm
read them: jump to the previous or next prompt, select a command's output,
click to move the cursor on the input line, redraw the prompt on a resize, open
a new split in the same directory. They are written only by an interactive
shell on a terminal, inside the bytes the prompt's frame writes anyway: a
script, `lesh -c` and a pipe get none of them. A change applies from the next
prompt.

| Setting | Default | What is written |
|---|---|---|
| `marks` | `true` | OSC 133, in the form of Ghostty's bash integration. `P;k=i` then `A;redraw=last;cl=line;aid=PID` where the prompt starts, `P;k=s` at each later line of a multi-line prompt and at each continuation (`PS2`) line, `B` where the input starts. All of them again on every full redraw of the prompt: a resize, `reset-prompt`, a prompt module's update. `C;` after Enter, before the command runs. `D;status;aid=PID` before the next prompt, or a bare `D` when the line ran nothing (an empty line, Ctrl-C). `PID` is the shell's own pid, so a terminal can tell a nested lesh's prompts from its parent's. The right prompt is not marked, as in Ghostty's integration. |
| `cwd` | `true` | OSC 7 `file://HOST/PATH` at every prompt and on every `cd`, so a `cd x && make` reports `x` while `make` runs. The path is percent-encoded. `file://` rather than kitty's `kitty-shell-cwd://` because every one of these terminals reads it and WezTerm reads only it. |
| `title` | `true` | OSC 2: at the prompt, the directory as zsh's `%(4~\|…/%3~\|%~)` writes it; while a command runs, its command line. |
| `cursor` | `false` | DECSCUSR: a bar in emacs mode and vi insert mode, a block in vi command and visual mode, and the terminal's own shape (`CSI 0 q`) before a command runs and when the shell exits. Off by default because it overrides the cursor the terminal's own settings choose; a vi user turns it on. |
| `steady` | `false` | With `cursor`, the steady shapes instead of the blinking ones. |
| `status` | `true` | Rex only (`REX_SERVER` set): Rex's program status, OSC 7501 (`state=...:id=lesh:app=lesh[:msg=BASE64]`). Every record names lesh's own id, so a program in the pane that reports to the root record keeps its own. `idle` at the prompt, `working` with the command line as `msg` while a command runs, and `error` with `msg` = the command line and ` (exit N)` before the prompt that follows a failed command. Exit status 130 (Ctrl-C) counts as idle. A blank line does not send `idle` again. When the user ends the shell (`exit`, Ctrl-D) lesh sends `state=clear:id=lesh`, which removes lesh's record and no other. A hangup sends nothing. Rex shows the state in its tab headers and session picker. |
| `resume` | `true` | OSC 7577 program resume, only when `OSC7577_TOKEN` is set and well formed (22 to 64 of `A-Za-z0-9_-`): `pid`, `time`, `argv` (lesh's own absolute path) and `cwd`, signed with `mac` = SHA-256 of the report, `:` and the token. The token itself is never written. Sent at the first prompt and at every prompt after a command, so a restored pane starts lesh in the directory it was in. `clear=1` when the user ends the shell, nothing on a hangup. |
| `notify` | `false` | A desktop notification at the prompt after a command that ran at least this many seconds: `lesh.terminal{ notify = 10 }`. `true` is 10 seconds; `false`, `0` or nil turn it off. Fractions work (`2.5`). The title is the command line, cleaned and cut to 256 bytes as `lesh.term.notify` does; the body is `finished in Ns`, or `failed (exit N) after Ns` for a non-zero status, in whole seconds. Never after a command that ended with 130 (Ctrl-C), never for a blank line. The time is the one the prompt's `duration` module shows. kitty gets OSC 99 with `o=unfocused` and decides for itself whether its window is focused. Ghostty, Rex, WezTerm (OSC 777) and iTerm2 (OSC 9) get theirs only when the terminal's last focus report before the command started said it was unfocused: while `notify` is on, focus reporting (mode 1004) is on while you edit on those terminals, and off while a command runs, as for a `focus` handler. Other terminals get nothing, and no mode 1004. |
| `progress` | `false` | OSC 9;4, Ghostty and Rex only: `9;4;3` (busy) after Enter, `9;4;0` before the next prompt. Off by default because the terminal then draws a bar for every command. Other terminals get nothing, because to one that reads only iTerm2's OSC 9 the bytes would show as a notification. |
| `protocols` | `true` | The terminal protocol layer (#410): the capability probe, synchronized output, mode 2027, focus reports, OSC 52 and the popup's OSC 8 links. See below. |

Control bytes in a directory name, a command line or the host name are dropped
before they are written, so text from outside cannot end a sequence early.

`protocols` (default `true`) switches the terminal protocol layer (#410) on
and off. It is separate from the settings above, which keep working either
way. With it off, lesh does not use any of these:

- the capability probe's own questions: XTVERSION, DA2 and the DECRQM queries
  for modes 2026, 2027, 2031, 1004 and 1006. The startup write still asks
  for the terminal's colours and asks the kitty keyboard question, with its
  DA1, as lesh did before the probe. `lesh.term.caps` keeps the
  environment's answer, so `term_caps` never fires.
- synchronized output (2026). Frames are not bracketed.
- grapheme clusters (2027). Mode 2027 is never set, and the editor measures
  clusters as it did before the probe.
- focus reports (1004). A `focus` handler gets no events. `notify` still
  works on kitty, which decides for itself whether the window has focus;
  terminals that need a focus report get no notification.
- mode 2031, as far as the theme is concerned: a theme made from the
  terminal's colours no longer follows a light/dark switch. A
  `color_scheme` handler you register still turns 2031 on.
- the clipboard (OSC 52). `lesh.term.clipboard` and the copy actions return
  `false, "turned off"`.
- hyperlinks (OSC 8) in the completion popup.

Turning it off at the prompt takes effect from the next prompt. A mode that
was on when you turned it off is still reset before every command and on
exit. Restoring modes is not a setting. `lesh.term.osc` is the raw escape
hatch and is not covered.

**Hyperlinks (OSC 8).** In the completion popup, every candidate that is a
file, directory, symlink or executable in the directory being completed is a
link to `file://HOST/absolute/path`. HOST is `gethostname`, and every byte of
the host and the path outside RFC 3986's path set is percent-encoded. The link
covers the name's cells and nothing else. It takes no columns, so the popup is
laid out exactly as it is without links. Links are written only by an
interactive shell to a terminal, only with `protocols` on, and only on Ghostty,
Rex, kitty, iTerm2 and WezTerm, which open them on a click. No other terminal
gets them, and neither do a pipe or a file. These candidates get no link:
commands found on `$PATH`, names the completer had to quote (a space, a quote,
a backslash), candidates from more than one directory (CDPATH), and paths a
completion provider listed itself. `ls --hyperlink[=WHEN]` is coreutils'
option and does not depend on this setting.

What `notify` cannot see. A terminal reports focus changes only while mode
1004 is on, and lesh turns it off before every command so the command gets the
terminal as it expects it. A focus change during the command is therefore not
seen: leave the window after starting a long command and Ghostty, Rex, WezTerm
and iTerm2 get no notification; start it while away and come back before it
ends, and they get one anyway. Until the terminal sends its first report lesh
counts the window as focused, so a terminal that never answers mode 1004, or
that says it has none, gets no notification. kitty has none of these limits,
because it decides at the moment the notification arrives.

Two more things happen on such a terminal with no setting, because neither
changes what is shown (#411):

- **What lesh asks.** At the first prompt it sends one batch of queries in one
  write: its colours (OSC 10 and 11), its name and version (XTVERSION
  `CSI > 0 q`), DA2 `CSI > c`, DECRQM `CSI ? Ps $ p` for modes 2027, 2031,
  1004, 1006 and 2026 (synchronized output), the kitty keyboard query
  `CSI ? u`, and DA1 `CSI c`. Nothing waits for the answers. They are read as
  input, and a terminal that never answers is treated as one that said no.
  Extension builtins see the terminal the answer names in their context's
  `host`, and a terminal known to draw 24-bit colour raises `color_depth` to
  truecolor even where `COLORTERM` was dropped (ssh, sudo). Lua reads the
  answer as `lesh.term.caps`, and `lesh.on('term_caps', fn)` runs when it
  arrives (see `lesh.term` below).
- **Synchronized output.** When the terminal answers DECRPM 2026 with 1 or 2,
  every frame the line editor writes goes between `CSI ? 2026 h` and
  `CSI ? 2026 l`: the prompt, each redraw with its highlight, autosuggestion,
  menu, popup, panels and pickers, the clear-screen and the erase before a
  command. The terminal then shows each frame whole, with no flicker or
  half-drawn popup. Both markers travel in the frame's own write, 16 bytes per
  frame, and a frame that changes nothing writes neither. `CSI ? 2026 l` goes
  out again with bracketed paste off before every command and on exit, so a
  command never starts with the screen frozen.

## `lesh.term` — what the terminal is

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `caps` | `lesh.term.caps.FIELD -> string \| boolean` | none: no allocation per read | raises on a write, and on a name that is not a field | available |
| `osc` | `lesh.term.osc(n, text) -> boolean` | one append to the next frame | raises when `n` is not an integer from 0 to 2^32-1, when `text` is not a string, or when `text` holds a C0 control, DEL, a C1 control (U+0080 to U+009F) or a byte that is not valid UTF-8 | available |
| `clipboard` | `lesh.term.clipboard(text) -> true \| false, reason` | one append to the next frame, base64 in place; a refusal allocates nothing | raises when `text` is not a string | available |
| `notify` | `lesh.term.notify(title [, body]) -> boolean` | one append to the next frame | raises when `title` or a given `body` is not a string | available |
| `progress` | `lesh.term.progress(value [, percent]) -> boolean` | one append to the next frame | raises for a percent outside 0..100 or a `value` of another kind | available |

`lesh.term.caps` is the answer to the probe described under "What lesh asks"
above. It is not a table. It is a view of the line editor's own record, so a
field read after the answer came in gives the new value. Every string it
returns is made once, when `lesh.term` is first touched, so a read allocates
nothing: a million reads of `caps.host` leave `collectgarbage('count')` where
it was. Assigning to a field raises. `pairs(lesh.term.caps)` walks the fields
in the order below, also without allocating.

| Field | Values | Source |
|---|---|---|
| `host` | `"rex"`, `"ghostty"`, `"kitty"`, `"iterm"`, `"wezterm"`, `"other"`, `"unknown"` | the environment at startup; XTVERSION once it answers (Rex stays Rex) |
| `answered` | boolean | DA1 came back, so every `"unknown"` below is final |
| `version` | string, `""` when not said | XTVERSION's text, `ghostty 1.2.0` |
| `color_scheme` | `"dark"`, `"light"`, `"unknown"` | the last DSR 997 report (mode 2031) |
| `truecolor` | boolean | the host draws 24-bit colour |
| `kitty_keyboard` | `"yes"`, `"no"`, `"unknown"` | `CSI ? u` |
| `synchronized_output` | same | DECRQM 2026 |
| `grapheme_clusters` | same | DECRQM 2027 |
| `color_scheme_reports` | same | DECRQM 2031 |
| `focus_reporting` | same | DECRQM 1004 |
| `sgr_mouse` | same | DECRQM 1006 |
| `clipboard` | same | DA1 attribute 52 (OSC 52) |

Until the terminal answers, each field reads what is known: the host from the
environment, every capability `"unknown"`. A script, `lesh -c` and `lesh
--check` have no terminal to ask, and read those values for good.

`lesh.term.osc(n, text)` writes `ESC ] n ; text ESC \` to the terminal through
the line editor. At the prompt it goes out with the next frame, inside that
frame's synchronized update, so it never lands in the middle of a redraw. From
a command (a Lua builtin), or a `precmd` or `preexec` handler, no frame is on
the screen and it is written at once. It returns `true` when written or queued,
and `false` when there is no terminal: in a script, `lesh -c` and `lesh
--check` it does nothing.

`lesh.term.clipboard(text)` puts `text` on the system clipboard through the
terminal: `ESC ] 52 ; c ; base64(text) ESC \`, written where `osc` writes. It
works over ssh, as long as the terminal allows OSC 52. Any bytes are allowed;
base64 carries them. It returns `true` when the text was written or queued.
Otherwise it writes nothing and returns `false` and the reason:

| Reason | When |
|---|---|
| `"no terminal"` | a script, `lesh -c`, `lesh --check`, or the write to the terminal failed |
| `"too large"` | `text` is longer than 75,000 bytes (100,000 once encoded, about what xterm and tmux keep) |
| `"not supported"` | the terminal's DA1 left out attribute 52, and it is not kitty, iTerm2, WezTerm, Ghostty or Rex, which take OSC 52 without saying so |
| `"turned off"` | `lesh.terminal{ protocols = false }` |

Before the terminal answers it tries: a terminal that does not know OSC 52
ignores it. Reading the clipboard back is not supported.

Two line-editor actions copy through the same path, with the same cap and the
same gate. No key is bound to either; bind one with `bind`, `bindkey` or
`lesh.keymap.set`:

| Action | Copies |
|---|---|
| `copy_to_clipboard` | the active selection (vi visual mode's region includes the character under the cursor), else the whole line |
| `copy_kill_to_clipboard` | the text the last kill or vi yank took; nothing when nothing was killed yet |

Killing and yanking never touch the system clipboard on their own. A copy that
is refused writes nothing and says nothing.

```sh
bind '<C-t>' copy_to_clipboard                   # emacs
bind -m vi_command '<C-t>' copy_to_clipboard     # vi, visual mode too
bindkey '^O' copy_kill_to_clipboard
```

`lesh.term.notify(title, body)` shows a desktop notification, in the form the
host reads: OSC 99 to kitty (`i=1:d=0` with the title, then `i=1:p=body`),
OSC 777 `notify;TITLE;BODY` to Ghostty, Rex and WezTerm, and OSC 9
`TITLE: BODY` to iTerm2. It is written where `osc` writes. Control characters
are dropped and a newline or tab becomes a space, so any text is safe; a `;` in
an OSC 777 title becomes a `,`. The title is kept to 256 bytes and the body to
1024. It returns `false`, and writes nothing, with no terminal or on any other
host. lesh sends no notification of its own.

`lesh.term.progress(value, percent)` writes OSC 9;4 (ConEmu's progress, which
Ghostty and Windows Terminal read) to Ghostty and Rex, where `osc` writes:
a number 0..100 is that much done (`9;4;1;N`), `true` is busy with no amount
(`9;4;3`), `false` or nil removes the bar (`9;4;0`), and `'error'` or
`'paused'` take an optional percent (`9;4;2[;N]`, `9;4;4[;N]`). It returns
`false` on any other host. The `progress` setting above clears only the bar it
put up itself.

Three events go with it (see `lesh.on`). `term_caps` runs once, when DA1 closes
the probe; a handler subscribed after that runs at the next turn of the prompt,
alone. Its argument is `lesh.term.caps` itself. `color_scheme` runs when the
terminal reports a switch between light and dark. While at least one
`color_scheme` handler is subscribed, lesh turns on mode 2031 at each prompt
(`CSI ? 2031 h`) and turns it off before every command, with the other modes.
With no handler the mode is written only for the theme: when some colour
is derived from the terminal's own colours and the terminal answered DECRQM
2031 with support, lesh turns the mode on as well. On a switch it then asks for
OSC 10 and 11 again (and the palette, if it asked for it before), and redraws
the prompt in the re-derived colours. A report of the scheme the
terminal already reported is not a switch and runs nothing. The handler's
`ev.scheme` is `"dark"` or `"light"`.
`focus` runs when the terminal window gains or loses focus (`CSI I`, `CSI
O`). It works like `color_scheme`: mode 1004 is on at each prompt only while a
`focus` handler is subscribed and the terminal did not answer that it has no
such mode, it is off while a command runs, and a report that repeats the last
one runs nothing. `ev.focused` is `true` or `false`. A focus report is never
typed into the line, whether or not lesh asked for it.

```lua
lesh.on('term_caps', function(caps)
  if caps.host == 'kitty' then lesh.terminal.cursor = true end
end)
lesh.on('color_scheme', function(ev)
  lesh.var.LESH_COLOR_COMMAND = ev.scheme == 'light' and 'blue' or 'cyan'
end)
lesh.on('focus', function(ev)
  if not ev.focused then lesh.term.osc(2, 'lesh (away)') end
end)
lesh.term.notify('build', 'finished') -- a notification, in the host's form
lesh.term.clipboard(lesh.var.PWD)    -- copy the directory
local ok, why = lesh.term.clipboard(big)
if not ok then print('not copied: ' .. why) end
```

## `lesh.sound` — simple tones

```lua
local sound = require("lesh.sound")   -- or lesh.sound: the same table
sound.note{ "C4", dur = 0.3, wave = "sine", vel = 0.8 }
```

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `note` | `note{ NOTE, dur =, wave =, vel = } -> boolean`, or `note(NOTE, dur, wave, vel)` | any context, an enqueue | raises for a bad note, a `dur` not above 0 or over 60, an unknown wave, a `vel` outside 0..1, or an unknown field | available (#416) |
| `tone` | `tone(hz, dur, wave, vel) -> boolean` | as `note` | raises for a frequency outside 1..22000 Hz, and as `note` | available |
| `tune` | `tune(TUNE, { tempo =, wave =, vel = }) -> boolean` | as `note`; every note is scheduled on the audio side | raises for a bad word in the tune (naming it) or an unknown option | available |
| `note_on` | `note_on{ NOTE, wave =, vel = } -> handle` or `false`; also `note_on(NOTE, wave, vel)` | as `note` | as `note` | available |
| `note_off` | `note_off(handle) -> boolean` | as `note` | raises for a value that is not a handle | available |
| `stop` | `stop() -> boolean`; `stop(handle) -> boolean` | as `note` | raises for a value that is not a handle | available |
| `play` | `play(path) -> handle`, `false`, or `nil, why` | reads and parses the file on the shell's side, then an enqueue | raises for a path that is not a string | available (#416 phase 2) |
| `soundfont` | `soundfont(path) -> boolean`; `soundfont() -> path` or `nil` | a stat: nothing is read until a song needs it, so it is safe in init.lua | raises for a path that is not a string; a path with no file behind it warns and answers `false` | available (#416 phase 2) |
| `volume` | `volume(level) -> boolean`; `volume() -> number` | as `note` | raises for a level outside 0..1 | available |
| `available` | `available() -> boolean` | the first call detects the device | never | available |

Each call answers `true` when it went through and `false` when there is no
sound: `lesh.opt.sound` is off, there is no audio device (an ssh session, a
sandbox, a machine with none), or this process is a forked child of a shell
that has already played. A malformed call raises at the caller's line, whether
or not there is sound. `note_on` answers a handle, a small integer, for
`note_off`. Nothing waits: a call puts a command on a queue the audio device's
own thread reads, and returns.

**Notes.** A note is a name, a letter `A` to `G` in either case, any number of
`#` or `b`, and an octave from `-1` to `9` (`C4` is middle C, MIDI 60; `A4` is
440 Hz): `"C4"`, `"A#3"`, `"Bb2"`. It can also be a MIDI number, `60` or
`"60"`, or a frequency, `"440hz"`. `tone` takes Hz as a number.

**Waves.** `"sine"` (the default), `"square"`, `"triangle"`, `"saw"` and
`"noise"` (white). `vel` scales the note from 0 to 1 (default 0.8); `dur` is in
seconds (default 0.3).

**Tunes.** Words separated by blanks: a note, optionally `:beats` (`E4:2`,
`G4:0.5`), or a rest, `r`, `-` or `_`, also with optional beats. One beat is
`60 / tempo` seconds (default tempo 120), and each note sounds for 90% of its
beats, so repeated notes are heard as two. Up to 256 words.

```lua
sound.tune("E4 E4 F4 G4 G4 F4 E4 D4 C4 C4 D4 E4 E4:1.5 D4:0.5 D4:2", { tempo = 160 })
```

**Voices.** Sixteen notes sound at once. A seventeenth takes the voice of the
oldest. Each note has a 5 ms attack and a 40 ms release, so nothing clicks.
`note_off` releases a held note; one that has already ended, or whose voice
was taken, is ignored. `stop()` releases every voice and drops every note a
tune has not started yet. `volume` is the master volume, 1 by default.

**Where it can be called.** Anywhere: init.lua, a key binding, a hook, a timer
and a reactor's slice (ADR-0024 refuses there only what forks or waits).

**When the device opens.** Requiring the module builds its table and nothing
else. The first call to anything that answers whether there is sound
(`available`, a note, `lesh.opt.sound`) loads the system's audio library once
(CoreAudio on macOS; PulseAudio, then ALSA, on Linux) and looks for a default
output device: that is the one-time detection, a few milliseconds. The first
note opens the device, in shared mode, so other programs keep playing. After
10 s with nothing sounding the device closes, and the next note opens it again.
A session that never plays loads and opens nothing.

**Forks.** A subshell, `cmd &` and a builtin in a pipeline are forked copies
of the shell. If the shell has already played, such a copy cannot use the audio
library (macOS's frameworks refuse after a fork), so `sound` and `lesh.sound`
answer false there and do nothing. A lesh script the shell would have run in
place is exec'd instead once the shell has played, so a script plays as usual.

### The `sound` option

`setopt sound`, `set -o sound` and `lesh.opt.sound` are one option, on by
default. It reads as on only where it is on AND the platform can play, so on a
machine with no audio device `lesh.opt.sound` reads false, and so does
`[[ -o sound ]]`. Turning it on there is refused and leaves it off, with one
warning:

```
setopt: sound: no audio device
```

`setopt` then returns 1, and `lesh.opt.sound = true` warns at its line. `set
-o sound` warns and keeps going (a script should not stop for want of
speakers). Turning it off is always allowed and makes every call a no-op that
answers false. `set -o` and `setopt` with no operand list what is held, and
detect nothing; once a read has found no device, what is held is off too.

### The `sound` builtin

The same engine, from scripts, the rc and `bind -x` functions:

```sh
sound note NOTE [SECONDS [WAVE [VELOCITY]]]   # sound note C4 0.5 triangle
sound tone HZ [SECONDS [WAVE [VELOCITY]]]     # sound tone 440 0.2
sound tune TUNE [TEMPO [WAVE [VELOCITY]]]     # sound tune 'C4 E4 G4 C5:2' 140
sound on NOTE [WAVE [VELOCITY]]               # prints a handle
sound off HANDLE
sound stop [HANDLE]                           # everything, or one note or file
sound play PATH                               # prints a handle
sound font [PATH]                             # no PATH: prints the one named
sound volume [LEVEL]                          # no LEVEL: prints the volume
sound available
```

It returns 0 when the call went through, 1 (silently) when there is no sound,
and 2 with a message for a malformed call. A file `sound play` cannot use, or
a `sound font` path with no file behind it, is a malformed call: 2, and the
reason.

### Files, songs and SoundFonts

`play` takes a file and picks how to play it from the extension, in any case:

| Extension | What plays it |
|---|---|
| `.wav`, `.flac`, `.mp3` | miniaudio's decoders, resampled to the device |
| `.mid`, `.midi` | a Standard MIDI File, type 0 or 1, through the loaded SoundFont |
| `.abc` | the first tune in an ABC file (the subset below), through the loaded SoundFont |

`play` answers a handle for `stop(handle)`. It answers `false` when there is no
sound, and `nil` plus the reason when the file cannot be played (an unknown
extension, a file that cannot be read or decoded, a song with no notes, eight
files already playing). The file is read and parsed before `play` returns; the
playing happens on the audio device's thread. `stop()` stops every file as well
as every note.

**SoundFonts.** `soundfont(path)` names the `.sf2` that MIDI and ABC songs
play through: program changes choose the instrument, and channel 10 plays
General MIDI drums (bank 128). Naming it costs a `stat` and nothing else: it
does not read the file, and does not even look for an audio device, so it
belongs in init.lua. The first song that needs it reads and parses the whole
file, once, before `play` returns (about 20 ms for 30 MB), and the session
keeps it. A path with no file behind it is refused at once: `false` and a
warning. A file that turns out not to be a SoundFont is found out by that
first song, which warns once and plays on the synth, as every song after it
does; `soundfont()` still answers the path you named. Naming another replaces
it, loaded or not; songs already playing finish with the one they started
with. Without a SoundFont, songs play on the built-in synth: a triangle wave
for every channel, short bursts of noise for the drums, and no instruments.

Keep songs and SoundFonts outside the repository you are working in, for
example:

```lua
local sound = require("lesh.sound")
sound.soundfont(lesh.env.HOME .. "/.config/lesh/sf/piano.sf2")
lesh.keymap.set("emacs", "<M-m>", function()
  sound.play(lesh.env.HOME .. "/.config/lesh/songs/waltz.mid")
end)
```

```sh
sound font ~/.config/lesh/sf/piano.sf2      # in the rc: reads nothing
sound play ~/.config/lesh/songs/reel.abc    # prints its handle
sound stop                                  # or: sound stop HANDLE
```

Do not capture the handle with `$( )`: that runs `sound` in a forked child,
which cannot play (see Forks above), and the song would stop with it.

**The ABC subset.** Enough for single-voice tunes:

- Header fields: `X:` starts a tune, `M:` meter (`4/4`, `C`, `C|`), `L:` the
  unit note length (default 1/8, or 1/16 under a meter below 3/4), `Q:` tempo
  (`1/4=120`, or a bare `120` for quarters; default a quarter at 120), `K:` key
  (`G`, `Dm`, `F#m`, `Bb`, modes such as `Ador` or `Emix`, `none`). `K:` ends
  the header. `M:`, `L:`, `Q:` and `K:` also work later, on their own line or
  inline as `[K:D]`. Every other field (`T:`, `C:`, `w:` ...) is skipped.
- Notes: `C` to `B` is the octave from middle C, `c` to `b` the octave above;
  each `,` lowers an octave and each `'` raises one. `^` sharp, `^^` double
  sharp, `_` flat, `__` double flat, `=` natural. An accidental lasts until the
  bar line; otherwise the key signature applies.
- Lengths multiply `L:`: `C2`, `C3/2`, `C/2`, `C/` (half), `C//` (quarter).
  `C>D` and `C<D` are broken rhythm.
- Rests: `z` and `x` take a length; `Z` and `Z4` rest whole bars.
- Ties: `C2-C2` is one note. Chords: `[CEG]`, with the length after `]` or on
  the first note. Tuplets: `(2`, `(3`, `(4`.
- Bars `|`, `||`, `|]`, `[|`; repeats `|:` ... `:|`, `::`; first and second
  endings `|1` ... `:|2`, or `[1` ... `[2`.
- Skipped: `%` comments, `"Am"` chord symbols and annotations, `!trill!` and
  `+...+` decorations, the one-letter decorations `.~HLMOPSTuv`, `{g}` grace
  notes and slurs.
- Not read: more than one voice (`V:` is ignored, so the voices would play one
  after the other), nested repeats, third and later endings, and any tune
  after the first.

### Keys that play

A key binds to a Lua function, or (`bind -x`) to a shell function that calls
the builtin. There is no widget per note: widgets take no arguments.

A tiny piano: Alt-P turns it on and off, and while it is on `a s d f g h j k`
play C4 to C5 instead of typing.

```lua
local sound = require("lesh.sound")
local piano = false
local keys = { a = "C4", s = "D4", d = "E4", f = "F4", g = "G4", h = "A4", j = "B4", k = "C5" }
lesh.keymap.set("emacs", "<M-p>", function() piano = not piano end)
for key, note in pairs(keys) do
  lesh.keymap.set("emacs", key, function(buf)
    if piano then
      sound.note{ note, dur = 0.4, wave = "triangle" }
    else
      buf:insert(key)
    end
  end)
end
```

The same from the rc, one note per key:

```sh
_note_c4() { sound note C4 0.4 triangle; }
bind -x '<M-a>' _note_c4
```

## `lesh.var` — shell variables

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| read | `lesh.var.NAME -> string` or `nil` | config | raises on a non-string key. An Array (#283) reads as its elements joined by one space; there is no array-typed access yet. | available |
| write | `lesh.var.NAME = string \| number \| false \| nil` | config, one crossing | raises for a bad name, a readonly variable, or another type. The export flag is left alone; `false` or nil unsets. Writing over an Array makes the name a scalar. | available |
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

## `lesh.abbr`: abbreviations

```lua
lesh.abbr{
  gco = "git checkout",
  L = { "% | less", position = "anywhere", cursor = "%" },
  co = { "checkout", command = "git" },
}
```

An abbreviation is replaced by its text in the line while you type, so you see and can
edit the long form before it runs; an alias stays as you typed it and is replaced when
the command runs. The history holds the long form, so `git checkout` is found there and
`gco` is not.

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| read | `lesh.abbr.NAME -> string`, a table, or `nil` | config | raises on a non-string key | available |
| write | `lesh.abbr.NAME = string \| table \| false \| nil` | config | raises for a bad name, field or value. `false` or nil removes every abbreviation of the name | available |
| table form | `lesh.abbr{ NAME = string \| table \| false, ... }` | config | as the write; a mistake anywhere applies nothing | available |

| Field | Meaning |
|---|---|
| `[1]` | the text |
| `position` | `"command"`, which is the default: only as a command's name. `"anywhere"`: as an argument and as the file of a redirection too |
| `command` | a command or a list of them, at least one and none empty: only as an argument of these |
| `cursor` | a marker in the text. It is taken out and the cursor goes there |

**The keys.** Space, `;`, `|`, `&`, `<`, `>`, `)` and Enter expand the word before the
cursor. Enter takes the whole word the cursor touches. Ctrl-Space types a space and
expands nothing, unless you bound that key yourself. Undo takes the text back and leaves
the abbreviation with its space; a second undo takes the typed word too, where fish takes
only the space. Pasted text is not expanded.

**Where a word is no abbreviation.** In quotes, inside backquotes, with a backslash before it, in a
comment or a here-document, in the list of a `for`, and as an argument, unless the abbreviation
is for arguments. `sudo gco` is an argument of `sudo`. After `command`, `builtin`,
`exec`, `noglob` and `nocorrect` a command begins, and it expands there. The text of an
abbreviation is not expanded again.

A name is one word and cannot hold a blank. One name can stand for several texts if their
`command` differs. Where more than one fits, the last one defined is used, and all of them
go before an alias of that name.

**A Space of your own.** If you bind Space or replace the `self-insert` widget, the word is
expanded only when your function asks: `zle expand_abbreviation`, or the action of that
name.

**In a shell file** the builtin `abbr` does the same, with fish's options:

```sh
abbr gco git checkout
abbr --position anywhere --set-cursor L '% | less'
abbr --command git co checkout
```

`abbr` alone prints them so that a file can hold the output. `abbr --list` prints the
names, `abbr --query NAME` says by its status whether one is there, `abbr --erase NAME`
removes the one with the same `--command`s, and `abbr --rename OLD NEW` renames it.
At the prompt an `anywhere` name expands there too, so quote it: `abbr --erase 'L'`.
fish's `--regex` and `--function` are not there yet ([#549]). The builtin is part of the
lesh preset only, and a function named `abbr`, such as zsh-abbr's, goes before it.

**Cost.** A shell without abbreviations has no table, and these keys test one pointer.
With some, the word is compared with the names, and the line is looked at only when one
matches.

[#549]: https://github.com/nanov/lesh/issues/549

## `lesh.plugins`: alias packs

```lua
lesh.plugins{ "git", "docker" }
lesh.plugins{ "docker", git = { except = { "g", "gst" } } }
```

A pack is a set of aliases that lesh ships, with the names oh-my-zsh users know.
The list turns packs on. `git = { except = {...} }` turns `git` on too and leaves
those aliases out. Calling `lesh.plugins` again adds to what is on.

| Pack | Aliases | Example |
|---|---|---|
| [`brew`](#the-brew-pack) | 33 | `bubu` runs `brew update && brew outdated && brew upgrade && brew cleanup` |
| [`docker`](#the-docker-pack) | 37 | `dps` runs `docker ps` |
| [`docker-compose`](#the-docker-compose-pack) | 19 | `dcup` runs `docker compose up` |
| [`git`](#the-git-pack) | 196 | `gst` runs `git status` |
| [`kubectl`](#the-kubectl-pack) | 109 | `kgp` runs `kubectl get pods` |
| [`npm`](#the-npm-pack) | 18 | `npmst` runs `npm start` |

**The names without aliases** (#539). Each is off until it is named, and works as
oh-my-zsh's plugin of that name does:

| Name | What it does |
|---|---|
| `sudo` | Esc Esc puts `sudo` before the line or takes it away ([`toggle_sudo`](#leshkeymap)). A single Esc still acts at once, in vi mode too |
| `copybuffer` | Ctrl-O copies the line being typed, or what is selected, to the clipboard (`copy_to_clipboard`) |
| `dirhistory` | Alt-Left goes back to the directory before, Alt-Right forward again, Alt-Up to the parent, Alt-Down into the first subdirectory. What is typed is dropped, and Ctrl-Y brings it back; with nowhere to go the line stays. The actions are `directory_back`, `directory_forward`, `directory_parent` and `directory_child` |
| `colored-man-pages` | `man`, `dman` and `debman` show bold, underlined and marked text in colours |

The keys are bound in emacs, vi insert and vi command mode. A key you bind or take
away yourself is yours, before `lesh.plugins` or behind it. One exception: a
key that has no binding of lesh's, such as Ctrl-O, is taken away only behind it.

In Terminal.app, iTerm2 and Ghostty, `dirhistory` also reads `ESC b` and `ESC f` as
Alt-Left and Alt-Right, because Option with an arrow can send those there. Alt-b and
Alt-f are the same bytes, so they no longer move by a word in these terminals, unless
you bind them yourself or the terminal reports them by the kitty keyboard protocol.

The colours of `man` are the variables a theme sets:
`lesh.theme.set{ ["man.bold"] = "cyan.bold", ["man.underline"] = "green", ["man.standout"] = "+8" }`.
`LESS_TERMCAP_*` values of your own win over both, and `PAGER` and `MANPAGER` stay as
they are. Only the command `man` itself gets them, not a function or alias of yours.

**Cost.** The packs are read-only data in the binary. `lesh.plugins` marks one as
on and makes no alias, so one pack costs as much as five. A command word is looked
for in the packs only when it is no alias of yours, and most words end at a test of
their first letter.

**Whose name wins.** Your own alias, function, `lesh.builtin` or `lesh.lazy` command
of a name wins over a pack's, whichever comes first in the file. So does
`unalias gst` in init.lua or in the rc file, and `lesh.alias.gst = false`. A pack's
alias hides a program of its name, as every alias does: with `git` on, `gcp` is
`git cherry-pick`, also where GNU `cp` is installed as `gcp`.

Unlike an alias you set, a pack's does not stop you from writing a function of its
name. `gst() { ... }` defines `gst`, and `unset -f gst` gives you the pack's back.

**Everything else sees an alias.** `alias`, `unalias`, `which`, `type`, `whence`,
`command -v`, `$aliases`, completion and the highlighter treat a pack's alias as one
you set. `unalias -a` turns every pack off.

**Reload.** `leshper lua reload` turns on the packs the new init.lua names. One you
took out of the file is gone. What you took away at the prompt with `unalias` is
back, and what the rc file took away stays away.

**Scripts** do not read init.lua, so a script or `lesh -c` has no pack, as it has no
`lesh.alias`.

`leshper plugins` lists the packs with a `*` in front of those that are on.
`leshper plugins git` lists what one holds, and marks what you left out and what an
alias or function of yours hides.

**Functions of the git pack.** Some of its aliases ask for a branch. These three
functions are there while the pack is on, and are made at their first call:

| Function | Prints |
|---|---|
| `git_current_branch` | the branch you are on, or the short commit when you are on none |
| `git_main_branch` | the first of `main`, `trunk`, `mainline`, `default`, `stable` and `master` that exists here, at `origin` or at `upstream`; `master` and status 1 when none does |
| `git_develop_branch` | the first of `dev`, `devel`, `develop` and `development` that exists here; `develop` and status 1 when none does |

A function of yours with one of these names is used instead, by the aliases too.

### `lesh.plugins`: your own

```lua
lesh.plugins{
  "git",
  mything = { keys = { "ctrl+t", { "vi_command", "g t" } }, opts = { width = 40 } },
  jump    = { commands = { { "j", desc = "go to a folder", args = "dirs" } } },
  tidy    = { events = { "chpwd" } },
  clock   = { start = true },
}
```

`mything` is the file `lua/plugins/mything.lua` beside your init.lua, or
`lua/plugins/mything/init.lua`. `require("plugins.mything")` finds the same one. A name
has up to 32 letters, digits, `_` and `-`.

| Field | What it says |
|---|---|
| `keys` | load at the first press of one of these. A key alone is one in `emacs`; `{ keymap, key }` names the keymap |
| `commands` | load at the first use of one of these. A command can carry its spec, as on a [`lesh.lazy` line](#leshbuiltin) |
| `events` | load at the first of these `lesh.on` events |
| `start` | `true` loads it where `lesh.plugins` stands, several in the order of their names |
| `opts` | the table that the file's `setup` gets |

Each needs a key, a command, an event or `start = true`, and `start` goes with none of the
others. From there on a plugin is a [`lesh.lazy`](#lesh-root) module: the first use loads
it and then runs, `setup` is called the same way, and a file that raises leaves nothing
behind. An error names the plugin and its line in init.lua:

```
lesh: plugin 'mything' (init.lua:3): lua/plugins/mything.lua:7: attempt to index a nil value
```

**Wrong entries** raise, with the line, before anything of the call applies: no trigger, an
unknown field or event, a command that is a shell builtin, one key or command for two
plugins (a Lua table has no order that would say which is later). Two plugins may wait
for one event.

**Names.** A bare string is always one of lesh's. Under the name of one of lesh's, only
`except` is allowed. An entry such as `git = { keys = ... }` is reported, and neither lesh's
`git` nor yours is turned on by it; the rest of init.lua runs. It does not raise because a
new version of lesh may bring a pack whose name your file already has.

**Reload.** A plugin starts afresh, with the new `opts`. The hooks, timers, builtins,
reactors, completions and actions that came from its file go, and so do the keys it bound
while it loaded, unless you bound them again since. Then it waits as the new init.lua says,
and its file is read again, together with modules below `plugins.mything`. A plugin that
init.lua no longer names is gone. Its aliases, options and variables stay, as init.lua's
own do. A reload that fails changes nothing.

**`leshper plugins`** lists your own below lesh's, with `waits`, `loaded` or `failed` and
what each waits for. `leshper plugins mything` adds the line that named it and its file,
and says whether that is there. `leshper lua check` loads every one, so a missing file and
an error show, and it warns when a plugin did not set up a key or a command that it waits
for.

**Cost.** A plugin that you do not use costs its placeholders. lesh does not look for its
file.

### The brew pack

| Alias | Runs |
|---|---|
| `ba` | `brew autoremove` |
| `bci` | `brew info --cask` |
| `bcin` | `brew install --cask` |
| `bcl` | `brew list --cask` |
| `bcn` | `brew cleanup` |
| `bco` | `brew outdated --cask` |
| `bcrin` | `brew reinstall --cask` |
| `bcubc` | `brew upgrade --cask && brew cleanup` |
| `bcubo` | `brew update && brew outdated --cask` |
| `bcup` | `brew upgrade --cask` |
| `bdr` | `brew doctor` |
| `bfu` | `brew upgrade --formula` |
| `bi` | `brew install` |
| `bl` | `brew list` |
| `bo` | `brew outdated` |
| `brewp` | `brew pin` |
| `brews` | `brew list -1` |
| `brewsp` | `brew list --pinned` |
| `bs` | `brew search` |
| `bsl` | `brew services list` |
| `bsoff` | `brew services stop` |
| `bsoffa` | `brew services stop --all` |
| `bson` | `brew services start` |
| `bsona` | `brew services start --all` |
| `bsr` | `brew services run` |
| `bsra` | `brew services run --all` |
| `bu` | `brew update` |
| `bubo` | `brew update && brew outdated` |
| `bubu` | `brew update && brew outdated && brew upgrade && brew cleanup` |
| `bubug` | `brew update && brew outdated && brew upgrade --greedy && brew cleanup` |
| `bugbc` | `brew upgrade --greedy && brew cleanup` |
| `bup` | `brew upgrade` |
| `buz` | `brew uninstall --zap` |

### The docker pack

| Alias | Runs |
|---|---|
| `dbl` | `docker build` |
| `dcin` | `docker container inspect` |
| `dcls` | `docker container ls` |
| `dclsa` | `docker container ls --all` |
| `dib` | `docker image build` |
| `dii` | `docker image inspect` |
| `dils` | `docker image ls` |
| `dipru` | `docker image prune --all` |
| `dipu` | `docker image push` |
| `dirm` | `docker image rm` |
| `dit` | `docker image tag` |
| `dlo` | `docker container logs` |
| `dnc` | `docker network create` |
| `dncn` | `docker network connect` |
| `dndcn` | `docker network disconnect` |
| `dni` | `docker network inspect` |
| `dnls` | `docker network ls` |
| `dnrm` | `docker network rm` |
| `dpo` | `docker container port` |
| `dps` | `docker ps` |
| `dpsa` | `docker ps --all` |
| `dpu` | `docker pull` |
| `dr` | `docker container run` |
| `drit` | `docker container run --interactive --tty` |
| `drm` | `docker container rm` |
| `drm!` | `docker container rm --force` |
| `drs` | `docker container restart` |
| `dst` | `docker container start` |
| `dsta` | `docker stop $(docker ps --quiet)` |
| `dstp` | `docker container stop` |
| `dsts` | `docker stats` |
| `dtop` | `docker top` |
| `dvi` | `docker volume inspect` |
| `dvls` | `docker volume ls` |
| `dvprune` | `docker volume prune` |
| `dxc` | `docker container exec` |
| `dxcit` | `docker container exec --interactive --tty` |

### The docker-compose pack

| Alias | Runs |
|---|---|
| `dcb` | `docker compose build` |
| `dcdn` | `docker compose down` |
| `dce` | `docker compose exec` |
| `dck` | `docker compose kill` |
| `dcl` | `docker compose logs` |
| `dclF` | `docker compose logs --follow --tail 0` |
| `dclf` | `docker compose logs --follow` |
| `dco` | `docker compose` |
| `dcps` | `docker compose ps` |
| `dcpull` | `docker compose pull` |
| `dcr` | `docker compose run` |
| `dcrestart` | `docker compose restart` |
| `dcrm` | `docker compose rm` |
| `dcstart` | `docker compose start` |
| `dcstop` | `docker compose stop` |
| `dcup` | `docker compose up` |
| `dcupb` | `docker compose up --build` |
| `dcupd` | `docker compose up --detach` |
| `dcupdb` | `docker compose up --detach --build` |

### The git pack

| Alias | Runs |
|---|---|
| `g` | `git` |
| `ga` | `git add` |
| `gaa` | `git add --all` |
| `gam` | `git am` |
| `gama` | `git am --abort` |
| `gamc` | `git am --continue` |
| `gams` | `git am --skip` |
| `gamscp` | `git am --show-current-patch` |
| `gap` | `git apply` |
| `gapa` | `git add --patch` |
| `gapt` | `git apply --3way` |
| `gau` | `git add --update` |
| `gav` | `git add --verbose` |
| `gb` | `git branch` |
| `gbD` | `git branch --delete --force` |
| `gba` | `git branch --all` |
| `gbd` | `git branch --delete` |
| `gbg` | `LC_ALL=C git branch -vv \| grep ": gone\]"` |
| `gbgD` | `git for-each-ref --format="%(if:equals=[gone])%(upstream:track)%(then)%(refname:short)%(end)" refs/heads \| grep . \| xargs git branch --delete --force` |
| `gbgd` | `git for-each-ref --format="%(if:equals=[gone])%(upstream:track)%(then)%(refname:short)%(end)" refs/heads \| grep . \| xargs git branch --delete` |
| `gbl` | `git blame -w` |
| `gbm` | `git branch --move` |
| `gbnm` | `git branch --no-merged` |
| `gbr` | `git branch --remotes` |
| `gbs` | `git bisect` |
| `gbsb` | `git bisect bad` |
| `gbsg` | `git bisect good` |
| `gbsn` | `git bisect new` |
| `gbso` | `git bisect old` |
| `gbsr` | `git bisect reset` |
| `gbss` | `git bisect start` |
| `gc` | `git commit --verbose` |
| `gc!` | `git commit --verbose --amend` |
| `gcB` | `git checkout -B` |
| `gca` | `git commit --verbose --all` |
| `gca!` | `git commit --verbose --all --amend` |
| `gcam` | `git commit --all --message` |
| `gcan!` | `git commit --verbose --all --no-edit --amend` |
| `gcann!` | `git commit --verbose --all --date=now --no-edit --amend` |
| `gcans!` | `git commit --verbose --all --signoff --no-edit --amend` |
| `gcas` | `git commit --all --signoff` |
| `gcasm` | `git commit --all --signoff --message` |
| `gcb` | `git checkout -b` |
| `gcd` | `git checkout "$(git_develop_branch)"` |
| `gcf` | `git config --list` |
| `gcfu` | `git commit --fixup` |
| `gcl` | `git clone --recurse-submodules` |
| `gclean` | `git clean --interactive -d` |
| `gclf` | `git clone --recurse-submodules --shallow-submodules --filter=blob:none --also-filter-submodules` |
| `gcm` | `git checkout "$(git_main_branch)"` |
| `gcmsg` | `git commit --message` |
| `gcn` | `git commit --verbose --no-edit` |
| `gcn!` | `git commit --verbose --no-edit --amend` |
| `gco` | `git checkout` |
| `gcor` | `git checkout --recurse-submodules` |
| `gcount` | `git shortlog --summary --numbered` |
| `gcp` | `git cherry-pick` |
| `gcpa` | `git cherry-pick --abort` |
| `gcpc` | `git cherry-pick --continue` |
| `gcs` | `git commit --gpg-sign` |
| `gcsm` | `git commit --signoff --message` |
| `gcss` | `git commit --gpg-sign --signoff` |
| `gcssm` | `git commit --gpg-sign --signoff --message` |
| `gd` | `git diff` |
| `gdca` | `git diff --cached` |
| `gdct` | `git describe --tags "$(git rev-list --tags --max-count=1)"` |
| `gdcw` | `git diff --cached --word-diff` |
| `gds` | `git diff --staged` |
| `gdt` | `git diff-tree --no-commit-id --name-only -r` |
| `gdup` | `git diff @{upstream}` |
| `gdw` | `git diff --word-diff` |
| `gf` | `git fetch` |
| `gfa` | `git fetch --all --tags --prune` |
| `gfg` | `git ls-files \| grep` |
| `gfo` | `git fetch origin` |
| `gg` | `git gui citool` |
| `gga` | `git gui citool --amend` |
| `ggpull` | `git pull origin "$(git_current_branch)"` |
| `ggpush` | `git push origin "$(git_current_branch)"` |
| `ggsup` | `git branch --set-upstream-to="origin/$(git_current_branch)"` |
| `ghh` | `git help` |
| `gignore` | `git update-index --assume-unchanged` |
| `gignored` | `git ls-files -v \| grep "^[[:lower:]]"` |
| `gk` | `gitk --all --branches &!` |
| `gl` | `git pull` |
| `glg` | `git log --stat` |
| `glgg` | `git log --graph` |
| `glgga` | `git log --graph --decorate --all` |
| `glgm` | `git log --graph --max-count=10` |
| `glgp` | `git log --stat --patch` |
| `glo` | `git log --oneline --decorate` |
| `glod` | `git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ad) %C(blue)<%an>%C(reset)"` |
| `glods` | `git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ad) %C(blue)<%an>%C(reset)" --date=short` |
| `glog` | `git log --oneline --decorate --graph` |
| `gloga` | `git log --oneline --decorate --graph --all` |
| `glol` | `git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ar) %C(blue)<%an>%C(reset)"` |
| `glola` | `git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ar) %C(blue)<%an>%C(reset)" --all` |
| `glols` | `git log --graph --pretty="%C(yellow)%h%C(auto)%d %s %C(green)(%ar) %C(blue)<%an>%C(reset)" --stat` |
| `gluc` | `git pull upstream "$(git_current_branch)"` |
| `glum` | `git pull upstream "$(git_main_branch)"` |
| `gm` | `git merge` |
| `gma` | `git merge --abort` |
| `gmc` | `git merge --continue` |
| `gmff` | `git merge --ff-only` |
| `gmom` | `git merge "origin/$(git_main_branch)"` |
| `gms` | `git merge --squash` |
| `gmtl` | `git mergetool --no-prompt` |
| `gmtlvim` | `git mergetool --no-prompt --tool=vimdiff` |
| `gmum` | `git merge "upstream/$(git_main_branch)"` |
| `gp` | `git push` |
| `gpd` | `git push --dry-run` |
| `gpf` | `git push --force-with-lease --force-if-includes` |
| `gpf!` | `git push --force` |
| `gpoat` | `git push origin --all && git push origin --tags` |
| `gpod` | `git push origin --delete` |
| `gpr` | `git pull --rebase` |
| `gpra` | `git pull --rebase --autostash` |
| `gprav` | `git pull --rebase --autostash --verbose` |
| `gpristine` | `git reset --hard && git clean --force -dfx` |
| `gprom` | `git pull --rebase origin "$(git_main_branch)"` |
| `gpromi` | `git pull --rebase=interactive origin "$(git_main_branch)"` |
| `gprum` | `git pull --rebase upstream "$(git_main_branch)"` |
| `gprumi` | `git pull --rebase=interactive upstream "$(git_main_branch)"` |
| `gprv` | `git pull --rebase --verbose` |
| `gpsup` | `git push --set-upstream origin "$(git_current_branch)"` |
| `gpsupf` | `git push --set-upstream origin "$(git_current_branch)" --force-with-lease --force-if-includes` |
| `gpu` | `git push upstream` |
| `gpv` | `git push --verbose` |
| `gr` | `git remote` |
| `gra` | `git remote add` |
| `grb` | `git rebase` |
| `grba` | `git rebase --abort` |
| `grbc` | `git rebase --continue` |
| `grbd` | `git rebase "$(git_develop_branch)"` |
| `grbi` | `git rebase --interactive` |
| `grbm` | `git rebase "$(git_main_branch)"` |
| `grbo` | `git rebase --onto` |
| `grbom` | `git rebase "origin/$(git_main_branch)"` |
| `grbs` | `git rebase --skip` |
| `grbum` | `git rebase "upstream/$(git_main_branch)"` |
| `grev` | `git revert` |
| `greva` | `git revert --abort` |
| `grevc` | `git revert --continue` |
| `grf` | `git reflog` |
| `grh` | `git reset` |
| `grhh` | `git reset --hard` |
| `grhk` | `git reset --keep` |
| `grhs` | `git reset --soft` |
| `grm` | `git rm` |
| `grmc` | `git rm --cached` |
| `grmv` | `git remote rename` |
| `groh` | `git reset "origin/$(git_current_branch)" --hard` |
| `grrm` | `git remote remove` |
| `grs` | `git restore` |
| `grset` | `git remote set-url` |
| `grss` | `git restore --source` |
| `grst` | `git restore --staged` |
| `grt` | `cd "$(git rev-parse --show-toplevel \|\| echo .)"` |
| `gru` | `git reset --` |
| `grup` | `git remote update` |
| `grv` | `git remote --verbose` |
| `gsb` | `git status --short --branch` |
| `gsd` | `git svn dcommit` |
| `gsh` | `git show` |
| `gsi` | `git submodule init` |
| `gsps` | `git show --pretty=short --show-signature` |
| `gsr` | `git svn rebase` |
| `gss` | `git status --short` |
| `gst` | `git status` |
| `gsta` | `git stash push` |
| `gstaa` | `git stash apply` |
| `gstall` | `git stash push --all` |
| `gstc` | `git stash clear` |
| `gstd` | `git stash drop` |
| `gstl` | `git stash list` |
| `gstp` | `git stash pop` |
| `gsts` | `git stash show --patch` |
| `gstu` | `git stash push --include-untracked` |
| `gsu` | `git submodule update` |
| `gsw` | `git switch` |
| `gswc` | `git switch --create` |
| `gswd` | `git switch "$(git_develop_branch)"` |
| `gswm` | `git switch "$(git_main_branch)"` |
| `gta` | `git tag --annotate` |
| `gts` | `git tag --sign` |
| `gtv` | `git tag --sort=version:refname` |
| `gunignore` | `git update-index --no-assume-unchanged` |
| `gunwip` | `git log --max-count=1 --format=%s \| grep -q -e --wip-- && git reset HEAD~1` |
| `gwch` | `git log --patch --abbrev-commit --pretty=medium --raw` |
| `gwip` | `git add --all && git commit --no-verify --no-gpg-sign --message "--wip-- [skip ci]"` |
| `gwipe` | `git reset --hard && git clean --force -df` |
| `gwt` | `git worktree` |
| `gwta` | `git worktree add` |
| `gwtls` | `git worktree list` |
| `gwtmv` | `git worktree move` |
| `gwtrm` | `git worktree remove` |

### The kubectl pack

| Alias | Runs |
|---|---|
| `k` | `kubectl` |
| `kaf` | `kubectl apply -f` |
| `kccc` | `kubectl config current-context` |
| `kcdc` | `kubectl config delete-context` |
| `kcgc` | `kubectl config get-contexts` |
| `kcn` | `kubectl config set-context --current --namespace` |
| `kcp` | `kubectl cp` |
| `kcsc` | `kubectl config set-context` |
| `kcuc` | `kubectl config use-context` |
| `kdcj` | `kubectl describe cronjob` |
| `kdcm` | `kubectl describe configmap` |
| `kdd` | `kubectl describe deployment` |
| `kdds` | `kubectl describe daemonset` |
| `kdel` | `kubectl delete` |
| `kdelcj` | `kubectl delete cronjob` |
| `kdelcm` | `kubectl delete configmap` |
| `kdeld` | `kubectl delete deployment` |
| `kdelds` | `kubectl delete daemonset` |
| `kdelf` | `kubectl delete -f` |
| `kdeli` | `kubectl delete ingress` |
| `kdelj` | `kubectl delete job` |
| `kdelno` | `kubectl delete node` |
| `kdelns` | `kubectl delete namespace` |
| `kdelp` | `kubectl delete pods` |
| `kdelpvc` | `kubectl delete pvc` |
| `kdels` | `kubectl delete svc` |
| `kdelsa` | `kubectl delete sa` |
| `kdelsec` | `kubectl delete secret` |
| `kdelss` | `kubectl delete statefulset` |
| `kdi` | `kubectl describe ingress` |
| `kdj` | `kubectl describe job` |
| `kdno` | `kubectl describe node` |
| `kdns` | `kubectl describe namespace` |
| `kdp` | `kubectl describe pods` |
| `kdpvc` | `kubectl describe pvc` |
| `kdrs` | `kubectl describe replicaset` |
| `kds` | `kubectl describe svc` |
| `kdsa` | `kubectl describe sa` |
| `kdsec` | `kubectl describe secret` |
| `kdss` | `kubectl describe statefulset` |
| `kecj` | `kubectl edit cronjob` |
| `kecm` | `kubectl edit configmap` |
| `ked` | `kubectl edit deployment` |
| `keds` | `kubectl edit daemonset` |
| `kei` | `kubectl edit ingress` |
| `kej` | `kubectl edit job` |
| `keno` | `kubectl edit node` |
| `kens` | `kubectl edit namespace` |
| `kep` | `kubectl edit pods` |
| `kepvc` | `kubectl edit pvc` |
| `kers` | `kubectl edit replicaset` |
| `kes` | `kubectl edit svc` |
| `kess` | `kubectl edit statefulset` |
| `keti` | `kubectl exec -t -i` |
| `kga` | `kubectl get all` |
| `kgaa` | `kubectl get all --all-namespaces` |
| `kgcj` | `kubectl get cronjob` |
| `kgcm` | `kubectl get configmaps` |
| `kgcma` | `kubectl get configmaps --all-namespaces` |
| `kgd` | `kubectl get deployment` |
| `kgda` | `kubectl get deployment --all-namespaces` |
| `kgds` | `kubectl get daemonset` |
| `kgdsa` | `kubectl get daemonset --all-namespaces` |
| `kgdsw` | `kubectl get daemonset --watch` |
| `kgdw` | `kubectl get deployment --watch` |
| `kgdwide` | `kubectl get deployment -o wide` |
| `kge` | `kubectl get events --sort-by=.lastTimestamp` |
| `kgew` | `kubectl get events --sort-by=.lastTimestamp --watch` |
| `kgi` | `kubectl get ingress` |
| `kgia` | `kubectl get ingress --all-namespaces` |
| `kgj` | `kubectl get job` |
| `kgno` | `kubectl get nodes` |
| `kgnosl` | `kubectl get nodes --show-labels` |
| `kgns` | `kubectl get namespaces` |
| `kgp` | `kubectl get pods` |
| `kgpall` | `kubectl get pods --all-namespaces -o wide` |
| `kgpl` | `kubectl get pods -l` |
| `kgpn` | `kubectl get pods -n` |
| `kgpvc` | `kubectl get pvc` |
| `kgpvca` | `kubectl get pvc --all-namespaces` |
| `kgpvcw` | `kubectl get pvc --watch` |
| `kgpw` | `kubectl get pods --watch` |
| `kgpwide` | `kubectl get pods -o wide` |
| `kgrs` | `kubectl get replicaset` |
| `kgs` | `kubectl get svc` |
| `kgsa` | `kubectl get svc --all-namespaces` |
| `kgsec` | `kubectl get secret` |
| `kgseca` | `kubectl get secret --all-namespaces` |
| `kgss` | `kubectl get statefulset` |
| `kgssa` | `kubectl get statefulset --all-namespaces` |
| `kgssw` | `kubectl get statefulset --watch` |
| `kgsswide` | `kubectl get statefulset -o wide` |
| `kgsw` | `kubectl get svc --watch` |
| `kgswide` | `kubectl get svc -o wide` |
| `kl` | `kubectl logs` |
| `kl1h` | `kubectl logs --since 1h` |
| `kl1m` | `kubectl logs --since 1m` |
| `kl1s` | `kubectl logs --since 1s` |
| `klf` | `kubectl logs -f` |
| `klf1h` | `kubectl logs --since 1h -f` |
| `klf1m` | `kubectl logs --since 1m -f` |
| `klf1s` | `kubectl logs --since 1s -f` |
| `kpf` | `kubectl port-forward` |
| `krh` | `kubectl rollout history` |
| `krsd` | `kubectl rollout status deployment` |
| `krsss` | `kubectl rollout status statefulset` |
| `kru` | `kubectl rollout undo` |
| `ksd` | `kubectl scale deployment` |
| `ksss` | `kubectl scale statefulset` |

### The npm pack

| Alias | Runs |
|---|---|
| `npmD` | `npm install --save-dev` |
| `npmF` | `npm install --force` |
| `npmI` | `npm init` |
| `npmL` | `npm list` |
| `npmL0` | `npm list --depth=0` |
| `npmO` | `npm outdated` |
| `npmP` | `npm publish` |
| `npmR` | `npm run` |
| `npmS` | `npm install --save` |
| `npmSe` | `npm search` |
| `npmU` | `npm update` |
| `npmV` | `npm --version` |
| `npmg` | `npm install --global` |
| `npmi` | `npm info` |
| `npmrb` | `npm run build` |
| `npmrd` | `npm run dev` |
| `npmst` | `npm start` |
| `npmt` | `npm test` |

## The history's settings

The history is configured by shell variables, so `lesh.var` (or `lesh.env`) is
its Lua door. They are not options because they hold values, not on/off. lesh
presets none of them; unset means lesh's own defaults.

| Variable | Meaning | Errors | Status |
|---|---|---|---|
| `LESH_HISTDIR` | The directory that holds the history (`history.data`, `history.new.log`) and the visited directories (`directories.log`). Unset, empty or relative: `$XDG_DATA_HOME/lesh`, or `~/.local/share/lesh`. | A directory that cannot be made prints one line and the session keeps its history in memory. | available |
| `SAVEHIST` | Records the history keeps on disk: the cap a rewrite of `history.data` evicts down to. `0` keeps every later command off the disk entirely, the log included; the session still remembers them. Unset: 262,144. | Not a count raises (`lesh.var`) or is refused (`SAVEHIST=abc`). | available |
| `HISTSIZE` | Accepted and ignored. lesh has no in-memory list for it to size: Up, Ctrl-R and the autosuggestion read the files and this session's commands directly. | As `SAVEHIST`. | available |
| `HISTFILE` | Never read. | none | available |

**When they are read.** The history opens after init.lua and the rc have run,
as zsh reads its history after its startup files, so either can set these.
History is therefore empty while the startup files run: `fc -l` in an rc lists
nothing, as in zsh. A later change applies at the end of the command that made
it. A new `LESH_HISTDIR` retargets the session from then on: what it already
wrote stays where it went, and the next command goes to the new directory, as
zsh does with a changed `HISTFILE`.

**Counts are checked.** `SAVEHIST` and `HISTSIZE` take decimal digits only.
`SAVEHIST=abc`, `SAVEHIST=-3` and `SAVEHIST=` are refused like a write to a
readonly variable: status 2 and the message
`SAVEHIST: 'abc' is not a non-negative integer`, and the old value stays. From
Lua, `lesh.var.SAVEHIST = 'abc'` raises with the same words before anything
applies. zsh coerces such a value silently (`abc` reads back as 0, which saves
nothing); lesh refuses because a cap that quietly became 0 would delete history.
`tests/spec_zsh/history_variables.spec` records the divergence.

**Departures from zsh.** zsh presets `HISTSIZE=30` and `SAVEHIST=0`, and an
unset `SAVEHIST` saves nothing; lesh presets neither, and unset means its
defaults. `HISTFILE` names one file in zsh's format, and lesh keeps a directory
of files in its own format. A `HISTFILE` copied from a zshrc must not point lesh
at a zsh history, so lesh ignores it and reads `LESH_HISTDIR`.

```lua
lesh.var{ LESH_HISTDIR = lesh.env.HOME .. "/.lesh/history", SAVEHIST = 50000 }
```

## `lesh.keys` and `lesh.actions` — key codes and action ids

A key is **one integer**: the codepoint or named-key id in the low bits and the
modifier flags above it. `lesh.keys` holds only the base keys (letters, digits,
punctuation, `enter`, `tab`, `escape`, `backspace`, `space`, `delete`,
`insert`, arrows, `home`, `end`, `pageup`, `pagedown`, `f1`..`f12`) and four
modifiers (`ctrl`, `alt`, `shift`, `super`). It stores no combinations: they are
computed. The decoder delivers no `super` and no `f13` and up, so a key with
`super` does not bind.

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| compose | `K(m1, ..., key) -> integer` (`lesh.keys` is callable) | config, no allocation | raises if an argument is not a number | available |
| base keys | `K.g`, `K.enter`, `K.f5`, ... `-> integer` | config, no allocation | an unknown name warns with did-you-mean and returns nil | available |
| capitals | `K.G == K(K.shift, K.g)` | config, no allocation | as above | available |
| key classes | `K.any_digit`, `K.any_letter`, composable: `K(K.alt, K.any_digit)`; the last key of a sequence only | config | as above | available |
| action ids | `lesh.actions.kill_line -> integer` | config, no allocation | an unknown name warns with did-you-mean and returns nil | available |
| keymap ids | `lesh.keymaps.emacs -> integer` | config, no allocation | as above | available |

```lua
local K, A = lesh.keys, lesh.actions
lesh.keymap.set("emacs", K(K.ctrl, K.g), A.kill_line)
lesh.keymap.set("emacs", A.edit_command_line, K(K.ctrl, K.x), K(K.ctrl, K.e))
```

- `K(...)` ORs its arguments, so modifier order does not matter and repeating a
  modifier is harmless. `K.ctrl + K.g` also works, since keys are numbers; each
  modifier carries a guard bit, so adding the same modifier twice is caught at
  bind time instead of silently becoming another modifier.
- An uppercase letter is shift plus the letter; input is normalised the same
  way, so there is one code per key.
- Strings (`"ctrl+g"`, `"ctrl+x ctrl+e"` for a sequence) are accepted as sugar
  and parsed once, at config time, into the same integers.
- A class matches only after an exact binding for the key missed, so
  `ctrl+x 5` bound exactly wins over `ctrl+x any_digit`. The binding learns the
  key pressed from `inv.key`.
- **Ctrl+Shift+letter** is distinguishable only when the terminal reports full
  key events (the kitty keyboard protocol, #278); in the legacy encoding Ctrl+g
  and Ctrl+Shift+g are the same byte. Binding one on a terminal that did not
  report support warns at bind time.

## `lesh.keymap`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `set` | `lesh.keymap.set(keymap, key, action)` | config; zero on lesh's side per keypress | raises for a bad argument type or a modifier given twice; an unknown keymap, key or action name warns with did-you-mean and skips the binding | available |
| `set`, sequence | `lesh.keymap.set(keymap, action, k1, k2, ...)` (varargs, no table) | config | as above | available |
| table form | `lesh.keymap{ [lesh.keymaps.emacs] = { [key] = action, [key2] = false, ... } }` | config, one crossing for every map and entry | type errors raise before anything applies; bad keys or actions warn per entry and the rest bind | available |
| `del` | `lesh.keymap.set(keymap, key, false)` | config | as `set` | available |
| `new` | `lesh.keymap.new(name, copy_of) -> id` | config | raises for a bad name or an unknown `copy_of` | available |
| `list` | `lesh.keymap.list(keymap) -> { { key, action, file, line }, ... }` | config | raises for an unknown keymap | available |

`list` gives every binding in the map, `key` in `bind`'s notation (`<C-g>`).
`file` and `line` are where `lesh.keymap` bound it; a shipped binding or one
`bind` made has neither. Rebinding a key from shell code keeps the origin it had.

Keys that carry over from oh-my-zsh (#418), in emacs mode; the first three rows
are in vi insert mode too:

| Key | Action |
|---|---|
| Ctrl-Right, Ctrl-Left, Ctrl-Delete | `accept_suggestion_or_forward_word`, `backward_word`, `kill_word` |
| PageUp, PageDown | `up_line_or_history`, `down_line_or_history` |
| Shift-Tab | `reverse_menu_complete` |
| Alt-Left | `backward_word` |
| Alt-. and Alt-_ | `insert_last_word`: the last word of the command before; again, and it is the one of the command before that. A count takes another word: Alt-2 Alt-. the second from the end, Alt-0 Alt-. the first |
| Alt-m | `copy_previous_shell_word`: the word before the cursor once more, `"a b"` being one word |

`bindkey` knows the last two as `insert-last-word` and `copy-prev-shell-word`,
and `bind` in bash mode the first of them as `yank-last-arg`.

`toggle_sudo` puts `sudo` before the line, or takes it away. On an empty line it
takes the command before. With `$SUDO_EDITOR`, `$VISUAL` or `$EDITOR` set,
`vim file` becomes `sudo -e file` and back. It has no key until
`lesh.plugins{ "sudo" }` or a binding of yours gives it one.

```lua
lesh.keymap.set("emacs", "escape escape", "toggle_sudo")
```

`bindkey '\e\e' sudo-command-line` does the same, and oh-my-zsh's plugin of that
name is used instead when it is loaded.

`expand_abbreviation` replaces the word at the cursor if it is an abbreviation, and
`insert_space` types a space that expands nothing ([`lesh.abbr`](#leshabbr-abbreviations)).

`action` is an action id (`lesh.actions.x`), an action name, or a Lua function.
A keymap is an id or a name. What crosses into the editor is integers only: key
codes, keymap ids and action ids. The row it writes is the one `bind` writes, so
a key bound to a named action runs no Lua and allocates nothing, and `bind -l`
shows Lua's keys too. A function is registered once as an action; only its key
enters Lua, with a borrowed buffer view.

A Lua-bound key runs as a coroutine. Its edits before a `lesh.run` are
committed as one undo step when it suspends, and its edits after are another.
An error in it is reported once per action.

**The duration warning.** Every run of a Lua-bound key is timed. One that holds
the line longer than `LESH_KEY_BLOCK_WARN_MS` milliseconds (default 100, `0`
turns it off) prints one line, once per action per session:

```
lesh: lua_key_1 (init.lua:12) blocked the line for 212 ms; use lesh.run (it doesn't block)
```

The time a binding spends suspended in `lesh.run` does not count.

## `lesh.action`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| register | `lesh.action{ name = string, desc = string, run = function(buf, inv) } -> id` | config to register; `run` is key | raises for a bad name (not snake_case, or dot-prefixed), a missing `run` or a non-string `desc` | available |
| `list` | `lesh.action.list() -> { { name, desc, file, line }, ... }` | config | none | available |

Built-in and Lua actions share one namespace. Registering a name that exists
replaces it; the first definition stays reachable as `.name`, so a wrapper can
call what it replaced. `list` leaves out the `.name` originals and lesh's own
plumbing (`lua_resume`, the timers' and lazy keys' actions); `desc`, `file` and
`line` are set for a Lua action and absent for a built-in one. `run` returns nothing; its edits are staged and committed
when it returns, as one undo step. `inv` is `{ key, count }`: the last key
pressed as a key code (nil when no key ran it) and the numeric argument (nil
when none was given).

## The buffer view (`buf`)

What `run` and Lua-bound keys receive. Valid only until the callback returns or
suspends; using it later raises.

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `len` | `buf:len() -> integer` | key, no allocation | raises after expiry | available |
| `cursor` | `buf:cursor() -> integer` (1-based) | key, no allocation | as above | available |
| `byte` | `buf:byte(i) -> integer` or `nil` | key, no allocation | as above | available |
| `has_prefix` | `buf:has_prefix(s) -> boolean` | key, no allocation | as above | available |
| `text` | `buf:text() -> string` | key, **copies the whole buffer** into a Lua string | as above | available |
| `sub` | `buf:sub(i[, j]) -> string` | key, **copies bytes `i..j`**, to the end without `j` | as above | available |
| `insert` | `buf:insert(s)` at the cursor | key, staged | raises for a non-string | available |
| `replace` | `buf:replace(i, j, s)` | key, staged | as above | available |
| `set` | `buf:set(s)` | key, staged | as above | available |
| `set_cursor` | `buf:set_cursor(i)` | key, staged | raises for a non-integer | available |
| `changed` | `buf:changed() -> boolean` | key, no allocation | raises after expiry | available |

`buf:changed()` is true when the binding resumed after a `lesh.run` and the line
was edited while it waited; it is false before any suspension.

Positions clamp into range and snap to grapheme cluster boundaries, so a write
cannot split a character.

## `lesh.theme`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `set` | `lesh.theme.set(slot, style)` | config | raises for a style the grammar rejects (it accepts `"cyan.bold"`, `"#89dceb"`, `"#fff+#333"`, derived colours such as `"+darken(bg,6%)"`, and spec tables; see [UI styling](#ui-styling)), a role that derives from itself, or a number that is not a `lesh.styles` value | available; style values since #260, derived colours and tables since #381 |
| table form | `lesh.theme.set{ [slot] = style, ... }` | config, one crossing | raises before anything applies | available |
| `kinds` | `lesh.theme.kinds(preset)`, `lesh.theme.kinds{ preset = ..., [kind] = glyph, ... }` | config, one crossing | raises for an unknown kind, a preset other than `letters` or `nerd`, or a glyph over 16 bytes or with a control character; nothing applies unless every entry checks | available |
| `kinds`, read | `lesh.theme.kinds() -> { preset = ..., [kind] = glyph }` | config | none | available |

Slots are the theme's names: `command.unknown`, `keyword`, `string.double`,
`suggestion`, and any name a plugin interns. A slot's style is the variable
`LESH_COLOR_<SLOT>` (`command.unknown` is `LESH_COLOR_COMMAND_UNKNOWN`), which
`lesh.theme.set` writes, so `lesh.var.LESH_COLOR_COMMAND_UNKNOWN = "red.bold"`
does the same without the style check.

**The kind glyphs** (#381). One table for every row that shows what it is: the
completion popup now, and the menu below the line, the history and directory
panels, `ls` and the prompt as they adopt it. The preset is `letters` (`c`
command, `f` file, `d` directory, `x` executable, `l` symlink, `o` option, `v`
variable, `b` branch) or `nerd` (Nerd Font icons). An override replaces one
kind's glyph and keeps the preset for the rest; `""` restores the preset's.
The kinds are `command`, `file`, `directory` (`dir`), `executable` (`exec`),
`symlink` (`link`), `option`, `variable` and `branch`. Every glyph has an ASCII
fallback, used when lesh draws in ASCII: a preset's is its letter, and so is an
override's unless the override is ASCII already.

```lua
lesh.theme.kinds("nerd")
lesh.theme.kinds{ preset = "letters", dir = "D", branch = "\u{e0a0}" }
print(lesh.theme.kinds().directory)   -- D
```

It is a function of its own rather than a key of `lesh.theme.set`, because
`set` maps slots to styles and a glyph is not a style. The colour of a kind's
glyph is still the theme's `panel.kind.<kind>` role. The C door is
`lesh_theme_kind_check`, `_set` and `_get` (`src/leshper/abi.h`).

## UI styling

Every floating thing lesh draws (the completion popup, the menu below the line,
the history and directories panels) takes its colours from **roles** and its
frame from **chrome**. Both are shell variables, so `.leshrc` and `init.lua`
set the same thing: `lesh.theme.set` writes `LESH_COLOR_<ROLE>`, and `lesh.ui`,
`lesh.complete{ popup = { chrome = ... } }` and the panels' `chrome` key write
`LESH_<SCOPE>_CHROME`. One parser reads each grammar on both doors. A value the
grammar refuses is refused at the assignment, with a message, and the variable
keeps what it had.

Colours and chrome are worked out when an input changes: a variable assigned,
the terminal's colours arriving, the colour depth changing, a reload. The
result is a flat table of final pens. A keystroke and a repaint index that
table and resolve nothing.

### Roles

The model is Neovim's highlight groups as blink.cmp uses them: a few generic
roles hold the pens, and each component's roles **link** to them. A role with
no pen of its own wears its link's. Setting a role gives it its own pen, and
unsetting it (`unset LESH_COLOR_POPUP_HINT`) puts the link back. Links chain:
`popup.hint` wears `panel.hint`, which wears `ui.hint`.

| Generic role | Used for | Default |
|---|---|---|
| `ui.float` | a floating window's background | palette 8 background |
| `ui.float.border` | its border | dim |
| `ui.float.title` | its title | → `ui.header` |
| `ui.float.footer` | its footer | dim |
| `ui.menu` | a list's rows | → `ui.float` |
| `ui.menu.selection` | the selected row | reverse |
| `ui.menu.selection.text` | the selected row's text | → `ui.menu.selection` |
| `ui.menu.selection.extra` | the selected row's description and source | → `ui.menu.extra` |
| `ui.menu.extra` | a row's description | dim |
| `ui.menu.kind` | a row's kind glyph | → `ui.menu.extra` |
| `ui.menu.match` | the letters that matched | bold, underline |
| `ui.scrollbar.thumb` | the scrollbar's thumb | → `ui.scrollbar.gutter` |
| `ui.scrollbar.gutter` | the scrollbar's track | dim |
| `ui.ghost` | the autosuggestion | → `suggestion` (palette 8) |
| `ui.hint` | key hints | dim |
| `ui.number` | row numbers | dim |
| `ui.header` | headers and status lines | dim |

The Default column is the palette look: what lesh draws before the terminal
has said what its colours are, at 256 colours, and under `NO_COLOR`. A
truecolor terminal that answers gets the adaptive default below.

| Component role | Links to |
|---|---|
| `panel` | `ui.menu` |
| `panel.border` | `ui.float.border` |
| `panel.title`, `panel.footer` | `ui.float.title`, `ui.float.footer` |
| `panel.header`, `panel.hint`, `panel.number` | `ui.header`, `ui.hint`, `ui.number` |
| `panel.selection`, `panel.match` | `ui.menu.selection`, `ui.menu.match` |
| `panel.selection.text`, `panel.selection.extra` | `ui.menu.selection.text`, `ui.menu.selection.extra` |
| `panel.detail` | `ui.menu.extra` |
| `panel.doc` | `ui.float` |
| `panel.scrollbar`, `panel.scrollbar.thumb` | `ui.scrollbar.gutter`, `ui.scrollbar.thumb` |
| `popup.<suffix>`, `history.<suffix>`, `dirs.<suffix>` | `panel.<suffix>` |
| `menu.selection`, `menu.selection.text`, `menu.header` | `ui.menu.selection`, `ui.menu.selection.text`, `ui.header` |

`panel.*` keeps working: a theme written for it still colours every panel, and
the generic roles sit under it. `<suffix>` is any of the `panel` roles above
(`popup.selection`, `history.border`, `dirs.match`). The menu below the line
(`menu`) has an empty pen of its own, so it stays on the terminal's background
whatever `ui.float` says. It has no description column, so it has no
`menu.selection.extra`.

### The default look

Once a truecolor terminal has answered its foreground and background, the
popup, the panels and the doc box are flat cards a shade off the terminal's own
background, with no border: lighter on a dark scheme, darker on a light one.
The selected row is a band tinted toward lesh's blue, `#4c7dff`, in bold, and
the matched letters are that blue pulled toward the foreground, in bold. No
palette slot is read, so the default asks no OSC 4.

The recipe, as you would write it yourself:

```lua
lesh.theme.set{
  ["ui.float"]                = "+elevate(bg,0.06)",
  ["panel.doc"]               = "+elevate(ui.float.bg,0.04)",
  ["ui.menu.selection"]       = "bold.+elevate(mix(ui.float.bg,#4c7dff,0.22),0.02)",
  ["ui.menu.selection.extra"] = "mix(fg,ui.menu.selection.bg,0.25)",
  ["ui.menu.match"]           = "bold.mix(#4c7dff,fg,0.35)",
  ["ui.menu.extra"]           = "mix(fg,ui.float.bg,0.4)",
  ["ui.scrollbar.thumb"]      = "mix(fg,ui.float.bg,0.6)",
  ["suggestion"]              = "mix(fg,bg,0.55)",
}
```

Writing it out is not quite the same as the built-in, which keeps the palette
look until it can derive every colour of a role: with no answer, at 256
colours, and under `NO_COLOR`. A role you set replaces its default, and
unsetting it brings the default back. The roles derived from another one
follow it: set `ui.float` and the selection, the description and the doc box
move with it.

To sink the cards below the background instead of raising them, flip the one
role the others derive from:

```lua
lesh.theme.set{ ["ui.float"] = { bg = "elevate(bg,-0.06)" } }
```

### The grammar

A role's value is the style grammar (`red.bold`, `#89dceb`, `#fff+#333`) with
derived colours added. `+` separates foreground and background; `.` joins
items.

```
derived := darken(src, amount) | lighten(src, amount)
         | elevate(src, [-]amount)
         | saturate(src, amount) | desaturate(src, amount)
         | mix(src, src, amount) | alpha(src, src, amount)
src     := fg | bg                    the terminal's own colours
         | <role>.fg | <role>.bg      another role's resolved colour
         | a colour | derived
amount  := 0 to 1, or 0% to 100%; elevate also takes -1 to 0
```

The maths is in OKLab. `darken` and `lighten` move lightness by `amount`;
`elevate` lightens a dark colour (OKLab L below 0.5) and darkens a light one,
and with a negative amount does the opposite. It steps in Okhsl's
toe-corrected lightness, so the step shows on a black background too:
`lighten(#000000,0.06)` is `#010101`, `elevate(#000000,0.06)` is `#0b0b0b`;
`saturate` and `desaturate` scale chroma by `1 ± amount`; `mix(a, b, t)` is `t`
of the way from `a` to `b`; `alpha(a, b, t)` is `a` at opacity `t` over `b`.

```sh
LESH_COLOR_UI_FLOAT='+darken(bg,6%)'
LESH_COLOR_UI_MENU_SELECTION='#ffffff+lighten(ui.float.bg,0.12).bold'
```

A derived colour that cannot be worked out yet, because it reads the terminal's
background before the terminal has said what it is, keeps the colour of the
items before it: `+8.+lighten(bg,6%)` is palette 8 until the answer arrives.
A role that derives from itself, directly or through others, is refused by
`lesh.theme.set`. A cycle made through variables set by hand keeps its
fallback.

At a terminal without truecolor a derived colour is stored as the nearest of
the 256-colour palette, once. lesh has no 16-colour depth to quantize to.

**The terminal's colours.** When lesh manages a terminal it asks its foreground
and background (OSC 10 and 11) once a session, in the same write as the
keyboard query at the first prompt, and does not wait for the answer. The
sixteen palette slots (OSC 4) are asked once, and only when a pen in use derives
from one. A terminal that answers nothing leaves derived colours at their
fallback. Scripts and pipes ask nothing.

### `lesh.theme.set` with tables, and `lesh.color`

`lesh.theme.set` takes a table as well as a string, and compiles it to the
grammar above:

```lua
lesh.theme.set{
  ["ui.float"] = { bg = { from = "bg", darken = 0.06 } },
  ["ui.menu.selection"] = { fg = "#ffffff", bg = { from = "ui.float.bg", lighten = 0.12 }, bold = true },
  ["ui.hint"] = { fg = { from = "fg", mix = "#808080", amount = 0.5 } },
  ["ui.ghost"] = { fg = { from = "fg", over = "bg", alpha = 0.4 }, italic = true },
}
```

A table's keys are `fg`, `bg` and the attributes (`bold`, `dim`, `italic`,
`underline`, `undercurl`, `strikethrough`, `reverse`). A colour is a string, a
palette number, or a derivation: `{ from = c, darken = t }` (or `lighten`,
`elevate`, `saturate`, `desaturate`; `elevate` takes -1 to 1), `{ from = a, mix = b, amount = t }`, or
`{ from = a, over = b, alpha = t }`, nested as deep as wanted. Every value is
checked, cycles included, before anything is written.

| Name | Signature | Cost | Errors |
|---|---|---|---|
| `darken`, `lighten`, `saturate`, `desaturate` | `lesh.color.darken("#rrggbb", t) -> "#rrggbb"` | pure | raises for a colour that is not `#rrggbb` or `t` that is not a number from 0 to 1 |
| `elevate` | `lesh.color.elevate("#rrggbb", t) -> "#rrggbb"` | pure | as above, with `t` from -1 to 1 |
| `mix` | `lesh.color.mix(a, b, t) -> "#rrggbb"` | pure | as above |
| `alpha_over` | `lesh.color.alpha_over(fg, bg, t) -> "#rrggbb"` | pure | as above |
| `get` | `lesh.color.get(role) -> { fg, bg, attrs }` or nil | config | raises for a name that is not a string |

`lesh.color.get` answers a role as the theme resolves it now: links followed,
derivations worked out, the terminal's answers used where they have arrived.
A colour is `"#rrggbb"` when its RGB is known, a palette number when only the
slot is, and nil for the terminal's own colour.

### Chrome

| Variable | Scope |
|---|---|
| `LESH_UI_CHROME` | every floating UI (Neovim's `winborder`) |
| `LESH_POPUP_CHROME` | the completion popup and its documentation window |
| `LESH_HISTORY_CHROME` | the history panel |
| `LESH_DIRS_CHROME` | the directories panel |

A value is space-separated `key=value` words, each optional:

```
border=none|single|rounded|double|heavy|<tl>,<t>,<tr>,<l>,<r>,<bl>,<b>,<br>
padding=<n>|<top>,<right>,<bottom>,<left>      0 to 9 cells
shadow=on|off
marker=<glyph>                                 marker= is none
track=<glyph> thumb=<glyph>                    the scrollbar's glyphs
title_align=left|center|right  footer_align=left|center|right
```

A glyph is at most 16 bytes with no space, comma or control byte. Layers, each
over the one before: lesh's base (no border, no padding), the component's
default, `LESH_UI_CHROME`, the component's own variable. The popup's default
is no border and one cell of padding left and right; nothing else has a
default, so a panel's chrome is unchanged unless you set one. A key
`LESH_UI_CHROME` sets reaches the popup too: `border=double` there makes the
popup double, as `winborder` reaches a Neovim float that set no border.

The popup's placement counts its chrome. Below the word it shrinks to the free
rows but keeps at least three list rows plus any border; above, the reserve
holds the border rows too. It never covers the terminal's last column. The
scrollbar takes the last cell of the right padding, inside the border, and a
popup with no right padding has none.

```lua
lesh.ui{ border = "single", padding = { 0, 1, 0, 1 }, scrollbar = { thumb = "█" } }
lesh.complete{ popup = { chrome = { border = "none", marker = ">" } } }
lesh.panels.history{ chrome = { border = "rounded" } }
print(lesh.ui().border, lesh.complete.popup.chrome.border)
```

| Name | Signature | Cost | Errors |
|---|---|---|---|
| `lesh.ui` | `lesh.ui{ border, padding, shadow, marker, scrollbar = { track, thumb }, title_align, footer_align }` | config | raises for an unknown key or a value the grammar refuses; nothing is written |
| read | `lesh.ui() -> { border, padding, shadow, marker, scrollbar, title_align, footer_align }` | config | none |
| `reset` | `lesh.ui.reset()` | config | none |

A call merges into what the variable holds: a key given replaces that key,
`false` drops it, the others stay. `border` is a style name or a list of eight
glyphs; `padding` is a number or four. `lesh.complete.popup.chrome` reads the
popup's chrome the same way. Each of these writes its variable through the
reload journal, so a reload that raises puts them back.

There is no event for a theme change yet. `on_theme_change` is #410's.

## Handles

Everything a call starts that outlives the call answers a **handle**, with the
same two methods (ADR-0024):

| Handle | From | `:close()` | `:alive()` |
|---|---|---|---|
| subscription | `lesh.on` | unsubscribes | still subscribed |
| timer | `lesh.timer` | stops it | still armed |
| builtin | `lesh.builtin` | unregisters it; a shipped one comes back | still this registration |
| reactor | `lesh.reactor` | unregisters it | still this registration (and `:wake()`, see [`lesh.reactor`](#leshreactor-and-leshcomplete)) |
| job | `lesh.job` | `SIGTERM`, then `SIGKILL`; `on_exit` runs | not over |

`:close()` is a no-op the second time and never raises; `:alive()` never
raises. A handle names one registration, not a name: after the same name is
registered again, or the thing ended another way (its owner ended, a reload
replaced it), the old handle answers `alive() == false` and closing it does
nothing. Dropping a handle closes nothing; it is garbage, the thing it named
keeps running. A verb on a handle that is closed answers `nil, "closed"`
(`job:write`, `job:kill`). In a reload, a close is undone with the rest of a
file that raises.

## `lesh.on` — events

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `on` | `lesh.on(event, fn) -> handle` or `nil, err` | config to subscribe; `fn` runs at the event's class | raises for an unknown event name (with did-you-mean) or a non-function; `nil, err` when the shell refuses the subscription | available |
| `:close` | `handle:close()` | config | none; a second `close` is a no-op | available |
| `:alive` | `handle:alive() -> boolean` | config | none | available |
| `list` | `lesh.hooks.list() -> { { event, file, line, errors }, ... }` | config | none | available |

| Event | When | Class | Event table |
|---|---|---|---|
| `preexec` | before an accepted line runs | command | `{ line }` |
| `precmd` | after it finishes, before the prompt | command | `{ status, duration_ms }` |
| `chpwd` | after the working directory changes | command | `{ old, new }` |
| `exit` | before the shell tears down | command | `{ status }` |
| `term_caps` | once, when the terminal answers the probe; at the next prompt turn for a handler subscribed later | prompt | `lesh.term.caps` itself |
| `color_scheme` | the terminal switched between light and dark (mode 2031, on only while a handler exists) | prompt | `{ scheme }`, `"dark"` or `"light"` |
| `focus` | the terminal window gained or lost focus (mode 1004, on only while a handler exists) | prompt | `{ focused }`, a boolean |

Each handler gets one event table, made when it subscribes and refreshed in
place for every call, so keep a field's value rather than the table. Handlers
run in the order they subscribed, on the command lane: the execution fiber by
default, the host's stack with `LESH_EXECUTION=inline`. `lesh.run` in a handler
waits there, as a command would. `precmd` also runs before the first prompt,
with status 0 and no time; `chpwd` fires once per line that moved the directory,
not for the one the shell starts in.

The two `prompt` events run while the line editor is on the screen, at the end
of a turn of the loop and before that turn's redraw, so a colour or setting a
handler changes is drawn at once. They run on the host's stack: `lesh.run` in
one holds the prompt until the program ends. `$?` is the same after them as
before. Anything a handler prints lands over the prompt, so change state and
leave the drawing to the editor (or use `lesh.term.osc`).

The same events, except `exit`, exist as shell functions: `preexec` (with the
line as `$1`, `$2` and `$3`), `precmd` and `chpwd`, zsh's names, each followed
by the functions its zsh Array names (`precmd_functions` and so on, which
add-zsh-hook writes). They run before the Lua handlers, and `$?` is restored
after them. The shell `chpwd` runs from `cd` itself, as zsh's does; the Lua
`chpwd` stays once per line. For `exit`, use `trap ... EXIT` or zsh's
`zshexit`.

A handler that errors is reported once; later errors are counted, and it stays
subscribed. `lesh.hooks.list()` shows the subscribed handlers in order, each
with its count.

## `lesh.builtin`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `builtin` | `lesh.builtin(name, fn(argv) -> status) -> handle`, or `lesh.builtin{ name, run = fn(argv, opts), desc, usage, help, options, commands, positional, args } -> handle` | config to register; `fn` is command; a spec is compiled on its first use, then a call's check reads it without allocating | raises for a name that collides with a core builtin, a name that cannot be a command word, a non-function, an unknown field (with did-you-mean) or a top-level field of the wrong type; a mistake deeper in the spec is printed once, at its first use, and the builtin then runs unchecked | available |
| `:close` | `handle:close()` | config | none; unregisters the name, and a builtin leshnici ships that it replaced comes back. A handle from before the name was registered again closes nothing. | available |
| `:alive` | `handle:alive() -> boolean` | config | none | available |

Interactive shells only: a Lua builtin sits in the table leshnici's builtins
use, which `set -o leshnici` turns on (on by default in an interactive shell).
Registering a name leshnici ships replaces that one. Registering a name twice
replaces the function. `argv[1]` is the builtin's name. The status is the
number returned; `nil` or `true` is 0 and `false` is 1. An error is printed
each time, with status 1. Output from `print` and `io.write` goes through the
builtin's file descriptors and is flushed before it returns, so it works in
redirections, pipelines and `$( )`.

Inside `$( )` the builtin runs in the shell itself (#433), not in a forked
child: `print`, `io.write` and `io.stdout:write` append to the substitution's
output, and what the builtin does to the shell through `lesh.var`, `lesh.opt`,
`lesh.cmd` and the other `lesh.*` calls is undone when the substitution ends,
as a subshell's would be. What it changes in Lua itself (a global, a table, an
upvalue) stays: the Lua state belongs to the shell, not to the subshell. In a
pipeline stage the builtin still runs in a forked child, and nothing it
changes in Lua reaches the parent. `lesh.in_subshell()` tells the two apart.

### A builtin's standard input (#388)

While a builtin runs, `io.read(...)`, `io.lines()`, `io.stdin:read(...)` and
`io.stdin:lines()` read its file descriptor 0: a pipe, a file, a here-string or
the terminal. So it works as a stage of a pipeline:

```lua
lesh.builtin("shout", function()
  for line in io.lines() do print(line:upper()) end
end)
-- cat log | shout | head
```

The formats are Lua's: `"*l"` (the default), `"*L"`, `"*n"`, `"*a"` and a byte
count, with or without the `*`. A read that fails answers `nil`, a message and
an error number (`mycmd <&-`), and `io.lines()` raises instead.

- **The call that is running decides**, not where a function was written. Any
  function a builtin calls may read, in a coroutine too. The same function
  called from a key binding or a hook raises, and so does an iterator kept from
  a builtin that has returned.
- **What it does not read is left.** In `{ mycmd; cat; } < file` and
  `cmd | { mycmd; cat; }`, `cat` goes on after the last line `mycmd` read. The
  exception is `"*n"` on a pipe, which also takes the character after the number.
- **`io.lines()` is the way to read much.** Reading lines from a pipe that
  another command may go on reading takes a system call for each byte. When the
  builtin is itself a stage (`cat log | mycmd`), nothing reads the pipe after it
  and `io.lines()` reads blocks. A command started with `lesh.cmd` in such a loop
  then misses what was read ahead. `io.read` never reads ahead on a pipe.
- **At the terminal**, Ctrl-D ends the input. Ctrl-C ends the read and the
  builtin with status 130; a `pcall` sees the error `interrupted`, and every
  later read of the call raises it again.
- **A trap** runs at once and the read goes on. Under `emulate sh` it ends the
  builtin with status 1, as it ends `read`.
- With `&` and no job control the input is empty, as for any command.

### A builtin's spec (#422)

The table form declares the command's arguments once. `desc`, `options`,
`commands`, `positional` and `args` are the spec table `lesh.complete.provider`
takes (#407; see `lesh.complete.provider` under [`lesh.complete`](#leshcomplete--completion-settings)):

```lua
lesh.builtin{
  name = "music", desc = "Play songs",
  options = {
    { "-v", "--volume", "volume", arg = { placeholder = "LEVEL" }, persistent = true },
    { "--color", "when to colour", arg = { "always", "never", "auto" } },
  },
  commands = {
    play = { desc = "play a song", positional = { { type = "file", placeholder = "NAME" } } },
    stop = { desc = "stop" },
  },
  run = function(argv, opts)
    -- music -v 0.5 play x: opts.path = { "play" }, opts.options.volume = "0.5",
    -- opts.operands = { "x" }
  end,
}
```

The spec drives:

- **Completion.** Tab on the builtin's line offers its options, values and
  subcommands with their descriptions. A `lesh.complete.provider` of the same
  name answers first.
- **Help.** `music --help` (and `music play --help` for a subcommand) prints a
  page built from the spec, and so does `help music`. `usage = "..."` replaces
  the generated usage line. `help = false` leaves `--help` to `run`.
- **A check before `run`.** An option the spec does not declare, an option
  with no value after it, a value outside a list of choices, an operand where
  only a subcommand may stand, or an option used with one it `excludes` is
  reported as `music: unknown option '--volme' (did you mean '--volume'?)`
  with status 2, and `run` is not called. Operands the spec says nothing about
  are accepted. A spec that declares no options anywhere on the way leaves
  option words to `run`.
- **Highlighting.** The first argument the check would refuse is painted
  `error.argument` while the line is typed. The word at the end of the line
  is not marked, because it may still be on its way to a good one.

`run` gets `argv` and `opts`: `opts.path` lists the subcommands named,
`opts.options` maps each option given to its value (`true` for a flag, a count
for a `repeatable` flag, a list for a `repeatable` option with a value), keyed
by its first long name without the dashes (`volume`), else its first name's.
`opts.operands` lists the other words. The four tables are reused from call to
call. The two-argument form gets no `opts` and is not checked.

A `lesh.lazy` line can carry the spec of a command it declares:
`commands = { { "music", desc = ..., options = ..., commands = ... } }`. The
command then completes, answers `--help` and refuses a bad line without
loading the module. A line that passes loads it, and a module that registers
the builtin without a spec of its own keeps the one from the lazy line.

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `in_subshell` | `lesh.in_subshell() -> boolean` | config; reads a field | none | available. True inside `( )`, `$( )` and a forked pipeline stage, whether the shell forked for it or not; false at the top level and in a hook. |

## `lesh.styles` — style values

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| named colours | `S.black` … `S.white`, `S.bright_black` … `S.bright_white` | config | an unknown name warns with did-you-mean and is nil | available |
| attributes | `S.bold`, `S.dim`, `S.italic`, `S.underline`, `S.undercurl`, `S.strikethrough`, `S.reverse`; `S.none` | config | as above | available |
| `fg` | `S.fg(n) -> style`, palette entry 0-255 | config | raises outside 0-255 | available |
| `hex` | `S.hex(0xRRGGBB) -> style` | config | raises outside 0-0xFFFFFF | available |
| `bg` | `S.bg(style) -> style`, that style's foreground as a background | config | raises for a non-style | available |
| combine | `S(...) -> style` | any; arithmetic, no allocation | raises for an argument that is not a style or a style string | available |

A style is a number: the attributes, the foreground and the background packed
into one integer, with `S.none` 0. In `S(...)` a later colour wins and
attributes OR, by arithmetic on the parts. A truecolour background does not
fit; a style with one is an interned id instead and works the same way.
Wherever a style is taken, a style string (`"cyan.bold"`, `"#89dceb"`,
`"1+blue"`) works too and is parsed once, except in a reactor's emit, where a
string is a theme slot name (see `req:span`). A number outside every style's
range raises where it is passed.

## `lesh.prompt`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| compose | `lesh.prompt(seg, ...) -> prompt` | config; no allocation once warm | raises for an argument that is not a segment or a string, for a value used after the `set` that consumed it, and for a build continued from another coroutine | available |
| `set` | `lesh.prompt.set(main[, continuation]) -> true` or `nil, err`; each a template string or a prompt value | config, one crossing | raises for a bad segment (unknown module, refused type) or template, and nothing applies; raises inside a prompt module, which runs within the render the set would replace; `nil, err` with no line editor | available |
| `preset` | `lesh.prompt.preset(name) -> true` or `nil, err` | config; reads a file only for a theme of yours | raises for a name that is no string or not a plain file name, for an unknown theme (the message lists those there are), for a mistake in the theme's file (the message names the file), and inside a prompt module. The prompt then stays as it was. `nil, err` with no line editor | available |
| `module` | `lesh.prompt.module(name, fn(ctx) -> string) -> constructor` | config to register; `fn` is prompt | raises for a bad name or a non-function. An error inside `fn` is reported once and the module renders empty. | available |
| `path`, `git`, `git_dirty`, `git_changed`, `git_clean`, `git_ahead`, `git_behind`, `user`, `host`, `status`, `duration`, `jobs`, `time`, `mode` | `P.path([style][, opts]) -> segment` | config | a name that is not snake_case raises at once; one that no module has raises at `set`, with did-you-mean | available |
| `env` | `P.env(name[, style][, opts])` | config | raises for a bad name | available |
| `char` | `P.char([normal][, root][, style][, { failed = style }])`; `»` and `#` by default | config | raises for a text with a blank | available |
| `literal` | `P.literal(text[, style][, { failed = style }])` | config | raises for empty text | available |
| `text` | `P.text(text)`, or a bare string inside `P(...)` | config | raises for empty text | available |
| `group` | `P.group(seg, ...)`: shown only when a module inside it renders | config | as compose; raises with no segments | available |
| `right` | `P.right([{ type = "transient" }])`: what follows it stands at the right edge | config | raises for another option; a second one, one in a group, or another type raises at `set` | available |
| `space` | `P.space`, one blank (the string `" "`) | none | none | available |
| `MAIN`, `CONTINUATION` | `P.MAIN` is 0 and `P.CONTINUATION` is 1: the prompts' numbers in the C ABI, and what `lesh.api.prompt_set` answers for the one it refused | none | none | available |

`set` takes each surface in either of two forms, and they set the same prompt.
A **template** is a string in the `prompt` builtin's language, compiled once.
**Typed values** are built from the constructors above. The same prompt both
ways:

```lua
local P, S = lesh.prompt, lesh.styles
-- a template
P.set("{path:cyan.bold}( {literal:magenta.bold::\u{e0a0}} {git:magenta.bold}) {char:blue.bold:» #} ",
      "{literal:red::\\\\} ")
-- typed values
P.set(
  P(P.path(S(S.cyan, S.bold)),
    P.group(" ", P.literal("\u{e0a0}", S(S.magenta, S.bold)), " ", P.git(S(S.magenta, S.bold))),
    " ", P.char("»", "#", S(S.blue, S.bold)), " "),
  P(P.literal("\\", S.red), " "))
```

| | Template | Typed values |
|---|---|---|
| Render | the same program, the same cost | the same program, the same cost |
| One set, in-process (JIT off) | about 0.6 µs | about 3.1 µs |
| One set, at shell start | about 1.1 µs | about 3.6 µs |
| Lua allocations per set | none | none once warm |
| lesh's allocations per set | 11: the scan and the stored program | 6: the stored program |
| A mistake is reported | at `set` | at the constructor's line, or at `set` for an unknown module or a refused type |

Figures for this prompt on the release binary (`lesh_bench prompt`,
`tools/lua_vs_rc_bench.py --prompt`). A surface left out of `set` keeps what it
had; `main` and `continuation` apply together or not at all.

A typed value is a number, not a table. A module with no options (`P.path(s)`,
`P.git(s)`, a Lua module's constructor) and a plain string never expire, so
`local branch = P.git(s)` works in any number of sets. Every other value
(`P.literal`, `P.char`, `P.env`, a module given options, `P.group`, `P(...)`)
lasts until the next `set` in the coroutine that built it, which releases it
whether it was passed to that `set` or not. Using it after that raises `prompt
value used after P.set; build it again`. A value under construction belongs to
its coroutine: building in another one raises until that coroutine's next
`set`. ADR-0013 has the rules.

A module may be named before it is registered: `P.weather` can stand above the
`P.module("weather", ...)` that makes it, or above the plugin that does. The name
is looked up by the `set` that shows it, so that is where a typo raises: `unknown
module 'gti' (did you mean 'git'?)`. `leshper lua check` also warns about a name
no `set` came to, at the line that used it.

`opts` is `{ type = string, prefix = string, postfix = string, failed = style }`.
The first three are the template language's slots (`P.path(nil, { type = "short" })`
is `{path::short}`), and `failed` is the style after a command that failed.

**A style by the last status.** In a template, `/` in the style slot of any module or
literal separates the style after a success from the one after a failure. Either side
may be empty, which is no style. In Lua the second one is the option `failed`.

```lua
P.set("{literal:green.bold/red.bold::➜} {char:/red:$ #} ")
P.set(P(P.literal("➜", S("green.bold"), { failed = "red.bold" }), " ",
        P.char("$", "#", nil, { failed = S.red }), " "))
```

**What git says.** Five modules ask git about the repository of the current folder.

| Module | Shows | In a template | In Lua |
|---|---|---|---|
| `git_dirty` | its mark, `*` by default, when something is not committed, new files included | `{git_dirty:red:✗}` | `P.git_dirty(S.red, { type = "✗" })` |
| `git_changed` | the same, but new files that git does not know do not count | `{git_changed:red:✗}` | `P.git_changed(S.red, { type = "✗" })` |
| `git_clean` | its mark, `✔` by default, when nothing is uncommitted | `{git_clean:green:✔}` | `P.git_clean(S.green)` |
| `git_ahead` | how many commits the upstream does not have; nothing for none | `{git_ahead:cyan::↑}` | `P.git_ahead(S.cyan, { prefix = "↑" })` |
| `git_behind` | how many commits the upstream has more; nothing for none | `{git_behind:cyan::↓}` | `P.git_behind(S.cyan, { prefix = "↓" })` |

The prompt never waits for them. It is drawn at once, `git status` runs behind it,
and the prompt is drawn again when the answer changes it, also under a line you are
typing. Until then it shows the last answer for the same repository, and nothing in a
new one.

- git is asked again after each command, and after a key's function that ran a
  program. A change made elsewhere shows after your next Enter.
- The next command stops a question that is still running; an Enter on an empty line
  lets it go on. After five seconds without an answer it
  is stopped too, the marks go, and that repository is left alone for a minute.
- Only what is on the prompt is asked: without `git_dirty` and `git_clean` git does not
  look for new files, and without `git_ahead` and `git_behind` it does not count
  commits. `status.showUntrackedFiles=no` in git's configuration holds here too.
- A repository's own configuration can name programs that `git status` runs. lesh starts
  none of them: git reads a copy of that configuration, in a private folder in
  `$TMPDIR`, with only the settings a status needs. A file whose filter the repository
  itself brings can therefore count as changed. Filters from your own git configuration, such as
  git-lfs, run.
- This needs git 2.26 or later. `leshper prompt NAME` does not ask git, so it shows
  none of these marks.

**Who and where.** `user` shows `$USER`, or `$LOGNAME`. `host` shows the machine's
name up to the first dot. With the type `ssh` they show only in a session over ssh:
`{user:cyan:ssh::@}{host:cyan:ssh}`, or `P.host(S.cyan, { type = "ssh" })`. A session is
over ssh when `$SSH_CONNECTION`, `$SSH_CLIENT` or `$SSH_TTY` is set.

**The right side.** What follows `{right}`, or `P.right()`, stands at the right edge
of the line you type on. All modules, styles and groups work there. It goes while the
text or a suggestion needs the room, and comes back. It is never a part of the text.

```lua
P.set("{path:cyan}> {right}{status:red::: ↵ }{time}")
P.set(P(P.path(S.cyan), "> ", P.right(), P.status(S.red, { postfix = " ↵ " }), P.time()))
```

- `{right}` stands once and outside groups, and takes no style and no text. The
  spelling is the same for `prompt`, for `set` and for a theme's file. A prompt set
  without it has no right side, whatever stood there before.
- In the second prompt it is the right side of the continuation lines.
- It stays on the line after Enter. `{right::transient}`, or
  `P.right({ type = "transient" })`, takes it off then, which makes a line easier to
  copy. `setopt transientrprompt` does that for every right prompt.
- It ends one column short of the edge. `ZLE_RPROMPT_INDENT=0` moves it to the edge.
- It is one line: with a line break or a tab in it, it is not drawn.

A Lua module's `ctx` is `{ status, arg }`: `$?`, and the module's type slot. It
is the same table on every call. The module runs at most once per render (the
render's memo) and must not wait: `lesh.run` and `lesh.cmd` raise inside it.
Returning `nil` or `""` hides it, as an empty module in a group hides the group.
Use a job and a variable for slow data.

A prompt set here outranks zsh's `PROMPT`/`PS1` and `PROMPT2`/`PS2` from an rc
file. With no `lesh.prompt.set` and no `prompt` template, a `PROMPT` or a
changed `PS1` is rendered with zsh's `%` escapes instead of this engine's
default. `RPROMPT` and `RPROMPT2` are drawn beside a zsh prompt and beside this
engine's default, but not beside a prompt set here, which has `{right}` for that.
ADR-0021 has the rule.

### Prompt themes

`lesh.prompt.preset(name)` sets a theme by its name, as `lesh.prompt.set` would.
A `set` or a `prompt` template that runs later replaces it.

These are in the binary:

| Name | What it shows |
|---|---|
| `lesh` | the default: the folder and `>`, or `#` for root |
| `robbyrussell` | `➜`, red after a failure; the last part of the folder, `git:(branch)` and `✗` |
| `ys` | `#`, user, host, folder, branch with `x` or `o`, time and a failed command's status; `$` on a line of its own |
| `bira` | user, host, folder and branch with `●`, in a two-line frame that ends in `$`; a failed command's status on the right |
| `avit` | folder and branch with `✗` or `✔`, over ssh also user and host; `▶` on a line of its own, red after a failure |
| `candy` | user, host, time, folder and branch with `*`; `-> %` on a line of its own |

All but `lesh` are written after the oh-my-zsh themes of the same names. They
show what lesh's prompt modules can, and leave out the rest:

- the seconds of the clock (`ys`, `candy`)
- the time since the last commit (`avit`)
- the Python, Ruby and Mercurial parts

`agnoster` is not shipped, because it needs a font with the Powerline symbols.
With such a font you can write one like it as a theme of your own.

**A theme of your own** is `NAME.lua` in `<config>/prompts/`, by default
`~/.config/lesh/prompts/`; `$XDG_CONFIG_HOME` moves it. The file is plain Lua. It
returns one or two values, the ones `lesh.prompt.set` takes: template strings or
typed values.

```lua
-- ~/.config/lesh/prompts/mine.lua
local P, S = lesh.prompt, lesh.styles
return P(P.path(S(S.cyan, S.bold)), P.group(" ", P.git(S.magenta)), " ", P.char(">", "#"), " ")
```

A file with the name of a shipped theme is used instead of it. The name must be a
plain file name: no `/`, no `..`, and no dot at the start.

**Cost.** Without `preset`, lesh reads and looks up nothing. A shipped theme costs
one `stat`, which looks for a file of yours with that name. Your own file is read
through the bytecode cache, like any module. A render costs the same as after
`set` with the same text.

**From the shell.** `leshper prompt` lists the themes, first those in the binary,
then your files, and says where a file of yours wins. A `*` marks the one that is
on. `leshper prompt NAME` prints that theme for the current folder and leaves your
prompt alone, with its right side at the width of the terminal. A file of yours runs there under the rules of `leshper lua check`.
Tab completes the names.

## Async: `lesh.timer`, `lesh.job`, `lesh.sleep`, `lesh.async`

A **task** is a Lua coroutine the loop drives: a Lua key binding, a timer
callback, a job callback, or a function passed to `lesh.async`. Only a task can
wait (`lesh.run`, `lesh.sleep`, `job:wait`). A wait yields that task alone and
the line stays live. Tasks resume at the prompt, never while a command runs
(ADR-0011). A coroutine you create yourself is not a task: yielding it out of a
lesh wait raises.

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `timer` | `lesh.timer(ms, fn(ev)) -> handle` or `nil, err` | config or command to start; `fn` is key | raises for `ms < 1` or a non-function; `nil, "timer limit (256) reached"` at the cap; `nil, "no line editor"` without one | available |
| `:close` | `handle:close()` | key | none; closing twice is a no-op | available |
| `:alive` | `handle:alive() -> boolean` | key | none | available |
| `sleep` | `lesh.sleep(ms)` | yields the task | raises outside a task and in a prompt module | available |
| `async` | `lesh.async(fn)` runs `fn` as a task, at once, until its first wait | key | raises for a non-function; an error in `fn` is reported once per call site | available |
| `job` | `lesh.job(argv[, opts]) -> job` or `nil, err` | command to start; callbacks are key | raises for a non-list `argv`, an empty one, a non-string element, an option of the wrong type, `tty`, and in a prompt module or a reactor; an unknown option warns. `nil, err` when the program cannot start, and `nil, "job limit (64) reached"` past 64 live jobs. | available |
| `:wait` | `job:wait([seconds]) -> result` or `nil, "timeout"` | yields the task | raises outside a task, and in the job's own `stdout` or `stderr` callback. A timeout does not kill the job. A job already over answers its result at once. | available |
| `:write` | `job:write(data) -> true` or `nil, "closed"` | key | raises for a non-string, or when the job was started without `stdin = true`. `"closed"` once stdin is closed or the job is over. | available |
| `:close_stdin` | `job:close_stdin()` | key | none | available |
| `:kill` | `job:kill([signal]) -> true` or `nil, "closed"` | key | raises for an unknown signal name. `signal` is a name (`"INT"`, `"SIGINT"`) or a number; the default is `TERM`. It signals the job's process group. | available |
| `:close` | `job:close()` | key | none. Ends the job as its owner's end would: `SIGTERM` to the process group, `SIGKILL` two seconds later, `on_exit` still runs. A job that is over: nothing. | available |
| `:alive` | `job:alive() -> boolean`: not over | key | none | available |
| `.pid` | `job.pid` | key | none | available |

A timer repeats every `ms` until stopped. Its event table is `{ missed }`, the
ticks it skipped because a command was running, the loop was busy, or its
previous call was still waiting. It fires once on its next chance and does not
replay the backlog. The table is the same table on every call.

`lesh.job` takes `lesh.run`'s options (`cwd`, `env` with `false` removing a
name, `clear_env`, `stdin` as a string, `stdout`/`stderr = false`, `timeout` in
seconds then `SIGTERM` and `SIGKILL` two seconds later, `max_bytes`) except
`tty`, plus:

| Option | Meaning |
|---|---|
| `stdin = true` | Keep the job's stdin open for `job:write`, until `job:close_stdin()`. |
| `stdout`, `stderr` | A function: called with each chunk as it arrives, as a task. That stream is then not kept in the result. |
| `lines = true` | The callbacks get whole lines, without the newline; a last line with no newline comes at exit. |
| `on_exit` | `fn(result)`, as a task, after every output callback. |
| `detach = true` | The job outlives the code that started it. |

The result has `lesh.run`'s shape: `code`, `signal`, `stdout`, `stderr`,
`timed_out`, `truncated`, `ok`. A job's callbacks run one at a time, in order:
while one waits, the job's later output stays buffered (up to `max_bytes`)
behind it. With `lines = true`, each stream passes at most 256 lines per loop
turn, so a large backlog is delivered over several turns and the editor still
reads keys between them. A `stdout` or `stderr` callback that calls `wait` on
its own job raises: the job is not over until that callback returns.

**Who owns a job.** Without `detach`, the code that started it: a job started
by a task is stopped when that task ends, and one started by a hook or a Lua
builtin when that call returns. A job started at config time (init.lua and the
modules it requires, outside any of those) belongs to the session, as a
detached one does. Stopping is `SIGTERM` to the process group and `SIGKILL` two
seconds later; `on_exit` still runs. Every job left when the shell exits is
killed and reaped.

`argv` is a list: `{ "git", "status" }`. It is never a shell string. To run
shell code, pass `{ "sh", "-c", code }` and accept what that means.

## `lesh.reactor` and `lesh.complete`

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `reactor` | `lesh.reactor{ name, events = { "buffer_changed", ... }, run = function(req)[, priority = n] } -> handle` or `nil, err` | config to register; `run` is key, on the reactor's own fiber | raises for a bad name, an unknown or empty event list, a non-function `run`, or a `priority` that is not an integer; an unknown field warns; `nil, "no line editor"` without one | available; `priority` since #424 |
| `now` | `lesh.now() -> ms`, the monotonic clock in milliseconds | none; allocates nothing, usable in a reactor | none | available (#424) |
| `complete.provider` | `lesh.complete.provider(name, fn(ctx) or spec) -> handle` or `nil, err` | config to register; `fn` runs at Tab | raises for a bad name | available; see [Providers](#providers) |

The events are `buffer_changed`, `cursor_moved` and `selection_changed`.
A reactor that asked to run again (`req:again`, `handle:wake()`) also gets
`timer`, which cannot be subscribed to.
Registering a name again replaces the reactor; the earlier handle is then not
alive and closing it does nothing. `handle:close()` unregisters the reactor.
`handle:wake()` runs it once more on the current line with the `timer` event,
as soon as the loop is free: from a `lesh.timer` callback, say. It answers
`true`, or `nil, "closed"` when the handle no longer names the reactor.

Spans from several reactors paint in layers. A reactor with a higher
`priority` paints above one with a lower; on equal priority the reactor
registered later paints above. The default is 0, so without `priority` the
order is registration order, whichever reactor answers first. Inside one
reactor's layer the span emitted later wins, so a nested span shows inside the
one around it. The same order picks which reactor's overlay is shown.
Each reactor runs on its own
fiber with its own Lua thread. `req` is live only while `run` runs; kept and
used later, it raises. `lesh.run`, `lesh.job` and `lesh.cmd` raise in a
reactor, and `lesh.sleep`, `lesh.async` and `lesh.reload` raise because a
reactor is not a task. A coroutine created inside `run` is still the reactor:
the same calls raise in it. An error is
reported once per reactor.

A reactor whose Lua spends 25 ms of CPU time without calling
`req:superseded()` is stopped:
`run` raises "ran 25 ms without calling req:superseded(), and was stopped",
which is reported like any other error, and the editor goes on. Each
`req:superseded()` call starts the 25 ms again, so a long walk that polls is
never stopped. Time the thread spends off the core, on a loaded machine, does
not count. A `pcall` inside `run` cannot keep it running. The clock is looked at
every 5 ms, so the stop can come a few milliseconds late. It stops compiled code
too, but not one long call into C, such as `string.find` with a pattern that
backtracks.

| `req` method | Answers or does |
|---|---|
| `req:len()`, `req:cursor()`, `req:text()`, `req:sub(i[, j])` | The buffer snapshot, as `buf` reads it. |
| `req:selection()` | `i, j` of the active selection, or `nil`. |
| `req:generation()`, `req:event()` | The snapshot's generation; the event's name. |
| `req:tick()` | The virtual clock the request was taken at, in 10 ms ticks: `math.floor(lesh.now() / 10)` at that moment, and the clock the prompt animates on. Derive a frame from it rather than counting runs. |
| `req:again(ms)` | Runs the reactor again on this line after `ms` milliseconds, rounded up to the 10 ms tick; `0` is the next tick. One rerun is pending per reactor: the next run's `again` replaces it, and a run that does not ask ends the animation. A keystroke runs the reactor as usual and drops the pending rerun. Reruns wait while a command runs; accepting or cancelling the line drops them. Raises for a negative or non-number `ms`. |
| `req:superseded()` | `true` once a newer request replaced this one. Each call also lets the loop run, so call it inside long loops and return when it says `true`. |
| `req:command_kind(name)` | `"external"`, `"builtin"`, `"function"`, `"alias"` or `nil`, by the shell's lookup. |
| `req:span(i, j, style)` | Highlights bytes `i..j` with a style name (a theme slot such as `"comment"`). Each name is looked up once and cached, so a repeated emit allocates nothing. |
| `req:virtual_text(i, text[, style])` | Shows `text` before byte `i`, outside the buffer. |
| `req:overlay(i, text[, style])` | A box anchored at byte `i`. |

A style can be combined inside `run`. Once the reactor is compiled, `S(S.cyan, S.bold)`
there costs 3 to 6 ns more than a style kept outside it.

A rainbow word: each `rainbow` typed on the line cycles through six colours
for a second and a half, then stays plain. The colours are built once, at
config time. The frame comes from the tick and the tick the word first
appeared at, so two words started apart stay out of step and a rerun that
runs late does not slow the cycle. When no word is still animating, `run`
stops asking and the reactor costs nothing until the next keystroke.

```lua
local S = lesh.styles
local wheel = { S.hex(0xff5555), S.hex(0xffaa33), S.hex(0xf1fa8c),
                S.hex(0x50fa7b), S.hex(0x8be9fd), S.hex(0xbd93f9) }
local LIFE = 150   -- ticks: 1.5 s
local born = {}    -- a word's first byte -> the tick it appeared

lesh.reactor{
  name = "rainbow", events = { "buffer_changed" }, priority = 10,
  run = function(req)
    local now, seen, animating = req:tick(), {}, false
    for i, j in req:text():gmatch("()rainbow()") do
      local start = born[i] or now
      seen[i] = start
      local age = now - start
      if age < LIFE then
        animating = true
        for k = i, j - 1 do
          req:span(k, k, wheel[(math.floor(age / 3) + k) % #wheel + 1])
        end
      end
    end
    born = seen
    if animating then req:again(30) end
  end,
}
```

## `lesh.jit` — compile during the load

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `jit` | `lesh.jit(fn) -> fn` | config | raises for a non-function or a C function | available |

You rarely need it. Everything a config load runs is interpreted: init.lua,
required modules, and chunks made by `load`, `loadstring`, `loadfile` and
`dofile`. When the load is over, LuaJIT compiles whatever is hot in your
builtins, hooks, reactors, completion providers, prompt modules, key bindings,
timers and job callbacks, with the helpers and module functions they call.
`lesh.jit(fn)` lets it compile `fn`, and the functions defined inside it, during
the load as well, and returns `fn`.

To keep a function interpreted, call `jit.off(fn)`, or `jit.off(fn, true)` for the
functions inside it too. `jit.off()` turns the compiler off.

A compiled function may wait or yield: every wait is a call into C, which always
runs in the interpreter.

**Ctrl-C stops Lua that runs on**, compiled or not. A callback that returns within
100,000 instructions of the key finishes as usual. After that every instruction
raises "interrupted", so a `pcall` cannot keep the loop alive, and nothing is
printed. A builtin's status is 130 and the rest of the line does not run. A key
binding is abandoned and the line you were typing stays. A `preexec` hook takes
the command with it. Programs and reads inside Lua answer Ctrl-C themselves:
`lesh.run` returns, and `io.read` raises. `lesh.cmd` returns as well, and the Lua
around it then has the same 100,000 instructions; a `lesh.cmd` or `lesh.source`
called in them runs nothing and leaves 130 in `$?`. Ctrl-C does not stop one long call
into C or a `__gc` function.

## `lesh.api` — the C ABI, one function per verb

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `lesh.api.<verb>` | the verb in `src/leshper/abi.h`, `src/ui/prompt/abi.h` or `src/runtime/abi.h`, `lesh_` dropped, arguments in the verb's order | the class of its caller | `LESH_ERR_INVAL` raises. Other negatives return `nil, name` (`"notfound"`, `"refused"`, `"superseded"`, `"recursion"`). `LESH_ERR_TOOSMALL` is retried inside and never returned. | available for the shell-state verbs (#276) and the keymap verbs (#259) below; the buffer and prompt verbs: no ticket |
| `option_get` | `lesh.api.option_get(name) -> boolean` or `nil, "notfound"` | config | raises for a non-string name | available |
| `option_name` | `lesh.api.option_name(index) -> string` or `nil, "notfound"`, 0-based, in `set -o` order | config | raises for a negative or non-number index | available |
| `option_set` | `lesh.api.option_set({ NAME = boolean, ... }, file, line) -> failed[, failures]` | config, one crossing | raises for a wrong type before the crossing | available |
| `var_get`, `env_get`, `alias_get` | `lesh.api.var_get(name) -> string` or `nil, "notfound"` | config | raises for a non-string name | available |
| `var_set`, `env_set` | `lesh.api.var_set({ NAME = string \| number \| false, ... }, file, line) -> failed[, failures]` | config, one crossing | raises for a wrong type before the crossing; per entry `"inval"` (bad name) or `"refused"` (readonly) | available |
| `alias_set` | `lesh.api.alias_set({ NAME = string \| false, ... }, file, line) -> failed[, failures]` | config, one crossing | raises for a wrong type before the crossing; per entry `"inval"` (empty or `=`) or `"notfound"` (removing what is not there) | available |
| `report` | `lesh.api.report(text)` writes `lesh: text` to stderr | config | raises for a non-string | available |
| `key_lookup`, `key_name` | `lesh.api.key_lookup(name) -> code`; `lesh.api.key_name(index) -> string`, 0-based | config | raises for a wrong type; `nil, "notfound"` past the end or for an unknown name | available |
| `action_id`, `keymap_id` | `lesh.api.action_id(name) -> id` | config | as above; `nil, "notfound"` with no line editor | available |
| `action_name`, `keymap_name` | `lesh.api.action_name(index) -> string`, 0-based | config | as above | available |
| `keymap_create` | `lesh.api.keymap_create(name, copy_of_id_or_0) -> id` | config | `nil, "notfound"` for an unknown `copy_of` | available |
| `keymap_bind` | `lesh.api.keymap_bind({ map, action, n, key1, ..., keyn, ... }, file, line) -> failed[, failures]`, action 0 unbinds | config, one crossing | raises for a malformed list before the crossing; per entry `"inval"` (a key that cannot be bound) or `"notfound"` | available |
| `action_register` | `lesh.api.action_register(name, fn, file, line, label) -> id` | config | raises for a bad name | available |
| `style_check` | `lesh.api.style_check({ [slot] = style, ... }) -> nil` or the first bad slot | config | raises for a non-table | available |
| `keyboard_protocol` | `lesh.api.keyboard_protocol() -> "kitty"`, `"legacy"` or `"unknown"` | config | none | available |
| `run` | `lesh.api.run(argv, opts)`, what `lesh.run` calls after checking | as `lesh.run` | none of its own | available |
| `timer_start`, `timer_stop` | `lesh.api.timer_start(ms, fn, file, line) -> id` or `nil, err`; `lesh.api.timer_stop(id)` | as `lesh.timer` | none of their own | available |
| `sleep`, `async`, `jit` | `lesh.sleep`, `lesh.async` and `lesh.jit` themselves | as those | as those | available |
| `job` | `lesh.api.job(argv, opts, file, line) -> job` or `nil, err`, what `lesh.job` calls after checking | as `lesh.job` | none of its own | available |
| `keymap_list` | `lesh.api.keymap_list(map_id) -> { { key, action, file, line }, ... }` or `nil, "notfound"` | config | raises for a non-number | available |
| `action_origin` | `lesh.api.action_origin(name) -> file, line`, nothing for an action Lua did not register | config | raises for a non-string | available |
| `hook_list` | `lesh.api.hook_list()`, what `lesh.hooks.list` returns | config | none | available |
| `builtin_register`, `reactor_register` | `lesh.api.builtin_register(name, fn, file, line, spec, usage, flags) -> generation` or `nil, "refused"` (`spec` a table or nil, `flags` 1 for `help = false`); `lesh.api.reactor_register(name, mask, fn, file, line, style_parts, priority) -> generation` or `nil, err`, `mask` a bitwise or of `LESH_EVENT_*` | config | as `lesh.builtin`, `lesh.reactor` | available |
| `reactor_wake`, `now` | `lesh.api.reactor_wake(name, generation) -> true` or `nil, "notfound"`, what a reactor handle's `:wake` calls; `lesh.api.now`, which is `lesh.now` | config | `reactor_wake` raises for a wrong argument type | available (#424) |
| `handle_close`, `handle_alive` | `lesh.api.handle_close(kind, key, generation) -> true` or `nil, "notfound"`; `lesh.api.handle_alive(kind, key, generation) -> boolean`. `kind` is 1 a hook, 2 a timer (`key` the id, no generation), 3 a builtin, 4 a reactor, 5 a completion provider (`key` the name). What every handle's `:close` and `:alive` call. | config | `handle_close` raises for an unknown kind or a wrong key type; `handle_alive` never raises | available |
| `builtin_spec` | `lesh.api.builtin_spec(name, spec, usage, flags, file, line)`: the spec of a command a `lesh.lazy` line declared (#422); `flags` 1 for `help = false`, 2 for a lazy line's | config | raises for a bad name or a non-table spec | available |
| `lazy_register` | `lesh.api.lazy_register(module, flat_keys, commands, event_ids, file, line, opts) -> nil` or the refused command name, what `lesh.lazy` calls after checking | config | raises for a non-table list | available |
| `plugins_register` | `lesh.api.plugins_register(list, file, line) -> nil` or what is wrong, with none registered; each entry `{ name, flat_keys, commands, event_ids, opts, start, when, labels }`, what `lesh.plugins` calls after checking (#540) | config | raises for a non-table list | available |
| `remember` | `lesh.api.remember(t, k, v)`: `t[k]` is about to be `v`, and a reload or a plugin's load that fails puts it back (#277, #540) | config | raises for a non-table `t` | available |
| `config_time` | `lesh.api.config_time() -> boolean`, whether a config is loading | config | none | available |
| `hook_event_id`, `hook_event_name` | `lesh.api.hook_event_id(name) -> id`; `lesh.api.hook_event_name(index) -> string`, 0-based | config | raises for a wrong type; `nil, "notfound"` for an unknown name or past the end | available |
| `hook_add`, `hook_remove` | `lesh.api.hook_add(event_id, fn, file, line) -> id` or `nil, err`; `lesh.api.hook_remove(id) -> true` or `nil, "notfound"` | config | raises for a wrong type | available |
| `action_reuse` | `lesh.api.action_reuse(file, line, label) -> name`: during a reload, the name a function bound at this line had before; nothing otherwise | config | raises for a wrong type | available |
| `keyboard_defer` | `lesh.api.keyboard_defer(text)`: a warning printed only if the terminal turns out to have the legacy keyboard protocol | config | raises for a non-string | available |
| `complete_provider` | `lesh.api.complete_provider(name, function_or_spec, file, line) -> generation` or `nil, err`, what `lesh.complete.provider` calls after checking | config | as `lesh.complete.provider` | available |
| `complete_source_name` | `lesh.api.complete_source_name(index) -> string`, 0-based: the words a spec's value may name a source by | config | raises for a negative or non-number index; `nil, "notfound"` past the end | available |
| `complete_set`, `complete_get` | `lesh.api.complete_set({ NAME = string \| boolean, ... }) -> nil` or the bad name and why; `lesh.api.complete_get(name) -> value` or `nil, "name"`. The popup's settings are dotted (`popup.row`). | config | raises for a wrong type | available |
| `terminal_set`, `terminal_get` | the same two for `lesh.terminal` | config | as above | available |
| `panel_set`, `panel_get` | `lesh.api.panel_set(panel, { { action, option, value }, ... }) -> nil` or the bad entry's index and why; `lesh.api.panel_get(panel, action, option) -> string` or `nil, why`. What `lesh.panels` calls. | config | raises for a wrong type | available |
| `prompt_module_register` | `lesh.api.prompt_module_register(name, fn, file, line) -> true` or `nil, "notfound"` with no line editor | config | raises for a name that is not snake_case | available |
| `prompt_module_name` | `lesh.api.prompt_module_name(index) -> string`, 0-based, in no order | config | raises for a negative or non-number index; `nil, "notfound"` past the end or with no line editor | available |
| `prompt_preset` | what `lesh.prompt.preset` calls with the name and `lesh.prompt.set`; not for other callers | config | as `lesh.prompt.preset` | available |
| `prompt_set` | what `lesh.prompt.set` calls with its own records; not for other callers | config | raises for a malformed record | available |
| `style_parse` | `lesh.api.style_parse(spec) -> fg, bg, attrs` or `nil, "inval"` | config | raises for a non-string | available |
| `theme_spec_check` | `lesh.api.theme_spec_check({ [role] = spec, ... }) -> nil` or the first bad role, the byte and `"syntax"` or `"cycle"` | config | raises for a non-table | available |
| `theme_kinds`, `theme_kinds_get` | `lesh.api.theme_kinds(kinds) -> nil` or the bad key and why; `lesh.api.theme_kinds_get() -> kinds` | config | raises for a non-table | available |
| `color_op`, `color_get` | `lesh.api.color_op(op, a, b, amount) -> "#rrggbb"` or `nil` and the bad argument's number; `lesh.api.color_get(role)`, which is `lesh.color.get` | config | raises for an unknown `op` or a non-string role | available |
| `chrome_check`, `chrome_get` | `lesh.api.chrome_check(text) -> nil` or the byte and why; `lesh.api.chrome_get(ui_text, own_text, component) -> chrome`, `component` 0 every panel, 1 the popup, 2 history, 3 directories | config | raises for a non-string | available |
| `wordchars_set`, `wordchars_get` | `lesh.api.wordchars_set(chars) -> nil` or why not; `lesh.api.wordchars_get() -> string` | config | none | available |
| `banner` | `lesh.api.banner(as_text)`: prints the banner, or with `true` returns it | as `lesh.banner` | none | available |

Offsets are 0-based bytes, as in the ABI. Out-parameters become return values:
`lesh.api.buffer_length(editor)` returns the length. A batch verb's per-entry
status array becomes `failed`, the count of entries that did not apply, and,
when it is not zero, a table from each such name to its status name. `file` and
`line` are the origin the shell records; leave them out for none. The layer
grows only by new verbs and never changes an existing one.

Each function is a `lua_CFunction` that calls its verb once. Strings reach the
verb as views of the Lua strings' own bytes, and the shell copies each one once,
into the entry that keeps it. Interpreted, as every chunk lesh loads is, this measured
7-8 times faster than an FFI call for a small verb (ADR-0013, "Two layers").

## Commands

| Name | Signature | Cost | Errors | Status |
|---|---|---|---|---|
| `leshper lua check` | `leshper lua check [file]` | runs once | Prints counts and warnings, applies nothing, runs no `lesh.cmd`. Exit 0 when clean, 1 with warnings, 2 on an error. | available |
| `leshper lua reload` | `leshper lua reload` | runs once | `lesh.reload()` from the shell. Prints nothing on success; warnings and the error go to stderr as at startup. Exit 0 reloaded, 1 reloaded with warnings, 2 not reloaded: the file raised (nothing it wrote stays), there is no init.lua, a config is loading, or the shell has no session config (a script, `lesh -c`). | available |
| `leshper lua types` | `leshper lua types [--luarc]` | runs once | Writes the API's definitions for lua-language-server and prints a line per file. `--luarc` also writes `.luarc.json` beside init.lua unless there is one. Exit 0 when the files are in place, 1 when one could not be written. See [Editor support](README.md#editor-support). | available |
| `leshper prompt` | `leshper prompt [theme]` | runs once | Lists the prompt themes, or prints one for the current folder. See [Prompt themes](#prompt-themes). Exit 0, or 1 for an unknown theme or a mistake in its file. | available |
| `leshper convert` | `leshper convert [file] [--stdout] [-o dir]` | runs once | Turns a zsh or sh config (`~/.zshrc` when none is named) into an init.lua and shell files, and reports every line by name. Writes over nothing. Exit 0 when done, 1 when the file cannot be read or parsed or a new one not written, 2 on a wrong option. See [Turning a .zshrc into Lua](README.md#turning-a-zshrc-into-lua). | available |

`leshper lua check` runs init.lua (or `file`) for real, against a scratch shell,
editor and prompt engine built the way a new interactive shell builds them, and
throws them away after. The live shell is not touched. Every setter runs its
usual checks, so the warnings are the ones startup would print. What would
reach outside the process is counted and not done: `lesh.cmd` returns 0,
`lesh.run` returns a successful result with no output, `lesh.job` returns
`nil, "not started (leshper lua check)"`, and a timer gets a handle that never
fires. No bytecode cache is written. Modules named by `lesh.lazy` are loaded
after a clean run, so their mistakes show too. A prompt module that is named and
that nothing registered by then is a warning. Output is one line of non-zero
counts, then one line per warning, then the error:

```
$ leshper lua check
init.lua: 2 theme slots, 9 aliases, 1 key, 1 prompt
```

It works in a script too (`lesh -c 'leshper lua check'`).
