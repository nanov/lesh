# ADR-0017: The conditional expression `[[ ... ]]`

**Status:** Accepted
**Date:** 2026-12-19

Issue #320. The owner's decisions are the issue's two comments of 2026-12-19.

## Context

lesh had no `[[`: `[[ -o errexit ]]` ran a command called `[[` and failed with
`not found`. zsh's own tests use it everywhere: B07emulate scored 5 of 20, and
with `[[` it scores 16. The owner settled three things: `[[` is a
reserved word in every mode, as in bash and zsh; `=~` is POSIX ERE through the
system `regcomp`/`regexec` with a per-shell cache; and the semantics are zsh
5.9's under zsh mode, and bash's where the two agree.

## Decision

**A compound command with its own lexing, chosen by the parser.** The lexer
already takes a mode on every call and the parser lexes one token ahead, so the
parser picks the mode for each token inside `[[`. There are three new modes:

- `conditional`, for every token in the construct. A token that begins with an
  operator byte is that operator, as in `command`: `(`, `)`, `&&`, `||`, `<` and
  `>` come out as the tokens they always were, and the parser reads them as the
  conditional's grammar. Inside a word, a `(` opens a group that runs to its
  matching `)`, and blanks, `|`, `<` and `>` inside the group belong to the word.
  `^f(o+)$` and `a(b c|d)` are each one word, as zsh lexes them. No digit run is
  a descriptor, so `[[ 1<2 ]]` compares.
- `conditional_operand`, for the word after a binary operator. It works like
  `conditional`, except that a `(` at the start of the token opens a group
  instead of a parenthesised sub-expression: `[[ $x == (a|b) ]]`.
- `conditional_regex`, for the word after `=~`. It works like the operand mode,
  and a single `|` outside any group also belongs to the word. bash reads
  `[[ $x =~ a|b ]]` this way. zsh refuses it as a parse error, and so do the
  presets with zsh's operators (#319): there the word ends at the `|`.

`]]` is not a reserved word. Only `[[` is, and because `[` is a pattern byte the
token is never `flag_literal`, so the parser recognises it by its text. The
parser marks `[[`, `]]` and a `!` inside as keywords as it accepts them, and the
highlighter paints them with no change of its own.

**The tree.** `conditional` holds one expression. `cond_unary` and
`cond_binary` carry a `cond_op` in `aux`, which the parser resolves from the
operator's text, so evaluation switches on a number and never compares a
string. `cond_not` holds one expression. `cond_and` and `cond_or` each hold a
whole run of operands, so a thousand-long `&&` chain is a loop to evaluate and
not a thousand frames of recursion. Only `!` and `( )` nest, and the parser's
depth guard bounds both.

The words carry three new roles. `cond_operand` expands like a case subject:
one value, quotes removed, no splitting and no globbing. `cond_pattern`, the
right side of `==`, `=` and `!=`, expands like a case pattern, with its quoted
parts escaped. `cond_regex`, the right side of `=~`, is one value for `regcomp`.

**zsh's grammar at the edges.** A word with no operator after it is `-n`. A
two-byte `-X` standing alone (`[[ -f ]]`) and a `-X` zsh has no test for
(`[[ -q x ]]`) both parse, and both fail when run with `unknown condition: -X`
at status 2, as in zsh. Every other malformed expression is one defect on the
conditional node, `syntax error: condition expected`, and the parser steps over
the rest up to `]]` so none of it runs as commands. The status is 2, lesh's
status for every syntax error; zsh -c exits 1. Input that ends inside `[[` is
incomplete, so the prompt continues the line.

**Where zsh and bash differ, `set -o zsh` decides.** With the option on, lesh
reads as zsh does; with it off (every script, by default) it reads as bash does:

- An unquoted expansion in a `==` pattern is text under zsh, unless
  `globsubst` is set. Under bash it is a pattern.
- A quoted byte in a `=~` operand only loses its quotes under zsh. Under bash it
  is matched literally, escaped for `regcomp`.
- `-nt` and `-ot` with a missing file are false under zsh. Under bash, as with
  lesh's `test`, an existing file is newer than a missing one.
- A regex that will not compile returns 1 under zsh and 2 under bash.

*Superseded by ADR-0018 (#329):* each of the four is its own option -
`globsubst`, `rematchquoteliteral`, `newerthanmissing` (which also governs
`test` and `[`) and `rematcherrorstatus` - and BASH_REMATCH follows
`bashrematch` alone. The lesh preset reads all four as zsh does, scripts
included; the bash preset reads them as bash does.

**`=~`.** The pattern is compiled with `REG_EXTENDED`, plus `REG_ICASE` when
`casematch` is off. Compiling and matching both run under the user's LC_CTYPE
through `uselocale`, scoped to those two calls; the shell itself stays in the C
locale (`substrate/collate.h` says why). `regexec` reads the subject in place
through `REG_STARTEND`. The executor keeps a sixteen-slot cache of compiled
patterns keyed by text, flags and locale, and replaces the least recently used
slot. A hit costs a few string compares and no allocation.

A match sets zsh's `MATCH`, `MBEGIN` and `MEND` and, when the pattern has
groups, `match`, `mbegin` and `mend`. Offsets count characters, and an unmatched
group's offsets are -1. A failed match changes nothing. Under sh or ksh
emulation, or with `bashrematch` set, the match fills `BASH_REMATCH` instead, and
a failed match empties it, as bash does. zsh itself fills `BASH_REMATCH` only
with `bashrematch`; the owner chose to fill it under sh and ksh emulation too.

**`-o`** reads the option as `setopt` finds it: aliases resolved, a state option
from the shell's state, lesh's own option where lesh has one, the recorded bit
otherwise, and a `no` prefix inverting any of them. An unknown name prints `no
such option` and returns 3, zsh's status. **`-v`** expands `${NAME+1}`, so it
sees Arrays, elements and the special parameters.

**Integer operands are arithmetic**, as in zsh and bash. A plain decimal operand
is read directly; anything else goes through the evaluator.

## Consequences

- Measured on release (2026-12-19, median of five): a 1e6-iteration
  `while [[ $i -lt 1000000 ]]; do i=$((i+1)); done` runs in 0.58 s and 13.0G
  instructions, against 0.95 s and 22.3G for the same loop with `[`.
  `[[ $s == foo* ]]` in that loop costs what `case $s in foo*)` does. A warm `[[`
  for a string compare, `-n`/`-z`, `-f`/`-d`, an integer compare or `==` against
  a pattern makes no call to malloc (`AllocationTest`). A warm `=~` makes two,
  inside the system `regexec`, and never recompiles.
- `[[` is reserved in every mode, so `tests/spec/curated_layer.spec` asserts it
  as a divergence from dash, which looks for a command called `[[` and fails
  with `not found`. No POSIX utility has that name.
- A `==` pattern uses the shared matcher, which has no alternation, so zsh's
  `[[ x == (a|b) ]]` parses and then matches `(a|b)` literally. Supporting it
  belongs to the matcher and to `case` as well.
- The `typeset -p` listing shows `MBEGIN` and `MEND` as strings; zsh makes them
  integers.
- `set -x` does not trace a `[[`.
