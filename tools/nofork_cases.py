#!/usr/bin/env python3
"""The never-fork yardstick: five fixed cases, three shells, every phase.

Step 1, correctness: each case's stdout, stderr and exit status must be the
same in lesh as built (the lane on), in the same binary with the lane switched
off (--fork-env, LESH_SPAWN=fork by default), and in `zsh -f`. A grid is
printed and any mismatch exits 1.

Step 2, performance (skipped with --check-only, and when step 1 fails): each
case in a loop of --iterations, --runs times per shell; best and median
microseconds per iteration, the empty loop's cost subtracted, and the ratio of
the lane to the fork. Run it on the RELEASE binary only (CLAUDE.md: never a
fork-heavy loop on the ASan build). Processes are capped with RLIMIT_NPROC at
the user's current count plus --spare.

    python3 tools/nofork_cases.py                    # ./build/release/lesh
    python3 tools/nofork_cases.py --check-only --lesh build/debug/lesh
    python3 tools/nofork_cases.py --launcher         # and the sixth case

--launcher adds an OPTIONAL SIXTH CASE, outside the five (#420): the shell
started as a launcher, `SHELL -c 'cmd'`, the way make, git, npm and system()
start one. It is not a loop inside the shell: this script starts the shell
--iterations times itself (posix_spawn, then waitpid), and subtracts the cost
of starting the command directly, so the number is what the shell adds. Its
lane switch is --launcher-env (LESH_LAST=wait: the last command is spawned
and waited for again), shown in the lesh-fork column. The five cases, and
their numbers, are the same with or without the flag.
"""

import argparse
import os
import resource
import statistics
import subprocess
import sys
import tempfile
import time

import memory_guard

CASES = [
    ("1 $(echo | sed)", "s=abc", 'x=$(echo "$s" | sed \'s/a/b/\')', 'printf "%s\\n" "$x"'),
    ("2 $(printf|grep|cut)", "", "x=$(printf '%s\\n' a b c | grep b | cut -c1)", 'printf "%s\\n" "$x"'),
    ("3 cat|grep|wc", "", 'cat "$NOFORK_FILE" | grep x | wc -l', ""),
    ("4 ( cd; ls )", "", "( cd /tmp && ls >/dev/null )", "echo $?"),
    ("5 $(f a b)", 'f() { echo "$1-$2"; }', "x=$(f a b)", 'printf "%s\\n" "$x"'),
]

# The optional sixth case (--launcher), NOT one of the five: the `-c` text
# whose output is checked, and the command that is timed as `SHELL -c CMD`.
LAUNCHER = ("6 sh -c 'cmd' (opt)", "/bin/echo hi >/dev/stdout", ["/usr/bin/true"])


def shells(args, fork_env=None):
    fork_name, _, fork_value = (fork_env or args.fork_env).partition("=")
    plain = {k: v for k, v in os.environ.items() if k != fork_name}
    forked = dict(plain)
    forked[fork_name] = fork_value
    return [
        ("lesh", [args.lesh], plain),
        ("lesh-fork", [args.lesh], forked),
        ("zsh", [args.zsh, "-f"], plain),
    ]


def process_cap(spare):
    count = subprocess.run(["ps", "-U", str(os.getuid())], capture_output=True, text=True).stdout
    limit = max(len(count.splitlines()), 1) + spare

    def apply():
        soft, hard = resource.getrlimit(resource.RLIMIT_NPROC)
        cap = limit if hard == resource.RLIM_INFINITY else min(limit, hard)
        resource.setrlimit(resource.RLIMIT_NPROC, (cap, hard))

    return apply


def run(argv, env, script, cwd, cap):
    return memory_guard.run(argv + ["-c", script], 600, env=env, cwd=cwd, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, stdin=subprocess.DEVNULL, preexec_fn=cap)


def check(args, env_file, cwd, cap):
    print("correctness (stdout, stderr, status):")
    width = max(len(c[0]) for c in CASES)
    ok = True
    for name, setup, body, show in CASES:
        script = "\n".join(p for p in (setup, body, show) if p) + "\n"
        results = []
        for shell, argv, env in shells(args):
            env = dict(env, NOFORK_FILE=env_file)
            r = run(argv, env, script, cwd, cap)
            results.append((shell, r.stdout, r.stderr, r.returncode))
        same = all(r[1:] == results[0][1:] for r in results)
        ok &= same
        print(f"  {name:<{width}}  {'pass' if same else 'FAIL'}  "
              f"out={results[0][1].decode().strip()!r} status={results[0][3]}")
        if not same:
            for shell, out, err, status in results:
                print(f"      {shell:<10} out={out!r} err={err!r} status={status}")
    if args.launcher:
        name, text, _ = LAUNCHER
        results = []
        for shell, argv, env in shells(args, args.launcher_env):
            r = run(argv, env, text, cwd, cap)
            results.append((shell, r.stdout, r.stderr, r.returncode))
        same = all(r[1:] == results[0][1:] for r in results)
        ok &= same
        print(f"  {name:<{width}}  {'pass' if same else 'FAIL'}  "
              f"out={results[0][1].decode().strip()!r} status={results[0][3]}")
        if not same:
            for shell, out, err, status in results:
                print(f"      {shell:<10} out={out!r} err={err!r} status={status}")
    return ok


