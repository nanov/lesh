# ADR-0014: Arrays and brace expansion

**Status:** Accepted
**Date:** 2026-12-17

Issue #283. The plan and the owner's decisions are its last two comments; this
records what was built and what was turned down.

## Context

#28 deleted `src/legacy/`, and with it brace expansion and array variables.
Decision #86 put both in Phase 3, the curated zsh layer. The motivating line was
an interactive one:

```
f=(...); d=(...); while :; do for i in {1..$#f}; do
  printf '\r%s\n\r%s\e[1A' ${f[i][1,2]} ${f[i][3,4]}; sleep $d[i]; done; done
```

It needs list assignment, `$#f`, chained subscripts and a range whose endpoint is
an expansion. lesh's rule is performance first, then zsh parity, then POSIX
(ADR-0001), and dash stays the reference for anything POSIX can spell.

## Decision

**Storage.** An Array's elements live packed in a side table: one byte buffer and
one table of end offsets per Array. A variable holds a 32-bit slot number in what
was padding, and a `static_assert` against a mirror struct without the slot keeps
a scalar the size it was. An Array costs two heap blocks whatever its length, an
element read is a view, and a reassignment that fits reuses both blocks. Released
slots go on a free list. At most 2^24 elements and 4 GiB of bytes per Array; zsh
has no cap.

Turned down: `std::vector<std::string>` (an allocation per element), a vector
member in `variable` (24 more bytes on every scalar), an owning pointer (8 more,
which moves the hash node into macOS malloc's next size class), and NUL-separated
bytes (O(n) indexing).

**Readers.** Every scalar reader, `lookup`, sees an Array as unset, so PATH, IFS,
arithmetic and the rest cannot be handed one. The expander reads Arrays through
one new virtual, `parameter_source::lookup_value`, with a default body. Every
subscript is evaluated before the name is read, because a subscript can assign
(`$f[i++]`) and a view held across that could point at moved storage.

**Where they exist.** In every mode. An Array can only be made by syntax POSIX
rejects (`f=(...)`) or never runs as an assignment (`f[i]=v`, which dash runs as a
command and fails), so no POSIX script can hold one. The spellings that do mean
something in POSIX are decided by type or by option:

- `${f[i]}` and the other braced forms were `bad substitution`; they are always
  subscripts now, on Arrays and, as characters, on scalars.
- `$f[i]` and `$#f`, unbraced, take a subscript or a count only when `f` holds an
  Array, unless `set -o zsh` is on.
- `set -o zsh` is on in interactive shells and off in scripts and `-c`, as
  `leshnici` is. With it on, `$s[1]`, `$#s` and `$nosuch[1]` follow zsh, and an
  unquoted element is exactly one field with empty elements dropped. With it off,
  elements split and glob as `$@`'s do, which is zsh with `shwordsplit` and
  `globsubst`.

  *Superseded by ADR-0018 (#329):* `set -o zsh` is now `emulate zsh`, and
  each reading is its own option. Elements split under `shwordsplit` and are
  patterns under `globsubst`; `$f[i]` takes a subscript unless `ksharrays` is
  on and `$#f` a count unless `posixidentifiers` is on, whatever `f` holds, so
  the Array-only fallback is gone. Scripts start in the lesh preset, where all
  four are off.

**Brace expansion** is always on, a recorded ADR-0001 divergence. Its structure
is read from the word as written: an unquoted, unescaped `{`, `,`, `..` or `}`
outside every expansion. A range's endpoints are expanded when the group is
read. Each generated word is prefix + alternative + suffix, expanded on from the
start, as in bash. zsh expands the word once and reads the braces of each field
after that. The owner turned down carrying brace marks through `expand_text` for
it. Since #347 the zsh presets get zsh's answer without them: only a word with an
array, a `$(cmd)` or the like beside its braces is expanded first, with each brace
written as a mark of random bytes, so that no value can hold one, and its fields
are then read as words (`expand_fields_then_braces`). A word may make at most 2^20 words. The lexer sets
`flag_brace` on a word with an unquoted `{`, so a word without one pays a single
bit test and a literal word keeps its fast path.

**Writes.** `f=(...)`, `f+=(...)` and `f+=v` on any name; `f[i]=v`, `f[i]+=v`,
`f[a,b]=v`, `f[i]=(...)` and `f[a,b]=(...)` on an Array or an unset name. A write
past the end fills the gap; one at 0 or before the start is refused, where zsh
prepends. A subscript write to a scalar is refused, since assigning a scalar's
characters is not built. `unset 'f[i]'` blanks the element and keeps the count,
as zsh does. An array assignment cannot prefix a command; zsh makes it
temporary, and lesh refuses with status 2.

**Elsewhere.** `export f` sets the flag and puts nothing in the environment, as in
zsh. `set` and `readonly -p` print an Array as a list the shell reads back;
`export -p` leaves it out. Lua's `lesh.var.f` reads the elements joined by one
space.

## Consequences

- A refused array write and a bad subscript exit 2, as every assignment and
  arithmetic error does in lesh; zsh exits 1. The spec corpus records each as a
  divergence. Amended by #394: under errorabort (the zsh and lesh presets) every
  refused write is zsh's error abort, status 1, contained by `eval`.
- Without `set -o zsh`, `$s[1]`, `$#s` and `$nosuch[1]` keep their POSIX meaning.
  A script that wants zsh's reading turns the option on.
- The whole-array pattern and replacement operators (`${f#a}`, `${f/a/b}`),
  parameter flags (`${(@)f}`), `${f[9]=x}`, `f[i]+=(...)`, Maps, and array
  elements inside `$(( ))` are not built. Each one is refused, never answered
  with a guess. `local` and `typeset`, with array operands, came with #285
  (ADR-0015); KSH_ARRAYS with #345 (ADR-0018), and with it `$((f))` reading an
  Array's first element under that option. Slices came with #348:
  `${f[@]:i:n}`, and `${f:i:n}` without ksharrays, take elements from a
  0-based offset in zsh's rules (a negative offset clamps, a negative length
  counts from the end); and under ksharrays `${!f[@]}` and `${!f[*]}` list the
  indices, as bash and ksh93 do. `f[i]+=(...)` came with #395: the list goes
  in after element i, and `f[a,b]+=v` appends to the element the range ends
  at, as in zsh. A write counted back past the start is still refused.
- Outside braces a subscript cannot hold a blank or an operator byte, because the
  word ends there: `$d[ i ]` and `$d[(1+1)]` need `${d[ i ]}`.
- Two differential suites test the zsh side: `spec_zsh` (option off, against
  `zsh -f -o shwordsplit -o globsubst +o nomatch`) and `spec_zsh_native` (option
  on, against `zsh -f`).
