#!/usr/bin/env python3
"""Tests of memory_guard.py, with limits of some tens of MB.

Nothing here grows without end: a child takes a fixed number of MB, sleeps for a few
seconds and is over.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import time
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
GUARD = str(TOOLS / "memory_guard.py")

# Takes 4 MB at a time up to `argv[1]`, after `argv[2]` seconds, and waits.
GROW = ("import sys,time\ntime.sleep(float(sys.argv[2]))\nkept=[]\n"
        "for i in range(int(sys.argv[1])//4): kept.append(bytearray(b'x')*(4<<20)); time.sleep(.02)\n"
        "time.sleep(float(sys.argv[3]))\nprint('lived')\n")


def grow(megabytes: int, after: float = 0, then: float = 4) -> str:
    return f'"{sys.executable}" -c "{GROW}" {megabytes} {after} {then}'


def environment(limits: str) -> dict[str, str]:
    env = dict(os.environ, MEMORY_GUARD_MB=limits)
    env.pop("MEMORY_GUARD_REPORT", None)
    return env


def guarded(script: str, limits: str = "60 150") -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, GUARD, "run", "/bin/sh", "-c", script], capture_output=True, text=True,
                          stdin=subprocess.DEVNULL, timeout=60, env=environment(limits))


class Guard(unittest.TestCase):
    def test_what_stays_below_is_left_alone(self):
        got = guarded(grow(20, then=0.7) + "; exit 7")
        self.assertEqual((got.stdout, got.stderr, got.returncode), ("lived\n", "", 7))

    def test_one_that_grows_is_killed_and_the_run_fails(self):
        got = guarded(grow(100) + "; echo went on; exit 0")
        self.assertEqual(got.stdout, "went on\n")
        self.assertEqual(got.returncode, 99)
        self.assertRegex(got.stderr, r"pid \d+ had \d+ MB, more than the 60 for one process; killed")
        self.assertIn(" 100 0 4", got.stderr)

    def test_all_together(self):
        one = grow(40)
        got = guarded(f"{one} & {one} & {one} & {one} & wait", "60 100")
        self.assertEqual((got.stdout, got.returncode), ("", 99))
        self.assertIn("more than the 100 for all", got.stderr)

    def test_the_command_has_a_limit_of_its_own_and_what_it_starts_the_usual_one(self):
        # The command holds more than the child that is killed, and lives.
        def run(own: str) -> subprocess.CompletedProcess:
            script = ("import subprocess,sys\nkept=bytearray(b'x')*(110<<20)\n"
                      "print(subprocess.run([sys.executable,'-c',sys.argv[1],'90','0','4']).returncode,flush=True)\n")
            return subprocess.run([sys.executable, GUARD, "run", "--own", own, sys.executable, "-c", script, GROW],
                                  capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=60,
                                  env=environment("60 400"))
        got = run("200")
        self.assertEqual((got.stdout, got.returncode), ("-9\n", 99))
        self.assertIn("more than the 60 for one process; killed\n", got.stderr)
        self.assertEqual(got.stderr.count("; killed"), 1)
        got = run("100")
        self.assertEqual((got.stdout, got.returncode), ("", 99))
        self.assertIn("more than the 100 for one process", got.stderr)

    def test_an_orphan_in_a_session_of_its_own(self):
        # Its parent is gone long before it grows.
        leave = ("import os,sys,time\n"
                 "if os.fork(): time.sleep(1.2); os._exit(0)\n"
                 "os.setsid()\n"
                 "if os.fork(): time.sleep(.8); os._exit(0)\n"
                 "os.execv(sys.argv[1], sys.argv[1:])\n")
        got = guarded(f'"{sys.executable}" -c "{leave}" {grow(100, after=1.5)} >/dev/null; sleep 4')
        self.assertEqual(got.returncode, 99, got.stderr)
        self.assertIn(" 100 1.5 4", got.stderr)

    def test_an_orphan_in_the_tools_group(self):
        got = guarded(f"( {grow(100, after=1)} >/dev/null & ); sleep 4")
        self.assertEqual(got.returncode, 99, got.stderr)

    def test_what_is_left_behind_is_ended(self):
        got = guarded("sleep 57 >/dev/null 2>&1 & echo $!; sleep .8")
        self.assertEqual(got.returncode, 0, got.stderr)
        with self.assertRaises(ProcessLookupError):
            os.kill(int(got.stdout), 0)

    def test_a_tool_names_its_case_and_fails(self):
        tool = (f"import subprocess,sys; sys.path.insert(0, {str(TOOLS)!r}); import memory_guard\n"
                "memory_guard.start(); memory_guard.case('the third one')\n"
                f"subprocess.run([sys.executable, '-c', {GROW!r}, '100', '0', '4'], start_new_session=True)\n"
                "print('all passed'); sys.exit(0)\n")
        got = subprocess.run([sys.executable, "-c", tool], capture_output=True, text=True, timeout=60,
                             env=environment("60 150"))
        self.assertEqual((got.stdout, got.returncode), ("all passed\n", 99))
        self.assertIn("case: the third one", got.stderr)

    def test_a_timeout_reaches_the_grandchildren(self):
        sys.path.insert(0, str(TOOLS))
        import memory_guard
        begun = time.monotonic()
        with self.assertRaises(subprocess.TimeoutExpired):
            # A group of its own holds the pipe open: `set -m`.
            memory_guard.run(["/bin/sh", "-c", "set -m; sleep 58 & wait"], timeout=0.5, stdout=subprocess.PIPE)
        self.assertLess(time.monotonic() - begun, 10)

    def test_every_tool_that_starts_something_is_guarded(self):
        # These start a compiler's or the system's own programs, or lesh under lldb.
        others = {"dynamic_surface.py", "order_file.py", "stack_frames.py", "memory_guard.py", "memory_guard_test.py"}
        for tool in sorted(TOOLS.glob("*.py")):
            text = tool.read_text()
            if tool.name not in others and re.search(r"subprocess\.|os\.fork|pty\.fork|posix_spawn", text):
                self.assertTrue("memory_guard.start()" in text, f"{tool.name} starts something unguarded")


if __name__ == "__main__":
    unittest.main()
