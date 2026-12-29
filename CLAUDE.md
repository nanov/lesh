## Agent skills

### Issue tracker

Issues live as GitHub issues on `nanov/lesh`, managed via the `gh` CLI. See `docs/agents/issue-tracker.md`.

### Triage labels

The five canonical triage roles, each label string equal to its name. See `docs/agents/triage-labels.md`.

### Domain docs

Single-context — one `CONTEXT.md` and `docs/adr/` at the repo root. See `docs/agents/domain.md`.

## Model tiers

Owner's standing directive, repo-wide: implementation task tickets are
dispatched to subagents, and **Opus-class is the gate for implementation**.
Drop to Sonnet-class only when the ticket is really clear — every decision
made, the brief precise, nothing left to interpret; Haiku-class only for
mechanical sweeps. The ticket brief plus the spec index is a task agent's
whole context; briefs are written for that. Grilling, charting, review and
merge judgment stay on the orchestrating session's model. A task agent that
hits a genuine design question stops and returns it to the tracker rather
than deciding on a cheaper tier.

## Measuring

Two numbers, two binaries, and they are not interchangeable.

**The gate is sanitized.** `ctest --preset debug` runs the unit tests and the
differential corpus under ASan/UBSan/LSan. This is where boundary inputs live -
#59, #62 and #63 each found real undefined behaviour from a one-line input the
conformance suite never sends. Never report a fix as verified without it.

**The scoreboard runs release.** `python3 tools/conformance.py` defaults to
`./build/release/lesh` and takes about two minutes; the same sweep on the debug
binary takes about twenty-eight and scores **six lower**, because ASan intercepts
the signals `kill2-p.tst` asserts. Build it with `cmake --preset release &&
cmake --build --preset release -j8`. The tool refuses and tells you how if the
binary is absent, rather than quietly measuring the wrong thing.

**Task agents run the gate once; conformance is the orchestrator's** (owner,
2026-08-31). A dispatched implementation agent verifies with its targeted gtest
filter plus ONE full `ctest --preset debug` on its committed tree - no
conformance baseline, no after-run, no release build for measurement. The
conformance sweep runs once per merge on the orchestrating session, compared
per-file against the stored baseline from the previous merge. Behavioral
differential harnesses (vs `gls`, `/bin/ls`, coreutils) are not measurement and
stay with the agent. Exception: a ticket whose acceptance criterion is itself a
release-binary measurement (an RSS curve, a bench number) keeps that one check.

