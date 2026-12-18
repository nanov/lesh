# ADR-0015: `local`, `typeset` and function scope

**Status:** Accepted
**Date:** 2026-12-18

Issue #285, split out of #283. The owner's design input is the issue's comment.

## Context

#28 removed `local` and `typeset` with `src/legacy/`. zsh parity needs both:
`local f=(a b)` for arrays in functions, and later `typeset -A` for Maps. zsh's
own `B02typeset.ztst` scored 0/79, all of it lost to `setopt noglob` in the
file's `%prep`, because lesh had no `setopt`.

## Decision

**Dynamic scope, held as an undo list.** The variable table always holds the
innermost binding of every name, so a lookup and an assignment are the one hash
probe they were and know nothing of scopes. `local x` moves the binding it hides
(value, flags, attributes and Array slot, nothing copied) onto an undo list; a
function call pushes a mark on entry, and its return puts back that call's
records, newest first. A return costs what the call declared, never a scan of
the table, which is the zsh cost the issue ruled out.

Putting a binding back re-runs the hooks a write runs: PATH forgets the command
hash, and OPTIND, FUNCNEST and the history settings are re-read. IFS needs no
hook, since every reader asks the table.

A binding's level is where its name sits on the undo list. Only the
declaration builtins and their listings ask for it, so the variable does not
carry it.

Measured on release, a 1e6-iteration assignment loop inside a function: 1.199 s
median before and after. 300k calls of a one-assignment function: 0.504 s before,
0.502 s after.

**zsh's rules for the builtins.** `typeset` and `declare` in a function are
local unless `-g`; `local` refuses `-g`; at the top level both make globals. A
local starts set and empty, unexported and without attributes, even over a
readonly or exported global. Declaring a name already local to this call keeps
its value, and with nothing to change lists it, as zsh does without
TYPESET_SILENT. An element operand (`typeset a[2]=x`) needs a local the call
already made. `integer` is `typeset -i`.

**Attributes live in a byte of padding.** `-i`, `-l`, `-u`, `-L`, `-R`, `-Z` and
`-U` are bits in the padding byte after the variable's flags, so the variable
stays 40 bytes (the `static_assert` from ADR-0014 still holds). A value is
STORED as readers see it: case-converted, justified, evaluated. The text as
assigned and the width sit in a side table that only a variable with a value
attribute has an entry in. A write pays one byte test, and a read pays nothing.
`typeset -p` prints the assigned text, as zsh does, and taking the attribute away
brings the text back. An Array carries `-U` and no value attribute:
`typeset -R10 a=(x y)` justifies nothing, as in zsh.

**Array operands are parsed after these four names only.** The parser reads
`name=(...)` and `name[i]=...` as operands when the command word, as written, is
`typeset`, `local`, `declare` or `integer`, the way zsh reads them as reserved
words. The executor expands each one while it builds argv and leaves the bare
name in argv. The builtin assigns it in its turn, so `typeset a=() a[2]=x` makes
the local before writing its element. Each operand is matched to its command by
the argv string that holds its name, and dropped when that command is over.

**`setopt` and `unsetopt` over the one option table** (#262). Case and
underscores do not count, and a `no` prefix inverts. lesh spells some options
negated (`noglob`, `noclobber`, `noexec`), so zsh's `glob` is `noglob` turned
the other way. A name the table does not have is an error, status 1, as in zsh.

**Refused, not half-done:** `-A` (no Maps), `-E`/`-F` (no floating point), `-T`,
`-h`, `-H`, `-t`, `-f`, and an integer base other than 10 (lesh's arithmetic
reads no `base#n`). Each reports and returns 2.

## Consequences

- B02typeset goes from 0/79 to 21/79. The rest needs what this ticket does not
  build: zsh's diagnostic wording and non-fatal readonly errors, `readonly`
  being local in a function, no splitting of unquoted scalars under `set -o
  zsh`, parameter flags (`(P)`, `(t)`, `(k)`), Maps, floats, tied parameters
  and anonymous functions.
- `readonly` and `export` stay POSIX's: global, and `readonly -p` in POSIX's
  form. zsh makes `readonly` a local `typeset -r` in a function.
- zsh options lesh has no model for (`typesetsilent`, `cbases`,
  `posixbuiltins`) are unknown to `setopt`, not accepted and ignored.
- `typeset -m` lists matches sorted by name; zsh lists them in its hash order.
