#!/usr/bin/env python3
"""lesh against the fastest of dash, bash and zsh, operation by operation, worst first.

    python3 tools/compare_shells.py                  # the table, about a minute
    python3 tools/compare_shells.py --growth         # strings, arrays, files, folders at 100, 1,000, 10,000
    python3 tools/compare_shells.py --only 'read|glob'
    python3 tools/compare_shells.py --ref old/lesh   # lesh against another lesh, in each preset
    python3 tools/compare_shells.py --script 'NAME'  # print what is run

lesh runs in the preset of the shell beside it: --emulate sh for dash, --emulate bash for
bash, plain for `zsh -f`. A row is the pair where lesh does worst. An operation that only
some shells have is compared with those.

WHAT IS COUNTED. The operation is repeated inside one process. Then the shell writes a word
and waits in a `read`, and is asked for its instructions, CPU time and system calls while
it still lives. Two runs with different numbers of turns give the cost of a turn, so the
start and the parse are out of it; the cost of the loop itself, measured for each shell
with `:` once and ten times in it, is taken off as well.

The ratio is of instructions for what a shell does by itself, and of wall time for
what starts a process (marked `w`), because nobody counts a child's instructions. What a
builtin leaves to the kernel (a glob, a file) is in them, and in the system calls.

A row counts as slower only when lesh is behind in every round. All shells must print the
same and nothing on stderr; a row where they do not is listed apart and has no ratio.

tools/operations.py (#334) is the longer measurement: time first, more turns, five minutes.
"""

import argparse
import ctypes
import math
import operator
import os
import platform
import re
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

os.environ.setdefault("MEMORY_GUARD_MB", "1000 2000")
import memory_guard
import operations
from operations import A, H, LIBC, P, W10, grown, op, rusage_info, slow

ROOT = Path(__file__).resolve().parent.parent
KINDS = ("sh", "bash", "zsh")
OTHERS = {"sh": ["/bin/dash"], "bash": [operations.BASH], "zsh": ["/bin/zsh", "-f"]}
NAMES = {"sh": "dash", "bash": "bash", "zsh": "zsh"}
WAIT = "\nprintf 'READY\\n' >&2\nread -r WAITING\n"
CAP = 4 << 20  # bytes of output of one run

NO = dict(sh=None)
ZSH = dict(sh=None, bash=None)
U = "u='Größe über Straße, naïve café – 12 €'; "
L30 = "a=(17 4 28 9 1 22 13 30 6 25 11 2 19 8 27 15 5 24 10 29 3 21 14 7 26 12 18 23 16 20); "
Z0 = "setopt ksharrays; "