def launched(argv, env, n, cwd, cap):
    """Seconds for n starts of argv from this process, each waited for."""
    cap()
    here = os.getcwd()
    os.chdir(cwd)
    try:
        start = time.perf_counter()
        for _ in range(n):
            pid = os.posix_spawn(argv[0], argv, env)
            _, status = os.waitpid(pid, 0)
            if status != 0:
                raise SystemExit(f"{argv} failed: wait status {status}")
        return time.perf_counter() - start
    finally:
        os.chdir(here)


def loop(setup, body, n):
    lines = [setup] if setup else []
    lines.append(f"i=0; while [ $i -lt {n} ]; do {body}; i=$((i+1)); done")
    return "\n".join(lines) + "\n"


def timed(argv, env, script, cwd, cap):
    start = time.perf_counter()
    r = run(argv, env, script, cwd, cap)
    elapsed = time.perf_counter() - start
    if r.returncode != 0:
        raise SystemExit(f"{argv[0]} failed: {r.stderr.decode()}")
    return elapsed


def bench(args, env_file, cwd, cap):
    n = args.iterations
    table = {}
    for shell, argv, env in shells(args):
        env = dict(env, NOFORK_FILE=env_file)
        empty = min(timed(argv, env, loop("", ":", n), cwd, cap) for _ in range(args.runs))
        for name, setup, body, _ in CASES:
            per = [(timed(argv, env, loop(setup, body, n), cwd, cap) - empty) / n * 1e6
                   for _ in range(args.runs)]
            table[(name, shell)] = (min(per), statistics.median(per))
    if args.launcher:
        name, _, command = LAUNCHER
        for shell, argv, env in shells(args, args.launcher_env):
            direct = min(launched(command, env, n, cwd, cap) for _ in range(args.runs))
            per = [(launched(argv + ["-c", " ".join(command)], env, n, cwd, cap) - direct) / n * 1e6
                   for _ in range(args.runs)]
            table[(name, shell)] = (min(per), statistics.median(per))
    width = max(len(c[0]) for c in CASES + ([LAUNCHER] if args.launcher else []))
    print(f"\nperformance: us per iteration, empty loop subtracted, {n} iterations, "
          f"best/median of {args.runs}")
    print(f"  {'case':<{width}}  {'lesh':>15}  {'lesh-fork':>15}  {'zsh':>15}  {'lesh/fork':>9}")
    for name in [c[0] for c in CASES] + ([LAUNCHER[0]] if args.launcher else []):
        cells = [table[(name, s)] for s in ("lesh", "lesh-fork", "zsh")]
        ratio = cells[0][1] / cells[1][1] if cells[1][1] > 0 else float("nan")
        row = "  ".join(f"{b:7.0f}/{m:7.0f}" for b, m in cells)
        print(f"  {name:<{width}}  {row}  {ratio:9.2f}")


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--lesh", default="./build/release/lesh")
    p.add_argument("--zsh", default="/bin/zsh")
    p.add_argument("--fork-env", default="LESH_SPAWN=fork",
                   help="NAME=VALUE that switches the phase's lane off")
    p.add_argument("--launcher", action="store_true",
                   help="add the optional sixth case, SHELL -c 'cmd' started from here (#420)")
    p.add_argument("--launcher-env", default="LESH_LAST=wait",
                   help="NAME=VALUE that switches the sixth case's lane off")
    p.add_argument("--iterations", type=int, default=300)
    p.add_argument("--runs", type=int, default=5)
    p.add_argument("--spare", type=int, default=256, help="processes allowed above the current count")
    p.add_argument("--check-only", action="store_true")
    args = p.parse_args()
    memory_guard.start()
    for path in (args.lesh, args.zsh):
        if not os.access(path, os.X_OK):
            print(f"nofork_cases: {path} is not executable"
                  + (" - build it: cmake --preset release && cmake --build --preset release -j8"
                     if path == args.lesh else ""), file=sys.stderr)
            return 2
    args.lesh = os.path.abspath(args.lesh)
    if not args.check_only and "debug" in args.lesh:
        print("nofork_cases: refusing to time the debug binary (CLAUDE.md)", file=sys.stderr)
        return 2
    cap = process_cap(args.spare)
    with tempfile.TemporaryDirectory() as cwd:
        data = os.path.join(cwd, "data.txt")
        with open(data, "w") as f:
            f.write("".join(f"{'x' if i % 3 == 0 else 'y'} line {i}\n" for i in range(50)))
        if not check(args, data, cwd, cap):
            return 1
        if not args.check_only:
            bench(args, data, cwd, cap)
    return 0


if __name__ == "__main__":
    sys.exit(main())
