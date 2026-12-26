#!/usr/bin/env python3
"""Guard what the release lesh costs to start (#417).

    python3 tools/vitals.py            # measure and compare with the baseline
    python3 tools/vitals.py --update   # and write what was measured as the baseline

Four starts, each with its instructions, page faults and Unix system calls:

  -c true             the whole run
  script              a file with one line, the whole run
  prompt              `lesh -i` without a configuration, until it waits for a key
  prompt, configured  the same with tools/vitals_init.lua

Each count is the one that a quarter of the runs stay below, and not the median: a
prompt takes 0.3 to 1.3 M instructions more in some runs, with the same system calls,
and how many runs do changes from minute to minute. The best quarter does not move. It
is compared with tools/vitals.baseline for this kind of machine (processor and macOS
version, since dyld and the kernel have their share).
More than the limit over it fails (exit 1); LIMITS has the limits. The time of each
start, and the time until a key typed at the first prompt is on the screen, are
printed and never fail anything: they belong to the load of the machine.

HOW MUCH IT CAN TELL is measured each time: a copy of the same binary takes turns
with it, and `noise` is how far the two are apart.

A system call of a whole run cannot be read once it is over, so for the first two it
is counted where the same shell, with `read x` behind its line, waits in that read.

The shells see an empty HOME of their own, a PATH of two dozen small files, and an
environment of four variables. Skips on other systems than macOS. Takes about twenty
seconds, and is not in ctest.
"""
import argparse
import concurrent.futures
import ctypes
import os
import platform
import re
import select
import shutil
import signal
import statistics
import struct
import subprocess
import sys
import tempfile
import termios
import time
from fcntl import ioctl
from pathlib import Path

import memory_guard

HERE = Path(__file__).resolve().parent
BASELINE = HERE / "vitals.baseline"
CONFIG = HERE / "vitals_init.lua"
DEFAULT_BINARY = HERE.parent / "build" / "release" / "lesh"

METRICS = ("instructions", "faults", "syscalls")
STARTS = ("-c true", "script", "prompt", "prompt, configured")
# How far over the baseline is a failure: a share, and at least so many.
LIMITS = {
	"instructions": (0.01, 0),
	"faults": (0.0, 2),
	"syscalls": (0.0, 1),
}
LINE = 'x=1; echo "hello $x"\n'
ANSWERS = {b"\x1b[c": b"\x1b[?62;22c", b"\x1b[6n": b"\x1b[1;1R"}
ESCAPE = re.compile(rb"\x1b(?:\[[0-?]*[ -/]*[@-~]|[\]P_^X][^\x07\x1b]*(?:\x07|\x1b\\)|[ -/]*[0-~])")
KEY = b"y"
PATIENCE = 20  # seconds, for a shell that never says anything

WHOLE_RUNS = 60
HELD_RUNS = 5
PROMPT_RUNS = 16
KEY_RUNS = 12
AT_ONCE = 4


class Failed(Exception):
	pass


def libproc():
	lib = ctypes.CDLL("/usr/lib/libproc.dylib", use_errno=True)
	lib.proc_pidinfo.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_uint64, ctypes.c_void_p, ctypes.c_int]
	return lib


PROC = libproc() if sys.platform == "darwin" else None
LIBC = ctypes.CDLL(None)


def instructions(pid):
	"""rusage_info_v4's ri_instructions: the 30th word behind a 16-byte uuid."""
	info = (ctypes.c_uint64 * 40)()
	if PROC.proc_pid_rusage(pid, 4, ctypes.byref(info)) != 0:
		raise Failed("proc_pid_rusage")
	return info[2 + 29]


def task(pid):
	"""Page faults and Unix system calls of a live process (struct proc_taskinfo)."""
	info = (ctypes.c_int32 * 24)()
	if PROC.proc_pidinfo(pid, 4, 0, ctypes.byref(info), ctypes.sizeof(info)) <= 0:
		raise Failed("proc_pidinfo")
	return info[13], info[19]


