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
for parsing (`node_options_incomplete`), and an unknown `--opt=`. A spec can describe part of a command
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

## The persistent spec cache (phase 4)

A compiled fish file is written to `${XDG_CACHE_HOME:-~/.cache}/lesh/specs/`
and read back by later sessions instead of parsing the file again.

- **The image** (`src/spec/spec_image.*`, in `lesh_spec`, no I/O). The spec's
  text and its seven row tables are copied verbatim behind a 72-byte header,
  each section 8-aligned. The header holds the magic, a 64-bit `hash_bytes`
  checksum of everything after it, a byte-order marker, `kFormatVersion`, the
  size of every row kind, the caller's key and the caller's extra bytes.
  `command_spec` now reads every table through pointers: a built spec points
  them at its own vectors, and a loaded one points them into the image. The
  loaded spec copies nothing and decodes nothing. Rows have no undefined
  padding bytes (`spare` fields, checked with
  `has_unique_object_representations`), so an image is deterministic.
- **Checked before it is trusted.** A load checks the checksum, then every
  index and text run against its table, and that every parent comes before
  its child, so a parent walk always ends. Any failure counts as a miss and
  the source is compiled again. These checks cost 14.5 us for git's 153 KB
  image, and the checksum is 12.6 us of that.
- **The key** is the source path, mtime in ns, size, inode, device, the
  producer's version (`kFishCompilerVersion`) and the kind. Any change misses,
  and the entry is rewritten the next time it is used.
- **Writes** go to `mkstemp` beside the entry, then `rename`. Two shells
  writing the same entry leave one whole copy. Any failure is silent. Writing
  costs 130 to 400 us, so the session does not write on the Tab. The Tab
  only records the entry as owed, and the session's idle work (#356) writes
  it after the frame that shows the answer.
- **Layout: one file per command, `<command>.<kind>`, read with `read(2)`.**
  Measured against two alternatives in the same run: the same file mapped,
  and one database file holding every entry behind a sorted index, mapped or
  `pread`. Release build, load average about 12, medians of 200 runs, 30
  entries (`lesh_completion_bench fishcache`):

| entry | image | cold (no cache) | hit (`spec()`, probe included) | per-file read | per-file mmap | db mmap | db pread |
|---|---|---|---|---|---|---|---|
| git | 153 KB | 933 us | 35.5 us | 34.2 us | 41.5 us | 44.3 us | 36.9 us |
| uv | 276 KB | 2611 us | 50.6 us | 50.1 us | 55.1 us | 56.0 us | 50.8 us |
| cargo | 54 KB | 305 us | 25.0 us | 23.0 us | 28.0 us | 29.4 us | 23.6 us |
| kill | 1.2 KB | 22 us | 19.3 us | 16.0 us | 23.7 us | 25.0 us | 17.3 us |

  A database `pread` reads as fast as a per-file read, and every mapped
  variant is 5 to 8 us slower because of its page faults and the `munmap`.
  The database would also cost the most to write: adding one command rewrites
  every entry (939 KB for these 30), and two shells adding different commands
  at the same time lose one of the two additions. The per-file layout gets
  the same read speed from the simplest write, which is why it was chosen. A
  hit of about 16 us is mostly `open`, `fstat`, `read` and `close` on this
  machine, and that floor is why files of a few KB gain little.
- **Cleanup**: entries are named after the command, not the source, so a
  stale entry is overwritten rather than added beside the old one. The
  directory holds at most one file per command ever completed. No size cap
  or eviction exists. A temp file left by a crash between `mkstemp` and
  `rename` stays until someone deletes it.

## Fish's own idioms (phase 5)

Phase 3 dropped every line that needed fish to evaluate something. Four of
the commonest such idioms are now read without running anything
(`fish_feature` in `ui/fish_completion.h`; each can be switched off, which
is how the tests compare against phase 3):