GROUPS = {
    "variables": [
        op("x=abc", 5, "x=abc"),
        op('x="$y/$z.txt"', 5, 'x="$y/$z.txt"', setup="y=/tmp/dir z=name"),
        op("x+=c", 4, "x=ab; x+=c", **NO),
        op("typeset -i n; n=n+1", 2, "n=n+1", setup="typeset -i n=0", pre="n=0", end="echo $n", **NO),
    ],
    "expansion": [
        op("${x:-d}, unset", 5, "x=${u:-d}"),
        op("${#x}", 4, "x=${#p}", setup=P),
        op("${x##*/}", 5, "x=${p##*/}", setup=P),
        op("${x%.*}", 5, "x=${p%.*}", setup=P),
        op("${x%%[0-9]*}", 3, "x=${v%%[0-9]*}", setup="v=release-12.4.1"),
        op("${x/a/b}", 4, "x=${p/local/other}", setup=P, **NO),
        op("${x//a/b}", 4, "x=${p//\\//:}", setup=P, **NO),
        op("${x//[class]/}", 4, "x=${p//[^a-z]/_}", setup=P, **NO),
        op("trim blanks by ${}", 3, 't=${s#"${s%%[![:space:]]*}"}; x=${t%"${t##*[![:space:]]}"}',
           setup="s='   some text here   '"),
        op("${x:2:3}", 4, "x=${p:5:5}", setup=P, **NO),
        op("upper case", 2, "x=${p^^}", setup=P, zsh="x=${(U)p}", **NO),
        op("${x:h}/${x:t:r}", 3, "x=${p:h}/${p:t:r}", setup=P, **ZSH),
        op("{1..20}", 3, ": {1..20}", end="echo", **NO),
    ],
    "text beyond ASCII": [
        op("${#x}, UTF-8", 3, "x=${#u}", setup=U, **NO),
        op("${x:2:3}, UTF-8", 3, "x=${u:6:4}", setup=U, **NO),
        op("${x//a/b}, UTF-8", 3, "x=${u//ß/ss}", setup=U, **NO),
    ],
    "words": [
        op('"$@" to a command', 5, ': "$@"', setup="set -- " + W10, end="echo $#"),
        op("split $x into 10 words", 5, "set -- $w", setup=f"w='{W10}'", zsh="set -- ${=w}", end="echo $#"),
        op("split at IFS=:", 4, "set -- $w", setup="w=/usr/bin:/bin:/usr/sbin:/sbin:/opt/bin; IFS=:",
           zsh="set -- ${(s.:.)w}", end="echo $#"),
        op("shift through 10", 3, f"f {W10}", setup='f() { while [ $# -gt 0 ]; do x=$1; shift; done; }', inner=1),
        op("getopts, 3 options", 3, "f -a -b val -c arg",
           setup='f() { OPTIND=1; while getopts ab:c o; do x=$o$OPTARG; done; }', inner=1),
    ],
    "arithmetic": [
        op("n=$((n+1))", 5, "n=$((n+1))", setup="n=0", pre="n=0", end="echo $n"),
        op("$(( (i*7+3) % 11 ))", 4, "x=$(( (i*7+3) % 11 ))"),
        op("((n++))", 5, "((n++))", setup="n=0", pre="n=0", end="echo $n", **NO),
        op("(( n < 5 && i > 2 ))", 3, "(( n < 5 && i > 2 ))", setup="n=3", end="echo $?", **NO),
        op("c ? a : b, <<, |, &", 2, "x=$(( i > 5 ? i << 3 | 1 : i & 6 ))"),
        op("$((16#ff)), 0x", 1, "x=$((16#ff + 0x1f))", **NO),
    ],
    "tests": [
        op('[ "$x" = abc ]', 5, '[ "$y" = abc ]', setup="y=abc", end="echo $?"),
        op('[ "$i" -lt 5 ]', 5, '[ "$i" -lt 5 ]', end="echo $?"),
        op('[ -n "$x" ] && y', 5, '[ -n "$y" ] && x=$y', setup="y=abc"),
        op("[ -f file ]", 5, "[ -f lines ]", end="echo $?"),
        op("[[ $x == *.gz ]]", 5, "[[ $p == *.gz ]]", setup=P, end="echo $?", **NO),
        op("[[ $x =~ re ]]", 4, "[[ $p =~ ([a-z]+)\\.tar ]]", setup=P, end="echo $?", **NO),
        op("=~ and its groups", 3, "[[ $v =~ $re ]]; x=${BASH_REMATCH[2]}",
           setup="v=v12.4.1; re='^v([0-9]+)\\.([0-9]+)'", zsh="[[ $v =~ $re ]]; x=$match[2]", **NO),
        op("[[ -d a && ! -e b ]]", 4, "[[ -d d10 && ! -e none ]]", end="echo $?", **NO),
        op("[[ a < b ]]", 1, "[[ $y < abd ]]", setup="y=abc", end="echo $?", **NO),
    ],
    "case": [
        op("case, 5 words", 5, "case $y in one) x=1;; two) x=2;; three) x=3;; four) x=4;; *) x=5;; esac",
           setup="y=four"),
        op("case, patterns", 5, "case $p in *.zip) x=1;; *.tgz|*.tbz) x=2;; /opt/*) x=3;; *.tar.*) x=4;; esac",
           setup=P),
        op("case, [classes]", 4, "case $v in ''|*[!0-9]*) x=no;; *) x=yes;; esac", setup="v=1234567"),
        op("case, -options", 4,
           "case $v in -h|--help) x=1;; -v|--verbose) x=2;; --out=*) x=${v#--out=};; -*) x=4;; esac",
           setup="v=--out=/tmp/file"),
    ],
    "loops and functions": [
        op("for over 10 words", 5, f"for x in {W10}; do :; done", inner=1),
        op("while [ ] of 10", 5, 'n=0; while [ "$n" -lt 10 ]; do n=$((n+1)); done', inner=1, end="echo $n"),
        op("for (( )) of 10", 4, "for ((n=0; n<10; n++)); do :; done", inner=1, end="echo $n", **NO),
        op("f a b", 5, "f a b", setup="f() { x=$1$2; }"),
        op("f, two locals", 5, "f a b", setup='f() { local s=$1 t=$2; x=$s$t; }'),
        op("f || x=$?", 4, "f || x=$?", setup="f() { return 1; }"),
        op("fib 10, by return", 2, "f 10; x=$?", setup="f() { if [ $1 -lt 2 ]; then return $1; fi; f $(($1-1)); "
           "set -- $1 $?; f $(($1-2)); return $(($2+$?)); }", unroll=1, inner=1),
        op("eval 'x=$y'", 3, "eval 'x=$y'", setup="y=abc"),
    ],
    "arrays and hashes": [
        op("a=(five words)", 4, "a=(a b c d e)", end="echo ${#a[@]}", **NO),
        op("x=${a[3]}", 5, "x=${a[3]}", setup=Z0 + A, bash=(A, "x=${a[3]}"), **NO),
        op("a[3]=x", 4, "a[3]=x", setup=A, end="echo ${#a[@]}", **NO),
        op("a+=(x)", 5, "a+=(x)", pre="a=()", end="echo ${#a[@]}", **NO),
        op("for over an array of 10", 5, 'for x in "${a[@]}"; do :; done', setup=A, inner=1, **NO),
        op("join an array", 3, 'IFS=,; x="${a[*]}"', setup=A, zsh="x=${(j:,:)a}", **NO),
        op("split a string", 3, 'IFS=, read -ra a <<< "$y"', setup="y=a,b,c,d,e,f", zsh="a=(${(s:,:)y})",
           end="echo ${#a[@]}", **NO),
        op("x=${h[key]}", 4, "x=${h[three]}", setup=H, **NO),
        op("h[$k]=x", 4, "h[$k]=x", setup=H + "k=three", end="echo ${h[three]}", **NO),
        op("keys of a hash", 3, 'for x in "${!h[@]}"; do :; done', setup=H,
           zsh='for x in "${(k)h[@]}"; do :; done', inner=1, end="echo ${#h[@]}", **NO),
        op("(( h[key]++ ))", 3, "(( h[three]++ ))", setup=H, pre="h[three]=0", end="echo ${h[three]}", **NO),
    ],
    "output": [
        op("echo a b c", 5, "echo a b c"),
        op("printf '%s\\n'", 5, "printf '%s\\n' \"$p\"", setup=P),
        op("printf, 3 fields", 4, "printf '%-10s %5d %x\\n' name 42 255"),
        op("printf '%s ' of 10", 3, f"printf '%s ' {W10}"),
        op("printf -v", 3, "printf -v x '%03d' 7", **NO),
        op("echo >/dev/null 2>&1", 4, "echo a >/dev/null 2>&1", end="echo $?"),
        op("echo >>file", 4, "echo a b c >>out", pre=": >out", end="/bin/cat out; : >out", inner=1),
        op("{ 3 echos; } >file", 3, "{ echo a; echo b; echo c; } >out", end="/bin/cat out", inner=1),
    ],
    "input": [
        op("while read, 1,000 lines", 5, "while read -r x; do :; done <lines", unroll=1, inner=1, end="echo"),
        op("while IFS=: read a b c", 5, "while IFS=: read -r x y z; do :; done <fields", unroll=1, inner=1, end="echo"),
        op("cat | while read, 1,000", 4, "/bin/cat lines | while read -r x; do :; done", unroll=1, inner=1,
           end="echo", waits=True),
        op("read << here-document", 3, "read -r x <<EOF\n$p and more\nEOF", setup=P, inner=1),
        op("read <<< string", 3, 'read -r x <<< "$p"', setup=P, inner=1, **NO),
        op("x=$(<file)", 3, "x=$(<short)", inner=1, **NO),
        op("1,000 lines to an array", 3, "mapfile -t a <lines", zsh='a=("${(@f)$(<lines)}")', unroll=1, inner=1,
           end="echo ${#a[@]}", **NO),
    ],
    "$( ) and pipelines": [
        op("$(echo a)", 5, "x=$(echo a)", inner=1, waits=True),
        op("$(f)", 5, "x=$(f)", setup="f() { echo a; }", inner=1, waits=True),
        op("$(external)", 5, "x=$(/usr/bin/basename /a/b)", inner=1, unroll=2, waits=True),
        op("$(echo | sed)", 5, "x=$(echo a b | /usr/bin/sed s/a/b/)", inner=1, unroll=2, waits=True),
        op("( cd dir; x=1 )", 3, "( cd /usr; x=1 )", inner=1, end="echo $?", waits=True),
        op("an external", 5, "/usr/bin/true", inner=1, unroll=2, end="echo $?", waits=True),
        op("an external, >file 2>&1", 5, "/bin/echo a >out 2>&1", inner=1, unroll=2, end="/bin/cat out", waits=True),
        op("cat <<EOF", 4, "/bin/cat <<EOF >out\n$p\nEOF", setup=P, inner=1, unroll=2, end="/bin/cat out", waits=True),
        op("f | external", 3, "f | /bin/cat", setup="f() { echo a; echo b; }", inner=1, unroll=2, waits=True),
        op("external | external", 4, "/bin/echo a b | /bin/cat", inner=1, unroll=2, waits=True),
        op("echo | read", 3, "echo a b | while read -r x; do :; done", inner=1, end="echo $?", unroll=2, waits=True),
        op("< <(echo)", 2, "read -r x < <(echo a)", inner=1, unroll=2, waits=True, **NO),
        op("external & wait", 2, "/usr/bin/true & wait", inner=1, unroll=2, end="echo $?", waits=True),
    ],
    "files": [
        slow("glob *, 1,000 files", 4, "set -- d1000/*", end="echo $#"),
        slow("glob */*/*.txt, 1,000", 3, "set -- tree/*/*/*.txt", end="echo $#"),
        slow("glob **/*.txt, 1,000", 2, "set -- tree/**/*.txt", end="echo $#",
             bash=("shopt -s globstar", "set -- tree/**/*.txt"), **NO),
        op("cd, twice", 3, "cd /usr; cd /tmp", end="echo $PWD", inner=1),
        op("(( $+commands[ls] ))", 3, "(( $+commands[ls] ))", end="echo $?", **ZSH),
        op("command -v", 3, "command -v ls >/dev/null", end="echo $?", inner=1),
    ],
    "long": [
        slow("parse 4,500 lines", 4, ". ./functions", end="fn_100 a b"),
        slow("parse 1,000 assignments", 4, ". ./assignments", end="echo $v999"),
        slow("parse a 1,000-line case", 2, ". ./cases", setup="v=none"),
        slow("append 10 KB", 4, "x=; for k in {1..1000}; do x+=0123456789; done", end="echo ${#x}",
             sh="x=; n=0; while [ $n -lt 1000 ]; do x=${x}0123456789; n=$((n+1)); done"),
        slow("bubble sort of 30", 2,
             "a=(\"${c[@]}\"); for ((m=${#a[@]}-1; m>0; m--)); do for ((n=0; n<m; n++)); do "
             "if (( a[n] > a[n+1] )); then t=${a[n]}; a[n]=${a[n+1]}; a[n+1]=$t; fi; done; done",
             setup=L30.replace("a=", "c="), zsh=(Z0 + L30.replace("a=", "c="),
             "a=(\"${c[@]}\"); for ((m=${#a[@]}-1; m>0; m--)); do for ((n=0; n<m; n++)); do "
             "if (( a[n] > a[n+1] )); then t=${a[n]}; a[n]=${a[n+1]}; a[n+1]=$t; fi; done; done"),
             end='echo "${a[@]}"', **NO),
        slow("count 1,000 words", 3, "h=(); for x in $w; do (( h[$x]++ )); done",
             setup="typeset -A h; w=$(/bin/cat repeated)", zsh="h=(); for x in ${=w}; do (( h[$x]++ )); done",
             end="echo ${#h[@]}", **NO),
    ],
}