def settled(pid, quiet):
	"""Waits until `pid` has run nothing for `quiet` seconds; its instructions."""
	last, since, end = -1, 0.0, time.monotonic() + PATIENCE
	while time.monotonic() < end:
		now = instructions(pid)
		if now != last:
			last, since = now, time.monotonic()
		elif time.monotonic() - since >= quiet:
			return now
		time.sleep(quiet / 8)
	raise Failed("a shell that does not come to rest")


class Bench:
	"""A folder with the binary, its copy, and a HOME for each kind of start."""

	def __init__(self, binary, root):
		self.root = root
		os.chdir(root)  # where every shell starts; not a repository
		self.lesh = []
		for name in "ab":
			(root / name).mkdir()
			self.lesh.append(str(root / name / "lesh"))
			shutil.copy2(binary, self.lesh[-1])
		(root / "bin").mkdir()
		for i in range(24):
			tool = root / "bin" / f"tool{i:02}"
			tool.write_text("#!/bin/sh\n")
			tool.chmod(0o755)
		self.script = str(root / "one.sh")
		Path(self.script).write_text(LINE)
		self.held = str(root / "two.sh")
		Path(self.held).write_text(LINE + "read x\n")
		for home in ("prompt", "prompt, configured"):
			self.home(home).mkdir(parents=True)
		config = self.home("prompt, configured") / ".config" / "lesh"
		config.mkdir(parents=True)
		shutil.copy(CONFIG, config / "init.lua")

	def home(self, start):
		return self.root / ("configured" if start.endswith("configured") else "home-empty")

	def environment(self, start):
		return {"PATH": str(self.root / "bin"), "HOME": str(self.home(start)),
			"TERM": "xterm-256color", "LC_ALL": "en_US.UTF-8"}

	def spawn(self, lesh, arguments, stdin=None):
		null = os.open(os.devnull, os.O_RDWR | os.O_CLOEXEC)
		actions = [(os.POSIX_SPAWN_DUP2, null if stdin is None else stdin, 0),
			(os.POSIX_SPAWN_DUP2, null, 1), (os.POSIX_SPAWN_DUP2, null, 2)]
		pid = os.posix_spawn(lesh, ["lesh", *arguments], self.environment("prompt"), file_actions=actions)
		os.close(null)
		return pid

	def whole(self, lesh, start):
		"""Instructions, faults and milliseconds of one run."""
		arguments = ["-c", "true"] if start == "-c true" else [self.script]
		begun = time.perf_counter()
		pid = self.spawn(lesh, arguments)
		# P_PID, WEXITED | WNOWAIT: over, and still there to be asked.
		LIBC.waitid(1, pid, ctypes.create_string_buffer(128), 0x04 | 0x20)
		took = 1000 * (time.perf_counter() - begun)
		count = instructions(pid)
		_, status, usage = os.wait4(pid, 0)
		if status != 0:
			raise Failed(f"lesh {' '.join(arguments)} ended with {status}")
		return count, usage.ru_minflt, took

	def held_calls(self, lesh, start):
		arguments = ["-c", "true; read x"] if start == "-c true" else [self.held]
		out, into = os.pipe()
		pid = self.spawn(lesh, arguments, out)
		os.close(out)
		try:
			settled(pid, 0.02)
			return task(pid)[1]
		finally:
			os.close(into)
			os.waitpid(pid, 0)

	def prompt(self, lesh, start, key=False):
		"""Counts of a prompt at rest, or with `key` the milliseconds to the prompt
		and to the key on the screen."""
		fd, terminal = os.openpty()
		ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 0, 0))
		name = os.ttyname(terminal)
		begun = time.perf_counter()
		# Not forkpty: what Python does between its fork and the exec would count as
		# the shell's. A new session takes the first terminal it opens for its own.
		pid = os.posix_spawn(lesh, ["lesh", "-i"], self.environment(start), setsid=True, file_actions=[
			(os.POSIX_SPAWN_OPEN, 0, name, os.O_RDWR, 0),
			(os.POSIX_SPAWN_DUP2, 0, 1), (os.POSIX_SPAWN_DUP2, 0, 2)])
		os.close(terminal)
		try:
			seen, shown, typed = b"", 0.0, 0
			answered = dict.fromkeys(ANSWERS, 0)
			end = time.monotonic() + PATIENCE
			# With the prompt there, until nothing has come for a while: the
			# terminal is asked its questions behind it.
			while select.select([fd], [], [], 0.1 if shown and not key else max(0.0, end - time.monotonic()))[0]:
				seen += os.read(fd, 65536)
				for question, answer in ANSWERS.items():
					while answered[question] < seen.count(question):
						os.write(fd, answer)
						answered[question] += 1
				if not shown and ESCAPE.sub(b"", seen).strip():
					shown = time.perf_counter()
					typed = len(seen)
					if key:
						os.write(fd, KEY)
				elif key and shown and KEY in ESCAPE.sub(b"", seen[typed:]):
					return 1000 * (shown - begun), 1000 * (time.perf_counter() - begun)
			if key or not shown:
				raise Failed("the key was not shown" if shown else "no prompt")
			count = settled(pid, 0.1)
			return (count, *task(pid))
		finally:
			os.kill(pid, signal.SIGKILL)
			os.waitpid(pid, 0)
			os.close(fd)


