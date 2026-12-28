# oh-my-zsh, built into lesh: what is there and what is missing

For #418. Compared: oh-my-zsh at commit 85eb471 (2026-12-22), read and not run,
and lesh at 8ff76557, tried on a terminal with an empty home folder.

The rules this follows: lesh's own code, nothing copied; nothing runs or loads
until it is used; a plugin the user loads wins over what lesh has. The last one
needs no work for commands and keys: a function or an alias is found before a
builtin, and a later `bindkey` replaces a default key.

The tables show lesh before this work. The first three points of the order are
built since: the keys and the two word widgets, `take` and `extract`, and the
sudo action.

Sizes: **S** is up to a day, **M** a few days, **L** a week or more. "Free" in
the last column means it needs no new Lua function and no new setting.

## The lib files

| File | What it gives | lesh has | Missing | Size | Free? |
|---|---|---|---|---|---|
| `directories` | `auto_cd`, `auto_pushd`, `pushd_ignore_dups`, `pushdminus` | all four on by default in an interactive shell | | | |
| | `...` to `......`, `-`, `1` to `9`, `md`, `rd`, `d`, `l`, `ll`, `la`, `lsa` | the parts they stand on: global aliases, `cd -N`, `dirs -v` | the aliases. A default alias shows in `alias` and can hide a program of that name | S | no: default names need an OK |
| `key-bindings` | Home, End, Delete, Up and Down by prefix, Ctrl-R, `C-x C-e` | `src/leshper/keymap.cpp`, `src/ui/session.cpp` | | | |
| | Ctrl-Left/Right, Ctrl-Delete, PageUp/Down, Shift-Tab | the actions, on no key | the keys: Ctrl-Left/Right did nothing | S | yes |
| | Esc-m `copy-prev-shell-word`, Esc-w `kill-region`, zsh's own Alt-. `insert-last-word` | nothing; `bindkey` names the widget and refuses | the two word widgets (S); a mark and region widgets for emacs mode (M) | S, M | yes |
| | Esc-l runs `ls` | `bindkey -s`; Alt-l is `down_case_word`, as in zsh | nothing worth a default | | |
| | Space as `magic-space` | binds, and types a space | **history expansion in the line editor**: `!!`, `!$` and `!:s` are left as they are there. The code is in `src/runtime/history_expand.cpp` (#347), and only a shell without the line editor calls it | M | yes |
| `history` | 50,000 entries, dates, one history for all shells, duplicates and lines that begin with a space | `src/ui/history/`, on by default; `history` and `fc` with `-i -E -f -t` (`src/runtime/builtin_history.cpp`) | `HIST_STAMPS` (`history -i` does it), `history -c`; `hist_verify` has nothing to do without history expansion | S | yes |
| `completion` | menu, either case, matches in the middle of a word, colours | `src/ui/completion*.cpp`, `lesh.complete`; `case = "smart"`, `fuzzy` and `menu = "select"` are the defaults | `-` and `_` as one letter, the waiting dots (lesh does not block, so not needed) | S | no: it needs a value for `case` |
| `theme-and-appearance` | colour for `ls` and `diff`, `LS_COLORS` | lesh's `ls` and completion read `LS_COLORS` and `LSCOLORS`; `colors` is one of lesh's own functions | colour is off until asked: `ls` at a prompt is plain | S | no: a default changes |
| `grep` | `--color=auto`, leaves out `.git` and the like | `src/leshnici/coreutils/grep/` | the default, as above | S | no |
| `git` | `git_prompt_info`, `git_prompt_status`, `git_current_branch` and more, for themes | the `git` prompt module, off the prompt's path (`src/leshnici/prompt/`) | the module shows the branch only. Changed files, ahead/behind, stash and a merge in progress are missing (M) | M | partly: showing more needs a type for `{git}` |
| `functions`, `clipboard` | `take`, `open_command`, `omz_urlencode`, `clipcopy`, `clippaste` | OSC 52 (`src/ui/clipboard.h`, `lesh.term.clipboard`) | `take` (S); `clipcopy` and `clippaste` (S) | S | yes |
| `misc` | URL quoting while typing, `PAGER=less`, `LESS=-R`, alias `_` | URL quoting when a config asks for it (`src/runtime/url_quote.cpp`) | default values for `PAGER` and `LESS` | S | no: they reach every program |

## The plugins

| Plugin | What it gives | lesh has | Missing | Size | Free? |
|---|---|---|---|---|---|
| `git` | about 210 aliases, and functions such as `git_main_branch` and `ggpnp` | completion of branches, tags, stashes, changed files and options (`src/ui/git_*.cpp`) | the aliases and about 15 functions | M | no: see "Alias packs" |
| `docker` | 41 aliases, completion | containers and images (`src/ui/docker_names.cpp`) | the aliases | S | no |
| `kubectl` | 126 aliases, completion | `kubectl`'s own bash or fish completion file, options from its manual page | the aliases; names of pods and namespaces, which need the server | S, M | no |
| `npm` | 19 aliases, F2 F2 switches `install` and `uninstall` | scripts of `package.json` (`src/ui/project_completion.cpp`) | the aliases | S | no |
| `brew` | 36 aliases, `brew shellenv` at start | completion files in brew's folders are found | the aliases. `shellenv` belongs in the environment file (#355) | S | no |
| `z` | jump to a folder you use | `z`, `zi` (`src/leshnici/jump/z.cpp`), `directory_picker` | | | |
| `sudo` | Esc Esc puts `sudo` before the line or takes it away | can be written in Lua as below | the full rule: an empty line takes the last command, `$EDITOR file` becomes `sudo -e file` and back | S | yes, as an action without a key |
| `extract` | `extract` and `x` unpack any archive into a folder of its own | nothing | the command | S | yes |
| `history` | `h`, `hl`, `hs`, `hsi` | Ctrl-R searches better than `hs` | four aliases | S | no |
| `colored-man-pages` | colour in `man` | nothing | seven `LESS_TERMCAP_*` values, for `man` alone | S | no: it changes how `man` looks |
| `command-not-found` | which package has the command | the function `command_not_found_handler` runs (`src/runtime/executor.cpp`) | asking brew, apt or dnf (#384) | S | a default needs an OK: it starts a program |
| `copypath`, `copyfile`, `copybuffer` | a path, a file or the line to the clipboard | the line: action `copy_to_clipboard`, no key | the two commands | S | yes |
| `dirhistory` | Alt-Left/Right go back and forward, Alt-Up to the parent | `cd -N`, and a picker of visited folders | a list of places to go back to, and four keys. Alt-Right is `forward-word` in lesh and should stay | M | yes, as actions without keys |
| `web-search` | `google words` opens the browser; 36 sites | nothing | one command with a table of sites | S | no: many new names |
| `macos` | `ofd`, `cdf`, `pfd`, `tab`, `quick-look`, `rmdsstore` and others | nothing | `ofd`, `pfd` and `cdf` are used most; `tab` and `split` drive one terminal each | S, M | no: new names |
| `vi-mode` | vi keys, a mode sign, the cursor's shape | `set -o vi` (`src/leshper/vi.cpp`), prompt module `mode`, the cursor's shape with `lesh.terminal{ cursor = true }` | | | |
| `fzf` | Ctrl-T files, Ctrl-R history, Alt-C folders | Ctrl-R (`src/ui/history_picker.cpp`), `directory_picker` | a picker for files (M). `eval "$(fzf --zsh)"` is meant to keep working | M | yes, as an action without a key |
| `zsh-autosuggestions` | the grey suggestion | `src/ui/reactors.cpp`, on by default | | | |
| `zsh-syntax-highlighting` | colour as you type | `src/ui/reactors.cpp`, on by default | the `brackets` and `pattern` highlighters | M | brackets yes, patterns no |

## The themes

All five work today as zsh prompts, `PROMPT` and `RPROMPT` with `prompt_subst`.
Each `$( )` in them runs at every prompt, though. The table is about lesh's
own prompt, which draws git's part when it is ready and never waits for it.

| Theme | Looks like | lesh's prompt cannot yet |
|---|---|---|
| `robbyrussell` | `➜  dir git:(main) ✗` | show `✗` for changed files; colour the arrow by the last status |
| `agnoster` | coloured blocks with arrows between them | change a block's colour with its state; leave the arrow out with its block |
| `af-magic` | a dashed line, folder, git, `»`; the status at the right | a line as wide as the terminal; a right prompt |
| `bira` | two lines, `user@host folder ‹branch›`, status at the right | user and host as modules; a right prompt; changed files |
| `ys` | `# user @ host in folder on git:main x [12:00:00] C:1` | user and host; changed files |

So four things cover all five: git's state, user and host, a style that follows
the last status, and a right prompt. Size M together. Ready themes by name come
after them.

## The order

Most use for the least work first.

1. **The missing keys and the two word widgets** (S, free). Ctrl-Left/Right is
   used all day and did nothing. Built.
2. **`take` and `extract`** (S, free). Built.
3. **The `sudo` action** (S, free, no key by default). Built.
4. `copypath`, `copyfile`, `clipcopy`, `clippaste` (S, free). Built.
5. History expansion in the line editor: `!!`, `!$`, `!:s`, then `magic-space`
   and `hist_verify` (M, free: #347 wrote the expansion, the editor has to call
   it). The largest gap in daily use; `sudo !!` is what people know.
6. Git's state, user and host in lesh's prompt (M).
7. Alias packs: git first, then docker, kubectl, npm, brew (M, needs the shape).
8. Default aliases, colour for `ls` and `grep`, coloured manual pages (S, each
   needs a yes or a no).
9. Themes by name (S once 6 is there, needs the shape).
10. Going back and forward through folders; a file picker (M each, free).
11. Suggestions for a command that is not found (S, #384).
12. Web search and the macOS commands (S).

## What a user can write today

Each line was tried in lesh at 8ff76557, but for the one that says otherwise.

```lua
-- lib/directories
lesh.alias{ md = "mkdir -p", rd = "rmdir", d = "dirs -v", l = "ls -lah", ll = "ls -lh" }
lesh.cmd[[alias -g ...=../..]]
lesh.cmd[[alias -- -='cd -']]
for i = 1, 9 do lesh.alias[tostring(i)] = "cd -" .. i end

-- colour
lesh.alias{ ls = "ls --color=auto", grep = "grep --color=auto" }

-- lib/functions; no longer needed, `take` is built in
lesh.cmd[[take() { mkdir -p -- "$@" && cd -- "${@[-1]}" }]]

-- keys
lesh.keymap.set("emacs", "ctrl+o", "copy_to_clipboard")
lesh.keymap.set("emacs", "alt+z", "directory_picker")
lesh.keymap.set("emacs", "escape escape", function(buf) buf:set("sudo " .. buf:text()) end)
-- and with the third commit of this work, the whole rule:
lesh.keymap.set("emacs", "escape escape", "toggle_sudo")

-- the plugins' aliases, the ones you use
lesh.alias{ gst = "git status", k = "kubectl" }

-- robbyrussell without the git part, as a zsh prompt
lesh.cmd[[PROMPT='%(?:%B%F{green}➜ :%B%F{red}➜ ) %F{cyan}%c%f%b ']]
```

With `escape escape` bound, a single Esc waits 400 ms for the second one before
it closes a list or a popup. That is why lesh binds no key to it by itself.

## Shapes that need the owner's OK

None of these is built.

1. **Alias packs.** (Built in #519, with `except`.) `lesh.plugins{ "git", "docker", "kubectl" }`, as the issue
   writes it. A pack is a table inside the program; naming it adds its aliases,
   and a name the user has already set is left alone. Open: may the user leave
   some out, as in `lesh.plugins{ git = { except = { "g", "gp" } } }`?
2. **Themes by name.** `lesh.prompt.preset("robbyrussell")`, which does what
   `lesh.prompt.set` with that template does.
3. **Git's state in the prompt.** More types for the module that exists:
   `{git:branch}` as now, `{git:dirty}` for a mark, `{git:ahead}`. And modules
   `user` and `host`.
4. **A right prompt.** (Built in #516, as `{right}` in the template.) `lesh.prompt.set{ main, right = ... }` or a third argument.
5. **A style that follows the last status**, for the coloured arrow:
   `{char:green|red:➜}`.
6. **Defaults to switch on, one yes or no each:** `...` and `-` and `1` to `9`;
   `md`, `rd`, `d`, `l`, `ll`; colour for `ls` and `grep`; coloured manual
   pages; `PAGER=less` and `LESS=-R`; asking brew or apt about a command that is
   not found.
7. **`x` for `extract`**, as in oh-my-zsh, and Esc Esc for the sudo action.
8. **`case = "hyphen"`** (or a field of its own) in `lesh.complete`, for `-` and
   `_` as one letter.
