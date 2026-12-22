# Never-fork regression net, bash preset: ported from ksh93u+m's tests/*.sh
# (docs/research/ksh93-tests-for-never-fork.md, #427). These are asserted against
# bash because dash has no `pipefail` (I23), because the diagnostics on stderr
# differ by shell while stdout does not (G04, J01), or because lesh answers as
# bash does (I08). Each case's comment gives its ID, the ksh file:line and the
# phase of #331 it guards.


# ---- I. Traps, signals, exit status, options ----

# I23: ksh signal.sh:513-525; phase 1,9
--- I23
set -o pipefail 2>/dev/null
foobar() { i=0; while [ $i -lt 10000 ]; do echo abcdefghijklmnopqrstuvwxyz; i=$((i+1)); done | head >/dev/null; }
foobar; echo ok


# ---- G. File descriptors and redirections ----

# G04: ksh io.sh:1077-1084; phase 4
--- G04
# stdout only: the diagnostic text differs by shell
exec 9>&1; exec 9>&-; v=$( { exec 9>&1; } ); { echo test >&9; } 2>/dev/null || echo failed


# ---- J. Jobs and process identity ----

# J01: ksh builtins.sh:478-488; phase 4,5
--- J01
# stdout only: the order of the stderr line differs by shell
false & pid1=$!
pid2=$(wait $pid1 2>/dev/null; echo "sub=$?" >&2; sleep 0 & echo $!) 2>/dev/null
wait $pid1; echo "parent=$?"; wait $pid2 2>/dev/null; echo "subjob=$?"


# ---- R. #331 phase 5: externals and pipelines spawned from the layer ----

# R01: phase 5 (pipefail, which dash has not, on a pipeline spawned from the layer)
--- R01
f() { :; }
x=$(f; /usr/bin/false | /usr/bin/true; echo $?; set -o pipefail; /usr/bin/false | /usr/bin/true; echo $?); echo "[$x]"
x=$(set -e -o pipefail; echo a; /usr/bin/false | cat; echo no); echo "[$x] $?"


# ---- S. #331 phase 6: a `( )` in a script runs in a layer ----

# S01: phase 6 (pipefail and arrays in a layered `( )`)
--- S01
a=(1 2 3); (a[1]=8; a+=(9); echo ${#a[@]} ${a[1]}; /usr/bin/false | /usr/bin/true; echo $?; set -o pipefail; /usr/bin/false | /usr/bin/true; echo $?); echo ${#a[@]} ${a[1]}
(set -e -o pipefail; echo x; /usr/bin/false | cat; echo no); echo "st=$?"

# T05: a file test of fd 1 asks about the capture, however the operand names
# it - expanded, relative, extra slashes (#432). fd 1 a file, so a pipe tells.
--- T05
T=$PWD; f=/dev/stdout
{
x=$([ -p "$f" ] && echo pipe; :); echo "1 [$x]"
x=$(cd /dev; [ -p stdout ] && echo pipe; :); echo "2 [$x]"
x=$(cd /; [ -f dev/fd/1 ] && echo file; :); echo "3 [$x]"
x=$([ -p //dev/stdout ] && echo pipe; :); echo "4 [$x]"
x=$(cd /dev; test -p stdout); echo "5 $?"
} >"$T/o"; cat "$T/o"; rm -f "$T/o"

# T06: a redirection that opens fd 1 by another name writes the capture,
# however the expanded target spells it; in ( ) fd 1 is the real one (#440).
--- T06
T=$PWD; f=/dev/stdout; g() { echo 7 >"$f"; }
{
x=$(cd /; y=1; echo 1 >dev/stdout); echo "1 [$x]"
x=$(y=1; echo 2 >"$f"); echo "2 [$x]"
x=$(y=1; echo 3 >//dev/stdout; echo 3b >/dev/./fd/1); echo "3 [$x]"
x=$(y=1; echo 4 >>"$f"; echo 4b >|"$f"); echo "4 [$x]"
x=$(y=1; exec >"$f"; echo 5); echo "5 [$x]"
x=$(y=1; echo 6 3>"$f" >&3); echo "6 [$x]"
x=$(g); echo "7 [$x]"
x=$(cd /dev; y=1; echo 8 >stdout); echo "8 [$x]"
(y=1; echo 9 >"$f")
} >"$T/o"; cat "$T/o"; rm -f "$T/o"
