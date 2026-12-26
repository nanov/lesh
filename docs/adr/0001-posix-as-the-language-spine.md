# ADR-0001: POSIX sh as the language spine

**Status:** Accepted
**Date:** 2026-08-20

## Context

lesh began as a zsh-inspired shell with an ad-hoc feature list driven by whatever was
interesting to build next. That makes "out of scope" indistinguishable from "not yet",
so scope never closes and nothing can be called finished.

The project's goal is systems craft, not adoption. But craft without a target degrades
into a toy, and the stated bar is "more crafted than a toy".

## Decision

**Full POSIX sh conformance is the language spine.** A curated zsh-inspired layer sits
on top, admitted one feature at a time by explicit decision.

## Consequences

- Scope becomes finite and externally defined. A feature is in scope when POSIX
  requires it, or when it is written into the scope document.
- Conformance is measurable. An external test suite becomes the scoreboard, and
  "how done are we" has a number.
- The surface is large: IFS field splitting, globbing, the full parameter expansion
  family, here-documents, `trap`, special-builtin error semantics.
- Job control is not scheduled in Phases 0-5. POSIX places it in the User
  Portability option rather than the mandatory core. (Built later: the terminal
  handoff in #158-#161, the job table with `jobs`, `fg` and `bg` in #275.)
- The single-pass parser cannot reach this target. See ADR-0002.

## Recorded divergences from dash

dash is the reference, not the specification. Where lesh deliberately differs, the
difference is written down and carried as a `[divergence: ...]` case in `tests/spec`,
so it stays a decision rather than becoming a drift.

Such a case is **not compared against dash**. dash cannot be the expectation of a
case whose whole content is that lesh answers differently, so the case states its own
expected output instead:

```
--- name [divergence: why, and what dash does instead]
code
=== expect [status: 127] [stderr]
the exact stdout lesh is expected to produce
```

`tools/spec_run.py` reports these in their own tally - neither a pass nor a
known-fail, so `known-fail` counts only gaps that are not yet implemented - and
FAILs if a recorded expectation stops holding. There are 81 such cases today.

The entries below are the divergences argued in this ADR. The rest are argued where
the cases are, in the block comments of `tests/spec/posix_gaps.spec` and
`tests/spec/invocation.spec` - 21 of the 74, chiefly the `getopts` state rules, the
POSIX `--` separator on the operand-only special builtins, the file-descriptor access
mode checks, `pipefail`, and how `command -v` writes a pathname. **They belong here
and are not here yet**; the marker text of each case carries its reason and the yash
assertion that settles it, which is the source to write them up from.

- **`kill -l` lists what the PLATFORM has, not what dash has** (issue #38). dash
  carries a fixed table of 32 signals; on glibc that omits `SIGRTMIN..SIGRTMAX`,
  which the platform really does define and which `trap` there really can take.
  lesh derives the list from `<signal.h>` and the C library, so the two lists agree
  on macOS and lesh's is longer on Linux. The corpus therefore asserts the shape and
  the round-trip properties of the list rather than its full text.
- **The `SIG` prefix is accepted on a signal name** (issue #38). `trap : SIGURG` and
  `kill -s SIGURG` work; dash recognises only the unprefixed spellings POSIX lists
  and rejects both. bash, ksh, yash and zsh all accept the prefix, POSIX does not
  forbid the wider set, and no case in the conformance suite asserts rejection.
- **A signal ignored on entry cannot be trapped or reset in the sh and bash
  presets** (issues #37, #495). That is POSIX's rule, and `trap` lists there what
  dash and bash list: dash the action the script asked for, though it never runs,
  bash every such signal as ignored. bash 5.3 lets `trap - SIG` end the ignore
  while it goes on listing it; lesh keeps it. In the lesh and zsh presets a trap
  on such a signal takes effect, as in zsh. zsh's `( )` and `$( )` also put an
  untouched one back at its default; lesh leaves it ignored there.
- **The "ignored on entry" rule applies only to a NON-interactive shell** (issue
  #37). POSIX XCU 2.11 scopes it that way; dash and bash both apply it to an
  interactive shell as well. The conformance suite agrees with POSIX rather than
  with them - `sigurg6-p.tst` runs the testee as `sh -i` with SIGURG already
  ignored and requires the trap to fire - so this divergence is measured by the
  suite rather than carried as a corpus case, which would only assert dash's bug.
- **An interactive shell CATCHES SIGINT rather than dying of it** (issue #52). POSIX
  XCU 2.11 has an interactive shell ignore SIGQUIT and SIGTERM and catch SIGINT, so
  the interrupt abandons the command being run and the shell reads on. dash gets the
  first two right and dies on the third: with input that is not a terminal its
  top-level unwind exits with status 130 instead of reading the next command, which
  is five assertions per file that dash fails in `sigint5-p.tst` and `sigint6-p.tst`.
  bash abandons the command and carries on, the conformance suite requires that, and
  lesh follows bash. `$?` afterwards is `128 + SIGINT`, which is zsh's answer and
  dash's exit status; bash answers 1 and is the outlier.
- **The interactive default action does not survive into a subshell** (issue #52).
  It belongs to the process that reads commands and has a prompt to return to, so a
  subshell, a command substitution and any command the shell runs take the default
  action back. dash and bash both keep sparing the subshell; the suite says both are
  wrong - `sigterm5-p.tst` requires `( "$TESTEE" -c 'kill -s TERM $PPID' )` under
  `sh -i +m` to be killed - so this one is settled by the suite rather than by either
  shell. dash additionally hands its interactive `SIG_IGN` straight to a forked child,
  which then survives a SIGTERM aimed at itself; it is inconsistent with its own
  `exec`, which does drop the ignore. bash and lesh drop it in both.
- **`return` with no operand inside a TRAP ACTION reports the status the trap
  interrupted** (issue #33's machinery, extended by the control-flow work). POSIX
  gives `exit` and `return` the same default - the status of the last command
  executed - and says of `exit` that when it "is executed in a trap action, the
  last command is considered to be the command that executed immediately preceding
  the trap action". dash applies that to `exit` and not to `return`; bash and zsh
  apply it to neither. The conformance suite asserts it for `exit` four times in
  `exit-p.tst`, all four of which dash passes, and once for `return` in
  `return-p.tst`'s 'default exit status in function in trap', which expects 19
  where dash, bash and zsh all answer 0. A shell whose two spellings of "the last
  command" answer the same question differently is the real defect, so lesh
  applies the rule to both.
- **`test -nt` and `-ot` compare against a file that does NOT exist** (issue #35's
  builtin, extended by the control-flow work). A file that is not there has no
  modification time, so an existing file is newer than it and it is older than
  every existing file: `test XXXXX -ot newer` and `test newer -nt XXXXX` are both
  true, which is what `test-p.tst` asserts and what bash answers. dash, zsh and
  macOS's own `test(1)` all report false the moment either `stat` fails, which
  makes an ABSENT file indistinguishable from one with an identical timestamp -
  and telling those two apart is the entire purpose of the operator, since
  `[ out -nt in ]` is how a hand-written build rule spells "rebuild" and there is
  no `out` on the first run. POSIX did not define these operators when dash
  adopted them; the suite and bash define them the useful way.
- **Brace expansion is always on** (issue #283). `echo {a,b}` prints `a b`, and
  `echo {1..3}` prints `1 2 3`, where dash prints each word as written. This is
  the one divergence that changes the meaning of a word a POSIX script can
  contain. The owner accepted it: bash and zsh both do it, the yash conformance
  suite has no brace list or range in any of its 122 files, and the only spec
  cases it moves are the three in `tests/spec/curated_layer.spec`. Quoting or
  escaping the brace keeps the word as written. A word holding a group is
  expanded once per generated word, as in bash, so `$(cmd){a,b}` runs `cmd`
  twice where zsh runs it once. ADR-0014 has the rules.
  *Superseded by ADR-0018 (#329):* the sh preset sets `ignorebraces`, as zsh's
  sh emulation does, so lesh run as `sh` expands no braces and agrees with
  dash; every other preset expands them.
- **`printf` reads `\e` and `\E` as ESC, and takes `-v VAR`** (issue #299). dash
  prints `\e` as written and refuses every option. POSIX leaves an escape outside
  its list unspecified, bash reads both spellings as ESC and zsh reads `\e`, and a
  prompt that cannot say `printf '\e[1A'` is the defect the issue was opened for.
  `-v VAR` is bash's and zsh's: it assigns the output instead of writing it, so
  `x=$(printf ...)` need not fork. Every other byte of `printf` is dash's, asserted
  in `tests/spec/printf.spec`; these two are asserted against zsh in
  `tests/spec_zsh/printf.spec`, with `\E` and a clustered `-vNAME` as divergences
  from zsh too.
- **`print` is a builtin in every mode** (issue #294). It is zsh's, and every
  zsh test corpus writes its output with it. dash has no `print`, so `print`
  in a POSIX script is a command not found, and no POSIX script can depend on
  that. The reference is `zsh -f`, in `tests/spec_zsh/print.spec`: -r, -l, -n,
  -N, `--` and the escapes are zsh's byte for byte. zsh's other options are
  refused with status 2, not implemented in part, and an unknown option is
  status 2 as in every lesh builtin, where zsh answers 1.
- **`$(<file)` is the file's contents** (issue #296). dash runs the body as a
  command that has only a redirection, so the substitution is empty. ksh, zsh
  and bash substitute the file, and lesh reads it in the shell with no fork.
  It applies when the body is one `<` (or `0<`) redirection and nothing else.
  A missing file is reported and answers 1, as in bash and zsh. A directory is
  reported and answers 1, as in zsh; bash answers 0 and reports nothing. An
  operand whose expansion has an effect (`$(<${f=x})`) is expanded and read in
  a forked child, so the effect does not reach the shell. zsh and bash both
  apply it in the shell. Pinned in `tests/spec_zsh/capture_file.spec` and
  `tests/spec_bash/capture_file.spec`.
- **An array assignment makes an array** (issue #283). `a=(x y)` is a syntax
  error in dash and an Array in lesh. No POSIX script can contain the syntax,
  so no POSIX script changes meaning.
