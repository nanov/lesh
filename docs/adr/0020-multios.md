# ADR-0020: multios

**Status:** Accepted
**Date:** 2026-12-20

Issue #353, from #347. zsh -f is the oracle.

## Context

The lesh and zsh presets have `multios` on. Before #353, `echo hi >a >b` opened
both files and wrote only to the last: a stayed empty where zsh writes hi to
both. The owner ordered a refusal first ("multios not supported yet", status 1,
command not run), then the real thing: output to every target, input from
every source, and a writer that finishes before the command's status is
reported. Under sh and bash the last target wins, as POSIX says.

## Decision

**A pipe and one writer process per multio fd.** `apply_redirections` walks a
command's redirections left to right as before. A second target for an fd in
the direction it already has joins it: the fd becomes a pipe, the earlier
target and the new one are kept as spare copies (fd 10 and up, close-on-exec),
and later redirections see the pipe, so `>a >b 2>&1` sends stderr to both
files and `>a 2>&1 >b` sends it to a only, as zsh does. After the last
redirection, one writer is forked per multio. An output writer copies each
block to every target in order and drops a target whose write fails. An input
writer reads each source to its end in order, here-document bodies and
here-strings (#352) included.
A redirection that does not join (another direction, `<>`, `>&-`) drops the
fd's multio and replaces it.

What joins:

- A file, `>>`, `>|`, a duplication `>&n`, and each word of a brace target
  `>{a,b}` or `<{a,b}`.
- A pipeline stage's pipe, which counts as the first target or source of the
  stage's own redirections: `echo hi >a | cat` writes to both, and
  `echo P | cat <a` reads P and then a. A `$( )` capture is not a target.
- The multio's own pipe, by `>a >b >&1`, would never end. zsh writes every
  earlier target a second time instead, and so does lesh.

**Why a process and not the shell.** The command can run in the shell
itself: `echo`, a function, `{ ...; }`. It can write more than a pipe holds
before it returns, so the copying has to run beside it. A fiber does not help:
the shell has one thread (ADR-0011), and a builtin's `write(2)` on a full pipe
blocks that thread. The only way to stay in the shell would be to hand
builtins a buffer instead of an fd, which breaks the moment a function runs an
external command. A forked writer handles builtins, functions, compound
commands and external commands the same way, and it is what zsh does.

**Who waits for the writer.** The command's status is reported only after
every writer has finished, so `echo hi >a >b; cat a` has no race.

- Redirections applied in the shell, around a builtin, a function or a
  compound command: the writer's pid goes into the restore array as a
  `saved_fd::writer` entry. `restore_fds` puts every fd back first, which
  drops the shell's holds on the pipe, then reaps the writer.
- Redirections applied in a forked child that is about to exec: nobody would
  be left to wait. `fork_command_from_writers` forks once more. The grandchild
  execs the command; the child waits for it, closes its own holds on the
  pipes, reaps the writers, and exits with the command's status, re-raising
  the signal if the command was killed by one. The shell's wait sees that.
- A forked child that runs the command itself and exits (a pipeline stage's
  builtin, a redirection-only command) calls `finish_orphan_writers` before
  `_exit`.
- `exec >a >b` gives the shell's own fds to the multio. Nothing waits for
  that writer; it ends when the shell's last holder of the pipe closes.

**A feeder ends with its command (#524, 2026-12-29).** The writer of an input
multio is a feeder. It used to be waited for like the others, so
`echo a | true </dev/tty` came back only after a line was typed, and that line
was lost; a fifo or a slow pipe held up a script the same way. Now:

- The feeder waits for its source and for the pipe together. `select(2)`
  reports the pipe's write end as readable once no reader is left, and then
  the feeder exits without reading. `poll(2)` does not know `/dev/tty` on
  macOS.
- Whoever ran the command closes its own holds, sends the feeder SIGURG and
  then reaps it. This reaches a feeder that is blocked in a read because
  another process took what `select` saw.
- If a background reader still holds the pipe, the feeder hands over to a
  child that nobody waits for, which delivers the remaining sources. A
  terminal is not among them: it belongs to the prompt again.
- A feeder in a job keeps the default SIGTSTP and SIGTTIN, so it stops with
  the job and `fg` continues it. A feeder of a command the interactive shell
  runs itself (`{ cat; } <a </dev/tty`) joins the group that has the terminal
  before each read. zsh's feeder stays behind there, and its cat sees the end
  of the input.

What is left: the feeder does not know whether a running command wants more,
so a line typed while the command runs goes to the command even if it never
reads it. zsh does the same. And if the command ends after `select` returned
and before the `read` a few instructions later, that one read is lost, at most
8 KiB and from a terminal usually one line.

**Multios stay off the spawn lane.** `redirections_fit_spawn` refuses a
command with a second target for any fd. The spawn lane restores fds right
after `posix_spawn`, and reaping there would block on a pipe the command
still holds. Inside `$( )` it would also stop the shell from reading the
capture the writer may be filling. The fork lane waits in the right order.

**The cost is paid only by a multio.** A command with no redirection returns
from `apply_redirections` before any state is built. A command with one target
per fd pays a few bit operations per redirection, and saves each fd once
instead of once per redirection. On release, base efe88ee, the #322 while
loop, `-c true` and a 10k `echo x >f` loop retire the same instruction counts
as before, within noise.

## Consequences

- A forked command with a multio is two processes and the writers. `$!` for
  `cmd >a >b &` is the waiting child, not the command, so `kill $!` does not
  reach the command.
- An output writer ignores the keyboard and job-control signals and `SIGPIPE`.
  It ends when its pipe does. If a background job started inside `{ ...; } >a >b`
  holds the pipe, the group's status waits for that job.
- Redirection errors keep lesh's status 2 where zsh says 1. That difference
  predates #353, and the spec cases do not depend on it.
- zsh refuses some shapes lesh accepts: fds above 9 without `{var}`, and a
  close or a `<>` on an fd that has a multio ("multio failed", "file mode
  mismatch"). In those cases lesh copies, or replaces the multio.
