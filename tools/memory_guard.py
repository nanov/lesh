#!/usr/bin/env python3
"""Ends what a tool started when it takes too much memory, and fails the run (#493).

A test that runs `x=$(yes)` in lesh grows by 2 GB a second, and several at once took
the machine down: macOS stops answering and restarts. No timeout is short enough and
no process group holds everything, so memory is watched itself:

    import memory_guard
    memory_guard.start()          # in main(), before anything is started

or around a command that knows nothing of it, as ctest does with lesh_tests:

    python3 tools/memory_guard.py run [--own MB] build/debug/lesh_tests

A PROCESS OF ITS OWN WATCHES, so a tool that is busy, or dead, is watched as well.
Twice a second, and ten times when something is large, it looks at every process that
comes from the tool: its children, theirs, and everything in a session or group that
one of them had, which is where an orphan stays when it loses its parent. A new
session whose every member lost its parent between two looks is not found.

OVER A LIMIT a process is killed with its children and its session. When all of them
together are over the second one, all are killed. The run says which command and
case it was, and ends with status 99 whatever it would have ended with. What the
tool leaves behind is ended when it ends.

THE LIMITS are 2 GB for one and 6 GB for all, and never more than an eighth and a
quarter of the machine's memory. MEMORY_GUARD_MB="one all" sets other ones, and
MEMORY_GUARD_REPORT=1 prints what was reached. `run --own MB` gives the command
itself another limit, and what it starts keeps the usual one: a sanitized lesh_tests
comes to over 2 GB, nearly all of it freed blocks that ASan keeps back to find a use
after free (150 MB instead of 1,100 for 1,582 tests with quarantine_size_mb=1).

WHAT IS COUNTED is the physical footprint on macOS, the number Activity Monitor
shows. The resident size leaves out what was compressed, and memory that fills up
is compressed first. On Linux it is the resident size and what is swapped out.
"""
from __future__ import annotations

import atexit
import ctypes
import os
import select
import signal
import struct
import subprocess
import sys
import time

FAILED = 99
MB = 1 << 20
CALM, ALERT = 0.5, 0.1  # seconds between two looks

# --- processes ------------------------------------------------------------------