def measure(binary):
	"""{start: {metric: (value, noise)}} and {start: [line of times]}."""
	counts, times = {}, {}
	binary = os.path.abspath(binary)
	with tempfile.TemporaryDirectory(prefix="vitals-", dir=os.path.realpath(tempfile.gettempdir())) as root:
		bench = Bench(binary, Path(root))
		pool = concurrent.futures.ThreadPoolExecutor(AT_ONCE)

		def turns(runs, work):
			"""`work` for each of the two binaries, `runs` times in turns."""
			jobs = [(i % 2 ^ side, pool.submit(work, bench.lesh[i % 2 ^ side]))
				for i in range(runs) for side in (0, 1)]
			out = ([], [])
			for side, job in jobs:
				out[side].append(job.result())
			return out

		def quarter(rows, column):
			return sorted(row[column] for row in rows)[(len(rows) - 1) // 4]

		def low(out, column):
			return quarter(out[0] + out[1], column), abs(quarter(out[0], column) - quarter(out[1], column))

		for start in STARTS[:2]:
			for lesh in bench.lesh:
				bench.whole(lesh, start)
			out = turns(WHOLE_RUNS, lambda lesh: bench.whole(lesh, start))
			held = turns(HELD_RUNS, lambda lesh: (bench.held_calls(lesh, start),))
			counts[start] = {"instructions": low(out, 0), "faults": low(out, 1), "syscalls": low(held, 0)}
			times[start] = sorted(row[2] for side in out for row in side)
		for start in STARTS[2:]:
			# The first makes the cache of the configuration, as the owner's first does.
			for lesh in bench.lesh:
				bench.prompt(lesh, start)
			out = turns(PROMPT_RUNS, lambda lesh: bench.prompt(lesh, start))
			counts[start] = {name: low(out, i) for i, name in enumerate(METRICS)}
			keys = [bench.prompt(bench.lesh[0], start, key=True) for _ in range(KEY_RUNS)]
			times[start] = sorted(row[0] for row in keys)
			times[start + ", first key"] = sorted(row[1] for row in keys)
		pool.shutdown()
	return counts, times


def machine():
	chip = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True).stdout.strip()
	return f"{chip or platform.machine()}, macOS {platform.mac_ver()[0].split('.')[0]}"


