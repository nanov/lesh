#!/usr/bin/env python3
"""Runs zsh's own Test/*.ztst files against lesh, with zsh as the judge (#295).

The files are vendored, unmodified, under third_party/zsh-tests/ (zsh's licence,
see the README there). This runner is not derived from zsh's harness; it reads the
same format and runs it the same way, and Test/ztst.zsh is the reference for
every rule below.

A SCOREBOARD, NOT A GATE, like tools/conformance.py: it is not in ctest, it always
exits 0 once it has measured, and the gate is still `ctest --preset debug`.

WHAT IS SCORED. Every chunk runs against BOTH the installed zsh and lesh, under
the same driver, and only the assertions THAT zsh passes are counted. A test this
zsh build fails, skips (ZTST_skip) or marks `f` and duly fails is left out of the
denominator, so the number measures lesh against the zsh on this machine rather
than against a zsh that may not exist here. The zsh binary, its version and a hash
of the corpus are stamped into the output, so a quoted number says what it was
measured against.

THE FORMAT, as Test/ztst.zsh reads it:
  - `%prep`, `%test`, `%clean` sections. Any line starting `#` in column 0 is
    dropped, inside a chunk too; an indented `#` is code.
  - A chunk is consecutive indented lines, indentation kept (here-documents
    depend on it), ended by a blank or whitespace-only line.
  - In `%test` a chunk is followed by a status line `N[flags][:message]`, where N
    is a status or `-` for "don't check", then `<` stdin, `>` stdout, `?` stderr,
    `*>` / `*?` (the whole comparison becomes a per-line zsh pattern match) and
    `F:` (a hint, ignored here).
  - Flags: `d` don't compare stdout, `D` don't compare stderr, `q` expand the
    expectations in the shell after the chunk ran, `f` expected to fail.

HOW A FILE RUNS. As ztst.zsh does: one shell process per file, `%prep` first,
then every test chunk in order through `eval` inside a function, so state carries
from chunk to chunk exactly as in zsh's own run. Each chunk's stdin, stdout,
stderr and status go to files. Per-chunk safety comes from the outside: the
driver writes a status file after each chunk, and a chunk that makes no progress
within --timeout has its whole process group killed. A chunk that hangs, crashes
the shell or exits it is recorded as such and the file RESUMES at the next chunk
in a fresh process, `%prep` re-run first - the state earlier chunks built is lost
for the rest of that file, which is a cost only the failing shell pays.

`$ZTST_testdir/../Src/zsh` is how a ztst file re-invokes the shell under test, so
each run's work directory has a `Src/zsh` symlink to the shell being measured: to
zsh for zsh's run, to lesh for lesh's.

CHECKED AGAINST ztst.zsh ITSELF. Run on zsh alone, this driver and zsh's own
harness (`ZTST_continue=1 zsh +Z -f ztst.zsh F.ztst`) report the same number
of passing assertions for every one of the 37 A-E files (1485 assertions),
with one exception: E01options:480 prints
$funcstack and expects `(anon)`, and the driver's innermost function has to be
named, because lesh cannot parse `() { ... }`. That one assertion is therefore
out of the denominator. D02glob's two `Misc/globtests` cases fail under both
runners, since only Test/ is vendored.

lesh runs with `set -o zsh`, which is `emulate zsh` since #329 (ADR-0018): these
are zsh's tests, and lesh's zsh reading is the thing measured. zsh runs as
`zsh -f`, as zsh's `make check` does.

Pattern lines are matched by zsh itself (`[[ $line == ${~pattern} ]]` under
`setopt extendedglob`, the harness's own test) for both shells: the matcher is
part of the judge, not of the shell under test.

SAFETY. Never run this against the debug (ASan) binary for anything deep: an ASan
fork costs the kernel ~150k-330k VM map entries on macOS, and it has panicked this
machine (CLAUDE.md, "Measuring"). The default is the release binary. Every run is
in its own session and process group with RLIMIT_NPROC set to the machine's
current process count plus 64, and the group is SIGKILLed after every run, hung
or not, so a stray background job cannot outlive its file.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import os
import re
import resource
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path

import memory_guard

DEFAULT_FILES = ["D05array", "D06subscript", "D09brace",
                 "B07emulate", "B02typeset", "D04parameter"]

STATUS_RE = re.compile(r"^([-0-9]+)([A-Za-z]*)(:.*)?$")


# --- parsing ------------------------------------------------------------------

@dataclass
class Test:
    line: int                    # 1-based line of the chunk's first line
    code: str
    xstatus: str                 # digits, or "-" for "don't check"
    flags: str
    message: str
    stdin: str = ""              # what ztst.zsh writes to $ZTST_in
    stdout: str = ""             # expected stdout, as a file's bytes
    stderr: str = ""
    stdout_pattern: bool = False
    stderr_pattern: bool = False


@dataclass
class ZtstFile:
    name: str
    srcdir: Path
    prep: list[str] = field(default_factory=list)
    tests: list[Test] = field(default_factory=list)


class ParseError(Exception):
    pass


def _blank(line: str) -> bool:
    return line.strip(" \t\n\r\v\f") == ""


def _indented(line: str) -> bool:
    return len(line) > 0 and line[0] in " \t" and not _blank(line)


def parse(path: Path) -> ZtstFile:
    """Parses a .ztst file the way Test/ztst.zsh's getline/getchunk/getredir do."""
    # ZTST_getline: column-0 `#` lines vanish everywhere, before anything else
    # sees them. Line numbers are kept for the report.
    raw = path.read_text(encoding="utf-8", errors="surrogateescape").split("\n")
    if raw and raw[-1] == "":
        raw.pop()
    lines = [(i + 1, l) for i, l in enumerate(raw) if not l.startswith("#")]

    out = ZtstFile(name=path.stem, srcdir=path.resolve().parent)
    pos = 0
    n = len(lines)

    def cur() -> str | None:
        return lines[pos][1] if pos < n else None

    def getchunk() -> tuple[int, str]:
        nonlocal pos
        while pos < n and _blank(lines[pos][1]):
            pos += 1
        start = lines[pos][0] if pos < n else 0
        code: list[str] = []
        while pos < n and _indented(lines[pos][1]):
            code.append(lines[pos][1])
            pos += 1
        return start, "\n".join(code)

    def getredir(char: str) -> str:
        # The caller has already stripped a leading `*`. Consecutive lines that
        # start with `char` make one block; print -r appends a newline.
        nonlocal pos
        block = [lines[pos][1][1:]]
        pos += 1
        while pos < n and lines[pos][1][:1] == char:
            block.append(lines[pos][1][1:])
            pos += 1
        return "\n".join(block) + "\n"

    section = None
    while pos < n:
        line = cur()
        m = re.match(r"^%([A-Za-z0-9]+)", line)
        if not m:
            if _blank(line):
                pos += 1
                continue
            raise ParseError(f"{path.name}:{lines[pos][0]}: line outside a section: {line!r}")
        section = m.group(1)
        pos += 1
        if section in ("prep", "clean"):
            while True:
                while pos < n and _blank(lines[pos][1]):
                    pos += 1
                if pos >= n or not _indented(lines[pos][1]):
                    break
                _, code = getchunk()
                if section == "prep":
                    out.prep.append(code)
            continue
        if section != "test":
            raise ParseError(f"{path.name}: bad section name: {section}")

        # ZTST_test's loop.
        while True:
            t: Test | None = None
            while True:
                line = cur()
                if line is None or line.startswith("%"):
                    break
                if _blank(line):
                    if t is None:
                        pos += 1
                        continue
                    break
                if _indented(line):
                    start, code = getchunk()
                    sl = cur()
                    m = STATUS_RE.match(sl) if sl is not None else None
                    if not m:
                        raise ParseError(f"{path.name}:{start}: expecting test status at: {sl!r}")
                    t = Test(line=start, code=code, xstatus=m.group(1),
                             flags=m.group(2), message=(m.group(3) or ":")[1:])
                    pos += 1
                    continue
                if t is None:
                    raise ParseError(f"{path.name}:{lines[pos][0]}: redirection before code: {line!r}")
                if line.startswith("*>"):
                    lines[pos] = (lines[pos][0], line[1:])
                    t.stdout_pattern = True
                    t.stdout += getredir(">")
                elif line.startswith("*?"):
                    lines[pos] = (lines[pos][0], line[1:])
                    t.stderr_pattern = True
                    t.stderr += getredir("?")
                elif line[0] == ">":
                    t.stdout += getredir(">")
                elif line[0] == "?":
                    t.stderr += getredir("?")
                elif line[0] == "<":
                    t.stdin += getredir("<")
                elif line.startswith("F:"):
                    pos += 1
                else:
                    raise ParseError(f"{path.name}:{lines[pos][0]}: bad line in test block: {line!r}")
            if t is None:
                break
            out.tests.append(t)
            if cur() is None or cur().startswith("%"):
                break
    return out


