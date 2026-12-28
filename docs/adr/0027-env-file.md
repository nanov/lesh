# ADR-0027: The env file

**Status:** Accepted
**Date:** 2026-12-28
**Amends:** [ADR-0012](0012-init-lua-and-the-luajit-runtime.md), the order of init.lua and the rc.

Issue #355. The owner accepted the eight points of the proposal in its comments.

## Context

`lesh -c` and a script read no file, so programs that run `$SHELL -c` did not find
what a user's PATH adds. zsh has `.zshenv` for this.

## Decision

**One file, `${XDG_CONFIG_HOME:-~/.config}/lesh/env`, in shell code.** Lua would
cost every `-c` a Lua state, and the snippets that belong here
(`. "$HOME/.cargo/env"`) are shell code. Every lesh in the lesh preset reads it
before anything else. The sh, bash and zsh presets do not, and there is no login
file and no file in `/etc`. `lesh -f` turns it off, and no variable does.

**`main` opens it, the executor runs it** (`start_shell`, `run_env_file`). An
absent file costs that one failed `open`. A script run in place (#330) goes through
the same `start_shell`, so it reads the file like one that was exec'd. The file has
an executor of its own, so a job it starts in the background is not in the shell's
job table.

**zsh's rules, except where a mistake would reach every script.** An error is
printed and ends the file, errexit and ZERR look at nothing in it, `exit` ends the
shell. Unlike zsh:

- `$?`, `$pipestatus`, `$_`, `$0` and the positional parameters are put back.
- errexit and noexec are put back to what the command line said.
- `${x?}` ends the file and not the shell.
- What is no regular file counts as absent. zsh waits for a FIFO's writer.

**Order: the env file, the shell rc, init.lua.** This turns ADR-0012's order of the
last two round. init.lua has the last word, as it already had after a `lesh.reload`,
which does not run the rc again.

**Repeats leave PATH once, after the file.** Dropping them on every assignment,
the first plan, would make scripts differ from zsh. An empty entry is an entry like
the others.

**A file that starts lesh is stopped at the third level.** zsh goes on without end.
While the file is read, `LESH_ENV_DEPTH` is in the environment of what it starts,
and it is gone afterwards. The second level still reads the file, because a tmux
server started there keeps the variable for all its shells.

**Its exports also go into the process's own environment**, where `getenv` reads
the locale, the time zone, the terminal and the paths of lesh's other files. Without
that a shell and the shell started inside it could keep their history in two places.

**Tools and tests must not read the developer's file.** `tools/memory_guard.py`,
which every tool starts, and `tests/unit/test_main.cpp` point `XDG_CONFIG_HOME`
elsewhere.
