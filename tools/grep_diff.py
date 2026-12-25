#!/usr/bin/env python3
"""lesh's grep against the greps it stands in for, byte for byte (#436).

    python3 tools/grep_diff.py [--lesh build/release/lesh] [--seed N] [--random N]
                               [--flavour bsd|gnu] [--show N]

Every case is run by lesh's builtin and by the real grep, and standard output,
standard error and status are compared. macOS's /usr/bin/grep is always there;
GNU grep is compared when `ggrep` is installed. A grep of another version is
skipped: lesh execs it, so there is nothing to compare.

WHAT IS COMPARED IS THE BUILTIN, never an exec that agrees with itself. lesh's
PATH leads to a small program that says "EXEC" and carries the version strings
lesh knows a grep by, so a case the builtin leaves to the real one is seen and
counted. A case marked `answered` fails if it is left.
"""

import argparse
import concurrent.futures
import os
import random
import shutil
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
UTF8, C = "en_US.UTF-8", "C"
MARK = {
    "bsd": ["%s (BSD grep, GNU compatible) %s", "2.6.0-FreeBSD"],
    "gnu": ["GNU grep", "3.12"],
}

FILES = {
    "a": b"abc\nfoo bar\n\xffx\nab\0c\nend",
    "b": b"hello\nx\n",
    "t": b"one\ntwo foo\nthree\nfoo four\nfive\nsix\nseven foo foo\n\neight\nfoo_bar\nbarfoo foo\n",
    "u": "één café\nCAFÉ É\nstraße\nk K s ſ i ı İ I\nσς Σ\nnaïve—dash\n日本語 text\nx١٢٣y 45\n".encode(),
    "bad": b"a\xffb\nabc\nc\xc3\xa9d\n\xe2\x82\nabc\xffz\nz\xffabc\nab\xc3\n\xc3\xa9 abc\nabc abc \xff\n",
    "nul": b"a\0b\nabc\n\0\nabc abc\nx\n",
    "nulu": b"\xc3\xa9\nx\xc3\xa9y\n\xe9\n\xffx\nx\xff\na\0b\n\xc3\xa9\0\nplain x\n",
    "bytes": b"".join(b"%cab %cx y%c\n" % (b, b, b) for b in range(128, 256)),
    "digits": "x١y\n١٢\n5١\nabc 45\n".encode(),
    "latenul": b"abc line\n" * 12000 + b"a\0b\nabc tail\n",
    "crlf": b"one\r\ntwo\r\n",
    "empty": b"",
    "nl": b"\n",
    "nlnl": b"\n\nx\n\n",
    "noeol": b"abc\nabd",
    "long": b"ab " * 9000 + b"\nshort ab\n",
    "wide": b"abab x " * 20 + b"\n",
    "big": b"".join(b"line %d of the big file %s\n" % (i, b"needle" if i % 97 == 0 else b"hay")
                    for i in range(9000)),
    "words": b"foo\nfoobar\nfoo-bar\n_foo\nfoo_\nbarfoo foo\nfoofoo foo\nfoo.\n(foo)\n",
    "pats": b"foo\nx\n",
    "nopats": b"",
    "blankpat": b"foo\n\n",
    "ab": b"".join(b"%s\n" % bin(i * 2654435761 % 2 ** 32)[2:].replace("0", "a").replace("1", "b").encode()
                   for i in range(400)),
}


def case(line, locale=UTF8, stdin=None, answered=True):
    return {"line": line.encode() if isinstance(line, str) else line, "locale": locale,
            "stdin": stdin, "answered": answered}


