#!/usr/bin/env python3
"""Everyday operations, lesh against zsh, bash and dash (#334).

    python3 tools/operations.py                      # the table, about 5 minutes
    python3 tools/operations.py --growth             # the same operation at 10, 100, 1,000 times the size
    python3 tools/operations.py --only 'read|glob'   # some of them
    python3 tools/operations.py --ref build/old/lesh # another lesh instead of the other shells
    python3 tools/operations.py --script 'NAME'      # print the script that is run

Three pairs, each lesh in the preset of the shell beside it:

    lesh                 against  zsh -f
    lesh --emulate bash  against  bash (/opt/homebrew/bin/bash)
    lesh --emulate sh    against  dash

An operation is a line of shell that a loop in one process repeats. It is timed as
the difference between many turns and one turn, so neither the start of the shell
nor the parse of the script is in it. The turns of the two shells of a pair are run
one after the other, again and again, so a busy moment hits both.

What is shown, per operation: instructions of the shell itself (not of its
children; the kernel keeps no such sum), and time, which is CPU of the shell and its
children (user and system) for the shell's own work, and wall time where a child
or a pipe is waited for. The lowest of the rounds is taken; `noise` is how far the
median lies above it. Over a third it is marked UNSURE and not ranked.

Every pair must print the same result and end with 0, or the operation is marked and not counted.

`often` is a guess from 1 to 5 of how often scripts do it, by hand. It only orders
the list of what is behind.

The result goes to tools/operations.tsv (tools/operations.growth.tsv).
"""

import argparse
import ctypes
import ctypes.util
import os
import platform
import re
import resource
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import memory_guard

ROOT = Path(__file__).resolve().parent.parent
TABLE = ROOT / "tools" / "operations.tsv"
GROWTH = ROOT / "tools" / "operations.growth.tsv"
BASH = "/opt/homebrew/bin/bash" if Path("/opt/homebrew/bin/bash").exists() else "bash"


# --- running one script -------------------------------------------------------

class rusage_info(ctypes.Structure):  # RUSAGE_INFO_V4 of <sys/resource.h>
    _fields_ = [("uuid", ctypes.c_uint8 * 16)] + [(n, ctypes.c_uint64) for n in (
        "user", "system", "pkg_idle", "interrupt", "pageins", "wired", "resident", "footprint",
        "start", "exit", "child_user", "child_system", "child_pkg_idle", "child_interrupt",
        "child_pageins", "child_elapsed", "disk_read", "disk_written", "qos_default", "qos_maint",
        "qos_background", "qos_utility", "qos_legacy", "qos_user_init", "qos_user_inter",
        "billed_system", "serviced_system", "logical_writes", "max_footprint", "instructions",
        "cycles", "billed_energy", "serviced_energy", "interval_footprint", "runnable")]


LIBC = ctypes.CDLL(ctypes.util.find_library("c"))


def instructions_of(pid: int) -> int:
    """Of an ended child that is not reaped yet; 0 where the system has none."""
    if platform.system() != "Darwin":
        return 0
    info = rusage_info()
    if LIBC.proc_pid_rusage(pid, 4, ctypes.byref(info)) != 0:
        return 0
    return info.instructions


class sample:
    def __init__(self, instructions, cpu, wall, out, status):
        self.instructions, self.cpu, self.wall = instructions, cpu, wall
        self.out, self.status = out, status


def run(argv, env, cwd, out_path, timeout=60) -> sample:
    with open(out_path, "wb") as out, open(os.devnull) as null:
        begin = time.perf_counter()
        child = subprocess.Popen(argv, env=env, cwd=cwd, stdin=null, stdout=out,
                                 stderr=subprocess.STDOUT, start_new_session=True)
        killer = signal.signal(signal.SIGALRM, lambda *_: memory_guard.kill_session(child.pid))
        signal.alarm(timeout)
        os.waitid(os.P_PID, child.pid, os.WEXITED | os.WNOWAIT)
        wall = time.perf_counter() - begin
        signal.alarm(0)
        signal.signal(signal.SIGALRM, killer)
        count = instructions_of(child.pid)
        _, status, use = os.wait4(child.pid, 0)
        child.returncode = status
    with open(out_path, "rb") as f:
        text = f.read()
    return sample(count, use.ru_utime + use.ru_stime, wall, text, status)


# --- the operations -----------------------------------------------------------

