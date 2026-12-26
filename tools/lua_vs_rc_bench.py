#!/usr/bin/env python3
"""The same configuration as `.leshrc` and as `init.lua`, timed on a pty (#276).

    python3 tools/lua_vs_rc_bench.py                    # 180 and 1,800 lines, 200 runs
    python3 tools/lua_vs_rc_bench.py --lines 600 --runs 100
    python3 tools/lua_vs_rc_bench.py --prompt           # the prompt set 1,000 times (#284)
    python3 tools/lua_vs_rc_bench.py --lesh build/debug/lesh   # not for numbers

For each size it writes three homes:

  none  no config at all: the baseline every other start is measured against
  rc    `~/.leshrc`: `V=...`, `export E=...`, `alias a=...` lines, two `set -o`
  lua   `~/.config/lesh/init.lua` with the same settings as table forms:
        `lesh.var{}`, `lesh.env{}`, `lesh.alias{}`, `lesh.opt{}`

then CHECKS that the rc and the lua shell end up in the same state (the
variables, the exported variables, the aliases and the options, compared as
listings), and only then times interactive starts - fork to the first
bracketed-paste enable, which is the prompt being ready - interleaved in a
random order so drift hits every case alike. The bytecode cache is warmed
before timing, as a user's second start would find it.

Numbers come from the RELEASE binary (`cmake --preset release && cmake --build
--preset release`); the debug one is ASan and measures the sanitizer.
"""

import argparse
import os
import pty
import random
import re
import select
import shutil
import statistics
import sys
import tempfile
import time

import memory_guard

MARK = b"\x1b[?2004h"  # the editor enables bracketed paste when the prompt is up


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)


