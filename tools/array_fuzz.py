#!/usr/bin/env python3
"""Random array and subscript snippets, lesh against zsh and bash (#297).

    python3 tools/array_fuzz.py [--seed N] [--count N] [--mode MODE] [--show N]
    python3 tools/array_fuzz.py --against BASE [...]
    python3 tools/array_fuzz.py --replay SEED:INDEX

Snippet INDEX of a seed is always the same one, whatever --count and --mode were.
A mode is a judge and a grammar: `zsh.` is `/bin/zsh -f` against a plain lesh, `ksh.`
the same with ksharrays on in both, `bash.` is bash against `lesh --emulate bash`.
Standard output and status must be equal, standard error empty in both or in neither.

ONE SNIPPET, ONE PROCESS. An error ends a zsh script, so many snippets in one process
would hide each other, and what one leaves behind would answer for the next. Two
shells start in about 10 ms, so eight at a time still do some hundreds a second.

A DIFFERENCE is asked for three times, then made small: lines go, then words and
signs, then values become `a`, as long as the same things differ (output, status,
error) and the judge's status stays. Differences whose small forms are alike but for
their values and numbers are one group. KNOWN lists the ones that are decided.

WITH --against, only what the older binary BASE has right and lesh has wrong counts:
what a change broke, which must be nothing (exit 0). A snippet both have wrong is made
small first, since one mistake can hide another.

NOTHING HERE CAN GROW. No loop, fork, pipeline, redirection or large index is ever
written, and no value holds a sign that would be one when a quote is cut off. The
PATH is empty, the working directory cannot be written, a shell has a session of its
own, 5 seconds and 64 KB of output, and tools/memory_guard.py watches. Give it the
release binary: a sanitized one is refused.
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import os
import random
import re
import selectors
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import memory_guard

ROOT = Path(__file__).resolve().parent.parent
BASH = "/opt/homebrew/bin/bash"
TIMEOUT, MOST = 5.0, 1 << 16

# `p` shows the status before it, how many words it got, and each of them.
PRELUDE = "p() { printf '%s %s\\n' $? $#; printf '<%s>\\n' \"$@\"; }\n"

ODDITY = ": an oddity of zsh, no script relies on it"
# (judges, what the small snippet holds, what lesh's error says, what the judge's says, reason)
KNOWN = [
    ("zsh ksh", "", "assignment to invalid subscript range", "^$",
     "a write at or before the start: zsh prepends, lesh refuses (owner, spec_zsh/arrays.spec)"),
    ("zsh ksh", r"^\w+\[[^]]*\]=\S* p\b", "", "",
     "an element write before a command: lesh refuses (owner, spec_zsh/arrays.spec)"),
    ("zsh ksh", r"\bprintf .*-v", "assignment to invalid subscript range", "assignment to invalid subscript range",
     "printf -v to element 0: zsh says the error and ends with 0, lesh with 1"),
    ("zsh ksh", r"^unset 'a\[(-[1-9]|\$?i\b)", "^$", "^$",
     "unset of an element counted from the end: zsh leaves some alone ('a[-2]' of three), lesh clears it"),
    ("zsh ksh", "", "illegal character|operand expected|operator expected|empty string|recursion limit", "",
     "text that is no arithmetic: zsh writes the variable after the error, or goes on" + ODDITY),
    ("zsh ksh", r"^typeset -[aA] (\w+)$[\s\S]*\(\(\1(\+\+|--|\W?=)", "", "",
     "arithmetic on a whole list or hash" + ODDITY),
    ("zsh ksh", r"\$\{\([^)]*t[^)]*\)(\$|[\w@*]+\[)", "", "", "(t) of an element or of a nested expansion" + ODDITY),
    ("zsh ksh", r"^\w+\[[^=]*\([^)]*([RrIiKk][^)]*[nbe]|[nbe][^)]*[RrIiKk]|[RrIiKk][^=]*\+=)", "", "",
     "a write by a search with n, b or e, or with +=" + ODDITY),
    ("zsh ksh", r"\$\{\([^)]*P", "", "", "(P) of a value that is no plain name" + ODDITY),
    ("zsh ksh", r"^unset .?\w+\[[^]]*\(", "", "", "unset of what a search finds" + ODDITY),
    ("bash", r"\$\{#\w+\[", "bad array subscript", "bad array subscript",
     "the length of an element before the start: bash ends the line, lesh says 0"),
    ("zsh ksh", r"\$\{\([^)]*[kv][^)]*\)[as@*]\w*\[", "", "", "(k) and (v) of an array's element" + ODDITY),
    ("zsh ksh", r"\$\{\w+\[[^]]*\]:?:?=", "assignment to invalid subscript range", "assignment to invalid subscript range",
     "the status after ${a[a]=}: zsh keeps the one of the line before, lesh says 1" + ODDITY),
    ("zsh ksh", r"\[\([^)]*[RrIi][^)]*\)[^],]*,[^]]*\]\[", "invalid subscript", "invalid subscript",
     "${a[(i)x,2][1]}: zsh says invalid subscript and goes on, lesh ends as without the [1]" + ODDITY),
]


# --- the grammar --------------------------------------------------------------------

VALUES = ["", "", " ", "a", "b", "ab", "abc", "abcab", "a b", " a b ", "*", "a*", "?b", "[a]", "x\ny", "\n",
          "é", "aéb", "日本語", "1", "2", "10", "07", "-1", "a\\b", "a:b:c", "B", "Ab"]
PATTERNS = ["a", "b", "*", "a*", "*b", "?", "??", "[ab]", "[^a]", "*b*", "é", "(a|b)", "[[:alpha:]]", "x", "1"]
KEYS = ["k", "a", "1", "a b", "é", "*"]


class Snippet:
    """Writes one snippet; `r` decides everything."""

    def __init__(self, r: random.Random, judge: str):
        self.r, self.judge = r, judge
        # The order of a hash is nobody's promise: either it has one key, or it is
        # only asked for one of them.
        self.keys = [r.choice(KEYS)] if r.random() < 0.6 else KEYS

    def quote(self, value: str) -> str:
        if "\n" in value:
            return "$'" + value.replace("\n", "\\n") + "'"
        if value.isalnum() and self.r.random() < 0.8:
            return value
        return f"'{value}'"

    def value(self) -> str:
        return self.quote(self.r.choice(VALUES))

    def values(self, most=5) -> str:
        return " ".join(self.value() for _ in range(self.r.randint(0, most)))

    def pattern(self) -> str:
        return self.r.choice(PATTERNS)

    def number(self) -> str:
        r = self.r
        return r.choice([str(r.randint(-7, 7)), str(r.randint(0, 4)), str(r.randint(1, 3)), "-1", "i", "$i", "i+1",
                         "$#a" if self.judge != "bash" else "${#a[@]}", str(r.choice([-49, 12, 49]))])

    def scalar_or_array(self) -> str:
        return self.r.choice(["a", "a", "a", "s"])

    def range(self) -> str:
        first = self.number()
        return f"{first},{first if self.r.random() < 0.25 else self.number()}"  # equal ends are a case of their own

    def subscript(self) -> str:
        r = self.r
        if self.judge == "bash":
            return r.choice([self.number(), self.number(), "@", "*"])
        kind = r.randrange(10)
        if kind < 4:
            return self.number()
        if kind < 6:
            return self.range()
        if kind < 7:
            return r.choice("@*")
        search = self.search()
        return search if kind < 9 else r.choice([f"{search},{self.number()}", f"{self.number()},{search}",
                                                 f"{search},{self.search()}"])

    def search(self) -> str:
        r = self.r
        flags = r.choice("rRiI") + r.choice(["", "", "", "e", "n:2:", "b:2:", "n:-1:", "en:2:", "b:-1:"])
        return f"({flags}){self.pattern()}"

    def flags(self) -> str:
        r = self.r
        one = lambda: r.choice(["@", "o", "O", "on", "On", "oi", "u", "a", "Oa", "U", "L", "C", "j:-:", "j::", "s:b:",
                                "s: :", "s::", "f", "F", "q", "qq", "qqq", "qqqq", "q-", "q+", "Q", "t", "w", "W", "k",
                                "v", "P", "c", "z", "M", "S", "l:3:", "r:4::-:", "l:3::x::y:", "e", "V", "0", "n", "i"])
        return "(" + "".join(one() for _ in range(r.choice([1, 1, 1, 2, 2, 3]))) + ")"

    def operator(self) -> str:
        r, pat = self.r, self.pattern()
        bash = self.judge == "bash"
        word = r.choice(["x", "", "$s", "'x y'", "${a[1]}"])
        forms = [f"#{pat}", f"##{pat}", f"%{pat}", f"%%{pat}", f"/{pat}/{word}", f"//{pat}/{word}", f"/#{pat}/{word}",
                 f"/%{pat}/{word}", f"//{pat}", f":-{word}", f"-{word}", f":+{word}", f"+{word}",
                 f":{self.offset()}", f":{self.offset()}:{self.offset()}"]
        forms += ["^", "^^", ",", ",,", f"^{pat}", "@Q", "@U", "@A", "@a", "@K"] if bash else \
                 [f":#{pat}", ":u", ":l", ":t", ":h", ":r", ":e", ":s/a/x/", ":gs/a/x/", "[1]", "[2,3]", "[-1]"]
        return r.choice(forms)

    def offset(self) -> str:
        number = str(self.r.choice([0, 0, 1, 1, 2, 3, 6, -1, -2, -6]))
        return f" {number}" if number[0] == "-" else number

    # One expansion, as it stands in a word.
    def expansion(self, grammar: str) -> str:
        r = self.r
        bash = self.judge == "bash"
        name = "h" if grammar == "assoc" else r.choice(["a", "a", "a", "a", "s", "@", "*", "u"])
        if grammar == "assoc":
            sub = r.choice([self.key(), self.key()] + ([] if bash else [f"(e){self.key()}"]) + (
                [] if self.keys is KEYS else ["@", "*"] if bash else ["@", "*", self.search(), f"(k){self.key()}"]))
        else:
            sub = self.subscript()
        whole = f"h[{sub}]" if grammar == "assoc" and self.keys is KEYS else name if name in "@*" else r.choice([name, f"{name}[@]", f"{name}[*]", f"{name}[{sub}]"])
        plain = name if name in "@*" else f"{name}[{sub}]"
        if grammar == "operators":
            return f"${{{whole}{self.operator()}}}"
        if grammar == "flags":
            nested = r.random() < 0.15
            inside = f"${{{whole}}}" if nested else whole
            return f"${{{self.flags()}{inside}{self.operator() if r.random() < 0.3 else ''}}}"
        forms = [f"${{{plain}}}", f"${{{plain}}}", f"${{{plain}}}", f"${{#{plain}}}", f"${{{whole}}}", f"${{#{whole}}}",
                 f"${{{plain}{self.operator()}}}"]
        if grammar == "assoc" and self.keys is KEYS:
            return r.choice(forms + ["${#h[@]}", f"${{{plain}+x}}"] + ([] if bash else ["${(ok)h}", "${(ov)h}"]))
        if bash:
            forms += [f"${{!{name}[@]}}", f"${{!{name}[*]}}", f"${{{plain}+x}}"] if name not in "@*" else []
        else:
            forms += [f"${plain}", f"$#{name}", f"${name}", f"${{+{plain}}}", f"${{={plain}}}", f"${{^{whole}}}",
                      f"${{~{plain}}}", f"${{{plain}[{self.number()}]}}", f"${{{plain}[{self.range()}]}}"]
            if grammar == "assoc":
                forms += ["${(k)h}", "${(v)h}", "${(kv)h}", "${(k)h[(R)a*]}", "${(kv)h[(I)*]}", "${(@k)h}", "${(kv)h[@]}"]
        return r.choice(forms)

    def key(self) -> str:
        key = self.r.choice(self.keys)
        return self.quote(key) if self.judge == "bash" or self.r.random() < 0.2 else key

    def word(self, grammar: str) -> str:
        r, expansion = self.r, self.expansion(grammar)
        return r.choice([expansion, expansion, f'"{expansion}"', f'"{expansion}"', f"x{expansion}y",
                         f'"x{expansion}y"', f'"$a{expansion}"'])

    def show(self, grammar: str) -> str:
        r = self.r
        if r.random() < 0.08:
            sub = self.number()
            return r.choice([f"p $(( a[{sub}] ))", f"(( a[{sub}] )); p", f"[[ -n ${{a[{sub}]}} ]]; p",
                             f"[[ -v a[{sub}] ]]; p", f"x=${{a[{sub}]}}; p \"$x\"", f"x=({self.word(grammar)}); p \"${{x[@]}}\""])
        return "p " + " ".join(self.word(grammar) for _ in range(r.choice([1, 1, 1, 2])))

    def dump(self, grammar: str, out: list[str]) -> list[str]:
        if grammar == "assoc" and self.keys is KEYS:
            return ["p ${#h[@]}", *(f"p \"${{h[{key}]-unset}}\"" for key in KEYS)]
        if any("[9999]" in line for line in out):  # too long to print
            return ["p ${#a[@]} \"${a[1]}\" \"${a[9999]}\""]
        say = "declare -p" if self.judge == "bash" else "typeset -p"
        return [f"{say} {name}" for name in (("h", "s") if grammar == "assoc" else ("a", "s", "i"))]

    def change(self, grammar: str) -> str:
        r = self.r
        bash = self.judge == "bash"
        if grammar == "assoc":
            key = self.key()
            forms = [f"h[{key}]={self.value()}", f"h[{key}]+={self.value()}", f"unset 'h[{key}]'", "h=()",
                     f"h=({self.quote(r.choice(self.keys))} {self.value()})", f"h=([{self.key()}]={self.value()})",
                     f"h+=({self.quote(r.choice(self.keys))} {self.value()})", f"typeset -A h", f"h={self.value()}"]
            forms += [] if bash else [f"h[(i){self.pattern()}]={self.value()}", f": ${{h[{key}]:={self.value()}}}",
                                      f"(( h[{key}]++ ))"]
            return r.choice(forms)
        name = self.scalar_or_array()
        sub = self.subscript()
        forms = [f"{name}[{sub}]={self.value()}", f"{name}[{sub}]={self.value()}", f"{name}[{sub}]+={self.value()}",
                 f"unset '{name}[{sub}]'", f"unset '{name}[{sub}]'", f"a+=({self.values(2)})", f"{name}+={self.value()}",
                 f"a={self.value()}", f"a=({self.values()})", f"(( a[{self.number()}] = {r.randint(0, 9)} ))",
                 f"(( a[{self.number()}]++ ))", f"(( a[{self.number()}] += i ))", f": ${{a[{sub}]:={self.value()}}}",
                 f": ${{a[{sub}]={self.value()}}}", f"read -r 'a[{self.number()}]'", f"typeset -a {name}", "unset a",
                 f"set -- {self.values()}", "shift", "local a", f"typeset 'a[{self.number()}]={self.value()}'",
                 f"printf -v 'a[{self.number()}]' %s {self.value()}"]
        if bash:
            forms += [f"a=([{r.randint(0, 9)}]={self.value()} {self.value()} [{r.randint(0, 9)}]={self.value()})",
                      f"a[{r.randint(0, 12)}]={self.value()}", f"a+=([{r.randint(0, 9)}]={self.value()})",
                      f"unset 'a[{r.randint(0, 3)}]'", f"a[9999]={self.value()}", "declare -i a", "declare -u a"]
        else:
            forms += [f"{name}[{sub}]=({self.values(3)})", f"{name}[{sub}]=({self.values(3)})",
                      f"{name}[{sub}]+=({self.values(2)})", f"set -A a {self.values()}", f"set +A a {self.values(2)}",
                      f"argv[{sub}]={self.value()}", f"argv[{sub}]=({self.values(2)})", f"a=({self.value()} $a[{sub}] $a)",
                      f"shift {r.randint(0, 3)} a", "typeset -U a", f"a=([{r.randint(1, 6)}]={self.value()})",
                      f"a[9999]={self.value()}", f"{r.randint(1, 5)}={self.value()}"]
        return r.choice(forms)

    def lines(self, grammar: str) -> list[str]:
        r = self.r
        out = [f"i={r.randint(-2, 3)}", f"s={self.value()}"]
        if grammar == "assoc":
            out += ["typeset -A h", f"h=({self.quote(r.choice(self.keys))} {self.value()})", f"a=({self.values(2)})"]
        else:
            out.append(f"a=({self.values()})")
            if r.random() < 0.25:
                out.append(f"set -- {self.values(4)}")
        if self.judge == "bash" and grammar != "assoc" and r.random() < 0.5:
            out.append(r.choice([f"a[{r.randint(4, 12)}]={self.value()}", f"unset 'a[{r.randint(0, 3)}]'"]))
        if grammar in ("write", "assoc") or r.random() < 0.1:
            for _ in range(r.randint(1, 3)):
                out.append(self.change(grammar))
            out += self.dump(grammar, out)
        if grammar != "write" or r.random() < 0.4:
            out += [self.show(grammar) for _ in range(r.randint(1, 2))]
        return out


GRAMMARS = {"zsh": ["read", "write", "operators", "flags", "assoc"], "ksh": ["read", "write", "operators", "flags"],
            "bash": ["read", "write", "operators", "assoc"]}
MODES = [f"{judge}.{grammar}" for judge, grammars in GRAMMARS.items() for grammar in grammars]


def snippet(seed: int, index: int) -> tuple[str, list[str]]:
    judge, grammar = MODES[index % len(MODES)].split(".")
    return judge, Snippet(random.Random(f"{seed}:{index}"), judge).lines(grammar)


# --- the shells ---------------------------------------------------------------------

class Shells:
    def __init__(self, lesh: str, scratch: str, base: str | None = None):
        self.judges = {"zsh": ["/bin/zsh", "-f"], "bash": [BASH, "--norc"], "ksh": ["/bin/zsh", "-f", "-o", "ksharrays"]}
        self.options = {"zsh": [], "bash": ["--emulate", "bash"], "ksh": ["-o", "ksharrays"]}
        self.lesh, self.base = lesh, base
        self.started = 0
        for name in ("home", "bin", "work"):
            os.mkdir(f"{scratch}/{name}")
        for name in ("a", "ab", "b1"):  # for a pattern that is globbed
            Path(f"{scratch}/work/{name}").touch()
        os.chmod(f"{scratch}/work", 0o555)
        self.work = f"{scratch}/work"
        self.env = {"PATH": f"{scratch}/bin", "HOME": f"{scratch}/home", "LC_ALL": "en_US.UTF-8"}

    def run(self, argv: list[str], lines: list[str]) -> tuple:
        """(output, status, whether it wrote an error)"""
        self.started += 1
        child = subprocess.Popen([*argv, "-c", PRELUDE + "\n".join(lines), "shell"], cwd=self.work, env=self.env,
                                 stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                 start_new_session=True)
        got = {child.stdout: b"", child.stderr: b""}
        due = time.monotonic() + TIMEOUT
        with selectors.DefaultSelector() as ready:
            for pipe in got:
                ready.register(pipe, selectors.EVENT_READ)
            while ready.get_map() and time.monotonic() < due and sum(map(len, got.values())) < MOST:
                for key, _ in ready.select(due - time.monotonic()):
                    data = os.read(key.fd, 8192)
                    got[key.fileobj] += data
                    if not data:
                        ready.unregister(key.fileobj)
            ended = not ready.get_map()
        try:
            if ended:
                child.wait(max(0.1, due - time.monotonic()))
        except subprocess.TimeoutExpired:
            ended = False
        if not ended:
            memory_guard.kill_session(child.pid)
            child.wait()
        output, error = (got[pipe].decode("utf-8", "backslashreplace") for pipe in (child.stdout, child.stderr))
        child.stdout.close()
        child.stderr.close()
        return output, child.returncode if ended else "stopped", bool(error), error

    def ask(self, judge: str, lines: list[str], lesh: str | None = None) -> tuple:
        return self.run([lesh or self.lesh, *self.options[judge]], lines)

    def both(self, judge: str, lines: list[str]) -> tuple:
        return self.run(self.judges[judge], lines), self.ask(judge, lines)

    def differs(self, judge: str, lines: list[str]) -> tuple | None:
        """What differs and the judge's status, or None."""
        return unlike(lines, *self.both(judge, lines))

    def worse(self, judge: str, lines: list[str]) -> tuple | None:
        """The same, when BASE has it right."""
        want, got = self.both(judge, lines)
        kind = unlike(lines, want, got)
        return kind if kind and not unlike(lines, want, self.ask(judge, lines, self.base)) else None

    # --- making it small ---

    def small(self, judge: str, lines: list[str], kind: tuple, differs) -> list[str]:
        most = max(map(int, re.findall(r"\d+", "\n".join(lines))), default=0)

        words = {first_word(line) for line in lines}

        def holds(shorter: list[str]) -> bool:
            # Two numbers that a cut joined must not make a large index.
            text = "\n".join(shorter)
            return max(map(int, re.findall(r"\d+", text)), default=0) <= most and sound(shorter, words) and \
                differs(judge, shorter) == kind

        while True:
            before = lines
            lines = cut(lines, holds)
            for at, line in enumerate(lines):
                # An expansion, a name, a run of blanks, one sign.
                parts = re.findall(r"\$?\w+|\s+|.", line)
                put = lambda parts: [*lines[:at], "".join(parts), *lines[at + 1:]]
                parts = unwrap(cut(parts, lambda parts: holds(put(parts))), lambda parts: holds(put(parts)))
                for n, part in enumerate(parts):
                    for plain in ("a", "1"):
                        if re.fullmatch(r"\w+", part) and part not in ("p", "a", "1", "h", "s", "i", "u", "x") and \
                                holds(put([*parts[:n], plain, *parts[n + 1:]])):
                            parts[n] = plain
                            break
                lines = put(parts)
            if lines == before:
                return lines


