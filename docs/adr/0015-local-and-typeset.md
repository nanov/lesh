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

**The base of an integer** (#319, which replaces the refusal above). In the
presets with zsh's arithmetic an integer without a base takes the base of the
last constant that names one (`0xff`, `16#ff`, `[16]255`, `010` under
octalzeroes), of those read in the same evaluation before the write. It keeps
that base until it is unset, its type changes or `typeset -i N` names another.
A constant in a subscript, in the value of a variable or in a math function's
argument does not count, and elements and scalars never have a base. They take
the text in the form of the last `[#base]` read before the write, if there is
one. A declaration with a value leaves the variable's old text out:
`a=16#A; integer a=5` is 5, and `integer a` alone is `16#A`. The
variable holds the text it is shown as, `16#FF`, with the digits and the base
in the side table of attributes. No variable is larger for it.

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

*Since ADR-0018 (#329), "under `set -o zsh`" below means: under the option
that now decides it - `zshdiagnostics` for the wording, `errorabort` for the
abort, `posixbuiltins` off for `readonly` as `typeset -r`. The lesh preset,
where every script starts, has all three zsh's way.*

All three apply under `set -o zsh` only. Without it, a refused readonly
assignment still prints dash's `r: is read only` and exits a script, an `eval`
or a dot script does not stop that, and `readonly` is still global and listed
as `readonly r='1'`.

**A readonly assignment prints zsh's message.** Every refusal reports through
`report_readonly`, which under `set -o zsh` prints `<where>: read-only
variable: r` whichever builtin refused. `<where>` is
zsh's `scriptname` and line: `(eval):3:` in an eval, `f:2:` in a function (the
line counted from the definition, and left out when it is 0), the dot script's
path in a dot script, `$0` otherwise. The executor keeps that frame beside the
command origin and puts the caller's back when a call, an eval or a dot script
ends. `typeset`'s own diagnostics take the same prefix with the builtin
named, `(eval):local:1: a[2]: can't create local array elements`. What the
refusal does next is the second follow-up's, below: it was first built to carry
on with status 1, on the wrong premise that `zsh -f` does.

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
`set -o` does not show them and `set -o cbases` is still an error.

B02typeset goes from 21/79 to 28/79 and D04parameter from 16/226 to 21/226.
The 1e6-assignment loop retires 0.1% more instructions in the same cycles.

## Second follow-up: the owner's corrected decisions (2026-12-19)

Again under `set -o zsh` only, and each measured against `zsh -f` 5.9.

**A refused readonly write is zsh's error abort.** `zsh -f` does not carry on
after one: it abandons the script and exits 1. An `eval` stops the abort and
returns 1, a dot script stops it and returns 126 (zsh's `.` answers 128 minus
SOURCE_ERROR), and a `( )`, a `$( )` or a pipeline stage stops it by being a
process of its own. Every way of writing aborts alike: a plain or `+=`
assignment, a prefix to a builtin, a function, `eval` or `.`, a `for`
variable, `typeset`, `local`, `export`, `readonly`, `unset`, `read` and
`printf -v`, at any depth of functions, loops and groups. The one exception is
zsh's too: a prefix to an EXTERNAL command is applied in zsh's child, so `r=2
/bin/echo` fails that command with status 1 and the script carries on. zsh's
`command` always names an external command, so `r=2 command true` is one as
well. An interactive shell abandons the line and reads the next. The EXIT
trap still runs.

The abort reuses the unwind POSIX's fatal errors already take.
`_exit_requested` stops every command list, loop, function, `eval` and dot
script, and a forked child exits on it; the abort sets it and `_aborting`
beside it, and `eval`, `.` and an interactive `run_input` clear both where zsh
contains the abort. A builtin's refusal reaches it through `try_run_builtin`,
which asks `report_readonly`'s flag on a failing status and turns the result
into `control_flow::exit_shell` with `failure_kind::aborts`. Nothing on the
success path changed: the 1e6-assignment loop in a function retires 27.50e9 to
27.52e9 instructions before and after, with and without `set -o zsh`, in 1.18 s
to 1.20 s median on release; the differences are run-to-run noise.

`zsh -c` skips the EXIT trap after an abort, and so does every subshell; a
script zsh reads from a file or from standard input runs it. lesh does the
same in the zsh and lesh presets since #319 (it ran the trap everywhere
before).

**State options are refused.** `interactive`, `shinstdin` and `singlecommand`
cannot change; `zle` and `monitor` cannot be turned on without a terminal or
job control; `exec` cannot be turned off in an interactive shell. Each refusal
is `can't change option: X` with the word as given, status 1, and the words
after it are still applied. Setting one to what it already is succeeds. A
listing shows what is true of lesh: interactive is `interactive()`, shinstdin
is "neither `-c` nor a script operand", zle is an interactive shell that took
a terminal, monitor is the session's job control (`forms_process_groups`),
and singlecommand is never on, as lesh has no `-t`. Turning zle or monitor off
is accepted as zsh accepts it and changes nothing, since a script cannot turn
lesh's editor or job control off; the listing still shows them on. Two things do
follow `set +m` at a prompt there: job notices stop, and a `&` job begins without
job control, in the shell's group with SIGINT and SIGQUIT ignored (#541). `set -m` and
`set -o monitor` are POSIX's: in the bash and sh presets they turn job control
on and off, in a script too (#275), as bash and dash do. At a prompt it starts
on, in `$-` and in `set -o` as well, so `set +m` there works at once. A subshell
shows it off in the zsh and lesh presets and as its parent has it in the other
two, as each shell does.

**zsh's alternative option names are aliases.** The twelve in zshoptions(1)'s
OPTION ALIASES: `braceexpand` (`noignorebraces`), `dotglob`, `hashall`,
`histappend`, `histexpand`, `log` (`nohistnofunctions`), `mailwarn`, `onecmd`,
`physical`, `promptvars`, `stdin` and `trackall`. Each resolves to its option
before anything else asks, with a `no` prefix in front of an alias inverting
it, so an alias of an option lesh implements reaches the real option. `setopt`
never prints an alias. `log` now records `histnofunctions` where it used to
turn off lesh's inert `nolog`.

**`typeset +r` makes a readonly name writable again,** silently and with
status 0, as zsh does without POSIX_BUILTINS. The other attributes and the
export flag stay. In a function it makes a writable local, as any `typeset`
there does, and with `-g` it reaches the global. Without `set -o zsh` it is
still refused.

ztst is unchanged per file (B02typeset 28/79, D04parameter 21/226, 83/407 in
all): its driver runs every chunk through `eval`, which contained the old
carry-on and contains the abort alike.
