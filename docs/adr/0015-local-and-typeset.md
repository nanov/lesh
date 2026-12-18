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
- `export` stays POSIX's. `readonly` does too, except under `set -o zsh`; see
  the follow-up below.
- `typeset -m` lists matches sorted by name; zsh lists them in its hash order.

## Follow-up: the owner's three decisions (2026-12-18)

All three apply under `set -o zsh` only. Without it, a refused readonly
assignment still prints dash's `r: is read only` and exits a script, and
`readonly` is still global and listed as `readonly r='1'`.

**A readonly assignment is zsh's message, status 1, and the script carries
on.** Every refusal reports through `report_readonly`, which under `set -o zsh`
prints `<where>: read-only variable: r` whichever builtin refused. `<where>` is
zsh's `scriptname` and line: `(eval):3:` in an eval, `f:2:` in a function (the
line counted from the definition, and left out when it is 0), the dot script's
path in a dot script, `$0` otherwise. The executor keeps that frame beside the
command origin and puts the caller's back when a call, an eval or a dot script
ends. `assignment_error` returns 1 instead of exiting when the refusal was a
readonly one; `export`, `unset` and `readonly` return 1 and are not fatal.
`zsh -f` itself abandons the rest of the script; carrying on is the owner's
choice, and the spec cases test inside an `eval`, where the two shells agree.
`typeset`'s own diagnostics take the same prefix with the builtin named,
`(eval):local:1: a[2]: can't create local array elements`.

**`readonly` is `typeset -r`.** In a function it makes a local. With no operand
it lists the readonly names as `name=value`, and `readonly -p` prints
`typeset -r foo=bar`, `typeset -g -r` for a global seen from a function, and
`export -r` for an exported scalar.

**zsh options lesh does not implement are recorded and inert.** `setopt`
holds a table of the 185 names zsh 5.9's `set -o` lists, with each one's
default. A name lesh's own option table answers to keeps its real behaviour;
any other is accepted, kept as one bit (set when it is away from zsh's
default) and listed by `setopt` with no operand as zsh lists it, `cbases` or
`nonomatch`. Nothing reads them: they are no-ops until each is implemented.
`set -o` does not show them and `set -o cbases` is still an error. zsh's
alternative spellings (`dotglob`, `braceexpand`) are not in the table, and
neither are the refusals zsh gives for `setopt interactive` and the other
state options.

B02typeset goes from 21/79 to 28/79 and D04parameter from 16/226 to 21/226.
The 1e6-assignment loop retires 0.1% more instructions in the same cycles.