def unlike(lines: list[str], want: tuple, got: tuple) -> tuple | None:
    if "typeset -A" in "\n".join(lines) and sorted(want[0]) == sorted(got[0]):
        got = (want[0], *got[1:])  # keys that a cut told apart, in another order
    parts = tuple(one != other for one, other in zip(want[:3], got[:3]))
    return (parts, want[1], want[2]) if any(parts) else None


def first_word(line: str) -> str:
    return re.match(r"\w*", line)[0]


def sound(lines: list[str], words: set[str]) -> bool:
    """Whether a cut left something a person could have written: the same commands with
    an operand, brackets that close, none of them empty. A snippet that is only a syntax
    error says nothing about the difference that was found."""
    for line in lines:
        if first_word(line) not in words or re.match(r"p[^ ]", line) or \
                re.fullmatch(r"(typeset|declare|local|set|unset|read|printf)( -\w*)*\s*", line) or \
                re.search(r"\$\{\W?\}|\$\{\(\)|\[\]|\(\)\]|\[\(\)|''\w|\w''|\$\{?[-$!?0]|\)\$\}|\)[],}]|\$\{\[", line) or \
                line.count("'") % 2 or line.count('"') % 2:
            return False
        open_ones = []
        for sign in re.findall(r"[][(){}]", line):
            if sign in "[({":
                open_ones.append(sign)
            elif not open_ones or open_ones.pop() + sign not in ("[]", "()", "{}"):
                return False
        if open_ones:
            return False
    return True