def fixed_cases():
    both = []
    flags = ["", "-n", "-c", "-v", "-vn", "-vc", "-l", "-L", "-q", "-o", "-on", "-h", "-H", "-Hn", "-s",
             "-m1", "-m2", "-m1 -n", "-m1 -v", "-m1 -c", "-m1 -o", "-w", "-x", "-wo", "-xo", "-wn", "-wc",
             "-wv", "-xv", "-xc", "-i", "-iw", "-a", "-an", "-ao", "-A1", "-B1", "-C1", "-nA1", "-nB1",
             "-nC2", "-A0", "-B0", "-vA1", "-vnB1", "-m1 -A2", "-m1 -C1 -n", "-m2 -A3 -n", "-c -A1",
             "-q -c", "-q -l", "-lv", "-Lv", "-ln", "-hc", "-Hc", "-E", "-F", "-Fw", "-Fx",
             "-Fi", "-Fo", "-Fv", "--color=always", "--color=always -n", "--color=always -H",
             "--color=always -Hn", "--color=always -v", "--color=always -o", "--color=always -on",
             "--color=always -C1", "--color=always -nC1", "--color=always -vC1", "--color=always -c",
             "--color=always -Hc", "--color=always -l", "--color=always -L", "--color=always -w",
             "--color=always -i", "--color=always -x", "--color=always -m1 -A2",
             "--color=auto", "--color", "--color=never", "--line-buffered"]
    for f in flags:
        for files in ("t", "t b", "words", "a", "nul", "nul t", "bad", "u"):
            for pattern in ("foo", "abc", "x"):
                if files == "words" and pattern != "foo":
                    continue
                both.append(case(f"grep {f} {pattern} {files}"))
        both.append(case(f"grep {f} foo", stdin="t"))
        both.append(case(f"grep {f} foo - b", stdin="t"))
        both.append(case(f"grep {f} abc bad nul", locale=C))
        both.append(case(f"grep {f} foo nofile t"))
        both.append(case(f"grep {f} foo t nofile"))
        both.append(case(f"grep {f} foo d t"))
        both.append(case(f"grep {f} abc latenul"))
        both.append(case(f"grep {f} zzz t empty nl"))
        both.append(case(f"grep {f} '' t nlnl empty noeol", answered=False))
        both.append(case(f"grep {f} b noeol wide"))
        both.append(case(f"grep {f} -e foo -e x t b", answered="w" not in f))
        both.append(case(f"grep {f} -f pats t b", answered="w" not in f))
        both.append(case(f"grep {f} -f nopats t b", answered=False))
        both.append(case(f"grep {f} -f blankpat t b", answered=False))
        both.append(case(f"grep {f} 'x*' t wide", answered="w" not in f and "color" not in f))
        both.append(case(f"grep {f} needle big | md5 -q"))
    for f in ("", "-n", "-v", "-o", "-c", "-w", "-i", "-a", "--color=always"):
        for pattern in (".", "^.", ".$", "^.$", "^..$", "[^a]", "[a-c]*", "[[:alpha:]]", "[[:upper:]]",
                        "[[:lower:]]", "[[:digit:]]", "[[:space:]]", "[[:punct:]]", "[[:alnum:]_]*", "é",
                        "[é]", "[^é]", "s", "k", "i", "[k]", "[s]", "[i]", "[^k]", "[^s]", "[a-z]", "[A-Z]",
                        "ss", "σ", "—", "日.語", "\\w", "\\W", "\\s", "\\S", "\\w*", "\\bk", "k\\b", "\\<k",
                        "k\\>", "\\Bb", "b\\B", "\\bx\\b", "a.*c", "^", "$", "^$", "c$", "^a", "x.y",
                        "[0-9]", "[[:xdigit:]]", "[^[:digit:]]", "[[:digit:]]\\{2\\}", "\\b[[:digit:]]", "a[[:digit:]]*", "b\\.", "a\\{2\\}", "(b", "a*b*c*"):
            for name in ("u", "bad", "nul", "nulu", "nlnl", "bytes", "digits"):
                for locale in (UTF8, C):
                    both.append(case(f"grep {f} '{pattern}' {name}", locale=locale, answered=False))
    # What broke ugrep's DFA cut, and what is slow in it.
    for pattern in ("a?(c|c.){2,}.e", ".{1,3}(a*[^ae]d)c", "c.[ae][^bd]b+.{1,3}", "[a-z]+ing [a-z]+ed",
                    "[a-z]+tion$", "[^a]b|c", "[^ac]b|a{2}.ad", "(a|b)*a(a|b){20}", "(a|b)*a(a|b){12}",
                    "(a|ab)(c|bcd)(d*)", "(a*)*b", "((a|b)*b){3}", "(ab|a)(bc|c)?"):
        for f in ("-E", "-Ec", "-Eo", "-Ev", "-Ex", "-Ei", "-En --color=always"):
            for files in ("t", "fuzz", "ab", "big", "noeol"):
                for locale in (UTF8, C):
                    both.append(case(f"grep {f} '{pattern}' {files}", locale=locale))
        both.append(case(f"grep -Ew '{pattern}' t fuzz", answered=False))
    # macOS's grep does not match an empty line with these, and lesh leaves them to it.
    for pattern in ("a{0,2}\\>|[xy]*", "b\\b|a*"):
        for f in ("-Ec", "-En", "-Ev"):
            both.append(case(f"printf 'a\\n\\nb-\\n' | grep {f} '{pattern}'", answered=False))
    # A needle for each branch.
    for f in ("-En", "-Ec", "-Ev", "-Eo", "-Ein", "-Em3"):
        for pattern in ("foo|line", "foo|bar|abd", "line 7|needle", "zz|needle"):
            both.append(case(f"grep {f} '{pattern}' t big noeol fuzz", answered=False))
    # Where standard input is left for the next reader.
    for f in ("-m1", "-m2", "-m1 -A1", "-m1 -c", "-m1 -v", "-m9999", "-q", "-l", "-L", "-c", ""):
        for name, pattern in (("t", "foo"), ("big", "line"), ("big", "needle"), ("noeol", "abd"), ("t", "zz")):
            both.append(case(f"{{ grep {f} {pattern}; cat; }} | md5 -q", stdin=name))
            both.append(case(f"{{ grep {f} {pattern} - t; cat; }} | md5 -q", stdin=name))
    # Places a builtin runs in other than a plain command.
    for line in ("cat t | grep foo", "grep foo t | cat", "grep -n foo t | sort -r", "printf 'a\\nb\\n' | grep b",
                 "echo \"$(grep -n foo t)\"", "x=$(grep -c foo t b); echo \"$x\" $?",
                 "echo \"$(cat t | grep foo | grep -v bar)\"", "if echo abc | grep -q b; then echo yes; fi",
                 "grep foo t && echo in || echo out", "grep zz t && echo in || echo out",
                 "! grep -q foo t; echo $?", "grep foo <t >out; cat out; rm out", "grep foo t >>out; cat out; rm out",
                 "grep foo t & wait", "( grep foo t )", "command grep foo t", "LC_ALL=C grep -o . bad",
                 "LC_ALL=C grep -c abc bad", "LC_ALL= LANG=C grep -o . bad", "grep foo t 2>&1 | grep two",
                 "grep foo nofile 2>&1", "grep foo nofile t 2>&1", "yes x | grep -m3 -n x",
                 "yes x | grep -q x; echo $?", "yes x | grep -l x", "grep -h foo t t | grep -c foo",
                 "for i in 1 2 3; do grep -c foo t; done", "grep foo t | head -1",
                 "cp t same; grep foo same >>same; cat same; rm same",
                 "cp t same; grep foo <same >>same; cat same; rm same", "cp t same; grep -c foo same >>same; cat same; rm same",
                 "grep foo t >/dev/null; echo $?", "grep foo nofile t >/dev/null; echo $?",
                 "grep -f pats t >pats; cat pats; printf 'foo\\nx\\n' >pats"):
        both.append(case(line, answered=False))
    for args in ("-C 1 foo t", "-A 1 foo t", "--context=1 foo t", "--after-context=1 -n foo t",
                 "--max-count=1 foo t", "--regexp=foo t", "--regexp=foo --regexp=six t", "--file=pats t",
                 "foo t -n", "-- foo t", "-e foo -- t", "-nex b", "-ne x b", "-he foo t b", "--count foo t",
                 "--ignore-case FOO t", "--invert-match foo t", "--only-matching foo t", "--quiet foo t",
                 "--silent foo t", "--word-regexp foo t", "--line-regexp five t", "--files-with-matches foo t b",
                 "--files-without-match foo t b", "--no-filename foo t b", "--with-filename foo t",
                 "--no-messages foo nofile", "--text abc nul", "--extended-regexp 'foo|x' t b",
                 "--fixed-strings foo t", "--basic-regexp foo t", "--line-number foo t", "-E -E 'foo|x' t",
                 "-e 'foo\nsix' t", "'foo\nsix' t", "-E 'foo|six\nfive' t", "-F 'a.b\nfoo' t",
                 "-e foo -e foo -o t", "-i FOO t", "-i 'STRASSE' u", "-F -- '-x' t", "-e -x t"):
        both.append(case(f"grep {args}"))
    for args in ("-P foo t", "-r foo .", "-z foo t", "-R foo t", "-I foo a", "-b foo t", "-y FOO t", "-Z foo t",
                 "-E -F foo t", "'\\(foo\\)\\1' t", "-E '(a)\\1' t", "'a\\{1' t", "'[a' t", "-E '(a' t",
                 "-E '*a' t", "-E 'a|' t", "-m0 foo t", "-C foo t", "--cou foo t", "-1 foo t",
                 "-hH foo t", "-lL foo t", "-lc foo t", "-ov foo t", "-oA1 foo t", "", "-e", "-E 'a{1,999}' t",
                 "'[b-a]' t", "'[[:foo:]]' t", "'[[.a.]]' t", "'\\' t", "-E 'a**' t", "-f - t", "-A x foo t",
                 "-i É u", "--nonsense foo t", "-f nofile t", "-x -e '' -e foo t"):
        both.append({**case(f"grep {args}"), "answered": None})
    return both