if sys.platform == "darwin":
    _LIBC = ctypes.CDLL(None, use_errno=True)
    _INFO = ctypes.create_string_buffer(136)   # struct proc_bsdinfo
    _USAGE = ctypes.create_string_buffer(96)   # struct rusage_info_v0

    def pids() -> list[int]:
        room = 4 * (_LIBC.proc_listallpids(None, 0) + 200)
        buffer = (ctypes.c_int * (room // 4))()
        return buffer[:max(_LIBC.proc_listallpids(buffer, room), 0)]

    def about(pid: int):
        """(parent, group, when it began), or None."""
        if _LIBC.proc_pidinfo(pid, 3, ctypes.c_uint64(0), _INFO, 136) != 136:
            return None
        raw = _INFO.raw
        return struct.unpack_from("I", raw, 16)[0], struct.unpack_from("I", raw, 100)[0], \
            struct.unpack_from("QQ", raw, 120)

    def memory(pid: int) -> int:
        if _LIBC.proc_pid_rusage(pid, 0, _USAGE) != 0:
            return 0
        return struct.unpack_from("Q", _USAGE.raw, 72)[0]
else:
    def pids() -> list[int]:
        return [int(one) for one in os.listdir("/proc") if one.isdigit()]

    def about(pid: int):
        try:
            with open(f"/proc/{pid}/stat", "rb") as f:
                fields = f.read().rpartition(b")")[2].split()
        except OSError:
            return None
        return None if fields[0] == b"Z" else (int(fields[1]), int(fields[2]), (int(fields[19]), 0))

    def memory(pid: int) -> int:
        try:
            with open(f"/proc/{pid}/status", "rb") as f:
                return sum(int(line.split()[1]) * 1024 for line in f if line.startswith((b"VmRSS:", b"VmSwap:")))
        except OSError:
            return 0


def session_of(pid: int) -> int:
    try:
        return os.getsid(pid)
    except OSError:
        return -1


def send(pid: int, number: int) -> None:
    try:
        os.kill(pid, number)
    except OSError:
        pass


def kill_session(leader: int) -> None:
    """Kills every process in the session of `leader`, orphans too. A process group is
    not enough: lesh gives each command one of its own. Not the caller's session."""
    if leader == os.getsid(0):
        raise ValueError("this would be the tool's own session")
    send(leader, signal.SIGKILL)
    for _ in range(20):
        members = [pid for pid in pids() if session_of(pid) == leader and about(pid) is not None]
        if not members:
            return
        for pid in members:
            send(pid, signal.SIGKILL)
        time.sleep(0.01)


def run(argv, timeout: float, **how) -> subprocess.CompletedProcess:
    """subprocess.run in a session of its own, which a timeout ends whole."""
    child = subprocess.Popen(argv, start_new_session=True, **how)
    try:
        out, err = child.communicate(timeout=timeout)
    except BaseException:
        kill_session(child.pid)
        child.communicate()
        raise
    return subprocess.CompletedProcess(argv, child.returncode, out, err)


# --- the tool's side --------------------------------------------------------------

_watcher: subprocess.Popen | None = None
_owner = 0


def limits() -> tuple[int, int]:
    """In MB: one process, and all of them."""
    given = os.environ.get("MEMORY_GUARD_MB", "").split()
    if given:
        return int(given[0]), int(given[1])
    machine = os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE") // MB
    return min(2048, machine // 8), min(6144, machine // 4)


def start(own: int = 0) -> None:
    """`own`: in MB, for what the tool itself starts, and not for what that starts."""
    global _watcher, _owner
    if _watcher is not None:
        return
    # A plain lesh reads ~/.config/lesh/env, a script and `-c` too (#355). No tool
    # may measure or test with the developer's: every tool starts here.
    os.environ["XDG_CONFIG_HOME"] = "/var/empty"
    one, together = limits()
    _owner = os.getpid()
    _watcher = subprocess.Popen(
        [sys.executable, os.path.abspath(__file__), "watch", str(_owner), str(one), str(together),
         str(own or one)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, start_new_session=True)
    if not select.select([_watcher.stdout], [], [], 30)[0] or _watcher.stdout.readline() != b"ready\n":
        raise SystemExit("memory guard: it did not start, so nothing is run")
    atexit.register(_finish)


def case(name: str) -> None:
    """What runs from here on, for the message; for a tool that runs one at a time."""
    if _watcher is not None and os.getpid() == _owner:
        try:
            _watcher.stdin.write(name.replace("\n", " ").encode() + b"\n")
            _watcher.stdin.flush()
        except OSError:
            pass  # it is gone, and `_finish` says so


def finish() -> bool:
    """Whether nothing had to be killed."""
    global _watcher
    watcher, _watcher = _watcher, None
    if watcher is None:
        return True
    try:
        said = watcher.communicate(timeout=30)[0]
    except (OSError, subprocess.TimeoutExpired):
        said = b""
    if said.strip() not in (b"0", b"1"):
        print("memory guard: it ended before the run did", file=sys.stderr)
    return said.strip() == b"0"


def _finish() -> None:
    if os.getpid() != _owner or finish():
        return
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.flush()
        except (OSError, ValueError):
            pass
    os._exit(FAILED)  # an exit handler has no other way to change the status


# --- the watcher --------------------------------------------------------------------

class Watch:
    def __init__(self, tool: int, one: int, together: int, own: int):
        self.tool, self.one, self.together, self.own = tool, one * MB, together * MB, own * MB
        known = about(tool)
        self.group, self.began = (known[1], known[2]) if known else (-1, (0, 0))
        self.session = session_of(tool)
        # pid: (when it began, the tool's own child it comes from, whether that is sure)
        self.seen: dict[int, tuple] = {}
        self.sessions: dict[int, int] = {}
        self.groups: dict[int, int] = {}
        self.parents: dict[int, int] = {}
        self.case = ""
        self.killed = 0
        self.most = self.most_together = 0
        self.most_name = ""

    def look(self) -> None:
        """Brings `seen` up to date."""
        me = os.getpid()
        now = {pid: known for pid in pids() if (known := about(pid)) is not None}
        seen: dict[int, tuple] = {}
        for pid, (began, root, sure) in self.seen.items():
            if pid in now and now[pid][2] == began:
                seen[pid] = (began, root, sure)
        children: dict[int, list[int]] = {}
        for pid, (parent, _, _) in now.items():
            children.setdefault(parent, []).append(pid)

        def take(pid: int, root: int, sure: bool) -> None:
            stack = [pid]
            while stack:
                one = stack.pop()
                if one in (me, self.tool) or one in seen:
                    continue
                seen[one] = (now[one][2], root, sure)
                stack.extend(children.get(one, []))

        for pid in children.get(self.tool, []):
            take(pid, pid, True)
        for pid in list(seen):
            for one in children.get(pid, []):
                take(one, seen[pid][1], seen[pid][2])
        # The orphans: by the session or group they are in. In the tool's own group
        # that is only likely, so such a one is held to its limit and to nothing else.
        for pid, (parent, group, began) in now.items():
            if pid in seen or pid in (me, self.tool):
                continue
            session = session_of(pid)
            if session in self.sessions:
                take(pid, self.sessions[session], True)
            elif group in self.groups:
                take(pid, self.groups[group], True)
            elif parent == 1 and group == self.group and session == self.session and began > self.began:
                take(pid, pid, False)
        self.sessions, self.groups = {}, {}
        for pid, (_, root, sure) in seen.items():
            session = session_of(pid)
            if sure and session not in (self.session, -1):
                self.sessions[session] = root
            if sure and now[pid][1] != self.group:
                self.groups[now[pid][1]] = root
        self.parents = {pid: now[pid][0] for pid in seen}
        self.seen = seen

    def kill(self, victims: set[int], why: str, worst: int) -> None:
        # Stopped first: it must not grow while its name is looked up.
        for pid in victims:
            send(pid, signal.SIGSTOP)
        root = self.seen[worst][1]
        lines = [f"memory guard: {why}; killed" + (f" with {len(victims) - 1} more" if len(victims) > 1 else "")]
        if self.case:
            lines.append(f"  case: {self.case}")
        lines.append(f"  command: {command(worst)}")
        if root != worst:
            lines.append(f"  started by: {command(root)}")
        for pid in victims:
            send(pid, signal.SIGKILL)
        self.killed += 1
        print("\n".join(lines), file=sys.stderr, flush=True)

    def with_its_own(self, worst: int) -> set[int]:
        """`worst`, what it started, and its session when that is not the tool's."""
        victims = {worst}
        session = session_of(worst)
        if session not in (self.session, -1):
            victims |= {pid for pid in self.seen if session_of(pid) == session}
        grew = True
        while grew:
            more = {pid for pid, parent in self.parents.items() if parent in victims} - victims
            victims |= more
            grew = bool(more)
        return victims

    def limit(self, pid: int) -> int:
        return self.own if self.parents[pid] == self.tool else self.one

    def step(self) -> float:
        """One look. The seconds to the next."""
        self.look()
        sizes = {pid: memory(pid) for pid in self.seen}
        if not sizes:
            return CALM
        worst = max(sizes, key=sizes.get)
        together = sum(size for pid, size in sizes.items() if self.seen[pid][2])
        if sizes[worst] > self.most:
            self.most = sizes[worst]
            self.most_name = self.case or (command(worst) if REPORT else "")
        self.most_together = max(self.most_together, together)
        # Not only the largest: it may be below its own limit and another over the usual.
        over = [pid for pid in sizes if sizes[pid] > self.limit(pid)]
        if over:
            one = max(over, key=sizes.get)
            self.kill(self.with_its_own(one),
                      f"pid {one} had {sizes[one] // MB} MB, more than the {self.limit(one) // MB} for one process", one)
            return 0.01
        if together > self.together:
            sure = {pid for pid in sizes if self.seen[pid][2]}
            self.kill(sure, f"{len(sure)} processes had {together // MB} MB, more than the "
                            f"{self.together // MB} for all, pid {worst} the most with {sizes[worst] // MB}",
                      max(sure, key=sizes.get))
            return 0.01
        return ALERT if sizes[worst] > self.one // 4 or together > self.together // 4 else CALM

    def end_the_rest(self) -> None:
        """Kills what the tool left behind."""
        for _ in range(20):
            self.look()
            rest = [pid for pid, (_, _, sure) in self.seen.items() if sure]
            if not rest:
                return
            for pid in rest:
                send(pid, signal.SIGKILL)
            time.sleep(0.01)


REPORT = bool(os.environ.get("MEMORY_GUARD_REPORT"))


def command(pid: int) -> str:
    try:
        text = subprocess.run(["ps", "-ww", "-o", "command=", "-p", str(pid)], capture_output=True,
                              timeout=5).stdout.decode("utf-8", "replace").strip()
    except (OSError, subprocess.SubprocessError):
        text = ""
    text = " ".join(text.split())
    return (text[:400] + " ..." if len(text) > 400 else text) or f"pid {pid}, which has ended"


def watch(tool: int, one: int, together: int, own: int) -> int:
    # The tool ends this by closing the pipe, and nothing else should.
    for number in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(number, signal.SIG_IGN)
    guard = Watch(tool, one, together, own)
    guard.look()
    os.write(1, b"ready\n")
    pending = b""
    due = time.monotonic()
    while True:
        if select.select([0], [], [], max(0.0, due - time.monotonic()))[0]:
            got = os.read(0, 65536)
            if not got:
                break
            pending += got
            *whole, pending = pending.split(b"\n")
            if whole:
                guard.case = whole[-1].decode("utf-8", "replace")
        if time.monotonic() >= due:
            due = time.monotonic() + guard.step()
    guard.end_the_rest()
    if REPORT:
        print(f"memory guard: at most {guard.most // MB} MB in one process ({guard.most_name}) and "
              f"{guard.most_together // MB} MB in all, of {one} and {together}"
              + (f", {own} for the command itself" if own != one else ""), file=sys.stderr)
    try:
        os.write(1, b"1\n" if guard.killed else b"0\n")
    except OSError:
        pass
    return 0


def run_guarded(argv: list[str], own: int) -> int:
    start(own)
    child = subprocess.Popen(argv)
    for number in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(number, lambda got, _: send(child.pid, got))
    signal.signal(signal.SIGINT, signal.SIG_IGN)  # the terminal sends it to both
    status = child.wait()
    if status < 0:
        print(f"memory guard: {argv[0]} ended by signal {-status}", file=sys.stderr)
        return 128 - status
    return status


if __name__ == "__main__":
    if len(sys.argv) == 6 and sys.argv[1] == "watch":
        sys.exit(watch(*map(int, sys.argv[2:])))
    if len(sys.argv) > 4 and sys.argv[1:3] == ["run", "--own"] and sys.argv[3].isdigit():
        sys.exit(run_guarded(sys.argv[4:], int(sys.argv[3])))
    if len(sys.argv) > 2 and sys.argv[1] == "run" and not sys.argv[2].startswith("-"):
        sys.exit(run_guarded(sys.argv[2:], 0))
    sys.exit("usage: memory_guard.py run [--own MB] COMMAND [ARGUMENT ...]")
