#!/usr/bin/env python3
"""Regenerate src/lesh.order, the order the release linker lays functions in (#435).

A non-interactive run calls a few hundred of lesh's 5,000 functions, and laid out
by source file they sit on some sixty 16 KB pages, each of which is a page fault.
The order file puts them side by side. The list is what the scripts below reach,
in the order they first reach it, and after them what a prompt reaches: a start
with a small init.lua, a few keys, one command (#354).

  cmake --build --preset release && python3 tools/order_file.py

needs lldb (`xcrun lldb`) and a release binary with its symbols. A name that no
longer exists is ignored by the linker, so a stale list costs page faults and
nothing else: run this when startup has moved, not on every change.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BINARY = ROOT / "build" / "release" / "lesh"
ORDER = ROOT / "src" / "lesh.order"

# First what every start does, then what ordinary scripts do.
SCRIPTS = [
	"true",
	r"""
a=1; b=two
f() { local c=$1; echo "$c $b"; return 0; }
for i in 1 2 3; do f "$i"; done
if [ "$a" = 1 ] && test -n "$b"; then echo yes; else echo no; fi
case $b in t*) echo match;; *) ;; esac
echo "${b#t}" "${b%o}" "${c:-d}" $((a + 2)) >/dev/null
while [ "$a" -lt 3 ]; do a=$((a + 1)); done
printf '%s %d\n' x 3
set -- p q; shift; echo "$1" "$@" "$#"
export V=1; unset V
cd /; echo *; x=$(echo sub); y=$(pwd)
cat <<END
text $x
END
. /dev/null; eval 'echo e'; ( echo subshell ); trap 'echo bye' EXIT
command -v ls; read -r line </etc/shells
""",
	"/usr/bin/true; /usr/bin/true && /bin/echo x | /bin/cat >/dev/null; y=$(/bin/echo z); /bin/ls / >/dev/null 2>&1; /usr/bin/true & wait",
]

# A prompt: the calls most configurations make, then keys typed at it.
INIT_LUA = r"""
lesh.keymap.set("emacs", "<A-x>", "undo")
lesh.prompt.set("{path:cyan.bold} {git:magenta.bold} {char:blue.bold:» #} ")
lesh.complete{ menu = "popup", auto = true }
lesh.theme.set{ suggestion = "240", keyword = "4" }
lesh.alias{ ll = "ls -l" }
lesh.opt.autosuggest = true
"""
KEYS = b"true\recho hi\x7f\x7fx\rexit\r"

LLDB = r'''
import lldb

def functions(debugger, argument, result, internal):
	debugger.SetAsync(False)
	target = debugger.GetSelectedTarget()
	points = target.BreakpointCreateByRegex(".", target.GetExecutable().GetFilename())
	error = lldb.SBError()
	info = lldb.SBLaunchInfo(open(argument + ".args").read().split("\0"))
	info.SetEnvironmentEntries(open(argument + ".env").read().split("\0"), False)
	terminal = open(argument + ".tty").read()
	if terminal:
		for fd in (0, 1, 2):
			info.AddOpenFileAction(fd, terminal, True, True)
	process = target.Launch(info, error)
	with open(argument, "w") as out:
		while process.GetState() == lldb.eStateStopped:
			thread = process.GetSelectedThread()
			if thread.GetStopReason() == lldb.eStopReasonBreakpoint:
				symbol = thread.GetFrameAtIndex(0).GetSymbol()
				out.write("_" + (symbol.GetMangledName() or symbol.GetName()) + "\n")
				points.FindLocationByID(thread.GetStopReasonDataAtIndex(1)).SetEnabled(False)
			process.Continue()
'''


def reached(arguments, tmp, terminal=""):
	module, names = tmp / "functions.py", tmp / "names"
	module.write_text(LLDB)
	(tmp / "names.args").write_text("\0".join(arguments))
	(tmp / "names.tty").write_text(terminal)
	(tmp / "names.env").write_text("\0".join([
		"PATH=/usr/bin:/bin", "TERM=xterm-256color", "LANG=en_US.UTF-8", f"HOME={tmp}",
		f"XDG_CONFIG_HOME={tmp}", f"XDG_CACHE_HOME={tmp}", f"XDG_DATA_HOME={tmp}"]))
	subprocess.run(["xcrun", "lldb", "-b",
		"-o", f"command script import {module}",
		"-o", "command script add -f functions.functions functions",
		"-o", f"functions {names}", str(BINARY)],
		check=True, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
	return names.read_text().splitlines()


def reached_at_a_prompt(tmp):
	(tmp / "lesh").mkdir(exist_ok=True)
	(tmp / "lesh" / "init.lua").write_text(INIT_LUA)
	ours, theirs = os.openpty()
	os.write(ours, KEYS)
	drain = subprocess.Popen(["/bin/cat"], stdin=ours, stdout=subprocess.DEVNULL)
	try:
		return reached(["-i"], tmp, os.ttyname(theirs))
	finally:
		drain.kill()
		drain.wait()
		os.close(theirs)
		os.close(ours)


def main():
	order = {}
	with tempfile.TemporaryDirectory() as tmp:
		for script in SCRIPTS:
			order.update(dict.fromkeys(reached(["-c", script], Path(tmp))))
		order.update(dict.fromkeys(reached_at_a_prompt(Path(tmp))))
	if len(order) < 100:
		print(f"order_file: only {len(order)} functions seen; is {BINARY} stripped?")
		return 1
	ORDER.write_text("# Written by tools/order_file.py (#435).\n" + "\n".join(order) + "\n")
	print(f"{ORDER}: {len(order)} functions")
	return 0


if __name__ == "__main__":
	sys.exit(main())
