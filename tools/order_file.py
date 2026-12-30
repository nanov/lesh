#!/usr/bin/env python3
"""Regenerate src/lesh.order, the order the release linker lays functions in (#435).

A non-interactive run calls a few hundred of lesh's 5,000 functions, and laid out
by source file they sit on some sixty 16 KB pages, each of which is a page fault.
The order file puts them side by side. The list is what the scripts below reach,
in the order they first reach it, and after them what a prompt reaches: a start
with a small init.lua, a few keys, one command (#354).

The functions come from a build of its own, the `order` preset: the release build
in which each function reports its first call (tools/function_trace.c). The report
is put in after inlining, so the functions are the release binary's own.

  cmake --preset release && cmake --build --preset release
  cmake --preset order && cmake --build --preset order --target lesh
  python3 tools/order_file.py

The list is mended, not written anew: a function that is missing goes behind the one
that was reached before it, a name that is gone goes away, and the others stay, those
that no run reaches any more among them. Then each function goes to the first start that
needs it, in the order it had (#540): the scripts, a prompt at rest without a
configuration, with one, with plugins, then what the keys reach, and last what nothing
does. Mended alone, what a prompt needs came apart with every function added. For some functions report nothing: assembly
(the stubs of src/lazy_libsystem.c, LuaJIT's interpreter) and what the compiler adds
by itself. Of the latter, a file's initializers all run, so a new one goes to the
front, and a thunk is known again when its class's layout has changed its name. A new
stub or thunk is not found.

The constants that `lesh -c true` reads go side by side too, first in their
sections (#418), and behind them those of a first prompt without a configuration (#515): spread over the file, they cost a page fault each, and how many
changed with every few KB of code added anywhere. The tables go into the order
file by name. The linker orders no string literals, but it keeps equal ones once,
where the first object has them: src/start_strings.cpp, first in the release
link, says each of them. That fails for the strings of a function that ThinLTO
takes into another file: they get names (`nm` shows `s _.str.4`), and a named
string is not folded. Such a function on the way of a start wants `noinline`.

Only `--constants` looks for the constants again, which takes a few minutes and needs
lldb (`xcrun lldb`) and with it macOS's Developer Mode.
Without it the tables in the list and the strings stay as they are.

A name that no longer exists is ignored by the linker, so a stale list costs page
faults and nothing else: run this when startup has moved, not on every change.
"""
import argparse
import bisect
import fcntl
import os
import re
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time
from pathlib import Path

import memory_guard

ROOT = Path(__file__).resolve().parent.parent
BINARY = ROOT / "build" / "release" / "lesh"
TRACED = ROOT / "build" / "order" / "lesh"
ORDER = ROOT / "src" / "lesh.order"
STRINGS = ROOT / "src" / "start_strings.cpp"

