#!/usr/bin/env python3
"""Scores lesh on the Oils project's shell spec tests, with the real shells as judges (#465).

The files are vendored, unmodified, under third_party/oils-tests/ (Apache 2.0, see
the README there). This runner is not derived from Oils' own; test/sh_spec.py in
their repository is the reference for the format.

A SCOREBOARD, NOT A GATE, like tools/conformance.py and tools/ztst.py: it is not in
ctest and exits 0 once it has measured, whatever the score. It exits 1 only when a
case differs from the stored baseline, so a script can ask that one question.
A run takes four to five minutes with four jobs on a busy machine.

THREE PAIRS. Each is lesh in one preset beside the shell that preset stands for:

    sh     lesh --emulate sh      dash
    zsh    lesh (plain)           zsh -f
    bash   lesh --emulate bash    bash 5

A case passes when lesh and the judge agree on stdout, on the exit status, and on
whether anything was written to stderr (its text is each shell's own, the rule
tools/spec_run.py has). The judge is the shell installed here, RUN every time; the
answers recorded in the files are only a hint (see THE HINT below).

EVERY ANSWER IS COUNTED ONCE. All three judges run every case. The sh pair counts
it when dash is a judge of it; the zsh pair when zsh is one and its answer is not
dash's; the bash pair when bash is one and its answer is neither's. So a case all
shells agree on is one point, in the sh pair, and not three. The groups printed:

    common          all three shells give this answer; counted in sh
    sh-specific     dash's answer, where zsh or bash has another or is no judge
    zsh-specific    zsh's answer, which is not dash's (bash may share it)
    bash-specific   an answer only bash gives

`--shared` also runs lesh in the presets whose answer was counted elsewhere, and
prints where that preset gets the shared answer wrong. It is not part of the score.

WHO IS A JUDGE of a case (`judge_role`). Not a shell the case turns away
(`case $SH in dash) exit`), nor one the file marks N-I (not implemented), nor dash
where it alone refuses a case the other two run alike, nor dash or bash where the
file marks their answer a BUG. zsh's BUG stays: what zsh does is
what a plain lesh is for. A shell the file does not list in compare_shells is a
judge only when it ran the case cleanly: nothing on stderr and the expected status.

HOW A CASE RUNS, the same for the judge and for lesh:
  - the script is a file, stdin is /dev/null, and the environment is built here,
    not inherited. $SH is the bare name dash, zsh or bash, first in PATH: a link to
    the judge, then to lesh, which picks its preset from that name (ADR-0018). A
    case that starts $SH again, or asks `case $SH in`, so reads the same name.
  - its own session, its own empty directory, HOME and TMPDIR beside that directory
    and never the user's. Both shells get the same path, so a path printed is no
    difference. SIGINT and SIGQUIT are at their defaults.
  - after it ends, every process left in its session is killed (ztst.py says why
    the process group is not enough).
  - in a macOS sandbox (SANDBOX): no network, no write outside the case's own tree,
    no signal to a process outside it, nothing read from the user's home but this
    repository. RLIMIT_NPROC stops a fork bomb.
  - a timeout is a guard against a hang, never a measure. A hung lesh fails, a hung
    judge takes the case out.

LEFT OUT, always by name and with a reason, `--left-out` lists them: cases about
OSH or YSH only (OSH_ONLY), cases that would touch the machine or need one that is
not here (SKIP), and cases in tools/oils.unstable, where a judge does not repeat its
own answer. `--probe N` asks each judge N times and prints that list; the two rows
added by hand say why in the file.

THE HINT. For a shell the file lists, the recorded answer is compared with what the
installed one said. A difference is usually the shell's version or macOS' tools; it
never changes a verdict and `--hints` prints them.

THE CAUSES. tools/oils.causes maps each failing case to a cause, and a cause to the
issue or suite that already knows it, so a gap is found once. A failing case missing
there is printed as NEW.

SAFETY. Release binary only: an ASan fork costs macOS' kernel ~150k-330k VM map
entries and has panicked this machine (CLAUDE.md, "Measuring").
"""

from __future__ import annotations

import argparse
import collections
import ctypes
import fnmatch
import hashlib
import json
import multiprocessing
import os
import re
import resource
import selectors
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path

import memory_guard

ROOT = Path(__file__).resolve().parent.parent
SUITE = ROOT / "third_party" / "oils-tests"
SHIMS = ROOT / "tools" / "oils_bin"
BASELINE = ROOT / "tools" / "oils.baseline"
UNSTABLE = ROOT / "tools" / "oils.unstable"
CAUSES = ROOT / "tools" / "oils.causes"