# --- running ------------------------------------------------------------------

def sq(s: str) -> str:
    return "'" + s.replace("'", "'\\''") + "'"


def dq_e(s: str) -> str:
    """Body for a double-quoted assignment approximating ${(e)s}: parameter,
    command and arithmetic substitution happen, quotes in the text stay literal."""
    return s.replace("\\", "\\\\").replace('"', '\\"').replace("`", "\\`")


def driver(zf: ZtstFile, start: int, rdir: Path, preamble: str, srcdir: Path) -> str:
    out = [preamble,
           # The variables ztst.zsh gives a chunk: where it runs, where the .ztst
           # files live, a scratch directory, and the shell under test - which
           # `make check` exports as ZTST_exe and is the Src/zsh symlink here.
           f"ZTST_testdir={sq(str(rdir.parent / 'Test'))}",
           f"ZTST_srcdir={sq(str(srcdir))}",
           f"ZTST_tmp={sq(str(rdir.parent / 'tmp'))}",
           f"ZTST_exe={sq(str(rdir.parent / 'Src' / 'zsh'))}",
           "ZTST_verbose=0",
           "ZTST_hashmark() { :; }",
           f"ZTST_R={sq(str(rdir))}",
           # The harness's own stdout, which chunks write progress notes to
           # (`print -u $ZTST_fd ...`). ztst.zsh allocates it with {var}>&1; a
           # single digit keeps the driver inside what every shell parses.
           "exec 9>&1",
           "ZTST_fd=9",
           # The chunk runs three functions deep, as in ztst.zsh (ZTST_test, then
           # ZTST_execchunk, then an anonymous function): $# is 0, `local` is scoped
           # to the chunk, and B02typeset prints $zsh_eval_context, which counts
           # the levels.
           "ZTST_exec() { ZTST_execchunk; }",
           "ZTST_execchunk() { ZTST_anon; }",
           "ZTST_anon() {\neval \"$ZTST_code\"\n}"]
    for j, code in enumerate(zf.prep):
        out.append(f"ZTST_code={sq(code)}")
        out.append(f"ZTST_exec >/dev/null 2>\"$ZTST_R/prep.err.{j}\"")
        out.append(f"printf '%s\\n' \"$?\" >\"$ZTST_R/prep.{j}\"")
    out.append("if [ -n \"${ZTST_unimplemented-}\" ]; then "
               "printf '%s\\n' \"$ZTST_unimplemented\" >\"$ZTST_R/unimplemented\"; exit 0; fi")
    for i in range(start, len(zf.tests)):
        t = zf.tests[i]
        out.append("ZTST_skip=")
        if "q" in t.flags and t.stdin:
            out.append(f"ZTST_qin=\"{dq_e(t.stdin[:-1])}\"")
            out.append(f"printf '%s\\n' \"$ZTST_qin\" >\"$ZTST_R/in.{i}\"")
        out.append(f"ZTST_code={sq(t.code)}")
        out.append(f"ZTST_exec <\"$ZTST_R/in.{i}\" >\"$ZTST_R/out.{i}\" 2>\"$ZTST_R/err.{i}\"")
        out.append("ZTST_status=$?")
        out.append(f"if [ -n \"$ZTST_skip\" ]; then printf '%s\\n' \"$ZTST_skip\" >\"$ZTST_R/skip.{i}\"; fi")
        if "q" in t.flags:
            for kind, text in (("out", t.stdout), ("err", t.stderr)):
                if text:
                    out.append(f"ZTST_qx=\"{dq_e(text.rstrip(chr(10)))}\"")
                    out.append(f"printf '%s\\n' \"$ZTST_qx\" >\"$ZTST_R/exp{kind}.{i}\"")
        out.append(f"printf '%s\\n' \"$ZTST_status\" >\"$ZTST_R/st.{i}\"")
    out.append("exit 0")
    return "\n".join(out) + "\n"