def generate(root, lines):
    """Three homes under `root` for a config of about `lines` lines."""
    units = max(1, (lines - 2) // 3)
    rc = []
    for i in range(1, units + 1):
        rc.append(f"V{i}=value_{i}")
        rc.append(f"export E{i}=exported_{i}")
        rc.append(f"alias a{i}='echo alias_{i}'")
    rc += ["set -o noclobber", "set -o pipefail"]
    write(f"{root}/rc/home/.leshrc", "\n".join(rc) + "\n")

    def table(form, entries):
        return [f"{form}{{"] + [f"  {k} = {v}," for k, v in entries] + ["}"]

    lua = []
    lua += table("lesh.var", [(f"V{i}", f'"value_{i}"') for i in range(1, units + 1)])
    lua += table("lesh.env", [(f"E{i}", f'"exported_{i}"') for i in range(1, units + 1)])
    lua += table("lesh.alias", [(f"a{i}", f'"echo alias_{i}"') for i in range(1, units + 1)])
    lua += ["lesh.opt{ noclobber = true, pipefail = true }"]
    write(f"{root}/lua/home/.config/lesh/init.lua", "\n".join(lua) + "\n")
    os.makedirs(f"{root}/none/home", exist_ok=True)
    return len(rc), len(lua)


# --prompt (#284): the README's prompt set N times, as a template from the rc
# file (`prompt` and `prompt -c`, the two surfaces) and as typed values from
# init.lua (one `P.set` of both).
PROMPT_MAIN = ("{path:cyan.bold}( {literal:magenta.bold::} {git:magenta.bold})"
               " {char:blue.bold:» #} ")
PROMPT_CONTINUATION = "{literal:red::\\\\} "
PROMPT_LUA = ("P.set(P(P.path(S(S.cyan, S.bold)), P.group(' ', P.literal('\\u{e0a0}', "
              "S(S.magenta, S.bold)), ' ', P.git(S(S.magenta, S.bold))), ' ', "
              "P.char('»', '#', S(S.blue, S.bold)), ' '), P(P.literal('\\\\', S.red), ' '))")


PROMPT_CASES = ["none", "rc", "lua-template", "lua", "lua-template-jit", "lua-jit"]


def generate_prompt(root, sets):
    """Homes under `root` that set the same prompt `sets` times: `rc` with the
    `prompt` builtin; `lua-template` with `P.set` of the two template strings;
    `lua` with typed values; and the two Lua ones again with `jit.on()` first
    (ADR-0006 ships the compiler off; this is the bench's switch)."""
    rc = []
    for _ in range(sets):
        rc.append(f"prompt '{PROMPT_MAIN}'")
        rc.append(f"prompt -c '{PROMPT_CONTINUATION}'")
    write(f"{root}/rc/home/.leshrc", "\n".join(rc) + "\n")
    head = ["local P, S = lesh.prompt, lesh.styles"]
    # In a Lua string the continuation's two backslashes are four.
    template = ("P.set('" + PROMPT_MAIN + "', '"
                + PROMPT_CONTINUATION.replace("\\", "\\\\") + "')")
    homes = {
        "lua": head + [PROMPT_LUA] * sets,
        "lua-template": head + [template] * sets,
        "lua-jit": ["jit.on()"] + head + [PROMPT_LUA] * sets,
        "lua-template-jit": ["jit.on()"] + head + [template] * sets,
    }
    for case, lines in homes.items():
        write(f"{root}/{case}/home/.config/lesh/init.lua", "\n".join(lines) + "\n")
    os.makedirs(f"{root}/none/home", exist_ok=True)
    return len(rc), len(homes["lua"])


def prompt_of(lesh, root, case):
    """The first prompt a start draws (what follows the editor's ready mark,
    up to its clear-to-end-of-line), after a continuation line has shown the
    continuation prompt's backslash."""
    pid, fd = spawn(lesh, root, case)
    try:
        seen = read_until(fd, MARK)
        if b"\x1b[K" not in seen[seen.index(MARK):]:
            seen += read_until(fd, b"\x1b[K")
        drawn = seen[seen.index(MARK) + len(MARK):]
        os.write(fd, b"if true\r")
        read_until(fd, b"\\")
    finally:
        stop(pid, fd)
    return drawn


def check_prompt(lesh, root):
    rc = prompt_of(lesh, root, "rc")
    for case in PROMPT_CASES[2:]:
        lua = prompt_of(lesh, root, case)
        if rc != lua:
            print(f"  rc  draws {rc!r}\n  {case} draws {lua!r}", file=sys.stderr)
            raise SystemExit(f"rc and {case} draw different prompts")
    if "\ue0a0".encode() not in rc:
        raise SystemExit(f"the prompt drawn is not the one set: {rc!r}")


def environment(root, case):
    home = f"{root}/{case}/home"
    return {
        "HOME": home, "PATH": "/usr/bin:/bin", "TERM": "xterm-256color",
        "XDG_CONFIG_HOME": f"{home}/.config", "XDG_CACHE_HOME": f"{root}/{case}/cache",
        "XDG_DATA_HOME": f"{root}/{case}/data", "XDG_STATE_HOME": f"{root}/{case}/state",
    }


def spawn(lesh, root, case):
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(lesh, [lesh, "-i"], environment(root, case))
    return pid, fd


def read_until(fd, marker, timeout=10.0):
    buf, end = b"", time.monotonic() + timeout
    while marker not in buf:
        left = end - time.monotonic()
        if left <= 0:
            raise SystemExit(f"timed out waiting for {marker!r}; saw {buf[-300:]!r}")
        r, _, _ = select.select([fd], [], [], left)
        if r:
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                chunk = b""
            if not chunk:
                raise SystemExit(f"the shell exited; saw {buf[-300:]!r}")
            buf += chunk
    return buf


def stop(pid, fd):
    memory_guard.kill_session(pid)
    os.waitpid(pid, 0)
    os.close(fd)


def start_once(lesh, root, case):
    t0 = time.perf_counter()
    pid, fd = spawn(lesh, root, case)
    try:
        read_until(fd, MARK)
        return (time.perf_counter() - t0) * 1000
    finally:
        stop(pid, fd)


# Each listing is filtered to the generated names and summarised as a line
# count and a checksum, so the comparison is exact without pulling megabytes
# through the pty.
STATE = (
    "printf 'S:%s:%s:%s:%s:END\\n' "
    "\"$(set | grep '^V[0-9]' | sort | cksum)\" "
    "\"$(export -p | grep ' E[0-9]' | sort | cksum)\" "
    "\"$(alias | grep '^a[0-9]' | sort | cksum)\" "
    "\"$(set +o | cksum)\"\r"
)


def state_of(lesh, root, case):
    pid, fd = spawn(lesh, root, case)
    try:
        read_until(fd, MARK)
        os.write(fd, STATE.encode())
        out = read_until(fd, b":END\r\n").decode(errors="replace")
    finally:
        stop(pid, fd)
    found = re.findall(r"S:([^:\r\n]*):([^:\r\n]*):([^:\r\n]*):([^:\r\n]*):END", out)
    if not found:
        raise SystemExit(f"{case}: no state line in {out[-300:]!r}")
    return found[-1]


def check(lesh, root):
    rc, lua = state_of(lesh, root, "rc"), state_of(lesh, root, "lua")
    names = ["variables", "exported", "aliases", "options"]
    bad = [n for n, a, b in zip(names, rc, lua) if a != b]
    if bad:
        for n, a, b in zip(names, rc, lua):
            print(f"  {n:9} rc={a}  lua={b}", file=sys.stderr)
        raise SystemExit(f"rc and init.lua disagree on: {', '.join(bad)}")
    empty = [n for n, a in zip(names, rc) if a.split()[-1] == "0" or a.startswith("4294967295")]
    if empty:
        raise SystemExit(f"nothing generated reached the shell: {', '.join(empty)}")
    return rc


def quantile(xs, p):
    xs = sorted(xs)
    return xs[int(p * (len(xs) - 1))]


def measure(lesh, root, runs, cases=("none", "rc", "lua")):
    cases = list(cases)
    for case in cases:  # warm: the bytecode cache, the page cache
        start_once(lesh, root, case)
        start_once(lesh, root, case)
    samples = {c: [] for c in cases}
    for _ in range(runs):
        order = cases[:]
        random.shuffle(order)
        for case in order:
            samples[case].append(start_once(lesh, root, case))
    return samples


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--lesh", default=os.path.join(here, "..", "build", "release", "lesh"))
    parser.add_argument("--lines", type=int, nargs="+", default=[180, 1800])
    parser.add_argument("--runs", type=int, default=200)
    parser.add_argument("--keep", help="write the homes here and keep them")
    parser.add_argument("--prompt", type=int, nargs="?", const=1000, metavar="SETS",
                        help="time setting the README's prompt SETS times (default 1,000): "
                             "`prompt` in .leshrc against `P.set` in init.lua (#284)")
    args = parser.parse_args()
    memory_guard.start()

    lesh = os.path.abspath(args.lesh)
    if not os.access(lesh, os.X_OK):
        raise SystemExit(f"{lesh}: not built. Run: cmake --preset release && "
                         "cmake --build --preset release -j8")
    if "/debug/" in lesh:
        print("warning: the debug binary measures ASan, not lesh", file=sys.stderr)

    base = args.keep or tempfile.mkdtemp(prefix="lesh-lua-vs-rc-")
    try:
        if args.prompt:
            root = os.path.join(base, "prompt")
            shutil.rmtree(root, ignore_errors=True)
            rc_lines, lua_lines = generate_prompt(root, args.prompt)
            check_prompt(lesh, root)
            samples = measure(lesh, root, args.runs, PROMPT_CASES)
            none = statistics.median(samples["none"])
            print(f"\n{args.prompt} prompt sets (.leshrc {rc_lines} lines, init.lua {lua_lines}), "
                  f"{args.runs} interleaved starts each; prompts checked identical")
            print(f"{'case':16} {'median ms':>10} {'p10':>8} {'p90':>8} {'vs none':>9} {'ns/set':>9}")
            for case in PROMPT_CASES:
                xs = samples[case]
                m = statistics.median(xs)
                print(f"{case:16} {m:10.2f} {quantile(xs, .1):8.2f} {quantile(xs, .9):8.2f} "
                      f"{m - none:+9.2f} {(m - none) * 1e6 / args.prompt:9.0f}")
            return
        for lines in args.lines:
            root = os.path.join(base, f"{lines}")
            shutil.rmtree(root, ignore_errors=True)
            rc_lines, lua_lines = generate(root, lines)
            check(lesh, root)
            samples = measure(lesh, root, args.runs)
            none = statistics.median(samples["none"])
            print(f"\n{lines} lines (.leshrc {rc_lines}, init.lua {lua_lines}), "
                  f"{args.runs} interleaved starts each; state checked identical")
            print(f"{'case':6} {'median ms':>10} {'p10':>8} {'p90':>8} {'vs none':>9}")
            for case in ["none", "rc", "lua"]:
                xs = samples[case]
                m = statistics.median(xs)
                print(f"{case:6} {m:10.2f} {quantile(xs, .1):8.2f} {quantile(xs, .9):8.2f} "
                      f"{m - none:+9.2f}")
    finally:
        if not args.keep:
            shutil.rmtree(base, ignore_errors=True)


if __name__ == "__main__":
    main()