- **Helpers in `-a`.** A substitution that is a whole word and calls one of
  fish's own listing helpers becomes the spec's named source:
  `__fish_complete_directories` (directory), `__fish_complete_path` and
  `__fish_complete_suffix` (file; the model filters no files, so the suffix
  is dropped), `__fish_complete_command` (command), `__fish_print_hostnames`
  (host), `__fish_complete_signals` (signal), `__fish_git_branches` (branch
  and remote branch), `__fish_git_local_branches`, `__fish_git_remote_branches`
  and `__fish_git_remotes`. `__fish_complete_subcommand` is a command at the
  first operand only, and a `-f` on its line applies to that operand alone,
  so the wrapped command's words still get files. Users, groups and pids are
  not mapped, because listing them needs imports lesh does not link (phase 1).
  Tags, remote branches without the remote, `user@host` and interfaces are
  not mapped either, because no source lists them.
- **Loops.** A top-level `for x in WORDS`, its words literal or a `$NAME` of
  literal words, is its body read once per word. The body's text is kept as
  offsets into the file, and each word is written in where fish would expand
  `$x`: unquoted or in double quotes, not in single quotes, not escaped, and
  not as part of a longer name. A `set` in the body counts for that pass.
- **The file's own condition functions** (bat's `__bat_no_excl_args`) are
  inlined where a condition calls one with no arguments, when the body is at
  most four statements of mapped conditions. `not` of one is inlined only
  when its body is a single term.