def read_baseline():
	"""{machine: {start: {metric: value}}}"""
	out, kind = {}, None
	for raw in BASELINE.read_text().splitlines() if BASELINE.exists() else []:
		line = raw.strip()
		if not line or line.startswith("#"):
			continue
		if line.startswith("["):
			kind = out.setdefault(line.strip("[]"), {})
			continue
		start, _, values = line.partition(":")
		kind[start] = dict(zip(METRICS, map(float, values.split())))
	return out


def write_baseline(all_of_them):
	out = ["# What the release lesh costs to start (tools/vitals.py --update).",
		"# start: " + " ".join(METRICS)]
	for kind, starts in sorted(all_of_them.items()):
		out += ["", f"[{kind}]"]
		out += [f"{start}: " + " ".join(f"{value:.0f}" for value in values.values())
			for start, values in starts.items()]
	BASELINE.write_text("\n".join(out) + "\n")


def main():
	ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
	ap.add_argument("binary", nargs="?", default=str(DEFAULT_BINARY))
	ap.add_argument("--update", action="store_true", help="write what was measured as this machine's baseline")
	args = ap.parse_args()
	memory_guard.start()

	if sys.platform != "darwin":
		print("vitals: skipped (not macOS)")
		return 0
	if not Path(args.binary).exists():
		print(f"vitals: {args.binary} not found; build it with "
			"`cmake --preset release && cmake --build --preset release -j8`")
		return 1

	kind = machine()
	begun = time.monotonic()
	try:
		counts, times = measure(args.binary)
	except Failed as why:
		print(f"FAIL: {why}")
		return 1
	baseline = read_baseline()
	known = baseline.get(kind, {})
	problems, lower = [], []
	print(f"{kind}; load {os.getloadavg()[0]:.0f}; {time.monotonic() - begun:.0f} s\n")
	print(f"{'start':20}{'':14}{'now':>12}{'baseline':>12}{'change':>9}{'noise':>8}{'limit':>8}")
	for start, values in counts.items():
		for metric, (now, noise) in values.items():
			share, least = LIMITS[metric]
			was = known.get(start, {}).get(metric)
			limit = max(share * (was or now), least)
			unit = (lambda n, of: f"{100 * n / of:.2f}%") if share else (lambda n, of: f"{n:.0f}")
			change = "-" if was is None else ("+" if now >= was else "") + unit(now - was, was)
			print(f"{start if metric == METRICS[0] else '':20}{metric:14}{now:12.0f}"
				f"{'-' if was is None else format(was, '.0f'):>12}{change:>9}{unit(noise, now):>8}{unit(limit, was or now):>8}")
			if was is not None and now - was > limit:
				problems.append(f"{start}: {metric} {was:.0f} -> {now:.0f} ({change}, limit {unit(limit, was)}"
					+ (f"; but noise is {unit(noise, now)}, run it again)" if noise > limit / 2 else ")"))
			elif was is not None and was - now > limit:
				lower.append(f"{start}: {metric}")
	print(f"\n{'milliseconds':34}{'fastest':>9}{'median':>9}")
	for start, runs in times.items():
		print(f"{start:34}{runs[0]:9.2f}{statistics.median(runs):9.2f}")
	print()

	if args.update:
		for problem in problems:
			print(f"went up: {problem}")
		baseline[kind] = {start: {metric: now for metric, (now, _) in values.items()}
			for start, values in counts.items()}
		write_baseline(baseline)
		print(f"baseline updated: {BASELINE}")
		return 0
	if not known:
		print(f"FAIL: no baseline for this kind of machine in {BASELINE}; make one from main with --update")
		return 1
	if problems:
		print("FAIL:")
		for problem in problems:
			print(f"  {problem}")
		return 1
	print("OK: within the limits" + (f"; lower by more than the limit, --update keeps it: {', '.join(lower)}" if lower else ""))
	return 0


if __name__ == "__main__":
	sys.exit(main())