class Patterns:
    """Random patterns of the kinds the builtin answers, and some it does not."""

    def __init__(self, rng):
        self.rng = rng

    def atom(self, depth, extended, letters):
        r = self.rng.random()
        pick = lambda: self.rng.choice(letters)
        if r < .48:
            return pick()
        if r < .60:
            return "."
        if r < .72:
            return "[" + "".join(sorted({pick() for _ in range(self.rng.randint(1, 3))} - {" "}) or ["a"]) + "]"
        if r < .77:
            return "[^" + "".join(sorted({pick() for _ in range(self.rng.randint(1, 3))} - {" "}) or ["a"]) + "]"
        if r < .82:
            return self.rng.choice(["[a-c]", "[[:alpha:]]", "[[:space:]]", "[a-z]", "[^a-d]", "[[:upper:]]", "[c-e0-9]"])
        if r < .87:
            return self.rng.choice(["\\w", "\\W", "\\s", "\\S", "\\b", "\\<", "\\>", "\\B"])
        if depth > 2:
            return pick()
        inner = self.choice(depth + 1, extended, letters)
        return f"({inner})" if extended else f"\\({inner}\\)"

    def piece(self, depth, extended, letters):
        a = self.atom(depth, extended, letters)
        if self.rng.random() < .62 or a[:2] in ("\\b", "\\<", "\\>", "\\B"):
            return a
        ops = ["*", "+", "?", "{2}", "{1,3}", "{2,}", "{0,2}"]
        op = self.rng.choice(ops)
        if not extended and op != "*":
            op = "\\" + (op if op in "+?" else op[:-1] + "\\}")
        return a + op

    def choice(self, depth, extended, letters):
        branches = 1 if self.rng.random() < .72 else 2
        out = []
        for _ in range(branches):
            text = "".join(self.piece(depth, extended, letters)
                           for _ in range(self.rng.randint(1, 5 if depth == 0 else 3)))
            if self.rng.random() < .07:
                text = "^" + text
            if self.rng.random() < .07:
                text += "$"
            out.append(text)
        return ("|" if extended else "\\|").join(out)


