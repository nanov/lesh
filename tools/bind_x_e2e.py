#!/usr/bin/env python3
"""Drives `bind -x` + `leshper` with the REAL atuin, fzf and zoxide (#186 step 2).

The unit suite's `UiPtyExecution` cases run a fake TUI with atuin's shape; this
is the same mechanism against the tools themselves, kept out of the suite
because it needs three third-party binaries and their TUIs' timing:

  a. atuin: `_atuin_search`, adapted from `atuin init zsh` line for line, bound
     to Ctrl-R. Enter in atuin's TUI puts the picked command on the line AND
     runs it (`__atuin_accept__:` -> `leshper accept-line`); Tab puts it on the
     line only, and the user's Enter runs it.
  b. fzf: a picker over a fixed list, driven through fzf's own TUI (a query
     typed, Enter), whose pick is appended to the line and not run.
  c. zoxide: `cd "$(zoxide query ...)"; leshper reset-prompt`, zoxide's widget
     shape, with a `{path}` prompt that has to show the new directory.

NOTHING OF THE USER'S IS TOUCHED: HOME, the atuin config/database/key files and
zoxide's data directory are all under a fresh temporary directory, and the
user's own `~/.leshrc` is never read (HOME points elsewhere).

A tool that is not installed is SKIPPED, not failed.

Usage: tools/bind_x_e2e.py [path-to-lesh]   (default ./build/debug/lesh)
"""

import fcntl
import os
import pty
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

TIMEOUT = 20.0
ANSI = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b[()][A-Za-z0-9]|\x1b[=>]|\r")


def find_tool(name, extra=()):
	for candidate in extra:
		if os.access(candidate, os.X_OK):
			return candidate
	return shutil.which(name)


ATUIN = find_tool("atuin", [os.path.expanduser("~/.atuin/bin/atuin")])
FZF = find_tool("fzf", ["/opt/homebrew/bin/fzf"])
ZOXIDE = find_tool("zoxide", ["/opt/homebrew/bin/zoxide"])

# atuin's zsh widget, in lesh: `zle -N` + `bindkey` is `bind -x`, `zle
# reset-prompt` and `zle accept-line` are `leshper`'s two verbs, and `[[ == ]]`
# is a `case`.
#
# THE TUI RUNS AS A FOREGROUND COMMAND, not inside `$( )`. atuin's own widget
# captures it with `$( ... 3>&1 1>&2 2>&3)`, and in lesh that cannot work today:
# a command substitution's child is put in a process group of its own, which is
# never the terminal's foreground group (#160's rule, "a command substitution
# that reads the tty fails cleanly instead of taking the terminal"), so the TUI's
# first read of the terminal fails or stops it. A foreground command is handed
# the terminal like any typed one; atuin draws on its stdout (the terminal) and
# answers on its stderr, which goes to a file the function reads back.
# `SUBST_RC` below is atuin's exact shape, run separately as a probe of that rule.
ATUIN_RC = r"""
_atuin_search() {
  _f=$(mktemp)
  ATUIN_SHELL=zsh ATUIN_LOG=error ATUIN_QUERY=$BUFFER atuin search "$@" -i 2>"$_f"
  output=$(cat "$_f"); rm -f "$_f"
  leshper reset-prompt
  if [ -n "$output" ]; then
    RBUFFER=''
    LBUFFER=$output
    case $LBUFFER in
      __atuin_accept__:*)
        LBUFFER=${LBUFFER#__atuin_accept__:}
        leshper accept-line;;
    esac
  fi
}
bind -x '<C-r>' _atuin_search
"""

# The same widget with atuin's own `$( )` capture, verbatim.
SUBST_RC = r"""
_atuin_subst() {
  output=$(ATUIN_SHELL=zsh ATUIN_LOG=error ATUIN_QUERY=$BUFFER atuin search "$@" -i 3>&1 1>&2 2>&3)
  leshper reset-prompt
  if [ -n "$output" ]; then
    RBUFFER=''
    LBUFFER=$output
    case $LBUFFER in
      __atuin_accept__:*)
        LBUFFER=${LBUFFER#__atuin_accept__:}
        leshper accept-line;;
    esac
  fi
}
bind -x '<C-r>' _atuin_subst
"""

# fzf as a foreground pipeline, for the same reason: it reads its keys from
# /dev/tty, which a `$( )` child cannot.
FZF_RC = r"""
_fzf_pick() {
  _f=$(mktemp)
  printf '%s\n' 'echo fzf-one' 'echo fzf-two-$((5 + 5))' | fzf --height 6 --reverse >"$_f"
  sel=$(cat "$_f"); rm -f "$_f"
  if [ -n "$sel" ]; then LBUFFER=$LBUFFER$sel; fi
  leshper reset-prompt
}
bind -x '<C-t>' _fzf_pick
"""

ZOXIDE_RC = r"""
_z_jump() { cd "$(zoxide query deep)" && leshper reset-prompt; }
bind -x '<C-g>' _z_jump
"""