IMAGE = 0x100000000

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
lesh.plugins{ "git" }
lesh.reactor{
	name = "mark", events = { "buffer_changed" }, priority = 10,
	run = function(req)
		if req:text() == "true" then req:span(1, 4, glow) end
	end,
}
return {}
"""
# And the configuration that tools/vitals.py starts with.
VITALS_LUA = ROOT / "tools" / "vitals_init.lua"
# The user's own plugins (#540).
PLUGINS_LUA = r"""
lesh.plugins{
	mine = { keys = { "alt+o" } }, jump = { commands = { "jump" } }, tidy = { events = { "chpwd" } },
}
"""
KEYS = [b"true\r", b"echo hi\x7f\x7fx\r", b"exit\r"]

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

# The address of every constant that a run reads: the pages of constants are made
# unreadable, and each read is let through by one step.
LLDB_CONSTANTS = r'''
import lldb
import re

PAGE = 16384
WANTED = {("__TEXT", "__const"), ("__TEXT", "__cstring"), ("__DATA_CONST", "__const")}

# `argument`: the file for the addresses, which has the environment beside it, then
# the arguments, or a terminal for a prompt. That one is killed from outside.
def constants(debugger, argument, result, internal):
	argument, *rest = argument.split()
	terminal = rest[0] if rest[0].startswith("/dev/") else None
	debugger.SetAsync(False)
	target = debugger.GetSelectedTarget()
	target.BreakpointCreateByName("main", target.GetExecutable().GetFilename())
	error = lldb.SBError()
	info = lldb.SBLaunchInfo(["-i"] if terminal else rest)
	for fd in range(3 if terminal else 0):
		info.AddOpenFileAction(fd, terminal, fd == 0, fd != 0)
	info.SetEnvironmentEntries(open(argument + ".env").read().split("\0"), False)
	process = target.Launch(info, error)
	print("pid", process.GetProcessID(), flush=True)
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
	out = open(argument, "w", buffering=1)
	while True:
		process.Continue()
		if process.GetState() != lldb.eStateStopped:
			break
		thread = process.GetSelectedThread()
		at = re.search(r"address=0x([0-9a-f]+)", thread.GetStopDescription(200))
		if not at or int(at.group(1), 16) // PAGE not in pages:
			raise RuntimeError(thread.GetStopDescription(200))
		address = int(at.group(1), 16)
		out.write(f"{target.ResolveLoadAddress(address).GetFileAddress()}\n")
		protect(address // PAGE, 1)
		thread.StepInstruction(False)
		protect(address // PAGE, 0)
	if not terminal and process.GetExitStatus() != 0:
		raise RuntimeError(f"lesh exited with {process.GetExitStatus()}")
'''


def nm(file):
	"""Address, type and name of each symbol, by address."""
	found = []
	for line in subprocess.run(["nm", "-n", str(file)], check=True, capture_output=True,
			text=True).stdout.splitlines():
		address, kind, name = line.split(" ", 2)
		if address:
			found.append((int(address, 16), kind, name))
	return found


def code(file):
	return [(address, name) for address, kind, name in nm(file) if kind in "tT"]


def sections(file):
	"""Address, size and file offset of each section."""
	found, now = {}, {}
	for line in subprocess.run(["otool", "-l", str(file)], check=True, capture_output=True,
			text=True).stdout.splitlines():
		word, _, value = line.strip().partition(" ")
		now[word] = value.strip()
		if word == "offset" and "sectname" in now:
			found[now["segname"], now["sectname"]] = (
				int(now["addr"], 16), int(now["size"], 16), int(value))
	return found


def constants(tmp):
	"""The tables, by symbol, and the strings that `lesh -c true` and then a prompt read."""
	module, reads = tmp / "constants.py", tmp / "reads"
	module.write_text(LLDB_CONSTANTS)
	(tmp / "reads.env").write_text(f"PATH=/usr/bin:/bin\0HOME={tmp}")
	def command(arguments):
		return ["xcrun", "lldb", "-b",
			"-o", f"command script import {module}",
			"-o", "command script add -f constants.constants constants",
			"-o", f"constants {reads} {arguments}", str(BINARY)]
	reads.unlink(missing_ok=True)
	subprocess.run(command("-c true"), check=True, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
	found = dict.fromkeys(map(int, reads.read_text().split()))
	reads.unlink()
	(tmp / "reads.env").write_text(f"PATH=/usr/bin:/bin\0HOME={tmp}\0TERM=xterm-256color\0LANG=en_US.UTF-8")
	watch_prompt(command, reads)
	found.update(dict.fromkeys(map(int, reads.read_text().split())))
	symbols = nm(BINARY)
	addresses = [address for address, _, _ in symbols]
	base, size, offset = sections(BINARY)["__TEXT", "__cstring"]
	text = BINARY.read_bytes()[offset:offset + size]
	tables, strings = {}, {}
	for address in found:
		if not base <= address < base + size:
			tables[symbols[bisect.bisect_right(addresses, address) - 1][2]] = None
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


def watch_prompt(command, reads):
	"""A prompt under lldb, until it has read nothing new for some seconds."""
	ours, theirs = os.openpty()
	fcntl.ioctl(theirs, termios.TIOCSWINSZ, struct.pack("4H", 24, 80, 0, 0))
	with tempfile.TemporaryFile("w+") as log:
		lldb = subprocess.Popen(command(os.ttyname(theirs)), stdin=subprocess.DEVNULL, stdout=log,
			stderr=log, start_new_session=True)
		try:
			seen, size, last, end = b"", 0, time.monotonic(), time.monotonic() + 600
			while lldb.poll() is None and time.monotonic() - last < 8:
				if time.monotonic() > end:
					raise RuntimeError("the prompt does not come to rest")
				if select.select([ours], [], [], 0.2)[0]:
					said = os.read(ours, 65536)
					if b"\x1b[c" in said:
						os.write(ours, b"\x1b[?62;22c")
					seen, last = seen + said, time.monotonic()
				now = reads.stat().st_size if reads.exists() else 0
				if now != size:
					size, last = now, time.monotonic()
			if b">" not in re.sub(rb"\x1b(\[[0-?]*[ -/]*[@-~]|\][^\x07\x1b]*(\x07|\x1b\\)|[^\[\]])", b"", seen):
				raise RuntimeError("no prompt under lldb")
		finally:
			log.seek(0)
			shell = re.search(r"^pid (\d+)$", log.read(), re.M)
			for stop, pid in ((os.kill, int(shell[1]) if shell else 0), (os.killpg, lldb.pid)):
				if pid > 1:
					try:
						stop(pid, signal.SIGKILL)
					except ProcessLookupError:
						pass
			lldb.wait()
			os.close(ours)
			os.close(theirs)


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


def environment(tmp, trace):
	return {
		"PATH": "/usr/bin:/bin", "TERM": "xterm-256color", "LANG": "en_US.UTF-8", "HOME": str(tmp),
		"XDG_CONFIG_HOME": str(tmp), "XDG_CACHE_HOME": str(tmp), "XDG_DATA_HOME": str(tmp),
		"LESH_FUNCTION_TRACE": str(trace)}


def run_script(script, tmp, trace):
	subprocess.run([TRACED, "-c", script], env=environment(tmp, trace), stdin=subprocess.DEVNULL,
		stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True, timeout=30)


def run_prompt(init, keys, tmp, trace):
	if init is not None:
		(tmp / "lesh" / "lua").mkdir(parents=True, exist_ok=True)
		(tmp / "lesh" / "init.lua").write_text(init)
		(tmp / "lesh" / "lua" / "extra.lua").write_text(EXTRA_LUA)
	ours, theirs = os.openpty()
	fcntl.ioctl(theirs, termios.TIOCSWINSZ, struct.pack("4H", 24, 80, 0, 0))
	shell = subprocess.Popen([TRACED, "-i"], env=environment(tmp, trace), stdin=theirs,
		stdout=theirs, stderr=theirs, start_new_session=True,
		preexec_fn=lambda: fcntl.ioctl(0, termios.TIOCSCTTY, 0))
	os.close(theirs)
	try:
		# Each line is typed once the shell has said nothing for a while.
		keys, end = list(keys), time.monotonic() + 30
		while shell.poll() is None:
			if time.monotonic() > end:
				raise RuntimeError("the prompt did not end")
			if select.select([ours], [], [], 0.5)[0]:
				try:
					said = os.read(ours, 65536)
				except OSError:
					break
				# What a terminal is asked for last, and every one answers.
				if b"\x1b[c" in said:
					os.write(ours, b"\x1b[?62;22c")
			elif keys:
				os.write(ours, keys.pop(0))
		if shell.wait(10) != 0:
			raise RuntimeError(f"the prompt exited with {shell.returncode}")
	finally:
		if shell.poll() is None:
			shell.kill()
			shell.wait()
		os.close(ours)


def reached():
	"""The functions the runs reach, in the order they first do, each with its run's number."""
	symbols = code(TRACED)
	addresses = [address for address, _ in symbols]
	order = {}
	configured = VITALS_LUA.read_text()
	at_rest = [None, configured, configured + PLUGINS_LUA]
	prompts = [(init, KEYS[-1:]) for init in at_rest] + [(init, KEYS) for init in (None, INIT_LUA, configured)]
	with tempfile.TemporaryDirectory() as name:
		tmp, trace = Path(name), Path(name) / "trace"
		runs = [lambda script=script: run_script(script, tmp, trace) for script in SCRIPTS]
		runs += [lambda prompt=prompt: run_prompt(*prompt, tmp, trace) for prompt in prompts]
		for number, run in enumerate(runs):
			run()
			for offset, in struct.iter_unpack("=I", trace.read_bytes()):
				order.setdefault(symbols[bisect.bisect_right(addresses, IMAGE + offset) - 1][1], number)
			trace.unlink()
	return order