# GNU coreutils go before macOS' own tools when Homebrew has them: the files were
# written against them (tac, stat -c, od's layout), and without them some cases would
# only compare two "command not found"s.
GNUBIN = "/opt/homebrew/opt/coreutils/libexec/gnubin"

# Pair -> the name the case sees as $SH. In the order an answer is counted.
PAIRS = {"sh": "dash", "zsh": "zsh", "bash": "bash"}
JUDGE_ARGS = {"sh": [], "zsh": ["-f"], "bash": []}
GROUPS = ("common", "sh-specific", "zsh-specific", "bash-specific")

# More output than any case writes: past this a shell is looping, not answering.
OUTPUT_LIMIT = 8 << 20

SANDBOX = """(version 1)
(allow default)
(deny network*)
(deny signal)
(allow signal (target same-sandbox))
(deny file-write*)
(allow file-write* (subpath (param "SLOT")) (subpath "/dev"))
(deny file-read-data (subpath (param "HOME")))
(allow file-read-data (subpath (param "ROOT")) (subpath (param "SLOT")))
"""

# A feature only OSH or YSH has: their option groups, their builtins.
OSH_ONLY = re.compile(
    r"\bshopt\s[^\n]*(?:ysh:|oil:|strict:|strict_|parse_|simple_|no_fork_last|"
    r"verbose_errexit|command_sub_errexit|dashglob|eval_unsafe_arith|ignore_flags_not_impl)"
    r"|\bset\s+-o\s+(?:strict|vi_osh)|\bjson\s+(?:read|write)\b|OILS_CRASH_DUMP|ysh-tilde-sub")
# ... unless every shell judged here is kept away from it.
OSH_GUARD = re.compile(r"case \$SH in bash\) ;; \*\) shopt[^\n]*")

# "file:line" -> why the case is not run. A write outside the case's own directory is
# stopped by the sandbox, for both shells, so such a case would measure the sandbox.
_OUTSIDE = "writes to a fixed path in /tmp"
_LINUX = "needs Linux: "
SKIP: dict[str, str] = {
    "bugs:142": _LINUX + "/dev/full", "bugs:157": _LINUX + "/dev/full",
    "builtin-cd:140": _OUTSIDE, "builtin-cd:155": _OUTSIDE, "builtin-cd:170": _OUTSIDE,
    "builtin-cd:182": _OUTSIDE, "builtin-cd:194": _OUTSIDE, "builtin-cd:343": _OUTSIDE,
    "builtin-cd:407": _OUTSIDE,
    "builtin-dirs:74": _OUTSIDE, "builtin-dirs:207": _OUTSIDE, "builtin-dirs:215": _OUTSIDE,
    "builtin-type-bash:90": _OUTSIDE, "builtin-type-bash:164": _OUTSIDE,
    "interactive:291": "runs ps, which is setuid and so refused in the sandbox",
    "redirect:193": _LINUX + "/proc/PID/fd", "redirect:327": _LINUX + "/proc/PID/fd",
}


# --- parsing ------------------------------------------------------------------

class ParseError(Exception):
    pass


@dataclass
class Case:
    file: str                    # "arith" for arith.test.sh
    line: int                    # of the `####` line
    name: str
    code: bytes = b""
    # shell name, or "" for the default -> {"stdout": bytes, "stderr": bytes,
    # "status": int, "qualifier": str}
    want: dict[str, dict] = field(default_factory=lambda: {"": {}})
    listed: tuple[str, ...] = ()  # compare_shells, versions dropped
    tmp_dir: bool = False         # legacy_tmp_dir: an empty _tmp is there

    @property
    def id(self) -> str:
        return f"{self.file}:{self.line}"


KEY_RE = re.compile(
    rb"##\s+(?:(OK(?:-\d)?|BUG(?:-\d)?|N-I)\s+([\w+/.-]+)\s+)?([\w-]+):\s*(.*)", re.DOTALL)
META_KEYS = {"our_shell", "compare_shells", "suite", "tags", "oils_failures_allowed",
             "oils_cpp_failures_allowed", "legacy_tmp_dir"}
CASE_KEYS = {"stdout", "stdout-json", "stderr", "stderr-json", "status", "code"}