class Shell:
	def __init__(self, path, home, env):
		master, slave = pty.openpty()
		fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
		pid = os.fork()
		if pid == 0:
			os.setsid()
			fcntl.ioctl(slave, termios.TIOCSCTTY, 0)
			os.dup2(slave, 0)
			os.dup2(slave, 1)
			os.dup2(slave, 2)
			if slave > 2:
				os.close(slave)
			os.close(master)
			os.chdir(home)
			os.execve(path, [path], env)
			os._exit(127)
		self.pid = pid
		self.master = master
		self.slave = slave
		self.log = ""

	def pump(self, seconds=0.05):
		deadline = time.time() + seconds
		while True:
			left = deadline - time.time()
			if left <= 0:
				return
			r, _, _ = select.select([self.master], [], [], left)
			if not r:
				return
			try:
				chunk = os.read(self.master, 65536)
			except OSError:
				return
			if not chunk:
				return
			text = chunk.decode("utf-8", "replace")
			# A TERMINAL ANSWERS A CURSOR-POSITION QUERY, and both TUIs ask one
			# before they draw inline (crossterm's and fzf's `--height`): without
			# the reply atuin gives up with "the cursor position could not be
			# read". The position is not what is under test, so any valid one is.
			for _ in range(text.count("\x1b[6n")):
				os.write(self.master, b"\x1b[20;1R")
			self.log += text

	def plain(self):
		return ANSI.sub("", self.log)

	def send(self, text):
		os.write(self.master, text.encode())

	def wait_for(self, needle, timeout=TIMEOUT, times=1):
		# A COUNT over the uncoloured log: the log holds everything the session
		# ever wrote, so a second occurrence has to be told from the first.
		deadline = time.time() + timeout
		while time.time() < deadline:
			if self.plain().count(needle) >= times:
				return True
			self.pump(0.05)
		return self.plain().count(needle) >= times

	def settle(self, seconds=0.4):
		self.pump(seconds)

	def close(self):
		try:
			self.send("\x15exit\r")
			self.pump(0.5)
		except OSError:
			pass
		try:
			os.kill(self.pid, signal.SIGKILL)
		except ProcessLookupError:
			pass
		try:
			os.waitpid(self.pid, 0)
		except ChildProcessError:
			pass
		os.close(self.master)
		os.close(self.slave)


results = []


def check(name, ok, detail=""):
	results.append((name, ok))
	# The detail is the session's tail, worth reading only when something failed.
	print(("  PASS  " if ok else "  FAIL  ") + name + (("   " + detail) if detail and not ok else ""))


def tail(shell, n=600):
	return repr(shell.plain()[-n:])


def atuin_env(home):
	config = os.path.join(home, ".config", "atuin")
	data = os.path.join(home, ".local", "share", "atuin")
	os.makedirs(config, exist_ok=True)
	os.makedirs(data, exist_ok=True)
	with open(os.path.join(config, "config.toml"), "w") as f:
		f.write(
			f'db_path = "{data}/history.db"\n'
			f'key_path = "{data}/key"\n'
			f'session_path = "{data}/session"\n'
			f'record_store_path = "{data}/records.db"\n'
			'auto_sync = false\n'
			'update_check = false\n'
			'enter_accept = true\n'
			'search_mode = "fuzzy"\n'
			'filter_mode = "global"\n'
			'inline_height = 12\n'
			'[daemon]\nenabled = false\n')
	return {"ATUIN_CONFIG_DIR": config}


def seed_atuin(env, command):
	started = subprocess.run([ATUIN, "history", "start", "--", command], env=env,
	                         capture_output=True, text=True, timeout=30)
	hid = started.stdout.strip()
	if not hid:
		return False, started.stderr
	ended = subprocess.run([ATUIN, "history", "end", "--exit", "0", "--duration", "1000", hid],
	                       env=env, capture_output=True, text=True, timeout=30)
	found = subprocess.run([ATUIN, "search", "--cmd-only", "atuin-picked"], env=env,
	                       capture_output=True, text=True, timeout=30)
	return command in found.stdout, ended.stderr + found.stderr