- **Option presence.** `__fish_contains_opt [-s X] NAME`, `__fish_seen_
  argument -s X -l NAME -o NAME` and a file's own `__<x>_contains_opt LONG
  [SHORT]` (rg's), on an option line, become constraints on the option.
  `not` of one is a one-way exclusion (`builder::excluded_by`). A plain one
  is a requirement (`builder::needs`): the option is offered only once one of
  the named options was used. That is the model change: an option row's
  `requirement_count` (a spare byte before) counts entries after its
  exclusions in the same run, and `kFormatVersion` went to 2. A requirement
  that names no option of the file can never be met, so the option stays
  declared for parsing but is never offered. On an operand line the
  condition still needs fish, because the model has no operand that depends
  on an option.

`kFishCompilerVersion` went to 2, so every cached entry is compiled again
once.

**Equivalence.** `UiCompleteFishSpec.PhaseFiveOnlyWidensWhatPhaseThreeMade*`
compiles each file twice, with phase 3's features and with everything, and
compares the specs row by row. A file where no phase-5 reading fired must
compile to the same rows. Elsewhere every phase-3 row must still be there,
unchanged or widened in one of these ways: more choices, more sources, the
default file given up by a newly mapped line's `-f`, or a hidden node
declared. The one row allowed to disappear is an option a loop's `$x`
spelled literally, such as `--$x-all`. Over the 46-file corpus and over
fish 4.9's 1,070 embedded files, every row passes. The #308 equivalence
(features off) is unchanged.

Coverage (release, 2026-12-23, `lesh_completion_bench fish`):

| corpus | lines | phase 3 mapped | phase 5 mapped | helper / loop / presence / inlined |
|---|---|---|---|---|
| phase 3's 46 files | 10,770 | 9,717 (90%) | 10,335 (96%) | 297 / 258 read / 82 / 36 |
| fish 4.9's 1,070 files | 35,175 | 26,884 (78%) | 28,050 (81%) | 317 / 1,009 read / 114 / 0 |

Per command: npm 228 to 469 of 484 (its `for c in ...` loops), uv 3,685 to
3,936 (`__fish_complete_directories`), rg 104 to 148 (`__rg_contains_opt`),
bat 17 to 54 (`__bat_no_excl_args`), git 1,502 to 1,521, hg 40 to 529.

**Cost.** Measured under load (load average about 14), alternated with
main's binary, minimum of three runs. A file none of this touches compiles
as before: git 861 to 869 us, tmux 164 to 165, tar 32 to 34, uv 2,537 to
2,658 (the binary's phase 3 mode alone measured 2,609). A file it touches
pays for what it now reads: npm 187 to 782 us and hg 521 to 2,037 us,
because each loop body is read once per word, so the spec is several times
larger (npm's image is 20 KB, now 74 KB); bat 33 to 54 us and rg 62 to 79 us
for the inlined functions and option lookups. That is paid once per changed
file. A cached first Tab reads the image: npm 21 to 32 us, rg 18 to 25 us,
git 40 to 39 us. Warm Tabs are unchanged where the candidates are (rg 6.4 us,
tar 7.9 us, git 1.0 us). npm's `npm install --` goes from 0 candidates in
161 ns to 22 in 1.6 us. The walk itself pays for requirements in `still_open`:
rg's 108 options take 366 ns, up from 284. Warm Tabs stay at zero mallocs
(`AllocationTest.AWarmTabOnAFishFileCostsNoHeap` and `...OnACachedFishSpec...`
now include the phase 5 fixtures).

## Lua builtins (#422)

A Lua builtin declares its arguments in the same table (`lesh.builtin{ name,
run, desc, usage, help, options, commands, positional, args }`), and the
compiled spec does four jobs. Completion reads it from a registry slot of its
own, after a user provider of the name and before the core. `spec::check`
(`src/spec/check.h`) walks a line the way the command would parse it and stops
at the first word it refuses; the builtin's trampoline runs it before `run`
(status 2 and a did-you-mean message), `spec::write_help` answers `--help` and
`help NAME`, and the highlighter paints the refused word `error.argument`. A
`lesh.lazy` line may carry a command's spec, so the command completes, answers
`--help` and refuses a bad line without loading its module.

Release, 2026-12-22, a 5-option, 4-subcommand spec: the check before a call
costs 15 ns for `music stop`, 213 ns for a 9-word line, and 4 ns for a
builtin with no spec while 100 others have one (one hash). With an empty
`run`, a whole call takes 1.38 us against 0.85 us for a plain builtin; the
difference is mostly the parsed view's Lua tables, refilled in place. The
check allocates nothing (`AllocationTest`). Compiling one spec takes 4.6 us
and holds 1,136 bytes. Registering 100 spec'd builtins takes 2.1 ms against
0.36 ms for 100 plain ones, including the chunk's parse, and keeps 235 KB of
spec tables on the Lua heap. 100 lazy commands with specs take 0.83 ms
against 0.22 ms bare, and keep 89 KB.

## Git's options (#464)

Without fish's file, `git commit --am<Tab>` had nothing to offer. Three sources
now fill git's spec, one subcommand at a time.

- `src/ui/git_options.cpp` is a text of 27 KB with the options, their values and
  a short description each, for 22 subcommands and git itself. The descriptions
  are lesh's own: git's documentation is GPL. The text is read the first time a
  subcommand is completed.
- Git itself. `git <cmd> --git-completion-helper-all` prints the options that
  the installed git takes, hidden ones included. Where it has answered, a
  described option it did not name is not offered, and one that lesh has no
  words for is offered bare. `log` and `show` name only some of their options,
  so for those the answer adds and does not remove. The same goes for a git
  too old for the `-all` form.
- `git.fish`, when there is one, describes what lesh has no words for and adds the
  options that lesh lacks, except long ones that git's answer has ruled out.

The question to git runs aside in the loop's idle time (`event_loop::run_aside`),
never on the key, so the first list may come without the answer. Only names from
`git --list-cmds=parseopt` are asked, because a builtin outside that list ignores
the flag and does its work: `fast-import` wrote files when tried. This also keeps
`git-foo` scripts and git aliases from being run. The child gets an empty
repository of its own in the cache directory, no configuration, no optional locks,
stdin from `/dev/null` and five seconds, after which its group is killed. The
answers are stored beside the other specs as `git-commit.helper`, keyed by the git
binary's inode, size and mtime. On macOS `/usr/bin/git` is a stub that can open an
installer, so the git behind `xcode-select` is asked instead.

`--no-` forms are held back until `--no` is typed. An option that needs a value is
offered with its `=`.

Measured in release on 2026-12-24: the first Tab in a session builds a subcommand
in 0.3 to 0.4 ms. After that a Tab takes 1 us for `git commit --am`, 3 us for
`git commit --` and 8 us for the 122 options of `git log --`. A letter typed into
the open list takes under 1 us. The binary grew by 55 KB, 27 KB of it the text.

## The files that changed (#475)

`git add ` and Tab offers `.` first and then the files that changed, each with a
word for what happened to it. `src/ui/git_changes.cpp` asks git and keeps the
answer; `git_completion::offer_changes` decides what each subcommand takes:

| Subcommand | Offered |
|---|---|
| `add` | `.`, changes in the working tree, new files, conflicts |
| `restore` | `.`, changes in the working tree; with `--staged` the staged ones |
| `checkout --` | as `restore`, without `.` |
| `diff` | changes, then branches and tags; with `--cached` the staged ones |
| `stash push`, `commit` | changes to tracked files, staged or not |
| `rm` | the ordinary files, and the deleted ones |

A file is left out where git would refuse it or lose its contents: `restore`
empties a file added with `-N`. What the line names already is left out too. The
ordinary files are listed for `--source`, a commit on the line,
`--pathspec-from-file`, `--git-dir`, outside a repository, and when the letters
typed begin no changed name.

Two runs make an answer: `git rev-parse` for where the shell stands in the
repository, then `git status --porcelain=v2 -z`. They run aside, like the question
for options, with optional locks, the fsmonitor, prompts and the pager off, and
submodules' files not looked at. A clean filter in the repository's configuration
can still run when a file's time or size has changed, as it does under fish and
zsh.

The space after `git add` or `git restore` asks, and so does the one after `--` for
the others. Otherwise the Tab does. An answer is good for two seconds, and ends
earlier when a command runs or the directory changes. A run is stopped after five
seconds or 2 MiB, and that directory is not asked about again for a minute.

A Tab that comes before the answer shows nothing for up to 400 ms. The
`completion_wait` effect tells the loop which action to run again when the answer
comes, if the line and the cursor are the same. After 400 ms the ordinary files
open. An open popup takes a later answer (#407, below); a menu below
the line keeps its rows.

Measured in release on 2026-12-24, on a loaded machine. Once the answer is there, a
Tab takes 1 to 2 ms from the key to the row on the screen. A Tab typed together
with the line takes 37 to 44 ms in a small repository and 105 to 141 ms in one of
50,000 files (361 ms on the first run). A space on a line that is not git's costs
under 0.1 us.

## The names in a repository and a project (#407)

**A repository's names** come from `src/ui/git_refs.cpp`, which reads the files
below `.git` and never runs git. It finds the directory that `-C` names, follows
the `.git` file of a worktree or a submodule, and reads `HEAD`, `refs/`,
`packed-refs`, `config` and two reflogs.

Local branches come first, in the order they were last used: `checkout: moving
from A to B` in HEAD's reflog says so, for up to 64 branches. The rest follow by
name, then remote branches, then tags. #461's rule, at most five used rows above an
alphabetical list, does not apply to these names. After `switch`, `checkout`, `merge`,
`rebase` and `branch -d` the current branch goes behind the other local ones, so the
first row is the branch used before it. Everywhere else it is the first.

| Line | Offered |
|---|---|
| `checkout`, `merge`, `rebase` | branches, remote branches, tags; `checkout` files too |
| `switch` | branches, and the remote ones as `git switch` takes them: `topic` for `origin/topic`, unless two remotes have one |
| `branch -d`, `branch -r -d` | local branches; remote ones |
| `tag -d` | tags |
| `push`, `fetch`, `pull` | remotes with their URL, without the password or token in it |
| `push origin` | branches and tags |
| `push --delete origin`, `fetch origin`, `pull origin` | the branches of `origin` |
| `stash pop`, `apply`, `drop`, `show` | `stash@{n}` with its message, the newest first |

Git's own aliases stand among the subcommands with their expansion as the
description, and `git co ` completes as `git checkout `. One that starts with `!`
is offered and not followed.

A Tab compares the size, times and inode of the files with those it has read, so
only what changed is read again. The key reads up to 1 MiB of `packed-refs` and
4096 directory entries. The rest is read in pieces of 512 KiB in the loop's idle
time, while the list waits as it does for `git status` (#475). A list has at most
5000 names; with more in the repository, the ones that match the word are taken, and
each letter asks again. On a network or external disk the child of #474 looks first,
and nothing is read in idle time.

Not read: a repository with reftables, `includeIf`, the system's configuration and
`GIT_CONFIG_GLOBAL`. With `--git-dir`, `--work-tree` or `--bare`, no names are
offered.

**A project's names** come from `src/ui/project_completion.cpp`. `npm run`, `yarn`,
`pnpm` and `bun` take the scripts of the nearest `package.json`, each with its
command. `make` takes the targets of the makefile that make would read, with
`-C`, `-f` and literal `include`s followed and `## text` as the description.
Neither program is run. Patterns and names with a variable in them are left out. A
file above 1 MiB is not read.