**A merge also runs the release `lesh_tests`** (#350, ADR-0019). mimalloc is
gone (ADR-0019, "Allocator decision"): every build runs the system malloc
behind `lesh::tl::alloc` and behind the Lua hook in `src/lua/runtime.cpp`, so
the heaps no longer differ between debug and release. The run stays because
the release binary still differs in what the gate cannot see: it links with
`-nostdlib++`, defines FlatBuffers' `operator new[]`/`delete` in
`src/flatbuffers_operators.cpp` (release only), turns libc++'s verbose abort
into `__builtin_abort`, and is built with ThinLTO and O3. No CMake test preset
covers it; the command is `cmake --preset release && cmake --build --preset
release -j8 && ./build/release/lesh_tests` (about 90 s). `lesh --version`
prints the build type only.

**A merge's release step also runs `python3 tools/dynamic_surface.py`** (#357)
after building release. The release lesh links only libSystem; the script
reads `otool -L` and `dyld_info -imports` and fails on a new dylib, on any
library's import count going up, or on a weak-def import, against
`tools/dynamic_surface.baseline`. The baseline only moves down: when a change
drops imports, run it with `--update` and commit the new file. It is also a
ctest test (`dynamic_surface`), registered in Release configurations on macOS
only, so `ctest --preset debug` never lists it.

**A merge's release step also runs `python3 tools/vitals.py`** (#417) after
building release, about 20 s. It measures four starts (`-c true`, a one-line
script, the first prompt without a configuration and with
`tools/vitals_init.lua`) and fails when instructions are more than 1%, page
faults more than 2 or system calls more than 1 over `tools/vitals.baseline` for
this kind of machine. Times are printed and never fail. `noise` is a copy of the
same binary; a failure with noise over half the limit says to run it again. Page
faults also move with the machine's load and the build folder (#538): compare
with the binary of the previous merge, in turns, before calling them a
regression. When a growth is wanted, run it with `--update` and commit the
baseline with the reason. A new kind of machine or macOS version needs its own
`--update`, from main. Run `tools/order_file.py` first when the layout moved. It
is in no ctest preset; single operations are `tools/operations.py`.

**There is ONE shell.** `LESH_FRONTEND` and `spec_run.py --frontend` are gone with
`src/legacy/` (#28); nothing reads the variable, and the corpus runs on one axis.
A command remembered from an older session that still sets it is harmless, and its
output is the shell you wanted either way.

**A plain lesh is the lesh preset, which is zsh - scripts and `-c` too** (#329,
ADR-0018). `set -o zsh` is no longer an option but `emulate zsh`, and `set +o zsh`
is `emulate sh`. Each corpus picks its preset: spec_dash runs lesh as `--emulate
sh` (braces off, POSIX readonly), spec_bash as `--emulate bash`, spec_zsh as
`-o shwordsplit -o globsubst +o nomatch` on both shells, spec_zsh_native plain.
Conformance gets the sh preset from argv[0], since the yash suite runs the testee
as `sh`. Probing a POSIX question by hand, run `lesh --emulate sh -c ...`; a bare
`lesh -c` answers zsh's way. A unit test asserting POSIX's answer installs sh
(`state.install_emulation({emulation::sh, true})`); a default `shell_state` is
the lesh preset.

**Never probe deep recursion or fork chains on the DEBUG binary - it panicked
this machine twice (2026-12-17).** On macOS every process forked from the
ASan build costs the kernel ~150k-330k `VM.map.entries` (release: ~70; bash
the same), so ~40-60 nested `$( )`/subshell levels exhaust the kernel zone and
the machine panics ("zone map exhausted ... VM map entries"). Fork-heavy or
unbounded-recursion probes run on `./build/release/lesh`, under `ulimit -u 64`;
if a debug run must nest, cap it well under 20 levels. Watch with
`zprint | awk '$1=="VM.map.entries"{print $7}'` (no sudo needed; a healthy
idle machine is ~330k).

**Never invoke `third_party/yash-tests/run-test.sh` directly.** It has no timeout
and reaps nothing, so one hung case spins a core until you notice - nineteen
minutes, once, on this machine. `tools/conformance.py` gives every case its own
process group and kills by group, and it clears the stale `.trs` files that would
otherwise be counted as this run's. Six times on this map a runner defect has
masqueraded as a shell bug, and this is the cheapest one to fall into.

**Editor-only changes need no sweep.** A change confined to `src/leshper/` or to
leshnici's PROMPT MODULES (`src/leshnici/prompt/`: `modules.*`, `git.h`,
`git_head.*`) cannot move the corpus or the conformance score - not because the
binary leaves that code out (`lesh` links `lesh_leshper`, and `lesh_leshnici`
above `lesh_ui` since #170), but because the conformance corpus is non-interactive: every case runs
a script on a pipe, and nothing in it ever enters the line editor. Iterate with
`./build/debug/lesh_tests --gtest_filter='Leshper*:Leshnici*'` (milliseconds),
adding `:Grapheme*` when positions or width are involved. The full sanitized gate
still runs once at merge; the exemption is from the sweeps, not the gate.
**leshnici's BUILTINS are NOT exempt** (#165). `src/leshnici/coreutils/`
(`builtins.*`, `ls.cpp`, `cat.cpp`, `head.cpp`, `tail.cpp` and `byte_stream.h`)
are shell builtins, not editor code: they run
in a script the moment it says `set -o leshnici`, and the seam that reaches them
is in `src/runtime/` (`extension_builtin`, `shell_state::set_extension_builtins`,
`try_run_builtin`, `classify_builtin`'s state-aware overload). A change to either
side runs the sweeps. A change to `grep/` there also runs
`python3 tools/grep_diff.py` (#436), which compares it with macOS's grep and,
when `ggrep` is installed, GNU grep. Their suites are `LeshniciBuiltins*`,
`LeshniciGrep*` and `LeshniciUtilities*`; `Options*` and `BuiltinRegistry*` are the seam's other
readers and belong in the same filter.
**`src/ui/` is NOT exempt** - the host is the interactive path itself, and
`UiPty` execs the real `lesh` binary, so a change there can move both. Its
suites are the `Ui*` ones (`UiLoop*`, `UiSession*`, `UiReactorFiber` - where the
phase, the group park and the tick's two slice positions are asserted; it
replaced `UiWorkers` when #202 replaced the pool with one fiber per reactor -,
`UiKnowledge*`,
`UiLoopProposals`, `UiLoopExecution` and `UiPtyExecution` - where #208's two
execution modes are each asserted twice over, once per mode -, and since #168
Phase B `UiHighlight`, `UiAutosuggest`,
`UiHistorySearch`, `UiComplete*`, `UiCommandKind`, `UiReactorTheme`, `UiPty` -
which was `LeshperPty` and is renamed for the same rule: a suite that execs the
real binary over a pty is the host's, not the editor's - and since #170
`UiPrompt*`, which was `LeshperPrompt*`: the prompt engine is `src/ui/prompt/`
because a prompt renders shell facts), and the filter above deliberately leaves
them out: `Leshper*` is the editor, `Ui*` is the host that drives it (#168). A
`src/ui/` change runs
`--gtest_filter='Ui*:Leshper*'` and then the sweeps. **`src/ui/` is where the
KNOWLEDGE lives now** - the highlighter, the autosuggester, the history searcher,
the completion sources, the shell's tables and, since #170, the prompt engine
all live there - so a change that looks like "just the editor" is a
`src/leshper/` change and a change to any of those is not. The one exception the
exemption still leans on:
`lesh_leshper` links `lesh_substrate` and nothing else, so a `src/leshper/` change
provably cannot reach syntax, the runtime or a file descriptor.

**`src/fiber/` IS NOT EXEMPT** (#202; #198 said this is when the exemption would
stop, and it did). It rested on `lesh_fiber` linking `lesh_substrate` and nothing
else WHILE nothing above it linked `lesh_fiber`. The second half is gone:
`event_loop` owns a `fiber::scheduler`, `lesh_ui` links the target, and every
reactor the editor has runs on a fiber - so `src/fiber/` is reached by `src/ui/`,
which is the interactive path itself. **A `src/fiber/` change runs
`--gtest_filter='Fiber*:Ui*'` and then the sweeps**, exactly as a `src/ui/` change
does; add `Leshper*` when what changed can reach a reactor's compute.

`Fiber*` alone (tens of milliseconds, including two `fork()`ed guard-page cases
and the death tests) is still the right iteration loop, and it is still where the
LeakSanitizer control for parked fiber stacks lives - which means something only under `ctest --preset debug`. **A green
`lesh_tests` is not a green gate**: LSan runs at process EXIT, so the leak a
fiber's stack holds shows up after the last `[ PASSED ]` line and only `ctest`
turns it into a red case. #202 found exactly that - 1915/1915 green, the process
leaking 512 KB.

**And `Fiber*` is a suite where RELEASE is not the same test.** Its guard-page
cases are about what the machine does rather than about what the code says: the
overflow case passed in debug for four tickets while the optimizer turned its
recursion into a jump in release, so it proved nothing there (#203). After
touching `src/fiber/` or those tests, run
`./build/release/lesh_tests --gtest_filter='Fiber*'` as well.

**`LESH_EXECUTION` is the one variable that selects anything** (#208), and it is
NOT the retired `LESH_FRONTEND`: there is still one shell. `LESH_EXECUTION=inline`
makes an accepted line run on the host's own stack instead of on the execution
fiber - the shell exactly as it ran before #208, with every foreground wait a
blocking `::waitpid`. Both modes are gated: `UiLoopExecution` and `UiPtyExecution`
run every case twice, and `UiPty`'s harness takes the value as its third
constructor argument. Unset is the fiber. If a hang or a fork-related sanitizer
report ever appears under a command, this variable is the first bisect.

**Job control is one table** (#275): `src/runtime/jobs.{h,cpp}` holds the jobs,
`job_builtins.cpp` has `jobs`, `fg`, `bg`, `disown` and `%n`, and the executor
waits, signals and hands over the terminal. The table is allocated at the first
`&` or the first stop. `cat`, `head` and `tail` that would read the terminal, and
`tail -f`, run in a child at the prompt so that Ctrl-Z can stop them. A change
there runs `--gtest_filter='*UiPtyJobs*:Cooperation*'` (every case in both
execution modes) and the three `jobs.spec` files, then the sweeps. Conformance
excludes job control, so it proves nothing about it.

**Type-ahead stays in the kernel** (#264, #500). The editor reads one byte at a
time and never past an Enter, so what is typed behind it is the command's. On
macOS a command runs without ICANON while the input queue may wrap
(`ui::terminal::note_read`; ICANON comes on only over an empty queue, or one of
at most 256 bytes quiet for 10 ms); `cat` then ends on Ctrl-C, not Ctrl-D.

**`LESH_SPAWN=fork` puts every external command back on fork+exec** (#290).
Unset, a simple command with no terminal to hand over starts with `posix_spawn`:
a script, `lesh -c`, and the commands inside a `&` job or a `$( )`. Since #352
here-docs and here-strings spawn too: the shell fills a pipe (up to 64 KiB) or
an unlinked temp file before the command starts, so no writer is forked. A
here-doc or here-string whose text fails `expands_without_effects`, several
inputs on one fd (multios), an operand whose expansion could assign, fail or
run something, noclobber, `<>` and a self-dup keep the fork, and so does every
command typed at a prompt: there the shell hands over the terminal, and a
suspended spawn (`POSIX_SPAWN_START_SUSPENDED`) would lose a Ctrl-Z that comes
before its SIGCONT (#483, #532). A startup file's and a hook's command does take
that spawn, terminal and all, on macOS (`spawns_with_terminal`), and a program in
the last stage of a typed pipeline spawns into the producers' group while one of
them lives (#523). Since never-fork phase 1 a PIPELINE of
externals and pure builtins spawns too, at top level without a terminal and as a
whole `$( )` body (`run_pipeline_without_fork`): externals are spawned, a pure
builtin stage runs in the shell and feeds the next stage like a here-string
(64 KiB, then a forked writer). Stages with functions, compound commands or
effects keep the fork. `ExecutorPipelineEquivalence` runs every case in both
lanes, and `tools/nofork_cases.py` is the five-case yardstick. `expands_without_effects` is that test, for a
redirection operand and for a `$( )` body's words alike (#303): reads and the
`:-` `-` `:+` `+` `#` `##` `%` `%%` operators pass; `=`, `?`, `$( )`, a
backquote, `$(( ))`, a non-literal subscript, `LINENO` and anything under
`set -u` do not.
`spawn_lane_fits` in `executor.cpp` is the list. Since #291 it also turns off
the no-fork `$( )` lanes: a body of one external command spawned straight
onto the capture pipe (`capture_without_fork`), a body of one pure builtin
(echo, printf, print, pwd, true, false, test, `[`, `:`) run in the shell into
an `output_sink`, and since #296 `$(<file)` read by the shell
(`read_capture_file`). Under the switch, or when the operand fails
`expands_without_effects`, `$(<file)` forks and the child reads the file, so
the output is the same in both lanes. `cmd &` keeps its fork on purpose: posix_spawn cannot set the
SIGINT/SIGQUIT ignore POSIX requires. It does NOT turn off #306's exec in
place - the last command of a `&` or `( )` child replacing that child - on
purpose, so `$!` is the command's pid in both lanes. Read once at startup. If a
command's signals, fds or status differ between a script and the prompt, set it
and compare. `ExecutorSpawnEquivalence` runs every case in both lanes.

**`LESH_LAST=wait` keeps the shell for the last command of `lesh -c`** (#420).
Unset, the last command of `-c` replaces the shell (exec in place), as dash and
zsh do, unless something could still run after it: a trap with a handler, a
deferred EXIT trap, a zshexit hook, `set -m`, an interactive shell. It reuses
#306's claim walk (list tail, `&&`/`||` right side, the taken `if`/`case`
branch, a brace group or `( )` whose redirections apply first); a pipeline,
`!`, loops, function calls, `eval` and `time` stop it. One rule for every
preset. Scripts and stdin are not claimed, like dash, bash and zsh. Read once
at startup. `LastInPlaceEquivalence` runs every case both ways.

**`LESH_SUBSHELL=fork` puts every `$( )` of shell code back on a fork** (#331
phases 3 and 4). Unset, a `$( )` body starts in a layer of the shell itself
(`capture_in_layer`): its output goes to a string through `output_sink`, and
leaving the layer undoes what the body changed. Functions, `eval`, `.`, `read`,
`alias` and nested `$( )` run there. The body forks only where it meets
something the layer cannot carry (`fork_out_of_layer`, the lazy fork): an
external, a pipeline, `&`, a coprocess, a process substitution, `exec cmd`,
`ulimit`, a trap on a real signal, a hook or extension builtin, a builtin that
writes fd 1 itself (`set`, `trap`, `export -p`, ...; `builtin_fits_layer` is the
list), a redirection or `[ -t 1 ]` that reaches fd 1. The child goes on from
there with the layer's state, and the parent reads its output into the same
string, reaps it, abandons the body and leaves the layer. A body that starts
with an external or a pipeline, `$(<file)`, xtrace and a ZERR trap keep the
forked lane; the #291/#296 no-fork lanes are still tried first. A redirection
of fd 1 inside the body sets the string aside until it is restored. A SIGINT
ends the body as it ended the child, with status 130, and stays pending for the
shell: with a trap the trap runs and the line goes on, without one a script dies
and the prompt abandons the line. The switch
also makes the last stage of a pipeline typed at a prompt a process again, which
the shell otherwise runs itself (#523, `last_stage.cpp`). Read once at startup.
`SubshellLayerEquivalence` runs every case in both lanes, and
`SubshellLayerInterrupt` and
`UiPtyExecution.ControlCInALayeredCommandSubstitution...` send the SIGINT in
both.

**`LESH_SCRIPT=exec` puts lesh's own scripts back on a re-exec of lesh** (#330).
Unset, a script lesh would have exec'd itself for - one with no shebang (the
ENOEXEC fallback, which re-ran `own_path`) or one whose shebang names this
binary (`#!/path/to/lesh -e`, `#!/usr/bin/env lesh`, compared by inode) - runs
in the forked child with no exec: `fresh_run` in `main.cpp` defaults the caught
signals, closes the close-on-exec fds, clears the runtime's globals, sets
`environ` to the block the exec would have passed and runs main's own startup
on the argv the kernel would have built. In the spawn lane the shell forks for
it instead of calling `posix_spawn`. `script_host.h` says what is classified and
what falls back to the exec: a shebang the kernels could read differently, an
interpreter that is not this image (a rebuilt binary), an invocation main would
refuse or that would be interactive, more than a sixteenth of the stack limit
inherited from the ancestors (a script calling itself), and the `exec` builtin.
One difference stays: `ps` shows the parent's command line, not the script's.
Finding a lesh shebang costs an open, a read and a close, paid once per
pathname: `script_verdicts` remembers every file that is not a lesh script,
filled in the shell before it forks, so a repeated command execs exactly as
it did before #330 (same calls, parent instructions within noise of base).
A remembered answer is never re-checked - a file rewritten into a lesh script
keeps being exec'd for the rest of the session, which is slower, never wrong.
Read once at startup. `ScriptInPlaceEquivalence` and
`UiPty.AScriptRunInPlaceSeesWhatAReExecedOneDid` run each case both ways. The
conformance runner starts the testee as `sh`, and every script without a
shebang it runs now takes this path.

**Per-file scores reproduce exactly; totals do not across environments.** Measure
before and after in the same environment and quote the delta, never a remembered
baseline. Four tickets on this map have opened with a headline number that was
already stale, so re-measure before working one. Under parallel agents, quote
per-file numbers only - a total measured under load is worthless.

## Tool routing

Serena and the built-ins overlap; each capability has one owner. Numbers below
were measured on this repo - see `serena-evaluation.md`.

**Serena's context prompt says Read and Edit are FORBIDDEN. That is wrong here,
and this file overrides it.** For a one-line change `Edit` sends 14 bytes where
`replace_symbol_body` sends the whole 1,035-byte body. The crossover is around
**15 lines**: below it use `Edit`, at or above it use `replace_symbol_body`,
which sends only the new text where `Edit` must quote old and new (~2x at 77
lines). Neither is forbidden.

**Serena owns symbol identity.** `find_symbol`, `find_referencing_symbols`,
`find_declaration`, `rename_symbol`. It is the only side that knows a
translation unit: renaming one of the two same-named `FakeVars` test classes
touched the right 2 sites, while a correct word-boundary regex silently
corrupted an unrelated file. Use `rename_symbol` whenever a name might be
ambiguous.

**Grep owns distinctive names.** Renaming `has_pattern_characters` across 5
files produced a byte-identical diff via `rename_symbol` and via
`grep -rlw | xargs perl -pi`. Reach for Serena when the identifier is also an
English word - "who uses `executor`" is 2 semantic hits against 106 grep hits.

**`get_diagnostics_for_file` before you build.** It agreed with
`clang++ -fsyntax-only` on every file tested. Cheaper than a build for
type errors; it is not a substitute for `ctest --preset debug`, which is still
the gate.

**Serena has no move, inline, or supertype lookup** on the LSP backend - those
are JetBrains-only. Use `git mv` plus perl, and read the class declaration.

**Serena line numbers are 0-based; `Read` and grep are 1-based.** Add one when
crossing over, or the closing brace goes missing.
