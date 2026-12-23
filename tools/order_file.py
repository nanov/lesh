#!/usr/bin/env python3
"""Regenerate src/lesh.order, the order the release linker lays functions in (#435).

A non-interactive run calls a few hundred of lesh's 5,000 functions, and laid out
by source file they sit on some sixty 16 KB pages, each of which is a page fault.
The order file puts them side by side. The list is what the scripts below reach,
in the order they first reach it.

  cmake --build --preset release && python3 tools/order_file.py

needs lldb (`xcrun lldb`) and a release binary with its symbols. A name that no
longer exists is ignored by the linker, so a stale list costs page faults and
nothing else: run this when startup has moved, not on every change.
"""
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

LLDB = r'''
import lldb

def functions(debugger, argument, result, internal):
	debugger.SetAsync(False)
	target = debugger.GetSelectedTarget()
	points = target.BreakpointCreateByRegex(".", target.GetExecutable().GetFilename())
	error = lldb.SBError()
	info = lldb.SBLaunchInfo(open(argument + ".args").read().split("\0"))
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


def reached(script, tmp):
	module, names = tmp / "functions.py", tmp / "names"
	module.write_text(LLDB)
	(tmp / "names.args").write_text("\0".join(["-c", script]))
	subprocess.run(["xcrun", "lldb", "-b",
		"-o", f"command script import {module}",
		"-o", "command script add -f functions.functions functions",
		"-o", f"functions {names}", str(BINARY)],
		check=True, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
	return names.read_text().splitlines()


def main():
	order = {}
	with tempfile.TemporaryDirectory() as tmp:
		for script in SCRIPTS:
			order.update(dict.fromkeys(reached(script, Path(tmp))))
	if len(order) < 100:
		print(f"order_file: only {len(order)} functions seen; is {BINARY} stripped?")
		return 1
	ORDER.write_text("# Written by tools/order_file.py (#435).\n" + "\n".join(order) + "\n")
	print(f"{ORDER}: {len(order)} functions")
	return 0


if __name__ == "__main__":
	sys.exit(main())
