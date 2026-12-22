# ADR-0026: One command spec model that every completion source compiles into

**Status:** Accepted (#407 phase 1 built the model; phase 2 the Lua table shape, decided by the owner 2026-12-22; phase 3 fish's files and subtrees on descent)
**Date:** 2026-12-22

Issue #407 (the completion spec system), with #308 (the provider registry)
and #422 (command specs for Lua builtins). Read with
[ADR-0019](0019-leshtl.md) (leshtl containers) and
[ADR-0024](0024-lua-conventions.md) (Lua conventions).

## Context

#308 phase 1 shipped a provider registry: user Lua, a hand-written core, fish's
files, a fallback. Each source described a command in its own way. The fish
reader kept a `fish_spec`, the core providers were C++ `if` chains, and the Lua
table form was turned into a closure in the prelude and run at every Tab.

The owner's decision on #407 (2026-12-21): lesh has its own compact spec model
(commands, subcommands, options with values, argument kinds, descriptions,
named generators that map to providers), and every source compiles into it.
Lua tables are the authoring form, Fig specs are converted offline, and there
is no new text format. Specs load lazily, and a Lua spec is compiled on its
first Tab, not when init.lua loads. #422 wants the same model to drive a Lua
builtin's help, validation and highlighting.

## Decision

**The model is `lesh::spec` (`src/spec/command_spec.h`), its own target
`lesh_spec`, below `lesh_lua` and `lesh_ui`.** A Lua table compiles into it on
the Lua side, the completer reads it on the UI side, and #422's help and
validation will read it from the Lua side. It is pure computation: no
descriptor, no syscall, no new import.

**Flat, indexed, interned.** A spec is one text buffer and seven
`tl::vector`s of fixed-size rows that refer to each other by 32-bit index:

- nodes: the command and its subcommands. Each node's children are one run,
  sorted by name, so a lookup is a binary search.
- options: every spelling (`-v`, `--verbose`, `-name`), a description, the
  value taken, repeatable / persistent / value-only-joined flags, and the
  options it excludes.
- values: a fixed list of choices with descriptions, a bitset of named
  sources (`file`, `directory`, `command`, `signal`, `job`, `variable`,
  `alias`, `function`, `shell_option`, `host`, `branch`, `remote_branch`,
  `remote`, `widget`, `keymap`), and an escape-hatch id that the spec's owner
  answers at Tab.
- positionals: one value per operand position. A node's `rest` covers every
  operand after them.

Each string is written into the buffer once, however many rows name it. A
`builder` takes rows in any order and lays them out in `finish()`. The spec it
returns never changes.

**Two halves of the walk.** `spec::resolve` (in `lesh_spec`) reads the words
before the cursor and reports where the cursor is: an option name, an option's
value (separate, `--opt=` joined, or `-oVALUE`), or operand *n* of a node,
which may also name a subcommand. It also reports which options are already
used. Short clusters (`-vo FILE`) and `--` are understood. #422 can reuse it
for validation. `ui::complete_from_spec` turns that position into candidates
in a provider sink. Named sources are listed by the core
(`completion_core.cpp`'s `offer_sources`).

**What a spec does not say passes down a tier.** This covers an undeclared
operand, an option word at a node with no options or with options declared only
for parsing (`node_options_incomplete`, which is how `git` leaves its option
lists to fish), and an unknown `--opt=`. A spec can describe part of a command
and let the next source answer the rest.

**`--opt=value` narrows the word.** `provider_sink::narrow(n)` tells the
completer that the candidates replace only the part of the word after its
first *n* bytes. `--color=al<Tab>` then offers `always` and replaces `al`, and
a file value after `--output=` is listed from its own directory.

**Who builds when.** A core spec (`kill`, `git` in this phase) is a
`spec_provider` that builds on its command's first Tab. A Lua table registered
through `lesh.complete.provider` is kept as a registry reference and compiled
by `lua/spec_compile.cpp` on its first Tab, in one walk. Its functions stay
Lua's as escape-hatch ids. The registry holds a user spec in the same slot as a
user function (`set_user_spec`), so the tier order is unchanged.

## Measurements (release build, 2026-12-22)

Warm Tab through the real completer, 20,000 repetitions, ns per Tab:

| Line | Before (#308 code) | After (spec) |
|---|---|---|
| `kill -TE` | 629 | 606 |
| `kill -s HU` | 480 | 496 |
| `git sw` | 547 | 565 |
| `git -C . sw` | 586 | 632 |
| `mytask --` (Lua table) | 388 | 157 |
| `mytask t` (Lua table) | 321 | 121 |
| `ls al` (no provider, control) | 155 | 147 |

The core specs cost the same as the `if` chains they replace, within noise.
A Lua table costs less than half what it did, because a static table no longer
calls Lua at Tab. `AllocationTest.AWarmTabOnASpecdCommandCostsNoHeap` pins a
warm Tab on `kill` and `git` at zero real mallocs.

## The Lua table shape (phase 2)

The owner decided the shape on 2026-12-22. It extends #308's `options` /
`args`, and #422 adopts the same table. `docs/lua/reference.md` ("Spec
tables") documents it with examples.

- A node (the table, or a subcommand's) has `options`, `positional` (one value
  per operand), `args` (every operand after those, as #308 shipped it) and
  `commands = { name = { ... } }`, nested to any depth. A subcommand also has
  `desc`.
- An option entry lists its spellings first (the first string, then each one
  that starts with `-`), then a description, so `{ "-v", "verbose" }` keeps
  working. Its fields are `desc`, `arg = <value>`, `repeatable = true` (not
  `repeat`, a Lua keyword; Fig calls it `isRepeatable`), `persistent = true`
  and `excludes = { "-q", ... }`.
- A value is a list of words or `{ word, desc }` entries, a source name, a
  function, or `{ type = <source or list>, choices = { ... }, placeholder =
  "..." }`. The source names are the model's, plus #308's plurals; `branch`
  means local and remote-tracking, `local_branch` and `remote_branch` one side
  each.
- A function gets the provider `ctx` plus `ctx.path` (the subcommands the line
  named) and `ctx.option` (the option whose value is wanted). `owner_hooks::
  dynamic` now takes the resolved `position` so the owner can fill them.
- Every key at every level is checked. The prelude checks the top level at
  registration. `lua/spec_compile.cpp` checks the rest at the first Tab and
  reports the path to the entry (`commands.build.options[1]: unknown field
  'repeat'`). A table that contains itself stops at 32 levels of `commands`.
- A Lua table or function named in several places compiles to one value row
  and one registry reference.

**The builder was trimmed in the same phase.** The pending rows are flat
vectors with no per-row allocation. What a row owns (spellings, choices,
children, exclusions, positionals) is placed in `finish()` by a counting sort,
and the finished vectors are exactly the size they hold. Strings are interned
through an open-addressing index into the spec's own text instead of a
`name_table` copy. A 64-entry cache of recently interned addresses, checked
against the bytes, skips the hash for a string given again (a literal, a Lua
string).

Release build, 2026-12-22, on the phase 1 synthetic spec of 150 subcommands
with 20 options each:

| | Phase 1 | Phase 2 |
|---|---|---|
| builder alone (names formatted before the clock) | 165 us | 73 us |
| as phase 1 measured it (6,150 `snprintf` calls inside the loop) | 373 us | 296 us |
| bytes held | 217,728 | 156,712 |
| the six-node test spec | 1,744 bytes | 1,450 bytes |

Most of phase 1's 373 us was the benchmark's own `snprintf`. A Lua table of
that size takes about 370 us on its first Tab, most of it in the Lua C API
walk. The reference's `mytool` example takes 4 us.

Warm Tab, 20,000 repetitions, ns per Tab:

| Line | ns |
|---|---|
| `mytask --` (#308's shape) | 159 |
| `mytask t` (#308's shape) | 116 |
| `mytool --` (full shape) | 264 |
| `mytool --color=a` | 211 |
| `mytool -v deploy rollback ` | 196 |
| `mytool build -j 4 l` | 212 |
| `ls al` (no provider, control) | 148 |

`AllocationTest.AWarmTabOnALuaFullSpecCostsNoHeap` pins a warm Tab on a
full-shape Lua spec at zero real mallocs.

## Fish's files and subtrees on descent (phase 3)

**Fish's files compile into the model.** `fish_spec` and its walk are gone
from lesh. `compile_fish_completions` (`src/ui/fish_completion.cpp`) reads a
`.fish` file into a `builder` on the command's first Tab, and the registry's
fish tier answers through `complete_from_spec` like every other spec. This is
#308 phase 2. The #308 reader is kept under `tests/unit/fish_reference.*` as
the oracle for the equivalence tests.

**The `-n` conditions that name a subcommand map onto nodes.** A condition
is read as `and`-joined terms:

| Term | Meaning in the model |
|---|---|
| `__fish_use_subcommand`, `__fish_<x>_needs_command`, `__fish_<x>_needs_subcommand`, `__fish_<x>_no_subcommand`, `__fish_is_first_arg`, `__fish_is_first_token` | before any subcommand of the command |
| `__fish_<x>_using_subcommand A B`, `__fish_<x>_using_command A B` | the first subcommand is A or B |
| `__fish_seen_subcommand_from A B` | one level further down, A or B |
| `not __fish_seen_subcommand_from ...` | before any subcommand at the level reached |

A line that holds *before* a subcommand belongs to its node alone: its `-a`
words become the node's subcommands, and its options are not persistent. A
line that holds *for* a subcommand holds under it too, because fish's
condition stays true there. Its options are persistent, and its `-a` words
are the operands of that node and of every node below it. An unconditional
line is a line for the command. A word that a condition names but no line
offers (`__fish_seen_subcommand_from start` where `start` is an operand)
becomes a node with the new flag `node_hidden`. A word naming it descends
into it, but the walker does not offer it as a subcommand. Fish offers an
option however often it was given, so every fish option is `repeatable`.

**`$NAME` is a top-level `set` of literal words.** A file's `set -l commands
a b c`, outside any `function`/`for`/`if` block, is remembered, and `$commands`
in a condition, in an `-a` list or after `-c` stands for those words, split
at spaces as the quoted list is. Any other variable and any command
substitution still needs fish. The line is then dropped, as #308 dropped it.
An option line keeps its option without the values.

**What still needs fish is dropped, as before.** That covers a condition
outside the table, `or`, a function of the file's own (`__rg_contains_opt`,
`__bat_no_excl_args`), a `for` loop's variable (npm's `$c`), and an `-a` that
runs something (`(__fish_complete_directories)`, `(__fish_git_branches)`).
`fish_coverage` counts every class, and `lesh_completion_bench fish [dir]`
prints them per file.

**Equivalence.** With the mapping off (`compile_fish_completions(...,
extended = false)`), the spec reader offers exactly what the #308 reader
did: the same adds, descriptions, kinds and file requests. This was compared
as a sorted multiset over every option spelling, every option's value, and
every operand followed by more, across the fixtures and 46 fish files on the
owner's machine (fish 4's embedded set, extracted read-only, plus the
Homebrew vendor directory): 4,535 lines.
`UiCompleteFishSpec.TheSpecReaderOffersWhatThe308ReaderDidOverACorpus` runs
that comparison when `$LESH_FISH_CORPUS` names a directory. With the mapping
on, a file says more, never less. The only answers that change are the ones
the model knows better: `--opt=value`, `-oVALUE` and a short cluster now
reach the option's value.

Coverage over those 46 files (release, 2026-12-22):

| | lines | mapped | of those through a condition |
|---|---|---|---|
| #308 reader | 10,770 | 1,098 | 0 |
| phase 3 | 10,770 | 9,717 (90% of the files' own lines) | 8,616 |

Per command: git 1,502 of 1,674 (#308: 1), uv 3,685 of 3,961 (0), cargo 729
of 772 (0), npm 228 of 484 (0; the rest is a `for` loop's `$c`), tmux 175 of
213 (1), systemctl 76 of 87 (24), ssh 28 of 36 (28), tar 115 of 116 (115),
kill 11 of 13 (11), make 18 of 22 (18), rg 104 of 150 (104; the rest is
`__rg_contains_opt`). docker's and brew's files hold nothing the reader can
use. docker's only loads `docker completion fish`, and brew's every line
has a condition built from its own functions. The cobra-generated files (gh,
helm, kubectl, flux, ...) ask the program itself at Tab and are out of reach
without running it.

**Cost.** Compiling costs about 1.4 times what the #308 parse did, because
it keeps far more: git's 249 KB file is 636 us to parse and 870 us to
compile, uv's 812 KB file is 1.8 ms and 2.5 ms, and tar's 9 KB file is 28 us
and 34 us. The compile remembers the last line's condition, since files
repeat one `-n` for a run of lines, which took git from 1,026 us to 870 us.
A warm Tab walks the compiled spec: about 300 ns for tar's or rg's 110
options, against 900 ns for the #308 walk. Through the whole completer, the
matching and sorting of the candidates dominate (tar's `tar --`: 7.9 us for
111 candidates). `AllocationTest.AWarmTabOnAFishFileCostsNoHeap` pins a warm
Tab at zero mallocs. Building fish's subtrees on descent would save at most the
compile's share over the parse, since every line must still be tokenized to
know where it belongs. The persistent compiled cache (#407, owner
2026-12-21) is what removes the parse.

**A large Lua table compiles one subtree at a time.** A `commands` table of
more than 16 entries (`kEagerCommands`) compiles each entry to its name and
description, a node flagged `node_deferred`. `spec::resolve` stops when the
words descend into one and reports it in `position::deferred`. The walker
then calls the owner's new `owner_hooks::expand`, and the Lua owner records
the subcommand's path and compiles the table again with that subtree whole.
Subtrees already descended into stay whole, and the rest stay names. Smaller
tables compile whole as before, so a hand-written spec's deep mistakes are
still reported at its first Tab. A deferred subtree's mistakes are reported
at the first Tab that descends into it.

Release build, 2026-12-22, the phase 1 synthetic 150x20 table, measured
under load and alternated with main's binary:

| | main (phase 2) | phase 3 |
|---|---|---|
| first Tab, `big sub1 -` | 472 us | 46 us |
| first Tab that descends nowhere, `big su` | (the same walk) | 26 us |
| a second subcommand's first descent, `big sub2 -` | 0 (built) | 30 us |
| `mytool` example, first Tab | 4.4 us | 4.4 us |

Warm Tabs on the phase 2 lines are within noise of main's (`mytool --` 266
to 280 ns against 276, `ls al` 148 against 152).

## Consequences

- One reader serves every source. Fish's files compile into it (phase 3).
  Fig's offline conversion and the persistent compiled cache will target
  `builder` too.
- A Lua spec's deep mistakes are reported at its first Tab, once, with the
  registration's file and line, rather than raised at registration. That is
  the cost of compiling lazily.
- A Lua spec of up to 16 subcommands per level compiles whole on its first
  Tab, which takes a few microseconds. A larger one compiles one subtree at a
  time (phase 3). Each first descent walks the table's top again, so a
  session that visits every subcommand pays more in total than one eager
  compile would. Built-in and offline-converted specs go through the builder
  directly and stay under 100 us at that size.
- A fish file's first Tab costs its whole parse: about 1 ms for git's and
  2.5 ms for uv's. Only the persistent cache removes that cost.