def random_text(rng, kind):
    alphabet = {
        "ascii": ["a", "b", "c", "d", "e", " ", "a", "b", "_", "-"],
        "mixed": ["a", "b", "c", "d", "E", "A", " ", "é", "É", "—", "日", "s", "S", "ſ", "k", "ı"],
    }["ascii" if kind == "ascii" else "mixed"]
    lines = []
    for _ in range(rng.randint(1, 40)):
        line = "".join(rng.choice(alphabet) for _ in range(rng.choice([0, 1, 3, 8, 20, 60]))).encode()
        if kind == "broken" and line and rng.random() < .4:
            at = rng.randrange(len(line))
            line = line[:at] + rng.choice([b"\xff", b"\xc3", b"\xe2\x82", b"\xed\xa0\x80", b"\xc0\x80"]) + line[at:]
        if kind == "nul" and line and rng.random() < .1:
            at = rng.randrange(len(line))
            line = line[:at] + b"\0" + line[at:]
        lines.append(line)
    return b"\n".join(lines) + (b"\n" if rng.random() < .9 else b"")


def quoted(text):
    return b"'" + text.replace(b"'", b"'\\''") + b"'"


def random_cases(seed, count, directory):
    rng = random.Random(seed)
    make = Patterns(rng)
    kinds = ["ascii"] * 4 + ["mixed"] * 3 + ["broken"] * 2 + ["nul"]
    for i in range(80):
        (directory / f"r{i}").write_bytes(random_text(rng, kinds[i % len(kinds)]))
    out = []
    for _ in range(count):
        extended = rng.random() < .6
        fixed = rng.random() < .08
        letters = rng.choice([list("abcde "), list("abc"), list("aAbBsSkKiI "), ["a", "b", "é", "—", "日", "s", " "]])
        pattern = "".join(rng.choice(letters) for _ in range(rng.randint(1, 5))) if fixed \
            else make.choice(0, extended, letters)
        flags = ["-F" if fixed else "-E" if extended else rng.choice(["", "-G"])]
        flags.append(rng.choice(["", "", "-n", "-c", "-v", "-o", "-o", "-on", "-l", "-L", "-q", "-m2", "-A1",
                                 "-B2", "-nC1", "--color=always", "--color=always -n", "-vn", "-cv", "-a", "-ao"]))
        flags.append(rng.choice([""] * 6 + ["-w", "-w", "-x"]))
        flags.append(rng.choice([""] * 5 + ["-i"]))
        text = f"r{rng.randrange(80)}"
        if rng.random() < .2:
            text += f" r{rng.randrange(80)}"
        line = b"grep " + " ".join(f for f in flags if f).encode() + b" -e " + quoted(pattern.encode()) + b" " + text.encode()
        out.append({"line": line, "locale": C if rng.random() < .3 else UTF8, "stdin": None, "answered": None})
    return out