def lasting(name):
	"""A thunk's name without the offset, which changes with the class's layout."""
	return re.sub(r"^__ZTh(n\d+|v\d+_n?\d+)_", "__ZTh_", name)


def merged(old, new, functions):
	"""The old list with each new function behind the one that was reached before it."""
	existing = set(functions)
	renamed = {lasting(name): name for name in existing.difference(old) if name.startswith("__ZTh")}
	current = (name if name in existing else renamed.get(lasting(name)) for name in old)
	order = [name for name in dict.fromkeys(current) if name]
	have, at = set(order), 0
	for name in new:
		if name not in have:
			order.insert(at, name)
			have.add(name)
			at += 1
		else:
			at = order.index(name) + 1
	return [name for name in functions
		if name.startswith("__GLOBAL__sub_I_") and name not in have] + order


def main():
	parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	parser.add_argument("--constants", action="store_true",
		help="look for the tables and strings again as well (needs lldb)")
	options = parser.parse_args()
	memory_guard.start()
	old = [line for line in ORDER.read_text().splitlines() if not line.startswith("#")]
	release = nm(BINARY)
	functions = [name for _, kind, name in release if kind in "tT"]
	seen = reached()
	if len(seen) < 100:
		print(f"order_file: only {len(seen)} functions seen; is {TRACED} stripped?")
		return 1
	missing = [name for name in seen if name not in functions]
	order = merged(old, [name for name in seen if name in functions], functions)
	order.sort(key=lambda name: (not name.startswith("__GLOBAL__sub_I_"), seen.get(name, len(seen))))
	if options.constants:
		with tempfile.TemporaryDirectory() as tmp:
			tables, strings = constants(Path(tmp))
		write_strings(strings)
		print(f"{STRINGS.name}: {len(strings)} strings")
	else:
		data = {name for _, _, name in release}.difference(functions)
		tables = dict.fromkeys(name for name in old if name in data)
	tables.update(dict.fromkeys(DATA))
	ORDER.write_text("# Written by tools/order_file.py (#435).\n" + "\n".join([*order, *tables]) + "\n")
	print(f"{ORDER}: {len(order)} functions, {len(tables)} tables")
	for name in missing:
		print(f"not in the release binary: {name}")
	return 0


if __name__ == "__main__":
	sys.exit(main())
