# lesh - a mess of a shell

```
      ..               .x+=:.
x .d88"               z`    ^%    .uef^"
 5888R                   .   <k :d88E
 '888R        .u       .@8Ned8" `888E
888R     ud8888.   .@^%8888"   888E .z8k
888R   :888'8888. x88:  `)8b.  888E~?888L
  888R   d888 '88%" 8888N=*8888  888E  888E
  888R   8888.+"     %8"    R88  888E  888E
  888R   8888L        @8Wou 9%   888E  888E
 .888B . '8888c. .+ .888888P`    888E  888E
^*888%   "88888%   `   ^"F     m888N= 888>
   "%       "YP'                 `Y"   888
J88"
@%
:"
```

A POSIX shell, built from scratch in C++23 as a systems-craft exercise.

Allocation discipline, data layout, and latency are treated as correctness properties
rather than optimizations. POSIX conformance is the scoreboard that keeps that honest.
Nobody has to use lesh for it to have succeeded.

## Status

Early, and openly incomplete — but the language is there. The separate-stages front
end ([ADR-0002](docs/adr/0002-separate-stages-replace-single-pass-parser.md)) passes
**99.8% of the yash POSIX suite**: pipelines, compound commands, functions, all of
parameter and arithmetic expansion, field splitting, pathname expansion,
here-documents, redirections, traps and the POSIX builtins. The single-pass parser it
replaced has been deleted.

Interactive works too, on lesh's own line editor. `lesh -i` gets syntax
highlighting driven by the real lexer, autosuggestions from history, path
completion, rebindable keys (`bind`), and a prompt built from a template
(`prompt`, with `{path}`, `{git}`, `{status}`, `{time}` and the rest).
`set -o vi` and `set -o emacs` pick the keymap, and `set +o autosuggest` and
`set +o highlight` turn those features off. init.lua reaches the same settings
as `lesh.opt.vi`, `lesh.opt.autosuggest` and so on. History lives in
`$LESH_HISTDIR` (default `~/.local/share/lesh`), and `SAVEHIST` caps what is kept
on disk; `HISTFILE` is not read.

`!!`, `!$`, `!str`, `^old^new^` and the rest of history expansion work as in zsh.
Enter replaces them, prints the line it is about to run, and keeps that line in the
history; nothing changes while you type. Only a typed line is read this way, never a
script, `-c`, `eval`, a sourced file or init.lua. A `!` in single quotes, behind a
backslash or right before a closing double quote (`"done!"`) is a plain character,
and so is one in a comment. As in zsh, `$!` with something right behind it, `$!)` or
`$!|cat`, is taken for an event: write `${!}` there. `setopt histverify` puts the new line on the prompt first.
`unsetopt banghist` turns it all off.

`rm *` and `rm dir/*` typed at the prompt ask first: `sure you want to delete all 12
files in /tmp/x [yn]?`. `n`, Enter and Ctrl-C remove nothing and drop the rest of
the line. It asks in functions as well, and not in scripts, sourced files or subshells.
`setopt rmstarsilent` turns the question off.

A `.zshrc`'s key bindings carry over: `bindkey` takes zsh's key strings
(`^R`, `\e[A`, `\C-x`), keymap names (`main`, `viins`, `vicmd`, `isearch`) and
widget names, and maps each widget to a lesh action when the binding is made.
`bindkey -v` is `set -o vi`. `zle -N name func` makes a widget out of a shell
function. A zsh widget lesh has no action for is refused with a message, and the
key keeps its binding. `bind` accepts the same widget names.

`zle -N self-insert func`, or any other name of zsh's own, gives `func` that
widget's keys, and `zle .self-insert` in it is still the editor's own code. Under
an operator (`d`, `y`, `c`) the motion stays the editor's. lesh's Up and Down are
`up-line-or-search` and `down-line-or-search`, where zsh has `up-line-or-history`
and `down-line-or-history`: a function under those zsh names gets the keys too, as
long as you have not bound them yourself.

A widget calls another one with `zle name`, on the same line. The widgets zsh
runs by name run in lesh too: `zle-line-init`, `zle-line-finish`,
`zle-line-pre-redraw`, `zle-keymap-select` and `zle-history-line-set`. vi-mode,
zsh-vi-mode and zsh-autosuggestions work from their stock files.

A trap (`TRAPUSR1`, `trap '...' WINCH`) runs at once while the prompt waits. It can
read `$BUFFER`, not write it, and a `TRAPxxx` function that says `return 1` gives
the line up.

A key can also run a shell function mid-edit (`bind -x`). Inside it, `$BUFFER`,
`$LBUFFER`, `$RBUFFER` and `$CURSOR` read and write the line, and `leshper
accept-line` / `leshper reset-prompt` do what zsh's `zle accept-line` /
`zle reset-prompt` do. That is enough for the zsh widgets of atuin, fzf and
zoxide, in their stock shape:

```sh
# atuin: Ctrl-R opens its search; Enter puts the pick on the line and runs it,
# Tab only puts it there (needs `enter_accept = true` in atuin's config).
_atuin_search() {
  output=$(ATUIN_SHELL=zsh ATUIN_LOG=error ATUIN_QUERY=$BUFFER atuin search "$@" -i 3>&1 1>&2 2>&3)
  leshper reset-prompt
  if [ -n "$output" ]; then
    RBUFFER=''
    LBUFFER=$output
    case $LBUFFER in __atuin_accept__:*)
      LBUFFER=${LBUFFER#__atuin_accept__:}
      leshper accept-line;;
    esac
  fi
}
bind -x '<C-r>' _atuin_search

# fzf: append a picked file to the line.
_fzf_file() {
  LBUFFER="$LBUFFER$(fzf --height 40%)"
  leshper reset-prompt
}
bind -x '<C-t>' _fzf_file

# zoxide: jump to the best match for what is typed; the prompt follows.
_z_jump() { d=$(zoxide query -- $BUFFER) && cd "$d" && BUFFER='' && leshper reset-prompt; }
bind -x '<C-g>' _z_jump
```

The TUIs read the terminal from inside `$( )`, as they do in zsh: a command
substitution's child stays in the shell's process group, which is the
terminal's foreground group. The same rule lets `x=$(head -1)` at the prompt
read a typed line. Ctrl-C during a `$( )` ends the child and abandons the rest
of the line.

`tools/bind_x_e2e.py` runs these against the real tools on a pseudo-terminal,
with a throwaway home directory.

What does not work yet: **job control** — a stopped or backgrounded child is
reported and the terminal reclaimed, but there is no job table and no `fg`/`bg`.
Brace expansion and array/map variables went with the old shell; they return with
the curated zsh layer, on the new core.

## What it is aiming at

- **Full POSIX sh conformance** as the language floor, with a curated zsh-inspired
  layer on top admitted one feature at a time.
- **Its own line editor.** replxx was a stopgap and is gone; the replacement is in,
  written against the real lexer and the error-tolerant parser, and still growing.
- **A plugin API** in LuaJIT, over a flat C capability surface its FFI consumes directly.
- **One self-contained binary.** Everything vendored and statically linked; no runtime
  shared-library dependencies.

## Documentation

| Document | What it holds |
|---|---|
| [`CONTEXT.md`](CONTEXT.md) | The glossary. What the project's words mean, and which ones to avoid. |
| [Scope and architecture](docs/superpowers/specs/2026-08-20-lesh-scope-design.md) | Scope boundaries, binding constraints, subsystem contracts, verification strategy, roadmap. |
| [`docs/lua/`](docs/lua/README.md) | How to configure lesh: init.lua, the env file, and the [`path` builtin](docs/lua/README.md#the-path-builtin). |
| [`docs/adr/`](docs/adr/) | The decisions with teeth, and why they were made. |

Planned work lives on the issue tracker, not in this file. The current effort is
charted as a [wayfinder map](https://github.com/nanov/lesh/issues/1); its open child
issues are the decisions still to be made.

## Building

```sh
git submodule update --init --recursive
cmake -B build
cmake --build build -j8
./build/lesh
```

Tests: `./build/lesh_tests`

Linux: `tools/linux-check.sh` builds the sanitized debug preset and runs its
`ctest` in an Ubuntu 24.04 container with apt.llvm.org's clang and libc++
(needs Docker).

`ls -G` is a build flavour (`-DLESH_LS_G_FLAVOR=gnu|bsd`, default: the host
platform): GNU's `-G` drops the group column, BSD's turns colour on at a
terminal. `ls`'s usage text names the flavour a binary was built with, and
`CLICOLOR`/`CLICOLOR_FORCE` work in both.

## Reading

- [zsh prompt expansion](https://zsh.sourceforge.io/Doc/Release/Prompt-Expansion.html#Prompt-Expansion)
- [mastering-zsh on aliases](https://github.com/rothgar/mastering-zsh/blob/master/docs/helpers/aliases.md)