def shim(directory, flavour):
    """The program lesh's PATH leads to: a grep by its strings, and no grep."""
    source = directory / f"{flavour}.c"
    strings = " ".join(f'__attribute__((used)) static const char m{i}[] = "{s}";'
                       for i, s in enumerate(MARK[flavour]))
    # As separate C strings, each with its NUL before it and after it.
    source.write_text(f"#include <unistd.h>\n__attribute__((used)) static const char m[] = \"\\0\";{strings}\n"
                      "int main(void) { write(1, \"EXEC\\n\", 5); return 99; }\n")
    binary = directory / f"bin-{flavour}"
    binary.mkdir()
    subprocess.run(["/usr/bin/cc", "-o", binary / "grep", source], check=True)
    return binary


def run_group(command, timeout, **how):
    """subprocess.run in a session of its own, which ends whole: a timeout that
    kills only the shell leaves the grep it started running for good."""
    child = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             start_new_session=True, **how)
    try:
        out, err = child.communicate(timeout=timeout)
    finally:
        try:
            os.killpg(child.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):  # nothing left of it
            pass
        child.wait()
    return subprocess.CompletedProcess(command, child.returncode, out, err)


def run_one(shell, arguments, env, directory, one):
    line = one["line"]
    stdin = open(directory / one["stdin"], "rb") if one["stdin"] else subprocess.DEVNULL
    try:
        done = run_group([shell, *arguments, b"cd " + os.fsencode(directory) + b"\n" + line], 60,
                         stdin=stdin, env={**env, "LC_ALL": one["locale"]})
        return done.returncode, done.stdout, done.stderr
    except subprocess.TimeoutExpired:
        return "timeout", b"", b""
    finally:
        if one["stdin"]:
            stdin.close()


def is_plain(one):
    line = one["line"]
    return one["stdin"] is None and one["line"].startswith(b"grep ") and \
        not any(x in line for x in (b" | ", b" >", b" &", b"; ", b"\n", b"<"))