def remove_tree(p: Path) -> None:
    """rm -rf that survives a test's chmod: B01cd and others leave directories
    with no permissions, and a fresh run must not find the old tree there."""
    if not p.exists():
        return
    subprocess.run(["chmod", "-R", "u+rwx", str(p)], capture_output=True)
    shutil.rmtree(p, ignore_errors=True)


def nproc_limit() -> int:
    ps = subprocess.run(["ps", "-ax"], capture_output=True, text=True).stdout
    return len(ps.splitlines()) + 64


@dataclass
class Shell:
    label: str
    path: str        # absolute
    argv: list[str]  # how to run a script file, minus the file
    preamble: str


@dataclass
class Outcome:
    verdict: str     # "pass", "fail", "skip"
    reason: str = ""


def reap_session(sid: int) -> None:
    """SIGKILLs every process in session `sid`, until none is left.

    Killing the process group is NOT enough here, and conformance.py's killpg
    would miss them: lesh (52228df) puts every child, a background job and a
    foreground external alike, in a process group of its own even in a
    non-interactive shell with job control off, so `sleep 100 &` in a chunk
    escapes killpg and outlives the run. setpgid cannot leave the session, so
    the session the driver leads still holds them all, orphans included."""
    for _ in range(50):
        ps = subprocess.run(["ps", "-ax", "-o", "pid="], capture_output=True, text=True).stdout
        victims = []
        for tok in ps.split():
            pid = int(tok)
            try:
                if os.getsid(pid) == sid:
                    victims.append(pid)
            except OSError:
                pass
        if not victims:
            return
        for pid in victims:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        time.sleep(0.02)