def parse(path: Path) -> list[Case]:
    """Reads one .test.sh the way Oils' tokenizer does.

    Two of its rules are easy to miss and both change what runs. A line whose first
    non-blank is `#` is dropped everywhere, inside code, here-documents and expected
    output alike. And a `## KEY:` line ends the code, so nothing after it runs."""
    name = path.name.removesuffix(".test.sh")
    meta: dict[str, str] = {}
    cases: list[Case] = []
    case: Case | None = None
    code_done = False
    block: tuple[dict, str] | None = None  # the open STDOUT:/STDERR: block

    def put(target: dict, key: str, value, where: str) -> None:
        # Oils refuses a shell's answer given twice, and lets a default be replaced.
        if key in target and "qualifier" in target:
            raise ParseError(f"{where}: {key} given twice")
        target[key] = value

    for number, line in enumerate(path.read_bytes().splitlines(keepends=True), 1):
        where = f"{path.name}:{number}"
        if line.startswith(b"####"):
            case = Case(name, number, line[4:].strip().decode("utf-8", "replace"))
            cases.append(case)
            code_done, block = False, None
            continue
        if re.match(rb"##\s+END", line):
            block = None
            continue
        m = KEY_RE.match(line)
        if m:
            block = None
            qualifier, shells, key, value = m.groups()
            key = key.decode()
            if case is None:
                if key not in META_KEYS or qualifier:
                    raise ParseError(f"{where}: unknown file metadata {key!r}")
                meta[key] = value.decode().strip()
                continue
            if key.lower() not in CASE_KEYS:
                raise ParseError(f"{where}: unknown key {key!r}")
            # Metadata may stand between the title and the code; code already read
            # is ended by it.
            code_done = code_done or bool(case.code)
            if key == "code":
                put(case.want[""], "code", value, where)
                case.code, code_done = value, True
                continue
            targets = []
            for shell in shells.decode().split("/") if qualifier else [""]:
                shell = shell.split("-")[0]
                target = case.want.setdefault(shell, {})
                if qualifier:
                    target.setdefault("qualifier", qualifier.decode())
                targets.append(target)
            for target in targets:
                if key in ("STDOUT", "STDERR"):
                    put(target, key.lower(), b"", where)
                elif key.endswith("-json"):
                    text = json.loads(value)
                    put(target, key.removesuffix("-json"),
                        text.encode("utf-8", "surrogatepass"), where)
                elif key == "status":
                    put(target, key, int(value), where)
                else:
                    put(target, key, value.rstrip(b"\n") + b"\n", where)
            if key in ("STDOUT", "STDERR"):
                block = (targets, key.lower())
            continue
        if line.startswith(b"##"):
            raise ParseError(f"{where}: bad ## line {line!r}")
        if line.lstrip().startswith(b"#"):
            continue
        if block is not None:
            for target in block[0]:
                target[block[1]] += line
        elif case is not None and not code_done:
            if case.code or line.strip():
                case.code += line
        elif line.strip():
            raise ParseError(f"{where}: text outside a case's code: {line!r}")

    listed = tuple(s.split("-")[0] for s in meta.get("compare_shells", "").split())
    for c in cases:
        if not c.code:
            raise ParseError(f"{path.name}:{c.line}: a case with no code")
        c.listed = listed
        c.tmp_dir = "legacy_tmp_dir" in meta
    return cases


SH_CASE_RE = re.compile(r"case\s+\"?\$\{?SH\}?\"?\s+in\b(.*?)\besac\b", re.DOTALL)


def turned_away(code: str, shell: str) -> bool:
    """Whether the case leaves early for `shell`: `case $SH in dash|mksh) exit ;; esac`."""
    for m in SH_CASE_RE.finditer(code):
        for arm in m.group(1).split(";;"):
            patterns, paren, body = arm.partition(")")
            if not paren:
                continue
            if any(fnmatch.fnmatchcase(shell, p.strip()) for p in patterns.strip(" (\n\t").split("|")):
                if re.search(r"\b(exit|return)\b", body):
                    return True
                break
    return False


def expected(case: Case, shell: str) -> dict:
    """The answer the file records for `shell`, its own values over the default ones."""
    own = case.want.get(shell, {})
    default = case.want[""]
    return {"stdout": own.get("stdout", default.get("stdout")),
            "status": own.get("status", default.get("status", 0)),
            "qualifier": own.get("qualifier", "")}


# --- running ------------------------------------------------------------------

@dataclass(frozen=True)
class Answer:
    stdout: bytes
    stderr: bytes
    status: int
    hung: str = ""               # "timed out", "endless output"

    def key(self) -> tuple:
        return self.stdout, self.status, bool(self.stderr), self.hung


def all_pids() -> list[int]:
    if sys.platform != "darwin":
        return [int(p) for p in os.listdir("/proc") if p.isdigit()]
    libc = ctypes.CDLL(None)
    buf = (ctypes.c_int * 16384)()
    return [p for p in buf[:libc.proc_listallpids(buf, ctypes.sizeof(buf))] if p > 0]


