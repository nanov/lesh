# ADR-0026: One command spec model that every completion source compiles into

**Status:** Proposed (#407 phase 1; the Lua surface for the full model is open)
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

## Consequences

- One reader serves every source. Fig's offline conversion, the persistent
  compiled cache and fish's reader (which could compile into the model rather
  than keep `fish_spec`) all target `builder`.
- The Lua surface for subcommands, option values, positional slots and named
  sources is not decided. #407's owner comments settle the model but not the
  table shape, and #422's sketch (`flags`, subcommands inside `args`) differs
  from #308's shipped `options` / `args`. Until the owner picks, the Lua
  compiler accepts only #308's shape.
- A Lua spec's deep mistakes are reported at its first Tab, once, with the
  registration's file and line, rather than raised at registration. That is
  the cost of compiling lazily.
- Whether a large spec compiles per subtree on descent is left to measurement
  (#422's refinement). Measured in this phase: the six-node test spec holds
  1,744 bytes; a synthetic spec of 150 subcommands with 20 options each
  builds in 373 us and holds 218 KB (vector capacities included). The build
  allocates per pending row, so trimming the builder is the first step if a
  bulk source makes the first Tab too slow.