def unwrap(parts: list, holds) -> list:
    """Takes away a pair of brackets or quotes, with what is in it or without."""
    at = 0
    while at < len(parts):
        close = {"[": "]", "(": ")", "{": "}", '"': '"', "'": "'"}.get(parts[at])
        for end in range(at + 1, len(parts)):
            if parts[end] == close:
                shorter = next((one for one in (parts[:at] + parts[end + 1:], parts[:at] + parts[at + 1:end] + parts[end + 1:])
                                if holds(one)), None)
                if shorter:
                    parts = shorter
                    break
        else:
            at += 1
    return parts


def cut(items: list, holds) -> list:
    """Leaves out as much as `holds` allows, large pieces first."""
    size = len(items) // 2 or 1
    while True:
        at = 0
        while at < len(items):
            shorter = items[:at] + items[at + size:]
            if shorter and holds(shorter):
                items = shorter
            else:
                at += size
        if size == 1:
            return items
        size //= 2


# --- the report ---------------------------------------------------------------------

def shape(judge: str, lines: list[str]) -> str:
    """What the small forms of one cause have in common."""
    text = "\n".join(lines)
    text = re.sub(r"\$?'[^']*'", "V", text)
    text = re.sub(r"(?<=[=(\s])[^\W\d_]\w*(?=[\s)]|$)", "V", text)
    text = re.sub(r"-\d+", "-N", re.sub(r"(?<![-\w])\d+", "N", text))
    return f"{'bash' if judge == 'bash' else 'zsh'} {text}"