**Names from files are not trusted.** A name with a control character, a character
that reverses the direction of text, or a `-` in front is not offered. In a
description such characters become blanks. What goes into the line is quoted as every
candidate is. `stash@{0}` needs no quotes: a pair of braces behind some other byte,
with no comma, `..` or brace in it, is plain text to lesh, zsh and bash. With zsh's
`braceccl` on it is not, and is quoted.

### make's sections and its marked targets

A `##@ Text` line opens a section, and `##@` alone closes it. With
`lesh.complete{ groups = true }` the menu below the line lists the targets under
these titles, in the file's order: a group's number from `LESH_PAGER_GROUP_OWN`
(128) on stands for a title that comes with the answer. The popup has no header
rows for any group, and none for these.

A target whose text has `[prod]` or `[danger]` in it, in any case, wears the role
`popup.danger` (`panel.danger` for every panel, `menu.danger` below the line). It
links to `command.unknown`, which is red. The selected row keeps the colour.

## The files that suit a command (#407)

`tsc` takes `.ts` files and `tar xf` an archive. They stand first in the list, by
name; every other file and directory follows, by name. When none of the files
suits, the list is as it was.

A value of the spec model says which: `suits`, a list of words. A word with a dot in
front is the end of a name, whatever its case; any other is a whole name
(`Dockerfile`). The image of a cached spec holds it, so its format is version 3.