def run_driver(script: Path, shell: Shell, cwd: Path, timeout: float,
               rdir: Path, first: int, last: int, nlimit: int,
               env: dict) -> tuple[int, str, str]:
    """Runs one driver. Returns (index of the first test with no status file,
    why it stopped: "done", "timeout", or "exited", and the last line the shell
    wrote outside a chunk's redirections - usually why it exited)."""
    def limits():
        try:
            resource.setrlimit(resource.RLIMIT_NPROC,
                               (nlimit, resource.getrlimit(resource.RLIMIT_NPROC)[1]))
        except (ValueError, OSError):
            pass

    log_path = rdir / "driver.log"
    log = open(log_path, "ab")
    log_start = log.tell()
    # PWD as a shell started there would see it; Python's own is stale.
    proc = subprocess.Popen(shell.argv + [str(script)], cwd=cwd, env=dict(env, PWD=str(cwd)),
                            stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                            start_new_session=True, preexec_fn=limits)
    nxt = first
    last_progress = time.monotonic()
    why = "done"
    while True:
        rc = proc.poll()
        while nxt < last and (rdir / f"st.{nxt}").exists():
            nxt += 1
            last_progress = time.monotonic()
        if rc is not None:
            break
        if time.monotonic() - last_progress > timeout:
            why = "timeout"
            break
        time.sleep(0.01)
    # The leader first, and waited for, so it is not left a zombie that every
    # later pass would find again; then everything else the session still holds.
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except OSError:
        pass
    proc.wait()
    reap_session(proc.pid)
    log.close()
    while nxt < last and (rdir / f"st.{nxt}").exists():
        nxt += 1
    if why == "done" and nxt < last:
        why = "exited"
    with open(log_path, "rb") as f:
        f.seek(log_start)
        tail = [l for l in f.read().decode("utf-8", "replace").split("\n") if l.strip()]
    return nxt, why, tail[-1] if tail else ""


def match_patterns(pairs: list[tuple[str, str]], zsh: str) -> list[bool]:
    """zsh decides each `*>` line, exactly as ZTST_diff p does."""
    if not pairs:
        return []
    data = b"".join(p.encode("utf-8", "surrogateescape") + b"\0" +
                    a.encode("utf-8", "surrogateescape") + b"\0" for p, a in pairs)
    prog = ('setopt extendedglob; '
            'while IFS= read -r -d "" p && IFS= read -r -d "" a; do '
            '[[ $a == ${~p} ]] && print 1 || print 0; done')
    r = subprocess.run([zsh, "-f", "-c", prog], input=data, capture_output=True,
                       timeout=60, start_new_session=True)
    res = r.stdout.decode().split()
    return [x == "1" for x in res] + [False] * (len(pairs) - len(res))


def lines_of(text: str) -> list[str]:
    # "${(f@)$(<file)}": trailing newlines stripped, then one element per line.
    return text.rstrip("\n").split("\n")


def short(s: str, n: int = 60) -> str:
    r = repr(s)
    return r if len(r) <= n else r[:n - 3] + "..."