# What operations.py --growth does not have. @N is the size.
S = "s=$(/bin/cat str@N); "
SU = "s=$(/bin/cat ustr@N); "
LA = "a=($(/bin/cat words@N)); "
ZLA = 'a=(${="$(/bin/cat words@N)"}); '
XY = "s=$(/bin/cat xyz@N); "
N3 = (100, 1000, 10000)


def more(name, body, setup="", end='echo "$x"', sizes=N3, **kinds):
    return grown(name, body, setup=setup, end=end, sizes=sizes, **kinds)


def arrays(name, body, zsh=None, end="echo ${#b[@]}", **kinds):
    return more(name, body, setup=LA, end=end, zsh=(ZLA, zsh or body), sh=None, **kinds)


GROW = [
    more("${#s}, UTF-8", "x=${#s}", SU, **NO),
    more("${s:N:1}, UTF-8", "x=${s: -3:1}", SU, **NO),
    more("each character, UTF-8", "for ((k=0; k<@N; k++)); do x=${s:$k:1}; done", SU, end="echo", **NO),
    more("${s//ß/ss}, UTF-8", "x=${s//ß/ss}", SU, end="echo ${#x}", **NO),
    more("${s##*é}, UTF-8", "x=${s##*é}", SU, end="echo ${#x}", **NO),
    more("${s%%[é]*}, UTF-8", "x=${s%%[@]*}", SU, end="echo ${#x}", **NO),
    more("upper case, UTF-8", "x=${s^^}", SU, zsh="x=${(U)s}", end="echo ${#x}", **NO),
    more("${s##*[0-9]}", "x=${s##*[0-9]}", S, end="echo ${#x}"),
    more("${s%%[0-9]*}", "x=${s%%[0-9]*}", S, end="echo ${#x}"),
    more("${s#*[@]}, none", "x=${s#*[@]}", S, end="echo ${#x}"),
    more("${s%[@]*}, none", "x=${s%[@]*}", S, end="echo ${#x}"),
    more("${s##*[@]*}, none", "x=${s##*[@]*x}", S, end="echo ${#x}"),
    more("${s//[a-z]/x}", "x=${s//[a-z]/x}", S, end="echo ${#x}", **NO),
    more("${s//a*b/x}, none", "x=${s//d*@/x}", S, end="echo ${#x}", **NO),
    more("${s//[@]/}, none", "x=${s//[@]/}", S, end="echo ${#x}", **NO),
    more("${s//(a|b)/}", "x=${s//@(a|b)/}", "shopt -s extglob; " + XY, end="echo ${#x}", sh=None,
         zsh=(XY, "x=${s//(a|b)/}")),
    more("${s//(#m)[ab]/$MATCH}", "x=${s//(#m)[ab]/$MATCH}", "setopt extendedglob; " + XY, end="echo ${#x}", **ZSH),
    more("${(S)s//(a|b)/}", "x=${(S)s//(a|b)/}", XY, end="echo ${#x}", **ZSH),
    more("${s%(q|r)}, none", "x=${s%@(q|r)}", "shopt -s extglob; " + XY, end="echo ${#x}", sh=None,
         zsh=(XY, "x=${s%(q|r)}")),
    more("declare -p a", "declare -p a >/dev/null", LA, end="echo", zsh=(ZLA, "typeset -p a >/dev/null"), sh=None),
    more("declare -p h", "declare -p h >/dev/null", "typeset -A h; for i in {1..@N}; do h[k$i]=word$i; done",
         end="echo", **NO),
    more("set, N variables", "set >/dev/null", ". ./variables@N", end="echo"),
    more("${s/%z/}", "x=${s/%z/}", S, end="echo ${#x}", zsh="x=${s/%z/}", **NO),
    more("[[ $s == *a*b*c ]]", "[[ $s == *a*r*@ ]]", S, end="echo $?", sizes=N3[:2], **NO),
    more("case *[!a-z]*", "case $s in *[@]*) x=1;; *) x=2;; esac", S),
    more("[[ $s =~ ^a.*b$ ]]", "[[ $s =~ ^usr.*7/.*z$ ]]", S, end="echo $?", **NO),
    more("[[ $s == $t ]]", '[[ $s == "$t" ]]', S + "t=$s", end="echo $?", **NO),
    more('[ "$s" = "$t" ]', '[ "$s" = "$t" ]', S + "t=$s", end="echo $?"),
    more("$'quoted' ${s@Q}", "x=${s@Q}", S, zsh="x=${(qq)s}", end="echo ${#x}", **NO),
    more("printf %q", "printf %q \"$s\"", S, end="echo", **NO),
    more("printf -v x %s", "printf -v x '%s,' $w", "w=$(/bin/cat words@N)", zsh="printf -v x '%s,' ${=w}",
         end="echo ${#x}", **NO),
    more("echo $s | read", "read -r x <<EOF\n$s\nEOF", S, end="echo ${#x}"),
    more("IFS=/ split of $s", "set -- $s", S + "IFS=/", zsh="set -- ${(s:/:)s}", end="echo $1", bash="set -- $s"),
    more("read -ra, one line", "read -ra a <words@N", zsh="read -rA a <words@N", end="echo ${#a[@]}", **NO),
    more("read of N short lines", "while IFS=, read -r x y; do :; done <lines@N", end="echo"),
    more("mapfile of N", "mapfile -t a <lines@N", zsh='a=("${(@f)$(<lines@N)}")', end="echo ${#a[@]}", **NO),
    more("$(printf) of N lines", "x=$(printf '%s\\n' $w)", "w=$(/bin/cat words@N)",
         zsh="x=$(printf '%s\\n' ${=w})", end="echo ${#x}"),
    more("$(f) that echoes N times", "x=$(f)", "f() { n=0; while [ $n -lt @N ]; do echo a; n=$((n+1)); done; }",
         end="echo ${#x}"),
    arrays("a+=(b c d)", "b=(); for x in \"${a[@]}\"; do b+=($x c d); done"),
    arrays("a=(\"${a[@]}\" x), 100 times",
           'b=("${a[@]}"); for k in 1 2 3 4 5 6 7 8 9 10; do b=("${b[@]}" x); done'),
    arrays("unset a[i], all", 'b=("${a[@]}"); for ((k=0; k<@N; k++)); do unset "b[$k]"; done',
           zsh='b=("${a[@]}"); while (( $#b )); do b[-1]=(); done'),
    arrays("${a[@]//x/y}", 'b=("${a[@]//o/0}")'),
    arrays("${a[-1]}", "x=${a[-1]}", end="echo $x"),
    arrays("x in \"${a[*]}\"", '[[ " ${a[*]} " == *" none "* ]]', end="echo $?"),
    arrays("${a[@]:n:10}, last", 'b=("${a[@]: -10}")'),
    arrays("array through a function", 'f() { local b=("$@"); x=${#b[@]}; }; f "${a[@]}"', end="echo $x"),
    more("${(o)a}", "b=(${(o)a})", ZLA, end="echo ${#b}", **ZSH),
    more("${(on)a}", "b=(${(on)a})", ZLA, end="echo ${#b}", **ZSH),
    more("${a:#w*7}", "b=(${a:#w*7})", ZLA, end="echo ${#b}", **ZSH),
    more("${a[(r)x]}, ${a[(I)x]}", "x=${a[(I)none]}", ZLA, **ZSH),
    more("${a:|b}", "c=(${a:|b})", ZLA + "b=($a)", end="echo ${#c}", **ZSH),
    more("${(f)s}", "a=(${(f)s})", 's=$(</dev/null; /bin/cat lines@N)', end="echo ${#a}", **ZSH),
    more("${(j:,:)${(s: :)w}}", "x=${(j:,:)${(s: :)w}}", "w=$(/bin/cat words@N)", end="echo ${#x}", **ZSH),
    more("sum an array", "n=0; for x in $w; do n=$((n+${#x})); done", "w=$(/bin/cat words@N)",
         zsh="n=0; for x in ${=w}; do n=$((n+${#x})); done", end="echo $n"),
    more("count words in a hash", "h=(); for x in $w; do (( h[$x]++ )); done",
         "typeset -A h; w=$(/bin/cat words@N)", zsh="h=(); for x in ${=w}; do (( h[$x]++ )); done",
         end="echo ${#h[@]}", **NO),
    more("unset h[k], all", "for k in {1..@N}; do h[k$k]=x; done; for k in {1..@N}; do unset \"h[k$k]\"; done",
         "typeset -A h", end="echo ${#h[@]}", **NO),
    more("a hash by h+=", "h=(); for k in {1..@N}; do h+=([k$k]=x); done", "typeset -A h", end="echo ${#h[@]}", **NO),
    more("copy a hash", "g=(); for k in \"${!h[@]}\"; do g[$k]=${h[$k]}; done",
         "typeset -A h g; for i in {1..@N}; do h[k$i]=x; done",
         zsh="g=(\"${(@kv)h}\")", end="echo ${#g[@]}", **NO),
    more("glob *[0-9].txt", "set -- d@N/*[0-9].txt", end="echo $#"),
    more("glob */ among files", "for x in d@N/*/; do :; done", "", zsh="for x in d@N/*(/N); do :; done",
         end="echo"),
    more("rm-like loop: [ -f ] per file", "for x in d@N/*; do [ -f \"$x\" ] && n=$x; done", end="echo $n"),
    more("N locals in a function", "f", "f() { for k in {1..@N}; do local v$k=1; done; }", end="echo", **NO),
    more("a case of N branches", ". ./cases@N; f none", end="echo $x"),
    more("run a case of N", "f none", ". ./cases@N"),
    more("if/elif of N", "g none", ". ./elifs@N"),
    more("a here-document of N lines", ". ./here@N", end="echo ${#x}", sizes=N3[:2]),
    more("one line, N commands", ". ./oneline@N", end="echo $v9"),
    more("nested quotes $(..)", ". ./nested@N", end="echo ${#x}"),
    more("N comments", ". ./comments@N", end="echo"),
    more("a=(N words) in a file", ". ./array@N", end="echo ${#a[@]}", **NO),
    more("an alias among N", "eval al5", ". ./aliases@N", end="echo $x"),
    more("(( expression )) of N terms", "x=$(( $e ))", "e=$(/bin/cat terms@N)"),
    more("N exports, an external", "/usr/bin/true", ". ./exports@N", end="echo"),
    more("append in a function's local", "f", "f() { local s=; for k in {1..@N}; do s+=abc; done; x=${#s}; }", **NO),
    more("a[$i]+=c on one element", "a=(); for k in {1..@N}; do a[1]+=abc; done", end="echo ${#a[1]}", **NO),
    more("h[k]+=c on one element", "h=(); for k in {1..@N}; do h[k]+=abc; done", "typeset -A h",
         end="echo ${#h[k]}", **NO),
    more("x=\"$x$c\"", "x=; for k in {1..@N}; do x=\"$x$k\"; done", end="echo ${#x}", **NO),
    more("x=$x$'\\n'$c", "x=; for k in {1..@N}; do x=$x$'\\n'$k; done", end="echo ${#x}", **NO),
]


