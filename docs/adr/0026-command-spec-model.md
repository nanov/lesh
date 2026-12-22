# ADR-0026: One command spec model that every completion source compiles into

**Status:** Accepted (#407 phase 1 built the model; phase 2 the Lua table shape, decided by the owner 2026-12-22)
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

## Consequences

- One reader serves every source. Fig's offline conversion, the persistent
  compiled cache and fish's reader (which could compile into the model rather
  than keep `fish_spec`) all target `builder`.
- A Lua spec's deep mistakes are reported at its first Tab, once, with the
  registration's file and line, rather than raised at registration. That is
  the cost of compiling lazily.
- A Lua spec compiles whole on its first Tab. That is a few microseconds for a
  hand-written spec. A very large one (thousands of options) costs a few
  hundred microseconds once, which is where compiling a subtree on descent
  (#422's refinement) would pay off. Built-in and offline-converted specs go
  through the builder directly and stay under 100 us at that size.