def loops(turns):
    """The turns as three nested loops of at most thirty words. One long word
    list costs bash and zsh the square of its length: 20,000 words take bash
    five seconds with nothing in the loop, and that would be counted here."""
    if turns <= 30:
        return 1, 1, turns
    if turns <= 900:
        return 1, -(-turns // 30), 30
    return -(-turns // 900), 30, 30


def rounded(turns):
    a, b, c = loops(turns)
    return a * b * c


class op:
    """`body` is one turn. `setup` runs once, `pre` before every hundred turns
    and `end` prints the result. zsh=, bash= and sh= replace the body for one
    kind of shell (a tuple is setup and body); None leaves that pair out."""

    def __init__(self, name, often, body, setup="", pre="", end='echo "$x"', unroll=10, inner=10,
                 waits=False, **kinds):
        self.name, self.often, self.body = name, often, body
        self.setup, self.pre, self.end = setup, pre, end
        self.unroll, self.inner, self.waits = unroll, inner, waits
        self.kinds = kinds

    def script(self, kind, turns):
        setup, body = self.setup, self.body
        if kind in self.kinds:
            other = self.kinds[kind]
            if other is None:
                return None
            setup, body = other if isinstance(other, tuple) else (setup, other)
        lines = [setup]
        for name, count in zip("KJI", loops(turns)):
            lines.append(f"for {name} in " + " ".join(map(str, range(count))) + "; do")
        if self.pre:
            lines.append(self.pre)
        if self.inner > 1:
            lines.append("for i in " + " ".join(map(str, range(self.inner))) + "; do")
        lines += [body] * self.unroll
        if self.inner > 1:
            lines.append("done")
        lines += ["done", "done", "done", self.end]
        return "\n".join(lines) + "\n"

    @property
    def per_turn(self):
        return self.unroll * self.inner


def slow(*args, **kw):
    """One that takes long by itself: no inner loop, no copies of the body."""
    kw.setdefault("unroll", 1)
    kw.setdefault("inner", 1)
    return op(*args, **kw)


P = "p=/usr/local/share/doc/file.tar.gz; "
A = "a=(alpha beta gamma delta epsilon zeta eta theta iota kappa); "
H = "typeset -A h; h[one]=1; h[two]=2; h[three]=3; h[four]=4; h[five]=5; "
NO = dict(sh=None)
W10 = "one two three four five six seven eight nine ten"

OPS = [
    # words and assignments
    op("the empty loop", 5, ":", end="echo"),
    op("x=abc", 5, "x=abc"),
    op("x=$y", 5, "x=$y", setup="y=abc"),
    op('x="$y/$z.txt"', 5, 'x="$y/$z.txt"', setup="y=/tmp/dir z=name"),
    op("x+=c", 3, "x=ab; x+=c", **NO),
    op("local/typeset x=1", 4, "typeset x=1", **NO),
    op("export x=1", 2, "export x=1"),
    op("unset x", 2, "x=1; unset x", end="echo ${x-gone}"),
    op("set -- a b c", 3, "set -- a b c", end="echo $#"),
    op('"$@" to a command', 4, ': "$@"', setup="set -- " + W10, end="echo $#"),
    op(": a b c", 3, ": a b c", end="echo"),
    op("true && true || false", 4, "true && true || false", end="echo $?"),
    # arithmetic
    op("x=$((i*3+1))", 5, "x=$((i*3+1))"),
    op("n=$((n+1))", 5, "n=$((n+1))", setup="n=0", pre="n=0", end="echo $n"),
    op("((n++))", 4, "((n++))", setup="n=0", pre="n=0", end="echo $n", **NO),
    op("(( n < 5 && i > 2 ))", 3, "(( n < 5 && i > 2 ))", setup="n=3", end="echo $?", **NO),
    op("an integer's ((n++))", 4, "((n++))", setup="typeset -i n=0", pre="n=0", end="echo $n", **NO),
    op("an integer's i=5", 3, "n=5", setup="typeset -i n=0", end="echo $n", **NO),
    # ${ }
    op("${x:-d}, set", 5, "x=${y:-d}", setup="y=abc"),
    op("${x:-d}, unset", 5, "x=${u:-d}"),
    op("${x:+a}", 3, "x=${y:+a}", setup="y=abc"),
    op("${#x}", 4, "x=${#p}", setup=P),
    op("${x##*/}", 5, "x=${p##*/}", setup=P),
    op("${x#*/}", 4, "x=${p#*/}", setup=P),
    op("${x%/*}", 5, "x=${p%/*}", setup=P),
    op("${x%%.*}", 4, "x=${p%%.*}", setup=P),
    op("${x#literal}", 4, "x=${p#/usr/}", setup=P),
    op("${x/a/b}", 4, "x=${p/local/other}", setup=P, **NO),
    op("${x//a/b}", 4, "x=${p//\\//:}", setup=P, **NO),
    op("${x:2:3}", 4, "x=${p:5:5}", setup=P, **NO),
    op("upper case", 2, "x=${p^^}", setup=P, zsh="x=${(U)p}", **NO),
    op("indirect", 2, "x=${!n}", setup="n=y y=abc", zsh="x=${(P)n}", **NO),
    op("quote a value", 2, "x=${p@Q}", setup=P, zsh="x=${(q)p}", **NO),
    # arrays
    op("a=(five words)", 4, "a=(a b c d e)", end="echo ${#a[@]}", **NO),
    op("x=${a[3]}", 4, "x=${a[3]}", setup=A, **NO),
    op("a[3]=x", 3, "a[3]=x", setup=A, end="echo ${a[@]}", **NO),
    op("a+=(x)", 4, "a+=(x)", pre="a=()", end="echo ${#a[@]}", **NO),
    op("${#a[@]}", 3, "x=${#a[@]}", setup=A, **NO),
    op("a slice", 2, 'b=("${a[@]:2:3}")', setup=A, end="echo ${b[@]}", **NO),
    op("copy an array", 2, 'b=("${a[@]}")', setup=A, end="echo ${b[@]}", **NO),
    op("for over an array of 10", 5, 'for x in "${a[@]}"; do :; done', setup=A, inner=1, **NO),
    op("join an array", 3, 'IFS=,; x="${a[*]}"', setup=A, zsh="x=${(j:,:)a}", **NO),
    op("split a string", 3, 'IFS=, read -ra a <<< "$y"', setup="y=a,b,c,d,e,f",
       zsh="a=(${(s:,:)y})", end="echo ${#a[@]}", **NO),
    op("x=${h[key]}", 4, "x=${h[three]}", setup=H, **NO),
    op("h[key]=x", 4, "h[three]=x", setup=H, end="echo ${h[three]}", **NO),
    op("keys of a hash", 3, 'for x in "${!h[@]}"; do :; done', setup=H,
       zsh='for x in "${(k)h[@]}"; do :; done', inner=1, end="echo ${#h[@]}", **NO),
    op("is a key there", 3, "[[ -n ${h[three]+x} ]]", setup=H, zsh="(( $+h[three] ))",
       end="echo $?", **NO),
    op("sort an array", 1, "b=(${(o)a})", setup=A, end="echo $b", bash=None, **NO),
    op("(( a[3]++ ))", 2, "(( a[3]++ ))", setup="a=(0 0 0 0 0)", pre="a=(0 0 0 0 0)",
       end="echo ${a[@]}", **NO),
    op("(( h[key]++ ))", 3, "(( h[three]++ ))", setup=H, pre="h[three]=0", end="echo ${h[three]}", **NO),
    # tests
    op("[[ $x == abc ]]", 5, "[[ $y == abc ]]", setup="y=abc", end="echo $?", **NO),
    op("[[ $x == *.gz ]]", 5, "[[ $p == *.gz ]]", setup=P, end="echo $?", **NO),
    op("[[ $x =~ re ]]", 4, "[[ $p =~ ([a-z]+)\\.tar ]]", setup=P, end="echo $?", **NO),
    op("[[ -n $x && -z $y ]]", 5, "[[ -n $p && -z $u ]]", setup=P, end="echo $?", **NO),
    op("[[ -f file ]]", 5, "[[ -f lines ]]", end="echo $?", **NO),
    op("[[ $i -lt 5 ]]", 4, "[[ $i -lt 5 ]]", end="echo $?", **NO),
    op("[[ ( a || b ) && c ]]", 3, '[[ ( $y == a* || $y == *b ) && $y != c ]]', setup="y=xb",
       end="echo $?", **NO),
    op('[ -n "$x" ] && y', 5, '[ -n "$y" ] && x=$y', setup="y=abc"),
    op("if ! [ -e none ]", 4, "if ! [ -e none ]; then x=1; fi"),
    op('[ "$x" = abc ]', 5, '[ "$y" = abc ]', setup="y=abc", end="echo $?"),
    op('[ "$i" -lt 5 ]', 5, '[ "$i" -lt 5 ]', end="echo $?"),
    op("[ -f file ]", 5, "[ -f lines ]", end="echo $?"),
    op("case, 5 words", 5, "case $y in one) x=1;; two) x=2;; three) x=3;; four) x=4;; *) x=5;; esac",
       setup="y=four"),
    op("case, patterns", 5, "case $p in *.zip) x=1;; *.tgz|*.tbz) x=2;; /opt/*) x=3;; *.tar.*) x=4;; esac",
       setup=P),
    op("if elif else", 5, 'if [ "$y" = a ]; then x=1; elif [ "$y" = b ]; then x=2; else x=3; fi',
       setup="y=c"),
    # loops
    op("for over 10 words", 5, f"for x in {W10}; do :; done", inner=1),
    op("while [ ] of 10", 5, 'n=0; while [ "$n" -lt 10 ]; do n=$((n+1)); done', inner=1, end="echo $n"),
    op("for (( )) of 10", 3, "for ((n=0; n<10; n++)); do :; done", inner=1, end="echo $n", **NO),
    # functions
    op("f", 5, "f", setup="f() { :; }", end="echo"),
    op("f a b, two locals", 5, 'f a b', setup='f() { local s=$1 t=$2; x=$s$t; }'),
    op("f with 10 arguments", 3, f"f {W10}", setup='f() { x=${#}$9; }'),
    op("shift through 10", 3, f'f {W10}', setup='f() { while [ $# -gt 0 ]; do x=$1; shift; done; }',
       inner=1),
    op("f && return 1", 4, "f || x=$?", setup="f() { return 1; }"),
    op("getopts, 3 options", 3, "f -a -b val -c arg",
       setup='f() { local o OPTIND=1; while getopts ab:c o; do x=$o$OPTARG; done; }', inner=1),
    op("eval 'x=$y'", 3, "eval 'x=$y'", setup="y=abc"),
    op("trap 'x' INT; trap - INT", 1, "trap : INT; trap - INT", end="echo $?"),
    op("cd, twice", 3, "cd /usr; cd /tmp", end="echo $PWD", inner=1),
    op("command -v", 3, "command -v ls >/dev/null", end="echo $?", inner=1),
    # output
    op("echo a b c", 5, "echo a b c"),
    op("printf '%s\\n'", 5, "printf '%s\\n' \"$p\"", setup=P),
    op("printf, 3 fields", 4, "printf '%-10s %5d %x\\n' name 42 255"),
    op("printf -v", 2, "printf -v x '%03d' 7", **NO),
    op("echo >file", 4, "echo a b c >out", end="cat out", inner=1),
    op("echo >>file", 4, "echo a b c >>out", pre=": >out", end="cat out", inner=1),
    # input
    op("while read, a line", 5, "while read -r x; do n=$((n+1)); done <lines", setup="n=0", unroll=1,
       inner=1, end="echo $n"),
    op("while IFS=: read, a line", 5, "while IFS=: read -r x y z; do :; done <fields", unroll=1, inner=1,
       end="echo"),
    op("cat file | while read, 1,000 lines", 4, "/bin/cat lines | while read -r x; do :; done", unroll=1,
       inner=1, end="echo", waits=True),
    op("read -ra from a line", 2, "read -ra a <short", zsh="read -rA a <short", inner=1,
       end="echo ${#a[@]}", **NO),
    op("read <<< string", 3, 'read -r x <<< "$p"', setup=P, inner=1, **NO),
    op("read << here-document", 3, "read -r x <<EOF\n$p and more\nEOF", setup=P, inner=1),
    op("x=$(<file), 40 bytes", 3, "x=$(<short)", inner=1, **NO),
    op("lines of a file to an array", 3, "mapfile -t a <lines", zsh='a=("${(@f)$(<lines)}")', unroll=1,
       inner=1, end="echo ${#a[@]}", **NO),
    # subshells and processes
    op("$(echo a)", 5, "x=$(echo a)", inner=1),
    op("$(f)", 5, "x=$(f)", setup="f() { echo a; }", inner=1),
    op("$(printf ...)", 4, "x=$(printf '%s-%s' a b)", inner=1),
    op("$(cd dir && pwd)", 4, "x=$(cd /usr/lib && pwd)", inner=1, waits=True),
    op("$(cat file)", 4, "x=$(/bin/cat short)", inner=1, unroll=2, waits=True),
    op("$(external)", 5, "x=$(/usr/bin/basename /a/b)", inner=1, unroll=2, waits=True),
    op("( x=1 )", 3, "( x=1 )", inner=1, end="echo $?", waits=True),
    op("an external", 5, "/usr/bin/true", inner=1, unroll=2, end="echo $?", waits=True),
    op("an external from PATH", 5, "basename /a/b", inner=1, unroll=2, end="echo $?", waits=True),
    op("echo | read", 3, "echo a b | while read -r x; do :; done", inner=1, end="echo $?", unroll=2,
       waits=True),
    op("echo | external", 5, "echo a b | /bin/cat", inner=1, unroll=2, waits=True),
    op("$(echo | sed)", 5, "x=$(echo a b | /usr/bin/sed s/a/b/)", inner=1, unroll=2, waits=True),
    op("two externals in a pipe", 4, "/bin/echo a b | /bin/cat", inner=1, unroll=2, waits=True),
    op("echo $x | grep -q", 5, 'echo "$p" | /usr/bin/grep -q tar', setup=P, inner=1, unroll=2,
       end="echo $?", waits=True),
    op("if grep -q; then", 5, "if /usr/bin/grep -q some short; then x=1; else x=2; fi", inner=1, unroll=2,
       waits=True),
    op("external >file 2>&1", 5, "/bin/echo a >out 2>&1", inner=1, unroll=2, end="cat out", waits=True),
    op("cat <<EOF >file", 4, "/bin/cat <<EOF >out\n$p\nEOF", setup=P, inner=1, unroll=2, end="cat out",
       waits=True),
    op("external & wait", 2, "/usr/bin/true & wait", inner=1, unroll=2, end="echo $?", waits=True),
    # files
    slow("glob, 10 files", 5, "set -- d10/*.txt", end="echo $#", unroll=5),
    slow("glob, 1,000 files", 4, "set -- d1000/*.txt", end="echo $#"),
    slow("glob, 10,000 files", 2, "set -- d10000/*.txt", end="echo $#"),
    slow("glob, one of 1,000", 3, "set -- d1000/f0077*.txt", end="echo $#"),
    slow("**/*.txt, 1,000 files", 2, "set -- tree/**/*.txt", end="echo $#", bash=None, **NO),
    slow("*(.), 1,000 files", 2, "set -- d1000/*(.)", end="echo $#", bash=None, **NO),
    slow("*(om[1]), 1,000 files", 2, "set -- d1000/*(om[1])", end="echo $#", bash=None, **NO),
    # long
    slow("split 1,000 words", 3, "set -- $long", end="echo $#",
         setup="long=$(cat words)", zsh="set -- ${=long}"),
    slow("build 10 KB by append", 3, "x=; for i in {1..1000}; do x+=0123456789; done",
         end="echo ${#x}",
         sh="x=; n=0; while [ $n -lt 1000 ]; do x=${x}0123456789; n=$((n+1)); done"),
    slow("build 100 KB by append", 1, "x=; for i in {1..10000}; do x+=0123456789; done",
         end="echo ${#x}",
         sh="x=; n=0; while [ $n -lt 10000 ]; do x=${x}0123456789; n=$((n+1)); done"),
    slow("source 1,000 lines", 4, ". ./assignments", end="echo $v999"),
    slow("source 4,500 lines of functions", 4, ". ./functions", end="fn_100 a b"),
    slow("eval 100 lines", 3, 'eval "$text"', setup="text=$(cat hundred)", end="echo $v99"),
]

SIZES = (10, 100, 1000, 10000)


def grown(name, body, setup="", end='echo "$x"', sizes=SIZES, **kinds):
    """N in setup and body is the size."""
    def at(n):
        def put(s):
            if isinstance(s, tuple):
                return tuple(put(p) for p in s)
            return s.replace("@N", str(n)) if s is not None else None
        return slow(name, 1, put(body), setup=put(setup), end=put(end), **{k: put(v) for k, v in kinds.items()})
    return name, sizes, at


STRING = "s=$(cat str@N); "
LIST = 'a=($(cat words@N)); '
ZLIST = "a=(${=\"$(cat words@N)\"}); "


def listed(name, body, end="echo ${#a[@]}", zsh=None, **kw):
    return grown(name, body, setup=LIST, end=end, zsh=(ZLIST, zsh or body), sh=None, **kw)


GROW = [
    grown("append to a string", "x=; for i in {1..@N}; do x+=abc; done", end="echo ${#x}",
          sh="x=; n=0; while [ $n -lt @N ]; do x=${x}abc; n=$((n+1)); done"),
    grown("prepend to a string", "x=; for i in {1..@N}; do x=a$x; done", end="echo ${#x}", sh=None),
    grown("${#s}", "x=${#s}", setup=STRING),
    grown("x=$s", "x=$s", setup=STRING, end="echo ${#x}"),
    grown("${s#*/}, first", "x=${s#*/}", setup=STRING, end="echo ${#x}"),
    grown("${s##*/}, last", "x=${s##*/}", setup=STRING, end="echo ${#x}"),
    grown("${s%/*}, last", "x=${s%/*}", setup=STRING, end="echo ${#x}"),
    grown("${s%%/*}, first", "x=${s%%/*}", setup=STRING, end="echo ${#x}"),
    grown("${s#*nothing}", "x=${s#*@@}", setup=STRING, end="echo ${#x}"),
    grown("${s%nothing*}", "x=${s%@@*}", setup=STRING, end="echo ${#x}"),
    grown("${s//a/b}", "x=${s//a/b}", setup=STRING, end="echo ${#x}", sh=None),
    grown("${s//[0-9]/}", "x=${s//[0-9]/}", setup=STRING, end="echo ${#x}", sh=None),
    grown("${s/nothing/b}", "x=${s/@@/b}", setup=STRING, end="echo ${#x}", sh=None),
    grown("${s: -3:2}", "x=${s: -3:2}", setup=STRING, sh=None),
    grown("each character", "for ((i=0; i<@N; i++)); do x=${s:$i:1}; done", setup=STRING, sh=None),
    grown("eat a string by ${s#?}", "t=$s; while [ -n \"$t\" ]; do t=${t#?}; done", setup=STRING,
          end="echo", sizes=(10, 100, 1000)),
    grown("[[ $s == *x* ]]", "[[ $s == *@@* ]]", setup=STRING, end="echo $?", sh=None),
    grown("[[ $s =~ re ]]", "[[ $s =~ [0-9]+@@ ]]", setup=STRING, end="echo $?", sh=None),
    grown("case $s in *x*)", "case $s in *@@*) x=1;; *) x=2;; esac", setup=STRING),
    grown("upper case", "x=${s^^}", setup=STRING, zsh="x=${(U)s}", end="echo ${#x}", sh=None),
    grown("split into words", "set -- $w", setup="w=$(cat words@N)", zsh="set -- ${=w}", end="echo $#"),
    grown("for over split words", "for x in $w; do :; done", setup="w=$(cat words@N)",
          zsh="for x in ${=w}; do :; done"),
    grown("shift through all", 'set -- $w; while [ $# -gt 0 ]; do shift; done', setup="w=$(cat words@N)",
          zsh='set -- ${=w}; while [ $# -gt 0 ]; do shift; done', end="echo $#"),
    grown("f \"$@\"", 'f "$@"', setup="f() { x=$#; }; set -- $(cat words@N)"),
    grown("append to an array", "a=(); for i in {1..@N}; do a+=(x); done", end="echo ${#a[@]}", sh=None),
    grown("a[i]=x, all", "a=(); for i in {1..@N}; do a[i]=x; done", end="echo ${#a[@]}", sh=None),
    listed("read every element", "for ((i=1; i<@N; i++)); do x=${a[i]}; done"),
    listed("for over an array", 'for x in "${a[@]}"; do :; done'),
    listed("copy an array", 'b=("${a[@]}")'),
    listed("${#a[@]}", "x=${#a[@]}"),
    listed("pop from the front", 'b=("${a[@]}"); while ((${#b[@]})); do b=("${b[@]:1}"); done',
           zsh='b=("${a[@]}"); while ((${#b[@]})); do shift b; done', sizes=(10, 100, 1000)),
    listed("join an array", 'IFS=,; x="${a[*]}"; unset IFS', zsh="x=${(j:,:)a}", end="echo ${#x}"),
    listed("${a[@]#w}", 'b=("${a[@]#w}")', end="echo ${#b[@]}"),
    grown("sort an array", "b=(${(o)a})", setup=ZLIST, end="echo ${#b[@]}", bash=None, sh=None),
    grown("unique an array", "b=(${(u)a})", setup=ZLIST, end="echo ${#b[@]}", bash=None, sh=None),
    grown("fill a hash", "h=(); for i in {1..@N}; do h[k$i]=x; done", setup="typeset -A h",
          end="echo ${#h[@]}", sh=None),
    grown("read a full hash", "for i in {1..@N}; do x=${h[k$i]}; done",
          setup="typeset -A h; for i in {1..@N}; do h[k$i]=x; done", sh=None),
    grown("keys of a hash", 'for x in "${!h[@]}"; do :; done',
          setup="typeset -A h; for i in {1..@N}; do h[k$i]=x; done",
          zsh='for x in "${(k)h[@]}"; do :; done', end="echo ${#h[@]}", sh=None),
    grown("while read", "while read -r x; do :; done <lines@N", end="echo"),
    grown("x=$(<file)", "x=$(<str@N)", end="echo ${#x}", sh=None),
    grown("$(cat file)", "x=$(/bin/cat str@N)", end="echo ${#x}"),
    grown("lines to an array", "mapfile -t a <lines@N", zsh='a=("${(@f)$(<lines@N)}")',
          end="echo ${#a[@]}", sh=None),
    grown("here-string", 'read -r x <<< "$s"', setup=STRING, end="echo ${#x}", sh=None),
    grown("echo $s", 'echo "$s"', setup=STRING, end="echo"),
    grown("printf '%s\\n' of many", "printf '%s\\n' $w", setup="w=$(cat words@N)", zsh="printf '%s\\n' ${=w}",
          end="echo"),
    grown("glob", "set -- d@N/*", end="echo $#"),
    grown("glob, none matches", "case d@N/*.none in *) x=1;; esac; for x in d@N/*.txt; do break; done"),
    grown("source assignments", ". ./assignments@N", end="echo $v9"),
    grown("source functions", ". ./functions@N", end="fn_1 a b"),
    grown("call one of N functions", "f", setup="f() { :; }; . ./functions@N", end="echo"),
    grown("read a variable among N", "x=$v5", setup=". ./assignments@N"),
    grown("$(echo) among N variables", "x=$(echo a)", setup=". ./assignments@N"),
    grown("( ) among N variables", "( x=1 )", setup=". ./assignments@N", end="echo"),
    grown("an external among N variables", "/usr/bin/true", setup=". ./assignments@N", end="echo"),
    grown("a function of N lines", "f", setup='eval "f() { $(cat assignments@N)\n}"', end="echo $v9"),
    grown("nested calls", "f @N", setup="f() { [ $1 -eq 0 ] || f $(($1-1)); }", end="echo", sizes=(10, 100)),
    grown("{1..N}", "for x in {1..@N}; do :; done", sh=None),
]


# --- the files they read ------------------------------------------------------

def assignments(n):
    return "".join(f"v{i}=value_{i}\n" if i % 3 else f'v{i}="$HOME/dir {i}"\n' for i in range(n))


FUNCTION = """\
# Installs one version, or says why it cannot.
fn_@() {
  local version="${1-}" prefix='' alias_name
  if [ -z "$version" ]; then
    echo "usage: fn_@ <version>" >&2
    return 127
  fi
  case "$version" in
    v*) prefix="${version#v}" ;;
    stable|unstable) prefix=$(fn_1 "$version") || return $? ;;
    *) prefix="$version" ;;
  esac
  for alias_name in "$prefix" "${2:-default}"; do
    [ "$alias_name" = "none" ] && continue
    printf '%s\\n' "$alias_name" | sed -e 's/^v//' -e "s#/#_#g" > /dev/null
  done
  while [ $# -gt 0 ]; do
    shift
  done
  if [ "${prefix}" != "$version" ] && [ -d "$HOME/.none/$prefix" ]; then
    echo "$prefix -> $version ($(basename "$PWD"))"
  else
    echo "$version"
  fi
}

"""


def functions(n):
    return "".join(FUNCTION.replace("@", str(i)) for i in range(n))


def words(n):
    return " ".join(f"word{i * 7919 % 10007}" for i in range(n)) + "\n"


def string(n):
    unit = "usr/local/share/data7/"
    return (unit * (n // len(unit) + 1))[:n - 1] + "z"


def prepare(folder: Path, growth: bool):
    def put(name, text):
        (folder / name).write_text(text)

    put("lines", "".join(f"line {i} of the file, some words\n" for i in range(1000)))
    put("fields", "".join(f"user{i}:x:{i}:20:A User:/home/user{i}\n" for i in range(1000)))
    put("short", "0123456789 0123456789 0123456789 abcdef\n")
    put("words", words(1000))
    put("assignments", assignments(1000))
    put("hundred", assignments(100))
    put("functions", functions(162))  # 4,500 lines, 130 KB
    for n in (10, 1000, 10000) + ((100,) if growth else ()):
        (folder / f"d{n}").mkdir()
        for i in range(n):
            (folder / f"d{n}" / f"f{i:05}.txt").touch()
    for i in range(1000):
        d = folder / "tree" / f"a{i % 10}" / f"b{i % 7}"
        d.mkdir(parents=True, exist_ok=True)
        (d / f"f{i}.txt").touch()
    if growth:
        for n in SIZES:
            put(f"str{n}", string(n))
            put(f"words{n}", words(n))
            put(f"lines{n}", "".join(f"line {i}\n" for i in range(n)))
            put(f"assignments{n}", assignments(n))
            put(f"functions{n}", functions(max(2, n // 28)))
    time.sleep(1.1)
    for i, d in enumerate(("d1000",)):
        (folder / d / "f00500.txt").touch()  # the newest


# --- measuring ----------------------------------------------------------------

class bench:
    def __init__(self, args, folder: Path):
        self.args, self.folder = args, folder
        self.work = folder / "work"
        self.env = {"PATH": "/usr/bin:/bin", "HOME": str(folder / "home"), "LANG": "en_US.UTF-8",
                    "TMPDIR": str(folder)}
        self.count = 0
        lesh = str(Path(args.shell).resolve())
        self.pairs = {
            "zsh": ([lesh], ["/bin/zsh", "-f"]),
            "bash": ([lesh, "--emulate", "bash"], [BASH]),
            "sh": ([lesh, "--emulate", "sh"], [shutil.which("dash") or "dash"]),
        }
        if args.ref:
            ref = str(Path(args.ref).resolve())
            self.pairs = {k: (new, [ref] + new[1:]) for k, (new, _) in self.pairs.items()}

    def turns(self, shell, operation, kind, n) -> sample:
        path = self.folder / f"script.{kind}"
        path.write_text(operation.script(kind, n))
        return run(shell + [str(path)], self.env, self.work, self.folder / "output")

    def quickest(self, shell, operation, kind, n) -> float:
        """Of three: one slow start would pass for a slow operation."""
        return min(self.turns(shell, operation, kind, n).wall for _ in range(3))

    def fit(self, shell, operation, kind) -> int:
        """So many turns that they take about 20 ms."""
        n, once = 2, self.quickest(shell, operation, kind, 1)
        while True:
            spent = max(self.quickest(shell, operation, kind, n) - once, 1e-5)
            if spent > self.args.ms / 1000 * 0.6 or n >= 27000:
                return n
            n = min(27000, max(n * 2, int(n * min(self.args.ms / 1000 / spent, 20))))

    def measure(self, operation, kind):
        """[(instructions, nanoseconds, noise)] of the two shells, and whether
        they said the same."""
        if operation.script(kind, 1) is None:
            return None
        pair = self.pairs[kind]
        said = [self.turns(shell, operation, kind, 2) for shell in pair]
        same = said[0].out == said[1].out and said[0].status == said[1].status == 0
        n = [self.fit(shell, operation, kind) for shell in pair]
        ones, manys = ([], []), ([], [])
        for _ in range(self.args.rounds):
            for which, shell in enumerate(pair):
                ones[which].append(self.turns(shell, operation, kind, 1))
                manys[which].append(self.turns(shell, operation, kind, n[which]))
        rows = []
        for which in (0, 1):
            per = (rounded(n[which]) - 1) * operation.per_turn
            # The lowest of each, then the difference: the lowest difference
            # would be the round whose one turn was disturbed.
            clock = (lambda s: s.wall) if operation.waits else (lambda s: s.cpu)
            one, many = [clock(s) for s in ones[which]], [clock(s) for s in manys[which]]
            spent = min(many) - min(one)
            spread = statistics.median(many) - min(many) + statistics.median(one) - min(one)
            count = min(s.instructions for s in manys[which]) - min(s.instructions for s in ones[which])
            rows.append((count / per, max(spent, 1e-9) * 1e9 / per, spread / max(spent, 1e-9)))
        return rows, same, said


def short(ns):
    if ns >= 1e6:
        return f"{ns / 1e6:.3g} ms"
    return f"{ns / 1e3:.3g} us" if ns >= 1e3 else f"{ns:.0f} ns"


def big(n):
    return f"{n / 1e6:.3g}M" if n >= 1e6 else f"{n / 1e3:.3g}k" if n >= 1e3 else f"{n:.0f}"


def versions(b):
    out = []
    for new, other in b.pairs.values():
        for s in (new, other):
            v = subprocess.run([s[0], "--version"], capture_output=True, text=True).stdout.split("\n")[0]
            line = f"{' '.join([Path(s[0]).name] + s[1:])}: {v or 'names no version'}"
            if line not in out:
                out.append(line)
    return out


def cap_processes() -> None:
    """A fork loop that ran away would take the machine: some room over what runs now, no more."""
    count = subprocess.run(["ps", "-U", str(os.getuid()), "-o", "pid="], capture_output=True, text=True)
    running = len(count.stdout.splitlines())
    soft, hard = resource.getrlimit(resource.RLIMIT_NPROC)
    room = running + 200
    if soft == resource.RLIM_INFINITY or room < soft:
        resource.setrlimit(resource.RLIMIT_NPROC, (room, hard))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--shell", default=str(ROOT / "build/release/lesh"))
    parser.add_argument("--ref", help="another lesh, in place of zsh, bash and dash")
    parser.add_argument("--only", default="", help="a regular expression on the names")
    parser.add_argument("--pair", default="zsh,bash,sh")
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--ms", type=float, default=20, help="how long one measurement runs")
    parser.add_argument("--growth", action="store_true")
    parser.add_argument("--script", help="print the script of one operation and stop")
    parser.add_argument("--no-write", action="store_true")
    args = parser.parse_args()
    memory_guard.start()
    if not Path(args.shell).exists():
        sys.exit(f"no {args.shell}: cmake --preset release && cmake --build --preset release -j8")
    kinds = args.pair.split(",")
    if args.script:
        for o in OPS:
            if o.name == args.script:
                for kind in kinds:
                    print(f"# {kind}\n{o.script(kind, 3)}")
        return
    wanted = re.compile(args.only)
    cap_processes()
    with tempfile.TemporaryDirectory(prefix="operations.") as made:
        folder = Path(made)
        (folder / "work").mkdir()
        (folder / "home").mkdir()
        prepare(folder / "work", args.growth)
        b = bench(args, folder)
        (growth if args.growth else table)(b, kinds, wanted, args)


def table(b, kinds, wanted, args):
    lines = ["# tools/operations.py writes this file.", f"# {time.strftime('%Y-%m-%d')}, {platform.machine()}"]
    lines += ["# " + v for v in versions(b)]
    lines.append("operation\toften\tpair\tlesh instructions\tother instructions\tlesh ns\tother ns\t"
                 "time ratio\tnoise\tresult")
    behind = []
    print(f"{'operation':32}{'pair':6}{'instructions':>18}{'time':>22}{'ratio':>8}{'noise':>7}")
    for o in OPS:
        if not wanted.search(o.name):
            continue
        for kind in kinds:
            got = b.measure(o, kind)
            if got is None:
                continue
            (new, old), same, said = got
            ratio = new[1] / old[1] if old[1] > 0 else 0
            noise = max(new[2], old[2])
            sure = noise < 0.34
            print(f"{o.name:32}{kind:6}{big(new[0]):>8} {big(old[0]):>8}{short(new[1]):>11}{short(old[1]):>11}"
                  f"{ratio:8.2f}{noise:7.0%}{'' if sure else '  UNSURE'}{'' if same else '   NOT THE SAME'}", flush=True)
            if not same:
                print(f"    lesh: {said[0].out[-80:]!r} {said[0].status}\n    other: {said[1].out[-80:]!r} {said[1].status}")
            lines.append(f"{o.name}\t{o.often}\t{kind}\t{new[0]:.0f}\t{old[0]:.0f}\t{new[1]:.0f}\t{old[1]:.0f}\t"
                         f"{ratio:.2f}\t{noise:.2f}\t{'same' if same else 'differs'}{'' if sure else ', unsure'}")
            if same and sure:
                behind.append((o.often * (ratio - 1), o, kind, ratio, new[1] - old[1]))
    behind.sort(key=lambda r: -r[0])
    print("\nbehind, by how often it occurs times how far:")
    for score, o, kind, ratio, lost in behind:
        if ratio > 1.03:
            print(f"  {score:6.2f}  {o.name:32}{kind:6}{ratio:6.2f}  +{short(lost)}")
    if not args.no_write and not args.only and not args.ref:
        TABLE.write_text("\n".join(lines) + "\n")
        print(f"\nwritten to {TABLE.relative_to(ROOT)}")


def growth(b, kinds, wanted, args):
    lines = ["# tools/operations.py --growth writes this file: nanoseconds of one run at each size,",
             "# and the power of the size the last step grew by (1 is linear, 2 quadratic).",
             f"# {time.strftime('%Y-%m-%d')}, {platform.machine()}"]
    lines += ["# " + v for v in versions(b)]
    lines.append("operation\tpair\tshell\t" + "\t".join(map(str, SIZES)) + "\tpower\tresult")
    import math
    for name, sizes, at in GROW:
        if not wanted.search(name):
            continue
        for kind in kinds:
            rows, fine, doubt = ([], []), True, 0.0
            for n in sizes:
                got = b.measure(at(n), kind)
                if got is None:
                    break
                (new, old), same, said = got
                doubt = max(doubt, new[2], old[2])
                if not same:
                    fine = False
                    print(f"    at {n}: lesh {said[0].out[-60:]!r}, other {said[1].out[-60:]!r}")
                rows[0].append(max(new[1], 1))
                rows[1].append(max(old[1], 1))
            if not rows[0]:
                continue
            power = [math.log(r[-1] / r[-2]) / math.log(sizes[len(r) - 1] / sizes[len(r) - 2]) for r in rows]
            for which, r in enumerate(rows):
                shell = "lesh" if which == 0 else "other"
                print(f"{name if which == 0 else '':30}{kind:5}{shell:6}" + "".join(f"{short(t):>10}" for t in r)
                      + " " * 10 * (4 - len(r)) + f"{power[which]:7.2f}"
                      + (f" {rows[0][-1] / rows[1][-1]:9.2f}" if which == 0 else "")
                      + ("" if fine else "  NOT THE SAME") + ("" if doubt < 0.34 else "  UNSURE"), flush=True)
                lines.append(f"{name}\t{kind}\t{shell}\t" + "\t".join(f"{t:.0f}" for t in r)
                             + "\t" * (4 - len(r)) + f"\t{power[which]:.2f}\t{'same' if fine else 'differs'}{'' if doubt < 0.34 else ', unsure'}")
    if not args.no_write and not args.only and not args.ref:
        GROWTH.write_text("\n".join(lines) + "\n")
        print(f"\nwritten to {GROWTH.relative_to(ROOT)}")


if __name__ == "__main__":
    main()