- A fish file says it with `__fish_complete_suffix`, whose endings go into `suits`.
- For a command whose own source says nothing there is a table in
  `src/ui/suitable_files.cpp`. The first Tab that lists files for a command makes a
  small spec from its rows. That spec orders files and offers nothing.
- An operand's row may hold for the first operand only: what follows
  `python x.py` is the program's own.
- A provider the user wrote is left alone, and so is a shell function's answer.
- There is no field for it in the Lua table yet.

## Options from the manual page (#407)

`foo -` and Tab, where no provider and no fish file knows `foo`: the options are read
from its manual page. No program runs for it, neither `foo --help` nor `man`: an
unknown program asked for its help may do something else. The source of the page is
read as text (`src/ui/man_options.cpp`); mdoc, the man macros and what pandoc,
docbook, pod2man and go-md2man write are understood. Each option comes with the first
sentence about it. On the machine it was written on, 1821 of 3189 pages gave
options; most of the others are about formats, functions and subcommands without any.

- **Which page.** `$PATH` finds the file, and `share/man` beside its `bin` has the
  page, or beside the `bin` a link leads to. So it is the page of the program that
  would run. `cargo build -` looks for `cargo-build` first.
- **When.** Never on a key. The Tab waits as it does for git (#475), the idle work
  finds and reads the page, and the list opens. A page is kept for the session and in
  the spec cache as `<command>.man`. One that was missing is looked for again after
  the next command.
- **Not read:** compressed pages, pages over 2 MiB, and pages on a disk that may not
  answer. The command then has no options, as before.
- git is left out: its own source has said what it knows.

## Docker's containers and images (#407)

`docker stop`, `exec`, `logs`, `rm`, `run`, `rmi` and the others that take a container
or an image get their names from Docker itself, over the Unix socket the program would
use. The docker program does not run. Only two requests exist:
`GET /containers/json?all=1` and `GET /images/json`.

- **Which socket:** `DOCKER_HOST`, else the context of `DOCKER_CONTEXT` or
  `config.json`, else `/var/run/docker.sock`. A `tcp:` or `ssh:` address is not asked,
  and a line with `-H` or `--context` in it gets nothing.
- **When:** the idle work connects and asks, and the loop's poll reads the answer. A
  Tab waits up to 400 ms, as for git (#475). An answer is good for two seconds and
  until the next command.
- **No socket** means no names and no wait. A Docker that takes the question and says
  nothing for a second is not asked again for half a minute.
- `stop`, `kill`, `pause`, `exec`, `attach`, `top`, `port` and `stats` offer the running
  containers, `start` those that are not, `unpause` the paused ones. A name that is on
  the line already is left out. The description is the image and the state.
- What stands behind the container of `exec` or the image of `run` is not docker's, and
  is answered as before.

## The names everyday commands take (#407)

**Hosts** (`ssh`, `scp`, `sftp`, `rsync`, `mosh`, and the value of `-J`;
`src/ui/ssh_hosts.cpp`). They come from `~/.ssh/config` or the file of `-F`, from what
it includes, and from the names in `known_hosts` that are not hashed. The description is
`User@HostName` where the configuration has them. At most 64 files and 1 MiB of
configuration are read, and only again when a size or a time changed. A key is never
opened: `Include ~/.ssh/*` finds them too, so a file that a pattern found is left out
when it has a name keys have (`id_*`, `*.pem`) or a `NAME.pub` beside it. `Match` lines
and names with `%` or `$` in them are not worked out.

**Processes** (`kill`, `pkill`, `pgrep`, `killall`; `src/ui/process_names.cpp`). The kernel
is asked, not `ps`: `sysctl` on macOS, `/proc` on Linux. Offered are the user's own, or all
for root, first those that were started from a terminal, and the newest before the others.
The description is the command line. `kill node` offers the numbers of the processes with
a word that begins like that, as zsh does. `sudo kill` still lists the user's own only.
`pkill -` and `killall -` offer the signals beside the options.

**Homebrew's packages** (`src/ui/brew_names.cpp`): `uninstall`, `upgrade`, `reinstall`,
`info`, `services start` and their like offer the installed formulae and casks with their
versions, `untap` the taps. They are the folders below `$HOMEBREW_PREFIX`, or below the
place brew has by default. `install` offers nothing: what could be installed is not in
those folders.

**Contexts and namespaces** (`src/ui/kube_names.cpp`) for `kubectl --context`, `-n` and
`config use-context`, for helm, flux, k9s and stern, and for kubectx and kubens. They
come from the files of `--kubeconfig`, `$KUBECONFIG` or `~/.kube/config`. No cluster is
asked, so a namespace that no context has is not offered. The file holds keys and tokens
as well: only its `contexts` and `current-context` are looked at, and the text is
overwritten after that.

**Pages of the manual** (`src/ui/manual_names.cpp`) for `man`: the names of the files in
the folders of `$MANPATH`, or else in those that `man` finds from `$PATH` and the
system's own, the developer tools' among them. Behind a name stand its sections, and
`man 3` or `-S 3` leaves those of that section. No page is opened, so a compressed one
is offered too. `man -k` and `-f`, and a system without
pages, have the command names, as before.

**Users and groups** (`src/ui/account_names.cpp`) for `chown` and `chgrp`: from
`/etc/passwd` and `/etc/group`, and with them `$USER` and those who have a home in
`/Users` or `/home`. The calls that would know them all (`getpwent`) ask a directory
service, which may wait for a server, so they are not made. People stand first and the
system's `_names` last. Behind `user:` stand the groups.

**The parts of a cargo project** (`src/ui/cargo_names.cpp`): `--bin`, `--example`,
`--test` and `--bench` offer the targets, `-F` the features and optional dependencies,
`-p` the packages of the workspace, and `cargo remove` the dependencies, or with `--dev`
those for tests. They are read from the nearest `Cargo.toml`, the workspace's above it and
those of its members, with the file names in `src/bin`, `examples`, `tests` and
`benches`; `cargo metadata` is not run. As for cargo itself, the targets are those of
the package the shell stands in, unless `-p` or `--workspace` says otherwise. A member
that only a path in a dependency makes one is not found.

**Python's packages** (`src/ui/pip_names.cpp`) for `pip uninstall`, `show` and
`install -U`: the names of the `*.dist-info` folders with their versions, for the `pip`
that the command would run, of an environment too. Its first line says which Python.
Apple's `/usr/bin/pip3` is no script and offers nothing.

The lists that are made this way are `background_names`: never read
on a key but by the idle work in small pieces, while the Tab waits up to 400 ms as for
git (#475); good for two seconds and until the next command; in no cache and no log; and
nothing of them exists before the first Tab behind one of their commands.

**A project's packages** (`src/ui/project_completion.cpp`): `npm uninstall`, `update`,
`outdated` and their like, and those of yarn, pnpm and bun, offer what the nearest
`package.json` asks for, with the version. Not with `-g`.

## An answer that comes after the list (#407)

When the 400 ms are over the list is made without the source. If the source answers
later, the completion runs once more (`k_completion_late`):

- **Popup open:** the new rows replace the old ones. The row the user is on stays
  selected and stays on its line of the screen. If that row is not among the new ones,
  the popup keeps its old rows. The selection never moves by itself.
- **Letters typed meanwhile** filter the open popup, and the late answer is for the
  word as it is now.
- **Nothing open:** the popup opens, if the line and the cursor are where they were and
  the popup is what completion uses (`auto`, or `menu = "popup"`).
- **Closed with Esc:** it stays closed. That lasts until another word begins, as for
  every popup (#453).
- **A menu below the line** keeps its rows. Its grid would move under the user.

## Completion functions of the shell (#487)

bash's completion files register functions with `complete`, and Tab asks them. A
command with a registration of its own, or any command once `complete -D` is
there, is answered by it and not by lesh's sources, as in bash. Every other
command keeps the sources above.

The completer never runs shell code. It is called in the middle of an editor's
step, so the first question finds the registration and waits, as for a program
that has not answered (#475), but without the clock. The loop then runs the
function the way it runs a widget's (`event_loop::run_in_place`): reactors
parked, the frame standing, the terminal in the editor's modes. The action that
asked runs again and finds the answer in `function_completions`.

- **One door.** `runtime/shell_completion.h` has two calls: is anything
  registered for this command, and run it. zsh's `compdef` functions, once lesh
  has the builtins they need, are a second table behind the same two.
- **Only a key asks.** A pause in the typing shows nothing for such a word. A
  letter typed into the open list filters it, and closes it where the answer does
  not cover the longer word.
- **No time limit**, as bash and zsh have none. Ctrl-C ends the function and
  leaves the line as it was.
- **Output.** What the function and its commands write to descriptors 1 and 2
  goes to a file without a name and is put above the line afterwards, without
  control sequences. A program that opens the terminal itself, as fzf does, draws
  on it, and the frame is drawn anew. Descriptor 0 stays the terminal.
- **State.** The function runs in the shell: variables and the working directory
  stay changed, `$?` does not. The `COMP_` names and `$COMPREPLY` are unset
  afterwards, as in bash.
- **`$COMP_TYPE` is 37**, what readline's `menu-complete` says. A row chosen in
  lesh's menu goes into the line as it is, and cobra's files (gh, kubectl, helm)
  write a description behind each match for 9.
- **Cost.** Without a registration a Tab pays one load and one test, and a key
  nothing.

lesh differs from bash where it knows the line better: after `if`, `!` and inside
`$(` the function runs, and a redirection's target is always a file.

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
  2.5 ms for uv's. With the persistent cache (phase 4), that cost is paid
  once per changed file, not once per session. A later session's first Tab
  reads the image: 35 us for git, 51 us for uv.
