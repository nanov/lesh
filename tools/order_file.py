#!/usr/bin/env python3
"""Regenerate src/lesh.order, the order the release linker lays functions in (#435).

A non-interactive run calls a few hundred of lesh's 5,000 functions, and laid out
by source file they sit on some sixty 16 KB pages, each of which is a page fault.
The order file puts them side by side. The list is what the scripts below reach,
in the order they first reach it, and after them what a prompt reaches: a start
with a small init.lua, a few keys, one command (#354).

The constants that `lesh -c true` reads go side by side too, first in their
sections (#418): spread over the file, they cost a page fault each, and how many
changed with every few KB of code added anywhere. The tables go into the order
file by name. The linker orders no string literals, but it keeps equal ones once,
where the first object has them: src/start_strings.cpp, first in the release
link, says each of them. That part takes about a minute.

  cmake --build --preset release && python3 tools/order_file.py

needs lldb (`xcrun lldb`) and a release binary with its symbols. A name that no
longer exists is ignored by the linker, so a stale list costs page faults and
nothing else: run this when startup has moved, not on every change.
"""
import bisect
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BINARY = ROOT / "build" / "release" / "lesh"
ORDER = ROOT / "src" / "lesh.order"
STRINGS = ROOT / "src" / "start_strings.cpp"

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

# Tables of pointers that scripts read (#347), after the ones the trace finds. A
# page of them is copied and fixed up when it is first read, which costs more
# than a page of code, so they go side by side too.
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

# The address of every constant that a run reads: the pages of constants are made
# unreadable, and each read is let through by one step.
LLDB_CONSTANTS = r'''
import lldb
import re

PAGE = 16384
WANTED = {("__TEXT", "__const"), ("__TEXT", "__cstring"), ("__DATA_CONST", "__const")}

def constants(debugger, argument, result, internal):
	debugger.SetAsync(False)
	target = debugger.GetSelectedTarget()
	target.BreakpointCreateByName("main", target.GetExecutable().GetFilename())
	error = lldb.SBError()
	info = lldb.SBLaunchInfo(["-c", "true"])
	info.SetEnvironmentEntries(open(argument + ".env").read().split("\0"), False)
	process = target.Launch(info, error)
	options = lldb.SBExpressionOptions()
	options.SetIgnoreBreakpoints(True)
	options.SetTryAllThreads(False)

	def protect(page, how):
		frame = process.GetSelectedThread().GetFrameAtIndex(0)
		call = f"(int)mprotect((void*){page * PAGE}ul, {PAGE}ul, {how})"
		if frame.EvaluateExpression(call, options).GetValueAsSigned(-1) != 0:
			raise RuntimeError(call)

	pages = set()
	for segment in target.GetModuleAtIndex(0).section_iter():
		for index in range(segment.GetNumSubSections()):
			section = segment.GetSubSectionAtIndex(index)
			if (segment.GetName(), section.GetName()) in WANTED:
				start = section.GetLoadAddress(target)
				end = start + section.GetByteSize()
				# No code on these pages: the release link aligns the sections.
				if start % PAGE:
					raise RuntimeError(f"{section.GetName()} starts inside a page")
				pages.update(range(start // PAGE, (end - 1) // PAGE + 1))
	for page in pages:
		protect(page, 0)
	seen = {}
	while True:
		process.Continue()
		if process.GetState() != lldb.eStateStopped:
			break
		thread = process.GetSelectedThread()
		at = re.search(r"address=0x([0-9a-f]+)", thread.GetStopDescription(200))
		if not at or int(at.group(1), 16) // PAGE not in pages:
			raise RuntimeError(thread.GetStopDescription(200))
		address = int(at.group(1), 16)
		seen[target.ResolveLoadAddress(address).GetFileAddress()] = None
		protect(address // PAGE, 1)
		thread.StepInstruction(False)
		protect(address // PAGE, 0)
	if process.GetExitStatus() != 0:
		raise RuntimeError(f"lesh -c true exited with {process.GetExitStatus()}")
	with open(argument, "w") as out:
		out.write("\n".join(map(str, seen)))
'''


def sections():
	"""Address, size and file offset of the sections with constants."""
	found, now = {}, {}
	for line in subprocess.run(["otool", "-l", str(BINARY)], check=True, capture_output=True,
			text=True).stdout.splitlines():
		word, _, value = line.strip().partition(" ")
		now[word] = value.strip()
		if word == "offset" and "sectname" in now:
			found[now["segname"], now["sectname"]] = (
				int(now["addr"], 16), int(now["size"], 16), int(value))
	return found


def constants(tmp):
	"""The tables, by symbol, and the strings that `lesh -c true` reads."""
	module, reads = tmp / "constants.py", tmp / "reads"
	module.write_text(LLDB_CONSTANTS)
	(tmp / "reads.env").write_text(f"PATH=/usr/bin:/bin\0HOME={tmp}")
	reads.unlink(missing_ok=True)
	subprocess.run(["xcrun", "lldb", "-b",
		"-o", f"command script import {module}",
		"-o", "command script add -f constants.constants constants",
		"-o", f"constants {reads}", str(BINARY)],
		check=True, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
	symbols = []
	for line in subprocess.run(["nm", "-n", str(BINARY)], check=True, capture_output=True,
			text=True).stdout.splitlines():
		address, _, name = line.split(" ", 2)
		if address:
			symbols.append((int(address, 16), name))
	addresses = [address for address, _ in symbols]
	base, size, offset = sections()["__TEXT", "__cstring"]
	text = BINARY.read_bytes()[offset:offset + size]
	tables, strings = {}, {}
	for address in map(int, reads.read_text().split()):
		if not base <= address < base + size:
			tables[symbols[bisect.bisect_right(addresses, address) - 1][1]] = None
			continue
		# strlen and its like read 16 bytes at once, from before the string.
		at = address - base
		start = text.rfind(b"\0", 0, at) + 1
		while start < min(at + 16, size):
			end = text.index(b"\0", start)
			if end > start:
				strings[text[start:end]] = None
			start = end + 1
	return tables, strings


def literal(text):
	return '"' + "".join(
		chr(byte) if 32 <= byte < 127 and byte not in b'"\\?' else f"\\{byte:03o}" for byte in text) + '"'


def write_strings(strings):
	STRINGS.write_text(
		"// Written by tools/order_file.py (#418). Do not edit.\n"
		"//\n"
		"// The strings a start reads. This file is first in the release link, and the\n"
		"// linker keeps equal strings once, where it meets the first: so these lie on\n"
		"// one page and not on nine. Nothing reads the table itself.\n\n"
		"namespace {\n\n"
		"[[gnu::used]] const char* const start_strings[] = {\n"
		+ "".join(f"\t{literal(text)},\n" for text in strings)
		+ "};\n\n} // namespace\n")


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
		tables, strings = constants(Path(tmp))
	if len(order) < 100:
		print(f"order_file: only {len(order)} functions seen; is {BINARY} stripped?")
		return 1
	tables.update(dict.fromkeys(DATA))
	ORDER.write_text("# Written by tools/order_file.py (#435).\n" + "\n".join([*order, *tables]) + "\n")
	write_strings(strings)
	print(f"{ORDER}: {len(order)} functions, {len(tables)} tables; {STRINGS.name}: {len(strings)} strings")
	return 0


if __name__ == "__main__":
	sys.exit(main())