def known(shells: Shells, judge: str, lines: list[str]) -> str | None:
    want, got = shells.both(judge, lines)
    for judges, holds, error, judge_error, reason in KNOWN:
        if judge in judges.split() and re.search(holds, "\n".join(lines), re.MULTILINE) and \
                re.search(error, got[3]) and re.search(judge_error, want[3]):
            return reason
    return None


def show(shells: Shells, judge: str, lines: list[str]) -> None:
    for line in lines:
        print(f"  {line}")
    answers = [*zip(("bash" if judge == "bash" else "zsh", "lesh"), shells.both(judge, lines))]
    if shells.base:
        answers.append(("base", shells.ask(judge, lines, shells.base)))
    for name, (output, status, _, error) in answers:
        print(f"  {name:4} {status}  {output!r}" + (f"  error {error.strip()!r}" if error else ""))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--lesh", default=str(ROOT / "build/release/lesh"))
    ap.add_argument("--against", metavar="BASE", help="count only what this older binary has right")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--count", type=int, default=200)
    ap.add_argument("--first", type=int, default=0, help="the first index")
    ap.add_argument("--mode", help=f"a part of a mode's name: {' '.join(MODES)}")
    ap.add_argument("--replay", metavar="SEED:INDEX")
    ap.add_argument("--show", type=int, default=40, help="how many groups")
    ap.add_argument("--jobs", type=int, default=4)
    args = ap.parse_args()
    lesh, base = os.path.abspath(args.lesh), args.against and os.path.abspath(args.against)
    for binary in (lesh, base) if base else (lesh,):
        if not os.access(binary, os.X_OK):
            ap.error(f"no {binary}: cmake --preset release && cmake --build --preset release -j4")
        if b"__asan_init" in Path(binary).read_bytes():
            ap.error(f"{binary} is sanitized; only a release binary is run here")
    if args.mode and not any(args.mode in name for name in MODES):
        ap.error(f"no mode {args.mode}: {' '.join(MODES)}")
    memory_guard.start()

    with tempfile.TemporaryDirectory(prefix="array_fuzz.") as scratch:
        shells = Shells(lesh, scratch, base)
        try:
            if args.replay:
                seed, index = map(int, args.replay.split(":"))
                judge, lines = snippet(seed, index)
                print(f"{seed}:{index} {MODES[index % len(MODES)]}")
                show(shells, judge, lines)
                return 0
            return fuzz(shells, args)
        finally:
            os.chmod(shells.work, 0o755)