def first_diff(exp: str, got: str) -> str:
    el, gl = exp.split("\n"), got.split("\n")
    for k in range(max(len(el), len(gl))):
        e = el[k] if k < len(el) else None
        g = gl[k] if k < len(gl) else None
        if e != g:
            if e is None:
                return f"line {k + 1}: extra {short(g)}"
            if g is None:
                return f"line {k + 1}: missing {short(e)}"
            return f"line {k + 1}: expected {short(e)}, got {short(g)}"
    return "differs"


def judge_file(zf: ZtstFile, shell: Shell, work: Path, timeout: float,
               nlimit: int, env: dict, zsh: str) -> tuple[list[Outcome], str]:
    """Runs a file against one shell. Returns per-test outcomes and a file-level
    note ("" when the file ran)."""
    root = work / shell.label
    (root / "Src").mkdir(parents=True)
    (root / "Test").mkdir()
    (root / "tmp").mkdir()
    os.symlink(shell.path, root / "Src" / "zsh")
    rdir = root / "results"
    rdir.mkdir()
    cwd = root / "Test"
    for i, t in enumerate(zf.tests):
        (rdir / f"in.{i}").write_text(t.stdin, encoding="utf-8", errors="surrogateescape")

    stopped: dict[int, str] = {}
    start = 0
    n = len(zf.tests)
    run = 0
    while start < n or (run == 0 and n == 0):
        script = rdir / f"driver.{run}.sh"
        script.write_text(driver(zf, start, rdir, shell.preamble, zf.srcdir),
                          encoding="utf-8", errors="surrogateescape")
        nxt, why, said = run_driver(script, shell, cwd, timeout, rdir, start, n, nlimit, env)
        run += 1
        if (rdir / "unimplemented").exists():
            return [], "unimplemented: " + (rdir / "unimplemented").read_text().strip()
        bad_prep = [j for j in range(len(zf.prep))
                    if not (rdir / f"prep.{j}").exists()
                    or (rdir / f"prep.{j}").read_text().strip() != "0"]
        if bad_prep:
            j = bad_prep[0]
            err = rdir / f"prep.err.{j}"
            errs = [l for l in err.read_text(errors="replace").split("\n") if l.strip()] \
                if err.exists() else []
            said = (errs[-1] if errs else said).replace(str(root), "$W")
            return [], f"%prep chunk {j + 1} failed" + (f": {short(said, 90)}" if said else "")
        if nxt >= n:
            break
        if why == "timeout":
            stopped[nxt] = "timed out"
        else:
            # What the chunk said on its own stderr is the likelier reason; what
            # the driver's log ends with is the fallback.
            err = rdir / f"err.{nxt}"
            errs = [l for l in err.read_text(errors="replace").split("\n") if l.strip()] \
                if err.exists() else []
            said = errs[-1] if errs else said
            stopped[nxt] = "the shell exited during this chunk" + (
                f": {short(said.replace(str(root), '$W'), 90)}" if said else "")
        start = nxt + 1
        # A fresh tree for the resumed run, as a fresh ztst.zsh would see it.
        remove_tree(cwd)
        cwd.mkdir()

    outcomes: list[Outcome | None] = [None] * n
    pat_jobs: list[tuple[int, str, list[tuple[str, str]]]] = []
    for i, t in enumerate(zf.tests):
        if i in stopped:
            outcomes[i] = Outcome("fail", stopped[i])
            continue
        if (rdir / f"skip.{i}").exists():
            outcomes[i] = Outcome("skip", (rdir / f"skip.{i}").read_text().strip())
            continue
        status = (rdir / f"st.{i}").read_text().strip()
        got_out = (rdir / f"out.{i}").read_bytes().decode("utf-8", "surrogateescape")
        got_err = (rdir / f"err.{i}").read_bytes().decode("utf-8", "surrogateescape")
        exp_out, exp_err = t.stdout, t.stderr
        if "q" in t.flags:
            if (rdir / f"expout.{i}").exists():
                exp_out = (rdir / f"expout.{i}").read_bytes().decode("utf-8", "surrogateescape")
            if (rdir / f"experr.{i}").exists():
                exp_err = (rdir / f"experr.{i}").read_bytes().decode("utf-8", "surrogateescape")
        if t.xstatus != "-" and t.xstatus != status:
            first_err = got_err.strip("\n").split("\n")[0] if got_err.strip() else ""
            first_err = first_err.replace(str(root), "$W")
            outcomes[i] = Outcome("fail", f"status {status}, expected {t.xstatus}"
                                  + (f"; stderr {short(first_err, 90)}" if first_err else ""))
            continue
        checks = []
        if "d" not in t.flags:
            checks.append(("stdout", exp_out, got_out, t.stdout_pattern))
        if "D" not in t.flags:
            checks.append(("stderr", exp_err, got_err, t.stderr_pattern))
        reason = ""
        for kind, exp, got, pat in checks:
            if pat:
                el, gl = lines_of(exp), lines_of(got)
                if len(el) != len(gl):
                    reason = f"{kind}: {len(gl)} lines, pattern expects {len(el)}"
                    break
                pat_jobs.append((i, kind, list(zip(el, gl))))
            elif exp != got:
                reason = f"{kind} {first_diff(exp, got)}"
                break
        outcomes[i] = Outcome("fail", reason) if reason else Outcome("pass")

    flat = [pair for _, _, pairs in pat_jobs for pair in pairs]
    verdicts = match_patterns(flat, zsh)
    k = 0
    for i, kind, pairs in pat_jobs:
        ok = verdicts[k:k + len(pairs)]
        k += len(pairs)
        if outcomes[i].verdict == "pass" and not all(ok):
            bad = ok.index(False)
            outcomes[i] = Outcome("fail", f"{kind} line {bad + 1}: {short(pairs[bad][1])} "
                                  f"does not match {short(pairs[bad][0])}")
    for o in outcomes:
        o.reason = o.reason.replace(str(root), "$W")
    return outcomes, ""


