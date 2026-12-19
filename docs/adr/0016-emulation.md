# ADR-0016: `emulate`, sticky emulation and local options

**Status:** Accepted
**Date:** 2026-12-19

Issue #286. The owner's design input is the issue's comment: follow zsh's
option-table model, where every option carries a mask of the emulations it
defaults on in.

## Context

#285 gave lesh `setopt` and `unsetopt`, and a table of zsh 5.9's 185 options,
most of them recorded and inert (ADR-0015). zsh's `emulate` resets that table
to another shell's defaults, `emulate -L` makes the change local to a
function, and `emulate X -c` runs code under X and marks the functions it
defines as sticky. zsh's `B07emulate.ztst` scored 0/20.

## Decision

**One table with zsh's masks.** `runtime/zsh_options.h` holds every zsh option
with a byte: one bit per emulation it is on in (zsh, sh, ksh, csh), zsh's
OPT_EMULATE (plain `emulate` resets it) and OPT_SPECIAL (nothing resets it).
The bits come from zsh itself: `zsh -f -c 'emulate -lR X'` for each X gives
every settable option's value, and `emulate -l X` gives the OPT_EMULATE set.
Installing an emulation writes each row it covers through the path `setopt`
uses, so a row lesh implements (`errexit`, `clobber` as `noclobber`, `glob` as
`noglob`) reaches lesh's real option and every other row sets its recorded bit.
lesh's own `zsh` option goes with the emulation, as an OPT_EMULATE row would:
on for zsh and csh, off for sh and ksh. `setopt`'s listing measures a recorded
option from the default of the emulation in force, as zsh's does.

**LOCAL_OPTIONS is saved lazily.** zsh copies every option on every function
call. lesh saves nothing until an option is written inside a call; that first
write saves the options as they were, and the one copy is the entry state of
every call between the deepest already saved and this one, since nothing
changed in between. Reading an option is `opts()` and costs what it did;
writing is `mutable_opts()` or a setter, and pays one compare of the call depth
against the deepest saved call. A return tests one number, the deepest call
with anything to put back. When the call returns with `localoptions` on (its
value at the return counts, as in zsh), the options and the emulation come
back.

**LOCAL_TRAPS** saves a signal's trap the first time a call changes it while
`localtraps` is on, and the return puts it back. LOCAL_PATTERNS is recorded:
lesh has no `disable -p`.

**Sticky emulation is zsh's.** A function defined while a sticky emulation is
in force (inside `emulate X -c`, or inside a sticky function) carries it. A
call installs it, unless the caller is already in the same sticky emulation,
and puts every option back on return. The same emulation means the same shell,
the same `-R` and the same `-o` flags, so each distinct one is interned once in
shell state and a function carries its number in the four bytes of padding
after `body`; `function_definition` stays three words, and "the same" is one
integer compare. The call path tests that number against zero and does nothing
else for a function that is not sticky.

**Started as `sh`.** As in zsh, the emulation comes from `--emulate NAME` (first
argument only, status 1 otherwise) or from argv[0]'s basename: a name starting
with `s` or `b` is sh, `k` ksh, `c` csh, after a leading `r`. Such a start
installs that shell's defaults before the command line applies, and turns the
`zsh` option off for sh and ksh, interactive or not. Any other name, `lesh` and
`zsh` included, starts as before: zsh's emulation and defaults, the `zsh`
option on only interactively.

*Superseded in part by ADR-0018 (#329):* the `zsh` option is gone (`set -o
zsh` is `emulate zsh`), bash and lesh are presets in the same byte, `b` names
bash, and a start under any name but a preset's is the lesh preset, scripts
included. The command line now applies over the preset instead of replacing
it.

## Consequences

- Measured on release: 300k calls of `f() { :; }` take 0.499 s median against
  0.500 s before. Instructions retired for 1.2M calls rise 0.12%; 0.09% of that
  is the builtin registry's linear scan meeting one more name (`emulate`),
  which every command name that is not a builtin pays, and about 5
  instructions per call are the sticky and restore tests.
- `emulate`'s single-letter invocation flags (`-x`, `-e`) are refused: zsh's
  letters are not sh's, and lesh's command line reads sh's. The command line
  does not take zsh option names either (`--emulate sh -o shwordsplit`).
- `shwordsplit` is recorded, not implemented. Under `emulate zsh` it reads off
  while lesh still splits unquoted scalars (ADR-0014); under `emulate sh` it
  reads on and the `zsh` option is off, which is when lesh splits.
- `emulate -R zsh` turns `emacs` and `vi` off, as zsh does; lesh's editor then
  stays in emacs, as with both off before.
- Starting as `sh` changes the conformance corpus's interactive cases: the yash
  suite runs the testee as `sh`, so a `-i` case there now has the `zsh` option
  off where it had it on.
- B07emulate goes from 0/20 to 5/20. Each of the other fifteen uses `[[`
  (`[[ -o NAME ]]` mostly), which lesh does not have; one also needs a zsh
  option name on the command line. The same checks written with
  `setopt`'s listing pass against `zsh -f` (tests/spec_zsh_native/emulate.spec).
