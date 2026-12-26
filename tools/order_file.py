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

# A prompt: the calls most configurations make, then keys typed at it. A function
# that is left out sits among code no start needs, so its first call is a page
# fault of its own.
INIT_LUA = r"""
lesh.keymap.set("emacs", "alt+x", "undo")
lesh.prompt.set("{path:cyan.bold} {git:magenta.bold} {char:blue.bold:» #} ")
lesh.complete{ menu = "popup", auto = true }
lesh.theme.set{ suggestion = "240", keyword = "4" }
lesh.alias{ ll = "ls -l" }
lesh.opt.autosuggest = true
lesh.env.EDITOR = "vi"
require("extra")
"""
EXTRA_LUA = r"""
local S = lesh.styles
local glow = S(S.hex(0xb8c4ff), S.bold)
lesh.action{ name = "say_hi", desc = "says hi", run = function() lesh.cmd("true") end }
lesh.keymap.set("emacs", "ctrl+g", lesh.actions.say_hi)
lesh.builtin{ name = "hello", run = function() return 0 end }
lesh.lazy{ module = "later", commands = { "later" }, keys = { "alt+l" } }
lesh.reactor{
	name = "mark", events = { "buffer_changed" }, priority = 10,
	run = function(req)
		if req:text() == "true" then req:span(1, 4, glow) end
	end,
}
return {}
"""
KEYS = b"true\recho hi\x7f\x7fx\rexit\r"

# Tables of pointers that every start reads (#347). A page of them is copied and
# fixed up when it is first read, which costs more than a page of code, so they
# go side by side too.
DATA = """
__ZN4lesh7runtime7zsh_opt6kTableE
__ZN4lesh7runtime13kBuiltinTableE
__ZN4lesh7runtime12_GLOBAL__N_19kBuiltinsE
__ZTVN4lesh7runtime21tree_walking_executorE
__ZN4lesh7runtime12_GLOBAL__N_111kInvocationE
__ZTVN4lesh7runtime11shell_stateE
__ZN4lesh8leshnici12_GLOBAL__N_118kExtensionBuiltinsE
__ZTVN4lesh7runtime21tree_walking_executor14runner_adapterE
__ZN12_GLOBAL__N_111kFreshShellE
__ZTVN4lesh7runtime12_GLOBAL__N_121noop_cooperation_implE
__ZN4lesh7runtime12_GLOBAL__N_111kZshVersionE
__ZN4lesh7runtime12_GLOBAL__N_113kComputedRowsE
__ZN4lesh7runtime12_GLOBAL__N_110kHookNamesE
__ZN4lesh7runtime12_GLOBAL__N_19kSubjectsE
__ZN4lesh7runtime12_GLOBAL__N_19kSetNamesE
__ZN4lesh7runtime12_GLOBAL__N_19kSubjectsE
__ZN4lesh7runtime12_GLOBAL__N_110kFunctionsE
___const._ZN4lesh7runtime7zsh_opt15emulation_namedENSt3__117basic_string_viewIcNS2_11char_traitsIcEEEE.kExact
__ZN4lesh7runtime12_GLOBAL__N_17kArraysE
__ZN4lesh7runtime12_GLOBAL__N_17kHashesE
__ZN4lesh7runtime11write_hooks12_GLOBAL__N_112kSpecialTiesE
__ZN4lesh7runtime12_GLOBAL__N_112kOptionTableE
""".split()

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
	(tmp / "lesh" / "lua").mkdir(exist_ok=True)
	(tmp / "lesh" / "lua" / "extra.lua").write_text(EXTRA_LUA)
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
	ORDER.write_text("# Written by tools/order_file.py (#435).\n" + "\n".join([*order, *DATA]) + "\n")
	print(f"{ORDER}: {len(order)} functions, {len(DATA)} tables")
	return 0


if __name__ == "__main__":
	sys.exit(main())