def reap_session(sid: int) -> None:
    """SIGKILLs what is left of session `sid`. Not the process group: a job, or any
    child lesh starts, has a group of its own, and cannot leave the session."""
    for _ in range(200):
        victims = []
        for pid in all_pids():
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
        time.sleep(0.005)


def remove_tree(p: Path) -> None:
    shutil.rmtree(p, ignore_errors=True)
    if p.exists():  # a case took its own permissions away
        subprocess.run(["/bin/chmod", "-R", "u+rwx", str(p)], capture_output=True)
        shutil.rmtree(p)


def limit_processes() -> None:
    """A ceiling on this user's processes, above what the machine runs now: a fork
    bomb meets it at once, other work starting meanwhile does not push us into it."""
    soft, hard = resource.getrlimit(resource.RLIMIT_NPROC)
    resource.setrlimit(resource.RLIMIT_NPROC, (min(hard, len(all_pids()) + 700), hard))


class Runner:
    """One worker's directory, in which it runs one shell at a time."""

    def __init__(self, base: str, shells: dict[str, str], lesh: str, timeout: float):
        self.slot = Path(base) / f"w{os.getpid()}"
        self.shells = shells
        self.lesh = lesh
        self.timeout = timeout
        self.ran = 0

    def run(self, case: Case, pair: str, lesh: bool) -> Answer:
        if self.ran % 100 == 0:
            limit_processes()
        self.ran += 1
        slot, name = self.slot, PAIRS[pair]
        remove_tree(slot)
        for d in ("bin", "home", "tmp", "case"):
            (slot / d).mkdir(parents=True)
        cwd = slot / "case"
        if case.tmp_dir:
            (cwd / "_tmp").mkdir()
        os.symlink(self.lesh if lesh else self.shells[pair], slot / "bin" / name)
        script = slot / "case.sh"
        script.write_bytes(case.code)
        env = {
            "PATH": f"{slot}/bin:{SHIMS}:{SUITE}/spec/bin:{GNUBIN}:/usr/bin:/bin:/usr/sbin:/sbin",
            "SH": name, "HOME": f"{slot}/home", "TMPDIR": f"{slot}/tmp", "TMP": str(cwd),
            # zsh writes its here-documents under this, /tmp/zsh by default.
            "TMPPREFIX": f"{slot}/tmp/zsh",
            "PWD": str(cwd), "REPO_ROOT": str(SUITE), "LC_ALL": "C.UTF-8", "TERM": "dumb",
            "USER": "oils", "LOGNAME": "oils",
        }
        argv = [f"{slot}/bin/{name}", *([] if lesh else JUDGE_ARGS[pair]), str(script)]
        if sys.platform == "darwin":
            argv = ["/usr/bin/sandbox-exec", "-D", f"SLOT={slot}", "-D", f"ROOT={ROOT}",
                    "-D", f"HOME={os.path.expanduser('~')}", "-p", SANDBOX, *argv]
        proc = subprocess.Popen(argv, cwd=cwd, env=env, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                start_new_session=True)
        out, hung = self.collect(proc)
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        status = proc.wait()
        reap_session(proc.pid)
        # As a shell would report it: Oils records 143 for a SIGTERM death.
        return Answer(out[0], out[1], status if status >= 0 else 128 - status, hung)

    def collect(self, proc: subprocess.Popen) -> tuple[list[bytes], str]:
        """Reads both streams to their end. A job the script left behind may still
        write to them, so the end of the script is not the end of the answer; if one
        never lets go, what was written is the answer once the guard is up."""
        got = [bytearray(), bytearray()]
        deadline = time.monotonic() + self.timeout
        with selectors.DefaultSelector() as sel:
            for i, stream in enumerate((proc.stdout, proc.stderr)):
                sel.register(stream, selectors.EVENT_READ, i)
            while sel.get_map():
                left = deadline - time.monotonic()
                if left <= 0:
                    return [bytes(g) for g in got], "" if self.exited(proc) else "timed out"
                for key, _ in sel.select(left):
                    data = os.read(key.fd, 1 << 16)
                    if not data:
                        sel.unregister(key.fileobj)
                        key.fileobj.close()
                    got[key.data] += data
                    if len(got[key.data]) > OUTPUT_LIMIT:
                        return [bytes(g[:200]) for g in got], "endless output"
        try:
            proc.wait(max(0.1, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            return [bytes(g) for g in got], "timed out"
        return [bytes(g) for g in got], ""

    @staticmethod
    def exited(proc: subprocess.Popen) -> bool:
        return proc.poll() is not None


RUNNER: Runner | None = None


def start_worker(base: str, shells: dict[str, str], lesh: str, timeout: float) -> None:
    global RUNNER
    # Not ignored here means not ignored in the cases: exec keeps an ignored signal
    # and turns a handler back into the default. This tool may run in the background
    # of a script, where SIGINT and SIGQUIT are ignored.
    signal.signal(signal.SIGINT, signal.default_int_handler)
    signal.signal(signal.SIGQUIT, signal.SIG_DFL)
    signal.pthread_sigmask(signal.SIG_SETMASK, [])
    resource.setrlimit(resource.RLIMIT_CORE, (0, resource.getrlimit(resource.RLIMIT_CORE)[1]))
    RUNNER = Runner(base, shells, lesh, timeout)


# --- judging ------------------------------------------------------------------

@dataclass
class Result:
    id: str
    name: str
    judges: dict[str, Answer] = field(default_factory=dict)   # pair -> answer
    role: dict[str, str] = field(default_factory=dict)        # pair -> "" or why it is no judge
    group: dict[str, str] = field(default_factory=dict)       # counted pair -> group
    shared: dict[str, str] = field(default_factory=dict)      # pair -> the pair that counts its answer
    lesh: dict[str, Answer] = field(default_factory=dict)     # pair -> answer
    hints: dict[str, str] = field(default_factory=dict)       # pair -> recorded vs installed
    unstable: list[str] = field(default_factory=list)         # pairs, from --probe

    def passed(self, pair: str) -> bool:
        return self.lesh[pair].key() == self.judges[pair].key()


def judge_role(case: Case, pair: str, answer: Answer) -> str:
    """"" when this shell judges the case, or why it does not."""
    shell = PAIRS[pair]
    want = expected(case, shell)
    if turned_away(case.code.decode("utf-8", "replace"), shell):
        return "turned away by the case"
    if want["qualifier"] == "N-I":
        return "not implemented there"
    if want["qualifier"].startswith("BUG") and pair != "zsh":
        return "recorded as its bug"
    if answer.hung:
        return answer.hung
    if shell not in case.listed and (answer.stderr or answer.status != want["status"]):
        return "not compared by the file, and it did not run cleanly"
    return ""


def assign(res: Result) -> None:
    """Counts each distinct answer once, in the first pair of PAIRS that gives it."""
    counted: dict[tuple, str] = {}
    everyone = {res.judges[p].key() for p in PAIRS}
    for pair in PAIRS:
        if res.role[pair]:
            continue
        key = res.judges[pair].key()
        if key in counted:
            res.shared[pair] = counted[key]
        else:
            counted[key] = pair
            res.group[pair] = "common" if pair == "sh" and len(everyone) == 1 else f"{pair}-specific"


def judge_case(job: tuple[Case, bool, int]) -> Result:
    case, shared, probe = job
    res = Result(case.id, case.name)
    for pair, shell in PAIRS.items():
        answer = res.judges[pair] = RUNNER.run(case, pair, False)
        for _ in range(probe - 1):
            if RUNNER.run(case, pair, False).key() != answer.key():
                res.unstable.append(pair)
                break
        res.role[pair] = judge_role(case, pair, answer)
        want = expected(case, shell)
        if shell in case.listed and res.role[pair] != "turned away by the case":
            if want["status"] != answer.status:
                res.hints[pair] = f"status {answer.status}, recorded {want['status']}"
            elif want["stdout"] is not None and want["stdout"].split() != answer.stdout.split():
                res.hints[pair] = first_difference(want["stdout"], answer.stdout, "recorded")
    if probe:
        return res
    # An extension is no gap: where dash alone refuses to run a case, it lacks the
    # feature, and lesh's sh preset, which has it, is not wrong about POSIX.
    dash, zsh, bash = (res.judges[p] for p in PAIRS)
    if not res.role["sh"] and dash.status and dash.stderr and zsh.key() == bash.key() \
            and not zsh.status and not zsh.stderr:
        res.role["sh"] = "refused by dash alone"
    assign(res)
    for pair in [*res.group, *(res.shared if shared else ())]:
        res.lesh[pair] = RUNNER.run(case, pair, True)
    return res


def short(data: bytes, limit: int = 60) -> str:
    text = repr(data.decode("utf-8", "backslashreplace"))
    return text if len(text) <= limit else text[:limit - 3] + "..."


def first_difference(want: bytes, got: bytes, who: str) -> str:
    a, b = want.split(b"\n"), got.split(b"\n")
    for i in range(max(len(a), len(b))):
        x = a[i] if i < len(a) else None
        y = b[i] if i < len(b) else None
        if x != y:
            return (f"stdout line {i + 1}: {short(y) if y is not None else 'nothing'}, "
                    f"{who} {short(x) if x is not None else 'nothing'}")
    return "same"


def explain(judge: Answer, lesh: Answer, shell: str) -> str:
    if lesh.hung:
        return lesh.hung
    parts = []
    if judge.stdout != lesh.stdout:
        parts.append(first_difference(judge.stdout, lesh.stdout, shell))
    if judge.status != lesh.status:
        parts.append(f"status {lesh.status}, {shell} {judge.status}")
    if bool(judge.stderr) != bool(lesh.stderr):
        parts.append(f"stderr {short(lesh.stderr.strip())}, {shell} silent" if lesh.stderr
                     else f"silent, {shell} says {short(judge.stderr.strip())}")
    elif lesh.stderr:
        parts.append(f"lesh says {short(lesh.stderr.strip())}")
    return "; ".join(parts)


# --- files beside this one ----------------------------------------------------

def read_table(path: Path) -> list[list[str]]:
    if not path.exists():
        return []
    return [line.split("\t") for line in path.read_text().splitlines()
            if line.strip() and not line.startswith("#")]


def read_causes() -> tuple[dict[str, tuple[str, str]], dict[tuple[str, str], str]]:
    """(cause -> (known as, what it is), (case id, pair) -> cause)."""
    causes, cases = {}, {}
    for row in read_table(CAUSES):
        if row[0] == "cause":
            causes[row[1]] = (row[2], row[3])
        else:
            cases[(row[0], row[1])] = row[2]
    return causes, cases


def version_of(pair: str, path: str) -> str:
    if pair == "sh":
        return "dash " + hashlib.sha256(Path(path).read_bytes()).hexdigest()[:12]
    r = subprocess.run([path, "--version"], capture_output=True, text=True, stdin=subprocess.DEVNULL)
    return r.stdout.splitlines()[0] if r.stdout else "?"


def find_bash() -> str:
    """bash 5: Homebrew's before macOS' own, which is 3.2."""
    for candidate in ("/opt/homebrew/bin/bash", "/usr/local/bin/bash", shutil.which("bash")):
        if candidate and os.path.exists(candidate):
            return os.path.realpath(candidate)
    return "/bin/bash"


# --- main ---------------------------------------------------------------------

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("files", nargs="*", help="files (arith) or cases (arith:27); default: all")
    ap.add_argument("--shell", default=str(ROOT / "build" / "release" / "lesh"))
    ap.add_argument("--dash", default=shutil.which("dash") or "/bin/dash")
    ap.add_argument("--zsh", default=shutil.which("zsh") or "/bin/zsh")
    ap.add_argument("--bash", default=find_bash())
    ap.add_argument("--timeout", type=float, default=60.0, help="seconds before a run counts as hung")
    ap.add_argument("--jobs", "-j", type=int, default=4)
    ap.add_argument("--verbose", "-v", action="store_true", help="every failing case, not only new ones")
    ap.add_argument("--shared", action="store_true",
                    help="also run the presets whose answer another pair counts; not scored")
    ap.add_argument("--hints", action="store_true", help="where a judge differs from its recorded answer")
    ap.add_argument("--left-out", action="store_true", help="every case not scored, and why")
    ap.add_argument("--probe", type=int, default=0, metavar="N",
                    help="run each judge N times and print the cases where it does not repeat itself")
    ap.add_argument("--show", action="store_true", help="print the code and every answer of the cases run")
    ap.add_argument("--json", help="write everything measured to this file")
    ap.add_argument("--update", action="store_true", help=f"store the result as {BASELINE.name}")
    args = ap.parse_args()
    memory_guard.start()

    if not SUITE.is_dir():
        print(f"Oils spec tests not vendored at {SUITE}", file=sys.stderr)
        return 0
    lesh = Path(args.shell).resolve()
    if not lesh.exists():
        print(f"no shell at {lesh}", file=sys.stderr)
        print("build it with: cmake --preset release && cmake --build --preset release -j8", file=sys.stderr)
        return 2
    if "debug" in lesh.parts:
        print("not on the debug binary: these cases fork, and an ASan fork chain has panicked "
              "this machine (CLAUDE.md, \"Measuring\")", file=sys.stderr)
        return 2
    shells = {"sh": args.dash, "zsh": args.zsh, "bash": args.bash}
    for pair, path in shells.items():
        if not os.path.exists(path):
            print(f"no {PAIRS[pair]} at {path}: it is the judge of the {pair} pair", file=sys.stderr)
            return 2

    wanted_files = {f.partition(":")[0].removesuffix(".test.sh") for f in args.files}
    wanted_cases = {f for f in args.files if ":" in f}
    unstable = {row[0]: row[1] for row in read_table(UNSTABLE)}
    everything: list[Case] = []
    for path in sorted((SUITE / "spec").glob("*.test.sh")):
        everything += parse(path)
    left_out: dict[str, str] = {}
    jobs: list[Case] = []
    names = {c.id: c.name for c in everything}
    if unknown := (set(SKIP) | set(unstable)) - set(names):
        print(f"no such case: {', '.join(sorted(unknown))}", file=sys.stderr)
        return 2
    for case in everything:
        if args.files and (case.file not in wanted_files or
                           (wanted_cases and case.id not in wanted_cases and
                            case.file not in args.files)):
            continue
        code = OSH_GUARD.sub("", case.code.decode("utf-8", "replace"))
        if case.id in SKIP:
            left_out[case.id] = SKIP[case.id]
        elif OSH_ONLY.search(code):
            left_out[case.id] = "OSH or YSH only"
        elif case.id in unstable and not args.probe:
            left_out[case.id] = f"unstable: {unstable[case.id]}"
        else:
            jobs.append(case)

    started = time.monotonic()
    base = os.path.realpath(tempfile.mkdtemp(prefix="oils."))
    results: list[Result] = []
    try:
        with multiprocessing.get_context("spawn").Pool(
                args.jobs, start_worker, (base, shells, str(lesh), args.timeout)) as pool:
            for res in pool.imap(judge_case, [(c, args.shared, args.probe) for c in jobs]):
                results.append(res)
    finally:
        remove_tree(Path(base))
    elapsed = time.monotonic() - started

    if args.probe:
        for res in results:
            if res.unstable:
                print(f"{res.id}\t{' '.join(res.unstable)}\t{res.name}")
        return 0

    print("# Oils spec tests: lesh beside dash, zsh -f and bash (tools/oils.py, #465)")
    for pair, path in shells.items():
        print(f"# {pair:5} {path}  {version_of(pair, path)}")
    print(f"# tools GNU coreutils: {GNUBIN if os.path.isdir(GNUBIN) else 'not here, macOS tools instead'}")
    print(f"# lesh  {lesh}  sha256:{hashlib.sha256(lesh.read_bytes()).hexdigest()[:12]}")

    if args.show:
        by_id = {c.id: c for c in jobs}
        for res in results:
            print(f"\n=== {res.id} {res.name}\n{by_id[res.id].code.decode('utf-8', 'replace').rstrip()}")
            for pair in PAIRS:
                why = res.role[pair] or res.group.get(pair) or f"shared with {res.shared[pair]}"
                for who, answer in ((PAIRS[pair], res.judges[pair]), ("lesh", res.lesh.get(pair))):
                    if answer is not None:
                        print(f"--- {pair}: {who} ({why}) status {answer.status} {answer.hung}")
                        sys.stdout.write(answer.stdout.decode("utf-8", "backslashreplace"))
                        if answer.stderr:
                            print("  2> " + answer.stderr.decode("utf-8", "backslashreplace").strip())

    # Per file and per pair.
    score = collections.defaultdict(lambda: [0, 0])
    verdicts: dict[tuple[str, str], tuple[str, str]] = {}
    no_judge = []
    for res in results:
        if not res.group:
            no_judge.append(res)
            left_out[res.id] = "no judge: " + "; ".join(f"{PAIRS[p]}: {w}" for p, w in res.role.items())
        for pair, group in res.group.items():
            ok = res.passed(pair)
            verdicts[(res.id, pair)] = ("pass" if ok else "FAIL", group)
            for key in (("file", res.id.partition(":")[0], pair), ("group", group), ("pair", pair)):
                score[key][0] += ok
                score[key][1] += 1

    def cell(key: tuple) -> str:
        passed, total = score[key]
        return f"{passed}/{total}" if total else "-"

    print(f"\n{'file':24}{'sh':>10}{'zsh':>10}{'bash':>10}")
    for name in sorted({c.file for c in jobs}):
        print(f"{name:24}" + "".join(f"{cell(('file', name, p)):>10}" for p in PAIRS))
    print(f"{'all files':24}" + "".join(f"{cell(('pair', p)):>10}" for p in PAIRS))

    print()
    for group in GROUPS:
        passed, total = score[("group", group)]
        if total:
            print(f"{group:16}{passed:5}/{total:<5}{100.0 * passed / total:6.1f}%")

    causes, cause_of = read_causes()
    failing = [(res, pair) for res in results for pair in res.group if not res.passed(pair)]
    per_cause = collections.Counter((cause_of.get((r.id, p), ""), r.group[p]) for r, p in failing)
    if failing:
        print("\nfailing, by cause:")
        totals = collections.Counter()
        for (cause, _), n in per_cause.items():
            totals[cause] += n
        for cause, n in totals.most_common():
            known, text = causes.get(cause, ("", "NOT MAPPED in tools/oils.causes"))
            split = ", ".join(f"{g.removesuffix('-specific')} {per_cause[(cause, g)]}"
                              for g in GROUPS if per_cause[(cause, g)])
            print(f"  {n:4}  {cause or 'NEW'}: {text}" + (f" [{known}]" if known != "-" and known else "")
                  + f"  ({split})")
        for res, pair in failing:
            cause = cause_of.get((res.id, pair), "")
            if args.verbose or not cause:
                print(f"  {cause or 'NEW'}  {pair:4} {res.id} {res.name[:60]!r}: "
                      + explain(res.judges[pair], res.lesh[pair], PAIRS[pair]))

    if args.shared:
        wrong = [(r, p) for r in results for p in r.shared if not r.passed(p)]
        total = sum(len(r.shared) for r in results)
        alone = [(r, p) for r, p in wrong if r.passed(r.shared[p])]
        print(f"\nshared answers, not scored: {total - len(wrong)}/{total} right; "
              f"{len(alone)} are wrong in this preset and right where they are counted:")
        for res, pair in alone:
            print(f"  {pair:4} {res.id} {res.name[:60]!r}: "
                  + explain(res.judges[pair], res.lesh[pair], PAIRS[pair]))

    hinted = [(r, p) for r in results for p in r.hints]
    if args.hints:
        print("\nthe installed shell differs from its recorded answer:")
        for res, pair in hinted:
            print(f"  {PAIRS[pair]:4} {res.id} {res.name[:60]!r}: {res.hints[pair]}")
    if args.left_out:
        print("\nnot scored:")
        for case_id, why in sorted(left_out.items()):
            print(f"  {case_id} {names[case_id][:60]!r}: {why}")

    kinds = collections.Counter(w.partition(":")[0] for w in left_out.values())
    print(f"\n{len(jobs) + len(left_out) - len(no_judge)} cases, {sum(len(r.group) for r in results)} answers "
          f"counted; {len(hinted)} answers differ from the recorded ones; left out: "
          + (", ".join(f"{n} {k}" for k, n in kinds.most_common()) or "none"))
    print(f"{elapsed:.0f} s", file=sys.stderr)

    if args.json:
        dump = [{"id": r.id, "name": r.name, "role": r.role, "group": r.group, "shared": r.shared,
                 "hints": r.hints,
                 "judges": {p: [a.stdout.decode("utf-8", "backslashreplace"),
                                a.stderr.decode("utf-8", "backslashreplace"), a.status, a.hung]
                            for p, a in r.judges.items()},
                 "lesh": {p: [a.stdout.decode("utf-8", "backslashreplace"),
                              a.stderr.decode("utf-8", "backslashreplace"), a.status, a.hung]
                          for p, a in r.lesh.items()}} for r in results]
        Path(args.json).write_text(json.dumps(dump, indent=1))

    # The baseline: one line per counted answer, compared by case and not by total.
    lines = [f"{verdict}\t{group}\t{case_id}\t{names[case_id]}"
             for (case_id, _), (verdict, group) in sorted(
                 verdicts.items(), key=lambda kv: (kv[0][0].partition(":")[0],
                                                   int(kv[0][0].partition(":")[2]), kv[0][1]))]
    if args.update:
        if args.files:
            print("--update needs a run of every file", file=sys.stderr)
            return 2
        header = ("# tools/oils.py --update writes this file: one line per counted answer.\n"
                  + "".join(f"# {PAIRS[p]}: {version_of(p, s)}\n" for p, s in shells.items()))
        BASELINE.write_text(header + "\n".join(lines) + "\n")
        print(f"stored {len(lines)} verdicts in {BASELINE.relative_to(ROOT)}")
        return 0
    if not BASELINE.exists():
        return 0
    ran = {c.id for c in jobs}
    old = {(row[2], row[1]): row[0] for row in read_table(BASELINE) if row[2] in ran}
    new = {(case_id, group): verdict for (case_id, _), (verdict, group) in verdicts.items()}
    changes = []
    for key in sorted(old.keys() | new.keys()):
        before, after = old.get(key, "not counted"), new.get(key, "not counted")
        if before != after:
            changes.append(f"  {before} -> {after}  {key[1]}  {key[0]} {names[key[0]]}")
    print(f"against {BASELINE.name}: " + (f"{len(changes)} changed" if changes else "no change"))
    print("\n".join(changes)) if changes else None
    return 1 if changes else 0


if __name__ == "__main__":
    sys.exit(main())