def run_batch(shell, arguments, env, directory, out, cases, start):
    locale = cases[0]["locale"]
    lines = []
    for i, one in enumerate(cases):
        n = start + i
        lines.append(one["line"] + b" >%s/o%d 2>%s/e%d </dev/null; echo $? >%s/s%d"
                     % (os.fsencode(out), n, os.fsencode(out), n, os.fsencode(out), n))
    script = out / f"batch{start}"
    # The real ones have patterns they never finish with.
    limit = b"ulimit -t 5\n" if shell == "/bin/sh" else b""
    script.write_bytes(limit + b"cd " + os.fsencode(directory) + b"\n" + b"\n".join(lines) + b"\n")
    done = run_group([shell, *arguments[:-1], script], 600, stdin=subprocess.DEVNULL,
                     env={**env, "LC_ALL": locale})
    if done.returncode not in (0, 1, 2, 99) or (done.stderr and not limit):
        print(f"  the shell itself: status {done.returncode} {done.stderr[-2000:]!r}")
    answers = []
    for i in range(len(cases)):
        parts = []
        for kind in "soe":
            path = out / f"{kind}{start + i}"
            parts.append(path.read_bytes() if path.exists() else b"missing")
            path.unlink(missing_ok=True)
        answers.append((int(parts[0]) if parts[0].strip().isdigit() else "lost", parts[1], parts[2]))
    return answers


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--lesh", default=str(ROOT / "build/release/lesh"))
    parser.add_argument("--seed", type=int, default=436)
    parser.add_argument("--random", type=int, default=4000)
    parser.add_argument("--flavour", choices=["bsd", "gnu"])
    parser.add_argument("--show", type=int, default=20)
    parser.add_argument("--only", help="cases whose line holds this text")
    parser.add_argument("--no-fixed", action="store_true")
    options = parser.parse_args()
    lesh = str(Path(options.lesh).resolve())

    greps = {}
    if "2.6.0-FreeBSD" in subprocess.run(["/usr/bin/grep", "-V"], capture_output=True, text=True).stdout:
        greps["bsd"] = "/usr/bin/grep"
    ggrep = shutil.which("ggrep") or shutil.which("ggrep", path="/opt/homebrew/bin:/usr/local/bin")
    if ggrep and "GNU grep) 3.12" in subprocess.run([ggrep, "-V"], capture_output=True, text=True).stdout:
        greps["gnu"] = ggrep
    if options.flavour:
        greps = {k: v for k, v in greps.items() if k == options.flavour}
    if not greps:
        print("no grep of a version lesh answers for is installed; nothing to compare")
        return 0

    failed = 0
    with tempfile.TemporaryDirectory(prefix="grep-diff-") as root:
        root = Path(root).resolve()
        data = root / "data"
        data.mkdir()
        for name, content in FILES.items():
            (data / name).write_bytes(content)
        (data / "d").mkdir()
        rng = random.Random(7)
        (data / "fuzz").write_bytes(b"\n".join(
            "".join(rng.choice("abcde ") for _ in range(rng.randint(1, 30))).encode() for _ in range(700)) + b"\n")
        cases = [] if options.no_fixed else fixed_cases()
        cases += random_cases(options.seed, options.random, data)
        if options.only:
            cases = [c for c in cases if options.only.encode() in c["line"]]
        for flavour, real in greps.items():
            fake = shim(root, flavour)
            real_bin = root / f"real-{flavour}"
            real_bin.mkdir()
            (real_bin / "grep").symlink_to(real)
            env = {"HOME": str(root), "TERM": "xterm"}
            ours = {**env, "PATH": f"{fake}:/usr/bin:/bin:/sbin"}
            theirs = {**env, "PATH": f"{real_bin}:/usr/bin:/bin:/sbin"}
            plain = [c for c in cases if is_plain(c)]
            others = [c for c in cases if not is_plain(c)]
            results = []
            with concurrent.futures.ThreadPoolExecutor(4) as pool:
                jobs = []
                for locale in (UTF8, C):
                    group = [c for c in plain if c["locale"] == locale]
                    for at in range(0, len(group), 250):
                        part = group[at:at + 250]
                        where = []
                        for who in ("ours", "theirs"):
                            out = root / f"{flavour}-{who}-{locale}-{at}"
                            out.mkdir()
                            where.append(out)
                        jobs.append((part,
                                     pool.submit(run_batch, lesh, ["-o", "leshnici", "-c"], ours, data, where[0], part, 0),
                                     pool.submit(run_batch, "/bin/sh", ["-c"], theirs, data, where[1], part, 0)))
                # One at a time: some of them write files of the directory.
                for part, a, b in jobs:
                    results += zip(part, a.result(), b.result())
            for one in others:
                results.append((one, run_one(lesh, ["-o", "leshnici", "-c"], ours, data, one),
                                run_one("/bin/sh", ["-c"], theirs, data, one)))
            results = [r for r in results if not (isinstance(r[2][0], int) and r[2][0] > 128)]
            answered = left = wrong = 0
            for one, mine, real_answer in results:
                if b"EXEC\n" in mine[1] or mine[0] == 99:
                    left += 1
                    if one["answered"] is not True:
                        continue
                    why = "left to the real grep"
                else:
                    answered += 1
                    if mine == real_answer:
                        continue
                    why = "differs"
                wrong += 1
                if wrong <= options.show:
                    print(f"{flavour} {one['locale']}: {one['line'].decode(errors='backslashreplace')}"
                          + (f" <{one['stdin']}" if one["stdin"] else "") + f"  -- {why}")
                    if why == "differs":
                        same = len(os.path.commonprefix([mine[1], real_answer[1]]))
                        at = 0 if same < 60 else same - 40
                        for label, value in (("lesh", mine), ("real", real_answer)):
                            print(f"    {label} {value[0]} {value[1][at:at + 140]!r} {value[2][:120]!r}")
            print(f"{flavour} ({real}): {answered} answered by lesh, {left} left to the real one, "
                  f"{wrong} wrong; seed {options.seed}")
            failed += wrong
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