def prepare(folder: Path, growth: bool) -> None:
    operations.prepare(folder, growth)

    def put(name, text):
        (folder / name).write_text(text)

    put("ten", operations.assignments(10))
    put("str100", operations.string(100))
    put("repeated", " ".join(f"w{i * 7919 % 97}" for i in range(1000)) + "\n")
    put("cases", "case $v in\n" + "".join(f"  opt{i}|--opt{i}=*) x=${{v#--opt{i}=}} ;;\n" for i in range(999))
        + "  *) x=other ;;\nesac\n")
    put("comments", "# A comment as they are written above functions, about seventy characters.\n" * 2000 + "x=1\n")
    if not growth:
        return
    for n in N3:
        unit = "Größe/über/naïve/"
        put(f"ustr{n}", (unit * (n // len(unit) + 1))[:n - 1] + "z")
        put(f"cases{n}", "f() {\ncase $1 in\n" + "".join(f"  opt{i}|--o{i}=*) x={i} ;;\n" for i in range(n))
            + "  *) x=other ;;\nesac\n}\n")
        put(f"elifs{n}", 'g() {\nif [ "$1" = a ]; then x=a\n'
            + "".join(f'elif [ "$1" = a{i} ]; then x={i}\n' for i in range(min(n, 1000))) + "else x=z\nfi\n}\n")
        put(f"here{n}", "read -r x <<EOF\n" + "a line of $HOME text\n" * n + "EOF\n")
        put(f"oneline{n}", "; ".join(f"v{i % 100}=b{i}" for i in range(n)) + "\n")
        put(f"nested{n}", 'x="' + "a $(echo \"b\") " * (n // 10) + '"\n')
        put(f"comments{n}", "# a comment line of some length, as in a script\n" * n)
        put(f"array{n}", "a=(\n" + "".join(f"  'item {i}'\n" for i in range(n)) + ")\n")
        put(f"aliases{n}", "".join(f"alias al{i}='x={i}'\n" for i in range(n)))
        put(f"xyz{n}", ("xyzab" * (n // 5 + 1))[:n])
        put(f"variables{n}", "".join(f"v{i}=word{i}\n" for i in range(n)))
        put(f"terms{n}", "+".join(str(i % 10) for i in range(n)))
        put(f"exports{n}", "".join(f"export e{i}=value\n" for i in range(min(n, 3000))))


# --- one run --------------------------------------------------------------------

class Broken(Exception):
    pass


class timebase(ctypes.Structure):
    _fields_ = [("numerator", ctypes.c_uint32), ("denominator", ctypes.c_uint32)]


def tick() -> float:
    base = timebase()
    LIBC.mach_timebase_info(ctypes.byref(base))
    return base.numerator / base.denominator


TICK = tick() if sys.platform == "darwin" else 1.0


class cost:
    """Of a shell so far: instructions, CPU ns, wall ns, system calls."""
    __slots__ = ("instructions", "cpu", "wall", "calls")

    def __init__(self, instructions, cpu, wall, calls):
        self.instructions, self.cpu, self.wall, self.calls = instructions, cpu, wall, calls

    def less(self, other, turns=1):
        return cost(*((getattr(self, n) - getattr(other, n)) / turns for n in self.__slots__))


def alive(pid: int, wall: float) -> cost:
    info = rusage_info()
    if LIBC.proc_pid_rusage(pid, 4, ctypes.byref(info)) != 0:
        raise Broken("it ended early")
    task = (ctypes.c_int32 * 24)()
    LIBC.proc_pidinfo(pid, 4, ctypes.c_uint64(0), ctypes.byref(task), ctypes.sizeof(task))
    return cost(info.instructions, (info.user + info.system) * TICK, wall * 1e9, task[19])


def run(argv, script: Path, env, cwd, out: Path, timeout=20.0):
    """(cost, output). Raises Broken for an error on stderr, a timeout, too much output."""
    with open(out, "wb") as sink:
        begin = time.perf_counter()
        child = subprocess.Popen(argv + [str(script)], env=env, cwd=cwd, stdin=subprocess.PIPE, stdout=sink,
                                 stderr=subprocess.PIPE, start_new_session=True)
        try:
            said, end = b"", begin + timeout
            while not said.endswith(b"READY\n"):
                left = end - time.perf_counter()
                if left <= 0 or not select.select([child.stderr], [], [], left)[0]:
                    raise Broken(f"no answer in {timeout:.0f} s")
                part = os.read(child.stderr.fileno(), 65536)
                if not part or len(said) > CAP:
                    raise Broken(said[-200:].decode(errors="replace") or "it ended early")
                said += part
            got = alive(child.pid, time.perf_counter() - begin)
            if said != b"READY\n":
                raise Broken(said[-200:].decode(errors="replace"))
            child.stdin.close()
            child.wait(5)
        except BaseException:
            memory_guard.kill_session(child.pid)
            raise
        finally:
            if child.poll() is None:
                child.kill()
            child.wait()
            child.stderr.close()
            if not child.stdin.closed:
                child.stdin.close()
    if out.stat().st_size > CAP:
        raise Broken("too much output")
    return got, out.read_bytes()


# --- the table ------------------------------------------------------------------

class bench:
    def __init__(self, args, folder: Path):
        self.args, self.folder = args, folder
        self.env = {"PATH": "/usr/bin:/bin", "HOME": str(folder / "home"), "LANG": "en_US.UTF-8",
                    "TMPDIR": str(folder)}
        lesh = str(Path(args.shell).resolve())
        self.lesh = {"sh": [lesh, "--emulate", "sh"], "bash": [lesh, "--emulate", "bash"], "zsh": [lesh]}
        if args.ref:
            ref = str(Path(args.ref).resolve())
            self.others = {k: [ref] + v[1:] for k, v in self.lesh.items()}
        else:
            self.others = OTHERS
        self.loop = {}

    def once(self, argv, operation, kind, turns):
        own = threading.get_ident()
        script = self.folder / f"script.{own}"
        script.write_text(operation.script(kind, turns) + WAIT)
        work = self.folder / f"work.{own}"
        if not work.exists():  # what an operation writes is in the folder it runs in
            work.mkdir()
            for one in (self.folder / "work").iterdir():
                (work / one.name).symlink_to(one)
        return run(argv, script, self.env, work, self.folder / f"output.{own}", self.args.timeout)

    def loop_of(self, argv, kind) -> cost:
        """One turn of the innermost loop, without what is in it."""
        key = tuple(argv)
        if key not in self.loop:
            each = []
            for unroll in (1, 10):
                o = op("", 1, ":", end="", unroll=unroll)
                few, many = self.once(argv, o, kind, 1)[0], self.once(argv, o, kind, 300)[0]
                each.append(many.less(few, 299 * 10))  # with `unroll` times `:`
            one, ten = each
            loop = one.less(ten.less(one, 9))
            loop.wall = loop.cpu  # the clock on the wall is too coarse for this
            self.loop[key] = loop
        return self.loop[key]

    def turns(self, argv, operation, kind, few: cost, out=b"", least=4) -> int:
        """So many that the run is some milliseconds longer than one with a single turn."""
        second = self.once(argv, operation, kind, 2)[0].less(few)
        clock = second.wall if operation.waits else second.cpu
        most = min(30 if operation.waits else 27000, CAP // 2 // (len(out) + 1))
        wanted = 1 + int(self.args.ms * 1e6 / max(clock, 1000))
        return operations.rounded(max(least, min(most, wanted)))

    def pair(self, operation, kind):
        """[(cost of a turn per round)] of lesh and of the other, and whether they said the same."""
        sides, said, counts, first = [], [], [], []
        shells = (self.lesh[kind], self.others[kind])
        for argv in shells:
            few, out = self.once(argv, operation, kind, 1)
            said.append(out)
            first.append([few])
            counts.append(self.turns(argv, operation, kind, few, out))
            sides.append([])
        if said[0] != said[1]:
            raise Broken(f"lesh said {said[0][-60:]!r}, {NAMES[kind]} {said[1][-60:]!r}")
        runs = ([], [])
        for turn in range(self.args.rounds):
            for which, argv in enumerate(shells):
                if turn:
                    first[which].append(self.once(argv, operation, kind, 1)[0])
                runs[which].append(self.once(argv, operation, kind, counts[which])[0])
        for which, argv in enumerate(shells):
            # The lowest short run for all: one that was disturbed would make the
            # shell look faster than it is.
            few = cost(*(min(getattr(c, n) for c in first[which]) for n in cost.__slots__))
            loop = self.loop_of(argv, kind)
            for many in runs[which]:
                each = many.less(few, (counts[which] - 1) * operation.per_turn)
                sides[which].append(each.less(cost(*(getattr(loop, n) / operation.unroll for n in cost.__slots__))))
        return sides


def least(rounds, name):
    return max(min(getattr(c, name) for c in rounds), 0.0)


def ns(v):
    return f"{v / 1e6:.3g} ms" if v >= 1e6 else f"{v / 1e3:.3g} us" if v >= 1e3 else f"{v:.0f} ns"


def big(v):
    return f"{v / 1e6:.3g}M" if v >= 1e6 else f"{v / 1e3:.3g}k" if v >= 1e3 else f"{v:.0f}"


def compared(b, operation, kinds):
    """The rows of every pair that has the operation: (ratio, sure, kind, lesh's rounds, the other's)."""
    rows, broken = [], []
    for kind in kinds:
        if operation.script(kind, 1) is None:
            continue
        memory_guard.case(f"{operation.name} ({kind})")
        try:
            new, old = b.pair(operation, kind)
        except Broken as why:
            broken.append((kind, str(why).strip().replace("\n", " ")[-150:]))
            continue
        # A shell that starts nothing for it on either side is asked for its instructions.
        timed = operation.waits and max(least(new, "wall"), least(old, "wall")) > 100_000
        field = "wall" if timed else "instructions"
        ratio = least(new, field) / max(least(old, field), 1.0)
        behind = [getattr(n, field) > getattr(o, field) for n, o in zip(new, old)]
        rows.append((ratio, all(behind) or not any(behind), kind, new, old, timed))
    return rows, broken


def table(b, args, kinds, wanted):
    begin = time.time()
    done, broken = [], []
    chosen = [(group, o) for group, ops in GROUPS.items() for o in ops
              if wanted.search(o.name) or wanted.search(group)]
    for kind in kinds:
        b.loop_of(b.lesh[kind], kind), b.loop_of(b.others[kind], kind)
    # Instructions do not depend on what else runs. What is timed runs alone.
    with ThreadPoolExecutor(args.jobs) as pool:
        got = {id(o): pool.submit(compared, b, o, kinds) for _, o in chosen if not o.waits}
        got = {key: one.result() for key, one in got.items()}
    for group, o in chosen:
        rows, bad = got[id(o)] if id(o) in got else compared(b, o, kinds)
        broken += [(o.name, *why) for why in bad]
        if rows:
            done.append((max(rows, key=lambda r: r[0]), group, o, rows))
    done.sort(key=lambda r: -r[0][0])
    other = "other" if args.ref else "fastest"
    print(f"{'operation':28}{'often':>6} {'against':8}{'ratio':>7}  {'instructions':>17}  {'cpu or wall':>19}"
          f"  {'calls':>11}  other pairs")
    for (ratio, sure, kind, new, old, timed), group, o, rows in done:
        clock = "wall" if o.waits else "cpu"
        rest = " ".join(f"{NAMES[r[2]]} {r[0]:.2f}" for r in rows if r[2] != kind)
        print(f"{o.name:28}{o.often:6} {NAMES[kind]:8}{ratio:7.2f}{'w' if timed else ' '}"
              f" {big(least(new, 'instructions')):>8} {big(least(old, 'instructions')):>8}"
              f"  {ns(least(new, clock)):>9} {ns(least(old, clock)):>9}"
              f"  {least(new, 'calls'):5.4g} {least(old, 'calls'):5.4g}  {rest}{'' if sure else '  UNSURE'}")
    print(f"\n{'group':24}{'rows':>5}{'slower':>8}{'median':>8}   lesh is furthest ahead in")
    for group in GROUPS:
        mine = [r for r in done if r[1] == group]
        if not mine:
            continue
        ratios = sorted(r[0][0] for r in mine)
        slower = sum(r[0][0] > 1.03 and r[0][1] for r in mine)
        best = ", ".join(f"{r[2].name} ({r[0][0]:.2f})" for r in mine[:-4:-1])
        print(f"{group:24}{len(mine):5}{slower:8}{ratios[len(ratios) // 2]:8.2f}   {best}")
    if broken:
        print("\nno measurement, the answers differ or one failed:")
        for name, kind, why in broken:
            print(f"  {name:28}{NAMES[kind]:6}{why}")
    print(f"\n{len(done)} operations, {time.time() - begin:.0f} s")


STARTS = re.compile(r"/bin/|\$\([^<(]|\( x")  # a process, in one of the shells


def growth(b, args, kinds, wanted):
    print(f"{'operation':32}{'pair':5}{'shell':6}" + "".join(f"{n:>10}" for n in N3) + "   power   ratio")
    flagged = []
    for name, sizes, at in GROW + (operations.GROW if args.all else []):
        sizes = [n for n in sizes if n in N3]
        if not wanted.search(name):
            continue
        for kind in kinds:
            if at(100).script(kind, 1) is None:
                continue
            table = ([], [])
            try:
                for n in sizes:
                    memory_guard.case(f"{name} at {n} ({kind})")
                    o = at(n)
                    o.waits = STARTS.search(o.script(kind, 1).split("\n", 1)[1]) is not None
                    said = []
                    for which, argv in enumerate((b.lesh[kind], b.others[kind])):
                        few, out = b.once(argv, o, kind, 1)
                        said.append(out)
                        turns = b.turns(argv, o, kind, few, out, 2)
                        field = "wall" if o.waits else "instructions"
                        by = operator.attrgetter(field)
                        again = 4 if o.waits else 1  # a time is disturbed more easily than a count
                        few = min(few, *(b.once(argv, o, kind, 1)[0] for _ in range(again)), key=by)
                        many = min((b.once(argv, o, kind, turns)[0] for _ in range(again + 1)), key=by)
                        table[which].append(many.less(few, turns - 1))
                    if said[0] != said[1]:
                        raise Broken(f"at {n} lesh said {said[0][-50:]!r}, {NAMES[kind]} {said[1][-50:]!r}")
            except Broken as why:
                print(f"{name:32}{kind:5}  {str(why).strip()[-170:]}", flush=True)
                if len(table[0]) == 0:
                    continue
            sizes_of = [[max(getattr(c, field), 500.0) for c in side] for side in table]
            power = [math.log10(v[-1] / v[-2]) if len(v) > 1 else 0 for v in sizes_of]
            full = min(len(v) for v in sizes_of)
            ratio = sizes_of[0][full - 1] / sizes_of[1][full - 1] if full else 0
            mark = " <<" if ratio > 1.2 or (power[0] > 1.3 and power[0] > power[1] + 0.2) else ""
            show = ns if field == "wall" else big
            for which, v in enumerate(sizes_of):
                print(f"{name if not which else '':32}{kind if not which else '':5}{('lesh', NAMES[kind])[which]:6}"
                      + "".join(f"{show(c):>10}" for c in v) + "          " * (3 - len(v))
                      + f"{power[which]:8.2f}" + (f"{ratio:8.2f}{mark}" if not which else ""), flush=True)
            if mark:
                flagged.append((ratio, power[0], name, kind))
    print("\nbehind, or growing faster than the other shell:")
    for ratio, power, name, kind in sorted(flagged, reverse=True):
        print(f"  {name:32}{NAMES[kind]:6}{ratio:8.2f}  power {power:.2f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--shell", default=str(ROOT / "build/release/lesh"))
    parser.add_argument("--ref", help="another lesh, in place of dash, bash and zsh")
    parser.add_argument("--only", default="", help="a regular expression on names and groups")
    parser.add_argument("--pair", default=",".join(KINDS), help="of sh, bash, zsh")
    parser.add_argument("--rounds", type=int, default=2)
    parser.add_argument("--ms", type=float, default=4, help="how long one run is")
    parser.add_argument("--jobs", type=int, default=4, help="how many at a time of what starts no process")
    parser.add_argument("--timeout", type=float, default=20)
    parser.add_argument("--growth", action="store_true")
    parser.add_argument("--all", action="store_true", help="with --growth: those of operations.py as well")
    parser.add_argument("--script", help="print the script of one operation and stop")
    args = parser.parse_args()
    if platform.system() != "Darwin":
        sys.exit("instructions and system calls of a live process are read the macOS way only")
    if not Path(args.shell).exists():
        sys.exit(f"no {args.shell}: cmake --preset release && cmake --build --preset release -j8")
    kinds = args.pair.split(",")
    if args.script:
        for o in [o for ops in GROUPS.values() for o in ops] + [at(100) for _, _, at in GROW]:
            if o.name == args.script:
                for kind in kinds:
                    print(f"# {kind}\n{o.script(kind, 3)}")
        return
    memory_guard.start()
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    signal.signal(signal.SIGINT, signal.default_int_handler)
    operations.cap_processes()
    # Not TMPDIR: it may be /tmp, which is a link and shared.
    room = subprocess.run(["getconf", "DARWIN_USER_TEMP_DIR"], capture_output=True, text=True).stdout.strip()
    with tempfile.TemporaryDirectory(prefix="compare.", dir=room or None) as made:
        folder = Path(made)
        (folder / "work").mkdir()
        (folder / "home").mkdir()
        prepare(folder / "work", args.growth)
        (growth if args.growth else table)(bench(args, folder), args, kinds, re.compile(args.only))


if __name__ == "__main__":
    main()