def main():
	path = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./build/debug/lesh")
	if not os.access(path, os.X_OK):
		print(f"no lesh binary at {path}; build it first")
		return 2

	# REALPATH, so the shell's `$PWD` and the prompt's `~` contraction agree on
	# one spelling (macOS's temporary directory is behind `/var` -> `/private/var`).
	home = os.path.realpath(tempfile.mkdtemp(prefix="lesh-bind-x-e2e-"))
	os.makedirs(os.path.join(home, "projects", "deep-target"))
	env = {
		"PATH": os.pathsep.join(
			[os.path.dirname(t) for t in (ATUIN, FZF, ZOXIDE) if t]
			+ [os.environ.get("PATH", "/usr/bin:/bin")]),
		"TERM": "xterm-256color",
		"HOME": home,
		"LANG": "en_US.UTF-8",
		"XDG_CONFIG_HOME": os.path.join(home, ".config"),
		"XDG_DATA_HOME": os.path.join(home, ".local", "share"),
		"_ZO_DATA_DIR": os.path.join(home, "zoxide"),
	}

	rc = "prompt '[{path}]>'\n"
	if ATUIN:
		env.update(atuin_env(home))
		env["ATUIN_SESSION"] = subprocess.run([ATUIN, "uuid"], env=env, capture_output=True,
		                                      text=True, timeout=30).stdout.strip()
		ok, detail = seed_atuin(env, "echo atuin-picked-$((6 * 7))")
		check("atuin: throwaway history seeded", ok, detail.strip()[:200])
		rc += ATUIN_RC
	if FZF:
		rc += FZF_RC
	if ZOXIDE:
		os.makedirs(env["_ZO_DATA_DIR"])
		subprocess.run([ZOXIDE, "add", os.path.join(home, "projects", "deep-target")], env=env,
		               check=True, timeout=30)
		rc += ZOXIDE_RC
	with open(os.path.join(home, ".leshrc"), "w") as f:
		f.write(rc)

	shell = Shell(path, home, env)
	try:
		check("prompt painted", shell.wait_for("[~]>"), tail(shell))

		if ATUIN:
			# ENTER IN ATUIN'S TUI: on the line and run.
			shell.send("atuin-pick")
			shell.wait_for("atuin-pick")
			shell.send("\x12")   # Ctrl-R
			drew = shell.wait_for("echo atuin-picked-$((6 * 7))", timeout=10)
			check("atuin: the TUI drew the seeded command", drew, tail(shell))
			shell.settle(0.5)
			shell.send("\r")
			check("atuin: Enter put it on the line and ran it",
			      shell.wait_for("atuin-picked-42\n"), tail(shell))
			check("atuin: the accepted line is in the scrollback after the prompt",
			      shell.wait_for("[~]>echo atuin-picked-$((6 * 7))"), tail(shell))
			shell.settle()

			# TAB IN ATUIN'S TUI: on the line only.
			shell.send("\x12")
			shell.wait_for("echo atuin-picked-$((6 * 7))", times=3, timeout=10)
			shell.settle(0.5)
			shell.send("\t")
			shell.settle(1.0)
			check("atuin: Tab did not run it", shell.plain().count("atuin-picked-42\n") == 1,
			      tail(shell))
			shell.send("\r")
			check("atuin: the user's Enter then ran it",
			      shell.wait_for("atuin-picked-42\n", times=2), tail(shell))
			shell.settle()

		if FZF:
			shell.send("echo pre; ")
			shell.wait_for("echo pre; ")
			shell.send("\x14")   # Ctrl-T
			check("fzf: the TUI drew", shell.wait_for("fzf-one", timeout=10), tail(shell))
			shell.send("two")
			shell.settle(0.5)
			shell.send("\r")
			check("fzf: the pick was appended to the line",
			      shell.wait_for("echo pre; echo fzf-two-$((5 + 5))"), tail(shell))
			shell.settle(0.5)
			check("fzf: and not run", "fzf-two-10\n" not in shell.plain(), tail(shell))
			shell.send("\r")
			check("fzf: Enter ran the whole line",
			      shell.wait_for("pre\n") and shell.wait_for("fzf-two-10\n"), tail(shell))
			shell.settle()

		if ZOXIDE:
			shell.send("kept")
			shell.wait_for("kept")
			shell.send("\x07")   # Ctrl-G
			check("zoxide: the prompt shows the jumped-to directory, the line kept",
			      shell.wait_for("[~/projects/deep-target]>kept"), tail(shell))
			shell.send("\x15pwd\r")
			check("zoxide: the shell is there",
			      shell.wait_for(os.path.join("projects", "deep-target") + "\n", times=1),
			      tail(shell))
	finally:
		shell.close()

	# ATUIN'S OWN `$( )` SHAPE, as information and not as a check: it is expected
	# to fail while a command substitution's child cannot read the terminal.
	if ATUIN:
		with open(os.path.join(home, ".leshrc"), "w") as f:
			f.write("prompt '[{path}]>'\n" + SUBST_RC)
		probe = Shell(path, home, env)
		try:
			probe.wait_for("[~]>")
			probe.send("\x12")
			drew = probe.wait_for("echo atuin-picked-$((6 * 7))", timeout=5)
			print(("  INFO  " if not drew else "  NOTE  ")
			      + "atuin with its own `$( )` capture: "
			      + ("the TUI drew" if drew else "the TUI never drew (a `$( )` child cannot "
			                                     "read the terminal)"))
		finally:
			probe.close()
	shutil.rmtree(home, ignore_errors=True)

	for name, tool in (("atuin", ATUIN), ("fzf", FZF), ("zoxide", ZOXIDE)):
		if not tool:
			print(f"  SKIP  {name}: not installed")
	failed = [name for name, ok in results if not ok]
	print(f"{len(results) - len(failed)}/{len(results)} passed")
	return 1 if failed else 0


if __name__ == "__main__":
	sys.exit(main())