# --- identity -----------------------------------------------------------------

def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def corpus_hash(files: list[Path]) -> str:
    h = hashlib.sha256()
    for p in sorted(files):
        h.update(p.name.encode() + b"\0")
        h.update(p.read_bytes() + b"\0")
    return h.hexdigest()


def git_rev() -> str:
    r = subprocess.run(["git", "rev-parse", "--short", "HEAD"], capture_output=True, text=True)
    dirty = subprocess.run(["git", "status", "--porcelain", "--untracked-files=no"],
                           capture_output=True, text=True).stdout.strip()
    return (r.stdout.strip() or "unknown") + ("+dirty" if dirty else "")


# --- main ---------------------------------------------------------------------

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("files", nargs="*",
                    help=f"ztst names (e.g. D05array) or paths; default: {' '.join(DEFAULT_FILES)}")
    ap.add_argument("--suite", default="third_party/zsh-tests/Test")
    ap.add_argument("--shell", default="./build/release/lesh")
    ap.add_argument("--zsh", default=shutil.which("zsh") or "/bin/zsh")
    ap.add_argument("--timeout", type=float, default=15.0,
                    help="seconds a single chunk may run without finishing")
    ap.add_argument("--output", "-o", help="also write the report to this file")
    ap.add_argument("--keep", action="store_true", help="keep the work directory")
    args = ap.parse_args()
    memory_guard.start()

    suite = Path(args.suite)
    if not suite.is_dir():
        print(f"ztst corpus not vendored at {suite}", file=sys.stderr)
        return 0
    shell = Path(args.shell)
    if not shell.exists():
        print(f"no shell at {shell}", file=sys.stderr)
        if shell.parts[-2:] == ("release", "lesh"):
            print("build it with: cmake --preset release && cmake --build --preset release -j8",
                  file=sys.stderr)
        return 2
    zsh = shutil.which(args.zsh) or args.zsh
    if not Path(zsh).exists():
        print(f"no zsh at {args.zsh}: zsh is the judge, nothing can be scored", file=sys.stderr)
        return 2
    zsh = os.path.realpath(zsh)
    zver = subprocess.run([zsh, "--version"], capture_output=True, text=True).stdout.strip()

    names = args.files or DEFAULT_FILES
    paths = []
    for nm in names:
        p = Path(nm)
        if not p.exists():
            p = suite / (nm if nm.endswith(".ztst") else nm + ".ztst")
        if not p.exists():
            print(f"no such ztst file: {nm}", file=sys.stderr)
            return 2
        paths.append(p)

    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("LC_", "ZDOTDIR", "ZTST_", "LESH_"))}
    env["LANG"] = "C"
    env["ASAN_OPTIONS"] = ":".join(
        [o for o in os.environ.get("ASAN_OPTIONS", "").split(":")
         if o and not o.startswith("detect_leaks")] + ["detect_leaks=0"])

    lesh_abs = os.path.realpath(shell)
    shells = [
        # `emulate -R zsh` is ztst.zsh's first act, and it is not a no-op after
        # -f: it puts back RCS and every other option -f changed, and C02cond
        # asserts `[[ -o rcs ]]`.
        Shell("zsh", zsh, [zsh, "-f"], "emulate -R zsh"),
        Shell("lesh", lesh_abs, [lesh_abs], "set -o zsh"),
    ]
    nlimit = nproc_limit()

    report: list[str] = []

    def emit(s: str = "") -> None:
        print(s, flush=True)
        report.append(s)

    emit("# ztst scoreboard: zsh's Test/*.ztst, scored only where this zsh passes (tools/ztst.py, #295)")
    emit(f"# date:   {datetime.datetime.now().isoformat(timespec='seconds')}")
    emit(f"# zsh:    {zsh}  {zver}  sha256:{sha256_file(Path(zsh))[:16]}")
    emit(f"# lesh:   {args.shell}  sha256:{sha256_file(shell)[:16]}  tree {git_rev()}")
    emit(f"# corpus: {os.path.commonpath([str(p.parent) for p in paths])}  {len(paths)} files  sha256:{corpus_hash(paths)[:16]}"
         f"  runner sha256:{sha256_file(Path(__file__))[:16]}")
    emit(f"# limits: {args.timeout:g}s per chunk, RLIMIT_NPROC {nlimit}")
    emit()

    tot_pass = tot_count = tot_tests = 0
    summary: list[str] = []
    for p in paths:
        try:
            zf = parse(p)
        except ParseError as e:
            emit(f"{p.stem}: PARSE ERROR {e}")
            continue
        # Resolved: macOS's /var is a symlink to /private/var, and a test that
        # compares $PWD against a path it built from $ZTST_testdir sees both.
        work = Path(os.path.realpath(tempfile.mkdtemp(prefix=f"ztst-{p.stem}-")))
        try:
            zres, znote = judge_file(zf, shells[0], work, args.timeout, nlimit, env, zsh)
            if znote:
                emit(f"{p.stem}: not scored, zsh's own run: {znote}")
                emit()
                continue
            lres, lnote = judge_file(zf, shells[1], work, args.timeout, nlimit, env, zsh)
        finally:
            if args.keep:
                print(f"  (work directory kept: {work})", file=sys.stderr)
            else:
                remove_tree(work)

        counted = [i for i, o in enumerate(zres) if o.verdict == "pass"]
        if lnote:
            lres = [Outcome("fail", lnote)] * len(zf.tests)
        passed = [i for i in counted if lres[i].verdict == "pass"]
        zfail = sum(1 for o in zres if o.verdict == "fail")
        zskip = sum(1 for o in zres if o.verdict == "skip")
        tot_pass += len(passed)
        tot_count += len(counted)
        tot_tests += len(zf.tests)
        line = (f"{p.stem}: lesh {len(passed)}/{len(counted)} of the assertions zsh passes"
                f" ({len(zf.tests)} in the file; zsh fails {zfail}, skips {zskip})")
        summary.append(line)
        emit(line)
        if lnote:
            # One reason for the whole file; listing it per assertion says nothing more.
            emit(f"  lesh: {lnote}; every assertion counts as failed, as in ztst.zsh")
            counted_fails = []
        else:
            counted_fails = counted
        for i in counted_fails:
            if lres[i].verdict != "pass":
                t = zf.tests[i]
                why = lres[i].reason if lres[i].verdict == "fail" else f"skipped: {lres[i].reason}"
                emit(f"  FAIL {p.stem}:{t.line} {t.message[:60]!r}: {why}")
        emit()

    pct = 100.0 * tot_pass / tot_count if tot_count else 0.0
    emit("# summary")
    for s in summary:
        emit(s)
    emit(f"ztst: lesh {tot_pass}/{tot_count} of the assertions zsh passes ({pct:.1f}%)"
         f" across {len(summary)} files, {tot_tests} assertions in them")

    if args.output:
        Path(args.output).parent.mkdir(parents=True, exist_ok=True)
        Path(args.output).write_text("\n".join(report) + "\n")
    return 0  # a scoreboard reports; it does not gate


if __name__ == "__main__":
    sys.exit(main())