def fuzz(shells: Shells, args) -> int:
    modes = {at for at, name in enumerate(MODES) if not args.mode or args.mode in name}
    indexes = []
    index = args.first
    while len(indexes) < args.count:
        if index % len(MODES) in modes:
            indexes.append(index)
        index += 1

    def one(index: int):
        judge, lines = snippet(args.seed, index)
        kind = shells.differs(judge, lines)
        if kind is None or (shells.base and shells.ask(judge, lines) == shells.ask(judge, lines, shells.base)):
            return None
        if any(shells.differs(judge, lines) != kind for _ in range(2)):
            return index, judge, lines, "unsteady"
        if shells.base:
            if worse := shells.worse(judge, lines):
                return index, judge, shells.small(judge, lines, worse, shells.worse), "differs"
            lines = shells.small(judge, lines, kind, shells.differs)
            return (index, judge, lines, "differs") if shells.worse(judge, lines) else None
        return index, judge, shells.small(judge, lines, kind, shells.differs), "differs"

    began = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        found = [difference for difference in pool.map(one, indexes) if difference]
    took = time.monotonic() - began

    groups = collections.defaultdict(list)
    decided = collections.Counter()
    for index, judge, lines, how in found:
        if how == "differs" and (reason := known(shells, judge, lines)):
            decided[reason] += 1
        else:
            groups[shape(judge, lines) if how == "differs" else "unsteady"].append((index, judge, lines))
    ranked = sorted(groups.values(), key=lambda group: (-len(group), len("".join(group[0][2]))))
    for group in ranked[:args.show]:
        index, judge, lines = min(group, key=lambda member: len("".join(member[2])))
        print(f"\n{len(group)} x {MODES[index % len(MODES)]}, {args.seed}:{index}")
        show(shells, judge, lines)
    for reason, times in decided.most_common():
        print(f"\nknown, {times} x: {reason}")
    print(f"\n{len(indexes)} snippets, {len(found)} {'are worse than the base' if shells.base else 'differ'} in {len(groups)} groups besides the known; "
          f"{took:.0f} s, {shells.started} shells, {shells.started / took:.0f} a second")
    return 1 if groups else 0


if __name__ == "__main__":
    sys.exit(main())
