# Diagrams

Each diagram has an `.excalidraw` source, which opens in excalidraw.com or the
VS Code Excalidraw extension, and an `.svg` export beside it. Both were drawn
from `main` on 2026-12-21. If the code moves, the code is right and the
diagram is stale.

## fiber-model: one thread, cooperative fibers

`fiber-model.excalidraw`, `fiber-model.svg`

The interactive process and what runs where. One OS thread hosts
`event_loop::turn()`, which is the only code that resumes a fiber. The
`fiber::scheduler` gives slices to three kinds of fiber: the emitters
(highlighter, autosuggester, `lesh_logo`), the idle fiber, and the execution
fiber that runs every accepted line. The waiter table is how a parked
`wait_child` gets its answer. Below the process are the kernel pieces the loop
polls (terminal, signal self-pipe) and the ways a child starts. The side panel
covers fiber states, the `LESH_*` switches, and how this differs from bash, zsh
and fish.

Drawn from:

- `docs/adr/0011-one-thread-cooperative-fibers.md` (and ADR-0009, which it
  supersedes)
- `src/fiber/scheduler.h`, `src/fiber/stack.cpp`
- `src/ui/loop.cpp`: `turn`, `poll_timeout_ms`, `tick_fibers`, `lane_for`,
  `idle_body`, `quiesce`, `resume_after_execution`, `execution_body`,
  `run_the_line`, `service_awaits`, `push_keys_to_command`
- `src/ui/loop.h`: `fiber_group`, `sliced_lanes`, `signal_hub`, the
  `cooperation` adapter
- `src/ui/reactors.cpp` (the registered reactors and their `kPollEvery`)
- `src/runtime/cooperation.h` (`wait_child`, `await_readable`,
  `await_deadline`)
- `src/leshper/abi.h` (staged writes and the commit)
- `src/lua/key_bindings.h` (Lua coroutines on the host stack)
- `CLAUDE.md` paragraphs on `LESH_EXECUTION`, `LESH_SPAWN`, `LESH_SCRIPT` and
  `LESH_TYPEAHEAD`; issues #202, #208, #264, #290, #291, #330

## fiber-sequence: a keystroke, a suggestion and a command

`fiber-sequence.excalidraw`, `fiber-sequence.svg`

Twenty steps on five lifelines (kernel, host, autosuggester, execution fiber,
child), shaded by phase. Steps 1 to 8: a keystroke wakes the poll, the commit
cancels the old suggestion walk, the autosuggester yields every 256 history
entries, and the host polls the terminal with a zero timeout between slices.
Steps 9 to 20: Enter arrives with `ls` typed after it, `quiesce()` parks the
emitters and pushes `ls` back to the kernel with TIOCSTI, the execution fiber
forks `sleep 1` and parks in `wait_child`, the host keeps turning until the
SIGCHLD byte, then wakes the fiber and returns to the prompt, which reads `ls`.

Drawn from the same files, mainly `turn`, `quiesce`, `run_the_line`,
`service_awaits` and `push_keys_to_command` in `src/ui/loop.cpp`.
