# Configuring lesh with Lua

lesh embeds LuaJIT 2.1. An interactive shell runs your `init.lua` after your
shell rc, and the `lesh` table in it reaches the shell's options, variables,
environment, aliases, keymaps, hooks and prompt.

This page covers where files go, what runs when, how errors are reported and
what each kind of call costs. Every function, with its signature and status, is
in [reference.md](reference.md). The decisions behind both pages are in
[ADR-0013](../adr/0013-lua-api-guide.md), and the runtime itself in
[ADR-0012](../adr/0012-init-lua-and-the-luajit-runtime.md).

## Where files live

| Path | What |
|---|---|
| `$XDG_CONFIG_HOME/lesh/env` | What every lesh needs, scripts included, in shell code: PATH and exports. See [The env file](#the-env-file). |
| `$XDG_CONFIG_HOME/lesh/init.lua` | Your config. `~/.config/lesh/init.lua` when `XDG_CONFIG_HOME` is unset or not absolute. |
| `<config>/lua/` | Your modules. `require("git")` loads `<config>/lua/git.lua`, then `<config>/lua/git/init.lua`. Nothing else is searched: not the current directory, not C modules. |
| `$XDG_CACHE_HOME/lesh/luac/` | The bytecode cache, `~/.cache/lesh/luac/` by default. Safe to delete at any time. |

`<config>` is the directory holding init.lua. An `$XDG_*_HOME` counts only when
it is an absolute path.

The cache stores each chunk compiled, with its line numbers, and checks it
against the LuaJIT build and the source's size and modification time. A changed
file is recompiled on the next start. If the cache directory cannot be written,
files load from source and nothing is printed.

## Load order

1. `env`, if it exists. Every lesh reads it: a prompt, a script, `lesh -c` and
   piped input.
2. The shell rc: `$ENV` if set, otherwise `~/.leshrc`. Interactive shells only.
3. `init.lua`, if it exists. Interactive shells only.

`lesh -f` reads none of them.

When init.lua and the rc both exist, both run, init.lua last, so it wins over a line
left in `.leshrc`. A shell without an init.lua never starts Lua and pays one
`stat` for the check.

These two run before the first prompt, after lesh has taken the terminal. Keymaps,
actions and the prompt are already set up when they run, so either file can
change them.

## The env file

`~/.config/lesh/env` is shell code, and lesh's counterpart of zsh's `~/.zshenv`.
Programs that run `$SHELL -c` (editors, tmux, ssh, fzf) get their PATH from it:

```sh
path prepend ~/.local/bin
. "$HOME/.cargo/env"
export EDITOR=vim
[[ -o login ]] && ulimit -n 4096
```

Every script pays for what is in it, so keep it to what scripts need. Aliases,
the prompt and keys belong in `init.lua` or `~/.leshrc`. A key bound in `env` is
gone at the prompt, which makes its keymaps later.

- **Who reads it.** Every lesh in the lesh preset. Not `lesh --emulate sh`,
  `bash` or `zsh`, not a lesh started under such a name, and not `lesh -f`. A
  `( )`, a `$( )` and a pipeline do not read it again. There is no second file for
  login shells and none in `/etc`.
- **What stays.** Exports, variables, functions, aliases, options and traps, as if
  the script had set them itself. The last status, `$_`, `$0`, the arguments and
  `$LINENO` are the script's own. `set -e` and `set -n` end with the file, or a
  forgotten one would break every script.
- **A mistake** is printed with its file and line. A syntax error, a pattern
  without a match or a `${x?}` ends the file, a command that fails does not, and
  the shell starts either way. Only `exit` ends the shell. `lesh -f` starts one
  without the file, to repair it.
- **PATH.** Each lesh started inside another reads the file again. So lesh drops
  repeats from PATH once, right after the file, and keeps the first of each.
  Without an `env` file PATH is left alone.
- **A file that starts lesh**, or a script lesh runs, starts itself. The third one
  inside the other does not read it and says so. Start that lesh with `-f`.
- **What is no plain file** (a folder, a FIFO, a device) or cannot be read counts
  as absent, without a message. A lesh that runs with another user's rights
  (setuid) does not read it.
- **`XDG_CONFIG_HOME`** exported there moves `init.lua`, as `ZDOTDIR` in a
  `.zshenv` moves `.zshrc`.
- **`lesh.reload`** runs init.lua again and not this file. Open a new shell, or
  source it: `. ~/.config/lesh/env`.

## The path builtin

`path` edits PATH and takes paths apart. It is there in the lesh preset only. A
function or an alias named `path` is used instead of it, and the array `$path`
has nothing to do with it: a script written for zsh runs as before.

| Command | What it does |
|---|---|
| `path prepend DIR...` | Puts the folders at the front, in the order given. One that is in the list already moves there. |
| `path append DIR...` | Puts them at the end. One that is in the list already stays where it is. |
| `path remove DIR...` | Takes out every entry equal to one of them. |
| `path has DIR` | Status 0 when the folder is in the list, 1 when not. Prints nothing. |

- `-v NAME` edits another list with colons: `path append -v MANPATH ~/man`.
- A `~` at the start is your home folder, in quotes too.
- Entries are compared as text, so `/a` and `/a/` are two. Whether a folder
  exists is not checked. To add one only if it does:
  `path is -d ~/go/bin && path append ~/go/bin`.
- The variable is written as `PATH=...` writes it, and not at all when nothing
  changes.

The other subcommands work on the text of a path, or ask about the file. They have
the names and options of fish's `path`, and its statuses but for three:

| Command | Prints | Example |
|---|---|---|
| `basename` | The last part. `-E` leaves the extension out. | `path basename a/b.c` is `b.c` |
| `dirname` | All but the last part. | `path dirname a/b.c` is `a` |
| `extension` | The extension with its dot. | `path extension a/b.c` is `.c` |
| `change-extension EXT` | The path with another extension, or with none for `''`. | `path change-extension o b.c` is `b.o` |
| `normalize` | The path without `//`, `.` and `..`, as text. | `path normalize a//b/../c` is `a/c` |
| `resolve` | The absolute path without symbolic links. | `path resolve /bin/../etc` is `/private/etc` on macOS |
| `filter` | The paths that exist and match. | `path filter -d *` is the folders here |
| `is` | Nothing: status 0 when one of the paths matches. | `path is -x ~/bin/run` |
| `mtime` | When the file was changed, in seconds. `-R` is how long ago. | `path mtime -R notes.md` |
| `sort` | The paths in order, numbers by their value. `-r`, `-u`, `--key basename`. | `path sort f10 f9` is `f9`, `f10` |

- `filter` and `is` take `-f`, `-d`, `-l` (file, folder, link), `-r`, `-w`, `-x`
  (what you may do with it), `-t TYPE,...`, `-p PERMISSION,...`, `-v` for the paths
  that do not match and `--all` to ask whether all of them do.
- Without a path they read standard input, one path a line. `-z` reads and `-Z`
  writes paths that end in a NUL byte, and `-q` prints nothing.
- Options come before or after the paths. `--` ends them:
  `path basename -- "$file"`.
- The status is 0 when there was an answer, 1 when not, and 2 for a wrong use. An
  answer may be the path as it was: `path basename x` prints `x` with status 0,
  where fish has 1. The same goes for `dirname` and `normalize`. `normalize -q` is 0
  when a path would change.
- `path extension x` has no extension to give, so its status is 1. Under `set -e`
  write `e=$(path extension "$f") || :`.
- `$(path dirname "$file")` starts no process.

## Coming from zsh

lesh never reads `~/.zshrc` or the other zsh files by itself. There are three
ways to have it run yours, oh-my-zsh and all:

| Where | What to write | When |
|---|---|---|
| `init.lua` | `lesh.source("~/.zshrc")` | You move over and want your lesh settings in Lua. |
| `~/.leshrc` | `. ~/.zshrc` | You keep everything in shell code. |
| a terminal | `ENV=~/.zshrc lesh` | You want to try it once and change no file. |

Your `~/.zshenv` is not read either: put `. ~/.zshenv` into `~/.config/lesh/env`.

All three run the file as `. ~/.zshrc` does: its aliases, functions, options and
variables stay. `$ZSH_VERSION` is `5.9` in lesh, so code that tests for zsh takes
its zsh branch. A line only lesh should run can test `$LESH_VERSION`:

```sh
[ -n "$LESH_VERSION" ] && alias reload='leshper lua reload'
```

### Turning a .zshrc into Lua

`leshper convert` does it for one file. It reads the file and runs none of it:

```
leshper convert [FILE] [--stdout] [-o DIR]
```

Without `FILE` it reads `~/.zshrc` and says so. It writes `init.lua`, and
`init.zsh` for longer shell code, into lesh's config directory or into `DIR`.
`--stdout` prints the files instead and writes none; the report then goes to
standard error.

Aliases, exports and plain variables, `PATH` edits, options, key bindings and
prompts become Lua. A line becomes Lua only where the Lua does exactly the same.
Functions, `if` and loops, `source`, `eval`, plugin managers, global and suffix
aliases, `zstyle`, and values the shell works out (`$(...)`, `${x:-y}`) stay as
they are.

The order of the file is kept, because a line may depend on the one before it.
Up to five lines of shell code stand in `init.lua` itself, in `lesh.cmd`. Longer
runs, and those with a function, go into a shell file that `init.lua` runs in
their place; there can be several:

```lua
lesh.env.EDITOR = "vim"
lesh.cmd [[
zstyle ':completion:*' menu select
alias -g G='| grep'
]]

-- ~/.zshrc, lines 4-9
if not lesh.source("~/.config/lesh/init.1.zsh") then return end

lesh.alias.ll = "ls -la"
```

An error such as a pattern without a match ends a `.zshrc`. `lesh.source` tells
`init.lua` about it and `lesh.cmd` does not, so a short run that could have such
an error goes into a file too, unless it is the last one.

After a line that can end the file early (`return`) or that changes how later
lines are read (`emulate sh`, `setopt rcquotes`), all the rest goes into one
shell file.

oh-my-zsh stays: the line that loads it is kept, with its plugins, so no alias pack
of lesh's is turned on beside it. If lesh has [packs](#alias-packs) for some of the
plugins, a comment before that line shows the `lesh.plugins{ ... }` that can take its
place, and the report says which other plugins lesh has built in.

A line that only loads zsh-abbr becomes `lesh.abbr{ ... }`. The abbreviations come from the
file zsh-abbr keeps them in, which is read and not changed, and the report names it. If
the line does more, they stand before it in a comment. A name of several words, such as
`git co`, is left out, and the report lists it.

The report has a line for each command of the original: converted, passed
through or dropped, and why. It names variables, aliases and options and never
prints a value. The new files are readable by you alone.

Everything goes to the prompt's files, `PATH` and exports too. Scripts and
`lesh -c` do not read those: copy what they need into [`env`](#the-env-file).

No file is written over. If you have an `init.lua`, the conversion is called
`converted.lua`; to use it, replace the line that sources your `.zshrc` with
`dofile("/path/to/converted.lua")`, as the report tells you.

It refuses a file it cannot parse, and one that asks for its own name or line at
the top level (`$0`, `${(%):-%x}`, `$LINENO`), because a converted file has another
name. It takes for granted that the files yours sources do not redefine `alias`,
`export`, `setopt`, `bindkey` or another builtin, do not change `IFS`, and do not
make a variable readonly or an array that yours then sets as plain text.

## Errors

lesh sorts failures by their cause.

**Your mistake raises an error.** A value of the wrong type, a name lesh cannot
accept, a function used where it is not allowed. The error carries the file and
line of your call, and lesh prints one line:

```
lesh: init.lua:14: lesh.opt: pipefail: value must be a boolean, not string
```

The rest of that file does not run. The shell starts anyway, with whatever ran
before the error applied. Wrap a section in `pcall` if you want the rest of the
file to run past it.

**The environment's failure returns `nil, err`.** A job that could not start or
timed out, a file that is missing, a limit reached. Your code decides what to
do:

```lua
local job, err = lesh.job({ "git", "fetch" }, { timeout = 5 })
if not job then print("fetch: " .. err) end
```

**An unknown option or setting name warns, and loading continues.**
The statement is skipped and the rest of the file runs, so one init.lua works on
an older lesh that lacks a newer option:

```
lesh: init.lua:9: unknown option 'noclober' (did you mean 'noclobber'?)
```

A wrong type always raises, and in a table form it raises before any entry
applies.

**A hook that errors is reported once.** Later errors from the same handler are
counted, not printed, and the handler stays subscribed. A failing handler never
stops the shell or the other handlers.

## What things cost

Four rules shape the API, and they exist to keep startup and typing fast.

**Config is data.** A setter writes into the same native table the
corresponding builtin writes: `lesh.opt` into the table `set -o` uses,
`lesh.alias` into the alias table. Once init.lua returns, the shell runs
as if a builtin had made those changes. No Lua runs while you type, unless
you bind a Lua function to a key.

**One crossing per table.** Each call from Lua into the shell's native code is
a crossing, and in interpreted code a crossing is the expensive part. The table
form of a setter is one crossing for the whole table:

```lua
lesh.opt.noclobber = true                         -- one crossing
lesh.opt{ noclobber = true, pipefail = true }     -- also one crossing
```

Prefer the table form when you set several values. Prefer `lesh.alias{}` to
`lesh.cmd("alias ...")`: `lesh.cmd` runs its text through the shell parser.
With table forms, a 1,800-line config adds about 0.55 ms to an interactive
start, against 1.55 ms for the same settings in `.leshrc`
(`tools/lua_vs_rc_bench.py`, #276).

**Nothing subscribed costs nothing.** The shell checks a flag before it builds
an event for `precmd`, `preexec`, `chpwd`, `exit`, `term_caps`,
`color_scheme` or `focus`, and enters Lua only when a handler exists. `lesh.*` submodules are built the first time you touch them. A
plugin can wait for its first key, command or event before it loads at all
(`lesh.lazy`).

**Never block the loop.** One thread runs the editor and the shell. A Lua call
that waits freezes the terminal, so there is no blocking `wait` or `sleep`, and
`os.execute`, `io.popen`, `os.exit` and reading stdin raise with what to use
instead. Work that waits runs in a coroutine, which yields back to the loop and
is resumed when its program, job or timer has news. A Lua-bound key that holds
the line past 100 ms prints one warning naming it
(`LESH_KEY_BLOCK_WARN_MS`, 0 turns it off).

Running something from Lua:

| To run | and wait for the result | and get a handle back |
|---|---|---|
| a program | `lesh.run(argv, opts)` | `lesh.job(argv, opts)` |
| shell code | `lesh.cmd(source)` | `lesh.cmd.start(source)` (planned, #280) |

`lesh.run` called from a key binding suspends the binding, not the editor: you
keep typing while the program runs, and the binding resumes with the result.
`lesh.cmd` runs shell code in the shell itself and waits. From a binding the
editor steps aside for it, as for a `bind -x` function, and the binding resumes
with its status.

### Cost classes

Every function in the reference has one of these classes.

| Class | When it runs | What it may do |
|---|---|---|
| **config-time** | While init.lua and the modules it requires load, or during a reload. | lesh copies only what it stores: one allocation per stored value at most, none for the call itself. Each table form is one crossing. It all counts against startup. |
| **per-command** | Once per command line you run: hooks, Lua builtins, `lesh.cmd`, starting a job. | lesh allocates nothing on its side once warm, beyond what the command stores. Must not block. |
| **per-prompt** | Once per prompt render or prompt tick. | lesh allocates nothing on its side once warm. No fork, no blocking I/O. The result is cached for that render. |
| **per-keystroke** | Once per key or buffer change: a Lua function bound to a key, buffer views, reactors, completion providers, timer and job callbacks. | lesh allocates nothing on its side of the call. Arguments are borrowed views. Keep your own code short. |

lesh keeps allocations to a minimum in every class: strings cross as views of
your Lua strings and are copied once, into the place that keeps them; a table
form reserves room for all its entries at once; and each hook reuses one event
table, so copy a field if you want to keep it after the handler returns. The
rules and the tests that enforce them are in ADR-0013.

**Borrowed views.** A per-keystroke callback receives the buffer as a view, not
a string. Reading through it allocates nothing:

```lua
lesh.action{
  name = "sudo_toggle",
  desc = "Add or remove sudo at the start of the line",
  run = function(buf)
    if buf:has_prefix("sudo ") then   -- no allocation
      buf:replace(1, 5, "")
    else
      buf:replace(1, 0, "sudo ")      -- an empty range inserts
    end
  end,
}
```

`buf:text()` and `buf:sub(i, j)` copy into a Lua string when you need one. A
view is valid only until your function returns. Keep the string, not the view.

### Timers

`lesh.timer(ms, fn)` repeats. A timer that missed ticks, because a command was
running or the loop was busy, fires once when it can, with the number it missed
in its event table. It does not catch up. At most 256 timers can be live at
once. Past that `lesh.timer` returns `nil, err`. The cap exists to catch a
plugin that starts a timer per prompt and never stops it.

### The JIT

Loading your config is interpreted, because compiling code that runs once costs
more than it saves. After that LuaJIT compiles what is hot in your callbacks and
in the functions they call; the fuzzy scorer in ADR-0013 runs 15 times faster
that way. You do not have to mark anything. `jit.off(fn)` keeps a function
interpreted, and `lesh.jit(fn)` compiles one while the config still loads. Ctrl-C
stops a loop either way.

## Two layers

`lesh.*` is the layer to use. `lesh.api.*` sits under it and binds the C ABI
one function per verb (`lesh_buffer_read` is `lesh.api.buffer_read`), with the
ABI's 0-based byte offsets and status codes. `lesh.api` is for plugin authors
who need a verb before `lesh.*` wraps it. It changes only by growing. `lesh.*`
uses Lua's 1-based indices and tables, and its shape is versioned by
`lesh.version.api`.

## A worked init.lua

```lua
-- ~/.config/lesh/init.lua

-- options and variables ---------------------------------------------------
lesh.opt.noclobber = true
lesh.opt.pipefail = true
lesh.env.EDITOR = "nvim"            -- export EDITOR=nvim
lesh.var.LESH_COLOR_SUGGESTION = "#6c7086"
if lesh.version.api >= 2 then
  -- a feature added after api 1
end
lesh.cmd("bind '<C-u>' kill_line")

-- table forms and aliases (#276) -----------------------------------------
lesh.opt{ noclobber = true, pipefail = true }
lesh.env{ EDITOR = "nvim", PAGER = "less -R" }
lesh.alias{
  ll = "ls -l",
  gs = "git status --short",
}

-- #259: actions and keys -------------------------------------------------
lesh.action{
  name = "insert_date",
  desc = "Insert today's date at the cursor",
  run = function(buf) buf:insert(os.date("%Y-%m-%d")) end,
}
lesh.keymap{
  emacs = {
    ["ctrl+x d"] = "insert_date",
    ["alt+g"] = function(buf) buf:set("git status") end,
  },
}
lesh.theme.set("command.unknown", "red.bold")

-- #260: hooks, builtins and the prompt ------------------------------------
local timing = lesh.on("precmd", function(ev)
  if ev.duration_ms > 5000 then
    io.stderr:write(("took %.1fs\n"):format(ev.duration_ms / 1000))
  end
end)
-- timing:close() unsubscribes; every handle has :close() and :alive().

lesh.builtin("mkcd", function(argv)
  if not argv[2] then return 2 end
  lesh.var._mkcd = argv[2]          -- pass data as a variable, never by quoting
  return lesh.cmd('mkdir -p -- "$_mkcd" && cd -- "$_mkcd"')
end)

-- The prompt, in either form; both lines set the same prompt (keep one).
local P, S = lesh.prompt, lesh.styles
P.set("{path:cyan.bold}( {literal:magenta.bold::\u{e0a0}} {git:magenta.bold}) {char:blue.bold:» #} ",
      "{literal:red::\\\\} ")
P.set(
  P(P.path(S(S.cyan, S.bold)),
    P.group(" ", P.literal("\u{e0a0}", S(S.magenta, S.bold)), " ", P.git(S(S.magenta, S.bold))),
    " ", P.char("»", "#", S(S.blue, S.bold)), " "),
  P(P.literal("\\", S.red), " "))

-- #261: async --------------------------------------------------------------
lesh.on("chpwd", function(ev)
  lesh.job({ "git", "-C", ev.new, "fetch", "--quiet" }, {
    detach = true,      -- outlive the hook; without it the fetch stops when the hook returns
    timeout = 10,
    on_exit = function(res)
      lesh.var.FETCH_STATUS = res.code   -- a prompt module can show it
    end,
  })
end)

-- Load a plugin on its first key or command ----------------------------
lesh.lazy{ module = "fzf_widgets", keys = { "ctrl+t" }, commands = { "fcd" } }

-- Modules in <config>/lua/
require("prompt")
```

### The prompt: a template or typed values

`lesh.prompt.set` takes either form, and the example above sets the same prompt
both ways. A **template** is the `prompt` builtin's language in a string, the
same text `.leshrc` would hold. **Typed values** are the prompt built from
`lesh.prompt` and `lesh.styles` values. The engine builds the same program from
both, so a prompt renders in the same time whichever form set it. What differs
is the cost of setting it, which is paid once per `set` at config time:

| | Template | Typed values |
|---|---|---|
| Render | the same program | the same program |
| One set, in-process (JIT off) | about 0.6 µs | about 3.1 µs |
| One set, at shell start | about 1.1 µs | about 3.6 µs |
| Lua allocations per set | none | none once warm |
| lesh's allocations per set | 11, the template's scan and the program | 6, the program |

The figures are for the example's prompt on the release binary, measured with
`lesh_bench prompt` and `tools/lua_vs_rc_bench.py --prompt` (1,000 sets each;
the same prompt from `.leshrc` costs about 3.1 µs a set at shell start). A
typed value is checked where you build it, so a bad style or argument raises
at your line rather than at `set`; a template is checked by `set`. A typed
value other than a module with no options or a plain string is valid until the
next `set` in its coroutine (see `lesh.prompt` in the reference).

### A prompt theme by name

lesh ships six prompts. This picks one:

```lua
lesh.prompt.preset("robbyrussell")
```

`leshper prompt` lists them, and `leshper prompt bira` prints one as it looks in
the current folder, without changing yours. `lesh` is the default, the prompt you
have without a configuration.

A theme of your own is a file in `~/.config/lesh/prompts/` that returns what
`lesh.prompt.set` takes. This is `~/.config/lesh/prompts/mine.lua`:

```lua
return "{path:cyan.bold:short}( {git:magenta}) {char:green:> #} ", "> "
```

`lesh.prompt.preset("mine")` sets it. If your file has the name of a theme lesh
ships, yours is used. The [reference](reference.md#prompt-themes) lists the
themes and what each one costs.

### Uncommitted changes, a failure, who and where

```lua
lesh.prompt.set("{user:cyan:ssh::@}{host:cyan:ssh:: }{path:cyan:short}"
  .. "( {git:magenta}{git_dirty:red:✗: }{git_ahead:green:: ↑}{git_behind:yellow:: ↓})"
  .. " {char:green/red:❯ #} ")
```

`git_dirty` shows `✗` when something is not committed, and the arrows count the commits
to push and to pull. git is asked behind the prompt, so Enter never waits for it.
`green/red` is green after a success and red after a failure. `user` and `host` with the
type `ssh` show only over ssh. The [reference](reference.md#leshprompt) has the details.

### Something on the right

```lua
lesh.prompt.set("{path:cyan}> {right}{status:red::: ↵ }{time}")
```

What follows `{right}` stands at the right edge and makes room when your text comes
near it. With `{right::transient}` it goes from the line when you press Enter. In a
`.zshrc`, `RPROMPT` does the same for a prompt of zsh's. The
[reference](reference.md#leshprompt) has the rules.

Check a config without applying it. Nothing reaches the running shell, and
`lesh.cmd`, `lesh.run`, jobs and timers are counted, not run:

```
$ leshper lua check
init.lua: 4 options, 2 env, 2 aliases, 2 keys, 1 action, 2 hooks, 1 builtin, 1 lesh.cmd (not run)
init.lua:9: unknown option 'noclober' (did you mean 'noclobber'?)
```

## Abbreviations

```lua
lesh.abbr{
  gco = "git checkout",
  L = { "| less", position = "anywhere" },
}
```

Type `gco` and a space, and the line says `git checkout `. An alias would stay `gco` in the
line and in the history; an abbreviation is the long form in both. Ctrl-Space types the
space without expanding. The [reference](reference.md#leshabbr-abbreviations) has the
rules, and the `abbr` builtin for shell files.

## Alias packs

lesh ships the short names oh-my-zsh users have in their fingers, in packs:

```lua
lesh.plugins{ "git", "docker" }
```

Coming from oh-my-zsh, this is what replaces `plugins=(git docker)` for the aliases.

Now `gst` is `git status` and `dps` is `docker ps`. To leave single ones out, name
them:

```lua
lesh.plugins{ "docker", git = { except = { "g" } } }
```

There are `brew`, `docker`, `docker-compose`, `git`, `kubectl` and `npm`.
`leshper plugins` lists them, and `leshper plugins git` shows every alias of one.
Your own alias or function of a name always wins, wherever it stands in the file.
Turning packs on makes no alias, so it costs next to nothing at startup. The
[reference](reference.md#leshplugins-alias-packs) has the rules and all the names.

## Your own plugins

A plugin of your own is a Lua file in `~/.config/lesh/lua/plugins/`. Its line in
init.lua says when to load it:

```lua
lesh.plugins{
  "git",                                   -- a pack of lesh
  dash  = { keys = { "ctrl+t" } },         -- lua/plugins/dash.lua
  jump  = { commands = { "j" } },
  tidy  = { events = { "chpwd" } },
  clock = { start = true },                -- at startup, such as a prompt part
}
```

Until you press Ctrl-T, lesh does not look at `dash.lua`. The first press loads it and
runs what it bound. This is the whole file, for a key that types today's date:

```lua
-- ~/.config/lesh/lua/plugins/dash.lua
local dash = {}

function dash.setup(opts)
  lesh.keymap.set("emacs", "ctrl+t", function(buf)
    buf:insert(os.date(opts.format or "%Y-%m-%d"))
  end)
end

return dash
```

`dash = { keys = { "ctrl+t" }, opts = { format = "%d.%m." } }` gives it another format.
lesh calls `setup` whenever the file returns a table that has one, with `opts` or, without
any, with an empty table. A file without `setup` can call `lesh.keymap.set` and the rest
directly.

If the file has a mistake, lesh prints it in one line and takes back what the file had
set until then. Correct the file and press the key again; there is nothing to restart.
`leshper plugins` lists your plugins below lesh's and shows which are loaded, and
`leshper lua check` finds a missing file or a plugin that never binds its key. The
[reference](reference.md#leshplugins-your-own) has the rules. lesh downloads nothing and
keeps no versions: the files are yours.

## Reloading

`leshper lua reload`, or `lesh.reload()` from Lua, runs init.lua again and
applies its result only if the whole file finishes. If it raises, the shell
keeps the config it had and the error names the file and line. On the first
start there is nothing to keep, so whatever ran before an error stays applied.

A reload runs in the same Lua state and adds to what is there: a setting the
new file no longer makes stays until you restart (an alias pack does not: the
packs on are those the new file names), and a module you `require`d
is not run again unless you clear `package.loaded` for it first. Your own plugins start
afresh: what a plugin's file bound and registered goes, and the file is read again when it
is next needed. `lesh.cmd` is
the exception to the rollback: it runs as the file runs, and what it did stays.
The reference lists what a reload matches across loads, so that hooks and
timers are not doubled.

## Finding what set what

Every binding, action, hook and timer remembers the file and line that created
it (#276 records it). `lesh.keymap.list()`, `lesh.action.list()` and
`lesh.hooks.list()` return it with each entry.

## Editor support

lesh ships type definitions for [lua-language-server](https://luals.github.io),
so an editor can complete the API, show its docs and flag mistakes:

```
$ leshper lua types --luarc
/home/you/.local/share/lesh/types/lesh.lua: written
/home/you/.local/share/lesh/types/sound.lua: written
/home/you/.config/lesh/.luarc.json: written
```

The definitions go to `$XDG_DATA_HOME/lesh/types/`, `~/.local/share/lesh/types/`
by default. Run `leshper lua types` again after an upgrade. It rewrites a file
only when its content changed.

`--luarc` also writes a `.luarc.json` beside init.lua, which tells the server
where the definitions are. If you have one already, lesh leaves it as it is and
prints what it needs:

```json
{
  "runtime.version": "LuaJIT",
  "runtime.builtin": { "io": "disable", "os": "disable" },
  "workspace.library": ["~/.local/share/lesh/types"],
  "diagnostics.globals": ["lesh"]
}
```

`runtime.builtin` turns off the server's own `io` and `os`. lesh has its own,
without the calls that would block the shell, and with the server's in place
`os.execute` would look fine.

**Neovim.** With `lua_ls` set up (from nvim-lspconfig, or
`vim.lsp.enable("lua_ls")`), open init.lua. `.luarc.json` makes the config
directory the project root, so the settings apply there and not to your other
Lua projects.

**VS Code.** Install the Lua extension (`sumneko.lua`) and open the config
directory as a folder: `code ~/.config/lesh`. A single file opened on its own
does not read `.luarc.json`.

The server does not check a value assigned through a global's path, so
`lesh.opt.noclobber = "yes"` passes. `lesh.opt{ noclobber = "yes" }` is flagged.
`leshper lua check` catches both.
