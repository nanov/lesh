# ADR-0021: zsh prompts beside the native prompt engine

**Status:** Accepted
**Date:** 2026-12-20

Issue #370. `zsh -f` is the oracle for the escapes.

## Context

lesh's prompt is the native engine (`src/ui/prompt/`, `lesh.prompt`, the
`prompt` builtin). Since #157 a user `$PS1` replaced it, painted as literal
bytes. A zsh user's `.zshrc` sets `PROMPT='%F{cyan}%~%f %# '` and `RPROMPT`,
and before #370 lesh painted the percent signs. #370 builds zsh's prompt
expansion and has to say which prompt a session shows when both kinds are
configured.

What a session starts with: `shell_state` seeds `PS1='$ '` and `PS2='> '`
(POSIX's defaults) and sets no `PROMPT`. The engine has a built-in default
template, and `configured()` is true once `lesh.prompt.set` or the `prompt`
builtin has set a surface.

## Decision

**The renderer is in the runtime.** `src/runtime/prompt_escapes.{h,cpp}`
renders zsh's escapes. `print -P` and the `(%)`/`(%%)` flags are runtime code
that a script reaches without a session, and `lesh_runtime` cannot link
`lesh_ui`. The session calls the same function.

**Precedence, decided once per prompt in `session::refresh_prompt`:**

1. An engine that `lesh.prompt` or `prompt` configured renders the left prompt
   and the continuation, whatever the prompt variables hold.
2. Otherwise, when the user chose a zsh prompt, zsh's expansion renders
   `PROMPT` (else `PS1`) and `PROMPT2` (else `PS2`). "Chose" means `PROMPT` or
   `PROMPT2` is set, or `PS1`/`PS2` differ from the seeded `$ `/`> `.
3. Otherwise the engine's built-in default renders.

The left prompt and the continuation always come from the same side.

**The right side goes with the prompt** (amended by #516, which gave the engine
one). Under rule 1 the right side is the engine's: what follows `{right}` in the
template, or nothing. `RPROMPT` is not drawn beside a prompt that was set in lesh's
language, for rule 1's reason, and because a prompt without `{right}` would
otherwise have no way to say that its right side is empty. Under rules 2 and 3
zsh's variables have it: `RPROMPT` (else `RPS1`) on the line the input starts on
and `RPROMPT2` (else `RPS2`) on each continuation line. Rule 3 is there because
nobody chose the built-in default, so an `RPROMPT` that was set is the only wish
there is.

**The choice is made before rendering.** `prompt_source::chosen()` answers
from the variables alone, so the side that loses is never rendered: a
PROMPT_SUBST `$(cmd)` in a `PROMPT` that the engine outranks never forks, and
the engine is not rendered (and arms no tick timer) while a zsh prompt shows.

Why `lesh.prompt` wins: it is lesh's own configuration and can only have been
written on purpose for lesh. A `PROMPT` usually comes from a `.zshrc` shared
with zsh, which the user may not have written with lesh in mind. A user who
wants the zsh prompt in lesh removes the `lesh.prompt` call; a user who wants
the engine does not have to edit a file zsh also reads.

**`PROMPT` and `PS1` are one parameter** (amended by #379). In zsh,
`PROMPT`/`PS1`, `PROMPT2`/`PS2`, `PROMPT3`/`PS3`, `PROMPT4`/`PS4`,
`RPROMPT`/`RPS1` and `RPROMPT2`/`RPS2` are pairs of names for one value, and
lesh now stores both names and writes both on every write
(`write_hooks::prompt_partner`, reached through `has_write_hook`, so a read
costs nothing and only a write to one of these twelve names does more than
store). `local` of one name makes both local. Unsetting one name leaves the
other, as in zsh. The startup seeding copies `PS1`, `PS2` and `PS4` into
`PROMPT`, `PROMPT2` and `PROMPT4`, or copies an inherited `PROMPT` into
`PS1`. Under the sh, ksh and bash presets the pairs are not tied and the zsh
names are not seeded: only `PS1`, `PS2` and `PS4` exist.

Rule 2's "chose" therefore compares values: the prompt reads `PROMPT`, else
`PS1`, and that value differing from `$ ` (or `PROMPT2`, else `PS2`, differing
from `> `) is the choice. A set `PROMPT` alone no longer counts, because the
seeding sets it.

**Bytes.** Colours and attributes are written as xterm SGR, independent of
`$TERM`. `%b` is `ESC[0m` and then the attributes and colours other `%`
escapes still have on, as in zsh (#486; it was `ESC[22m`, which kept a colour a
theme had written raw as `%{$fg[red]%}`). Those are written again after `%B`,
`%u` and `%s` too. Width is lesh's grapheme width, escape sequences
counting zero, so `%{...%}` is accepted and changes nothing.

**The right prompt's placement** is zsh's, for both kinds (#516;
`tools/right_prompt_diff.py` compares the screens). It ends `ZLE_RPROMPT_INDENT`
columns short of the right edge, 1 when that is unset and 0 when it is no number
above 0, on the row the input starts on. It is hidden when the input, a wrap, an
autosuggestion or a box leaves no blank column before it, and never drawn when it
holds a line break or a tab. It stays in the scrollback after Enter and Ctrl-C
unless it is transient: `transientrprompt` for either kind, or `{right::transient}`
in the template. Two differences from zsh are meant:

- A command of several lines is one line of the editor's until it is accepted, so
  a transient right prompt goes from all its lines then. zsh takes it off each line
  as Enter leaves it. What stays in the scrollback is the same.
- lesh writes `^C` behind a line that Ctrl-C gave up, and zsh writes nothing. A
  right prompt that the `^C` would reach goes.

## Consequences

- `PS1='$ '` typed deliberately still reads as "no choice" (#157's accepted
  imprecision), and so does an inherited `PS1`, which the seeding overrides.
  An exported `PROMPT` in the environment counts as a choice unless it is
  `$ `: it becomes `PS1` too.
- Under `emulate sh` PROMPT_PERCENT is off and PROMPT_SUBST on, so a `PS1`
  gets POSIX's parameter expansion and no `%` escapes, as zsh's sh emulation
  gives it.
- `%h`/`%!` count the lines this session recorded, not the events loaded from
  the history file. `%e` is always 0. `%(l..)` counts the columns already
  rendered on the line; zsh's answer outside the line editor differs and is
  not matched.
- A zsh prompt costs a fork per prompt only for a `$(cmd)` under PROMPT_SUBST,
  as in zsh. Everything else, `%D{...}` included, is in-process.
