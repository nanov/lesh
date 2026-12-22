# Never-fork regression net, lesh preset against zsh: arrays, RANDOM, options and
# traps that a `( )` or `$( )` body must hand back. Ported from ksh93u+m's
# tests/*.sh (docs/research/ksh93-tests-for-never-fork.md, #427). Each case's
# comment gives its ID, the ksh file:line and the phase of #331 it guards.


# ---- A. Variables, arrays, attributes, environment ----

# A04: ksh arrays.sh:288-306; phase 5
--- A04
x=(1 2 3); (x[2]=8; x+=(9); echo ${#x[@]} $x[2]); echo ${#x[@]} $x[2]

# A05: ksh arrays.sh:297-306; phase 5
--- A05
typeset -A x; x=(one 1 two 2); (x[two]=8; x[four]=4; echo ${#x}); echo ${#x} $x[two]

# A06: ksh arrays.sh:690-712; phase 5
--- A06
unset foo; (typeset -a foo=(1 2 3)); echo ${+foo}
(typeset -A foo; foo=(a b)); echo ${+foo}

# A07: ksh arrays.sh:228-236; phase 4
--- A07
: $(list=(foo bar)); echo ${#list}
list=(foo bar bam); (list=(one two three four)); echo $list[2]

# A08: ksh arrays.sh:1087-1092; phase 5
--- A08
typeset -a a; a=(1 2 3); (typeset -A b; b=(k v); a=(x)); echo ${(t)a} $a

# A15: ksh variables.sh:229-232; phase 5
--- A15
typeset -i x=3; y=1/0; ( x=y ) 2>/dev/null && echo assigned || echo refused; echo $x

# A18: ksh arrays2.sh:330-348; phase 5
--- A18
typeset -A a; a=(k1 v1 k2 v2); (unset 'a[k1]'; echo ${#a}); echo ${#a} $a[k1]


# ---- C. Special variables ----

# C07: ksh variables.sh:118-127; phase 4
--- C07
RANDOM=456; a="$RANDOM $RANDOM"; RANDOM=456; : $(: $RANDOM $RANDOM); b="$RANDOM $RANDOM"; [ "$a" = "$b" ] && echo same

# C08: ksh variables.sh:88-95 (zsh semantics: no reseed); phase 4,5
--- C08
RANDOM=7; a=$(echo $RANDOM); b=$RANDOM; [ $a = $b ] && echo same || echo differ


# ---- G. File descriptors and redirections ----

# G09: ksh subshell.sh:1533-1542; phase 4
--- G09
got=$(
for i in a b c
do read A; printf %s "$A"; X=$(<&-)
done <<EOF
y
y
y
EOF
); echo $got

# G26: ksh io.sh:536-538; phase 5
--- G26
n=$(exec {n}</dev/null; echo $n); [ -r /dev/fd/$n ] && echo open || echo closed


# ---- I. Traps, signals, exit status, options ----

# I11: ksh basic.sh:831-838; phase 4,5
--- I11
# lesh has no DEBUG trap (`trap ':' DEBUG` fails): the status half is kept, stderr and
# the final status of `trap - DEBUG` are not asserted
exec 2>/dev/null
trap ':' DEBUG; (exit 123); echo $?; r=$(exit 123); echo $?; trap - DEBUG; :

# I13: ksh subshell.sh:1116-1121; phase 4,5
--- I13
e1=$( (f() { return 267; }; f); echo $? ); e2=$( (ulimit -t unlimited; f() { return 267; }; f); echo $? ); echo $e1 $e2

# I24: ksh options.sh:384-389; phase 4,5
--- I24
( set -o pipefail; false | true; echo $? ); false | true; echo $?
(set -e); false; echo still; (set -u); echo "[$nosuch]"; (set -f); echo /bi?

# I26: ksh options.sh:613-616 (#121); phase 1,5
--- I26
set -e -o pipefail; (exit 3) | true; echo "still here"

# I30: ksh functions.sh:1146-1158 (zsh: function-scoped EXIT trap); phase 4
--- I30
A() { trap 'echo TRAP A' EXIT; }; B() { trap 'echo TRAP B' EXIT; A; }; x=$(B); echo $x

# I31: ksh options.sh:595-608; phase 4,5
--- I31
set -o ignorebraces; echo $(echo {a,b}) $( (echo {a,b}) ) `echo {a,b}`


# ---- M. Nesting, here-documents, eval, scripts ----

# M05: ksh subshell.sh:548-551; phase 4
--- M05
x="$(sed 's/^/Hello /' <(echo Fred | sort))"; echo $x
for i in 1 2; do echo "$(cat <(echo n$i))"; done


# ---- P. #331 phase 3: a `$( )` of shell code runs in a layer, no fork ----

# P01: phase 3
--- P01
x=$(print -r -- a; [[ b == b ]] && print m; repeat 2 print -n r; echo); echo $x
x=$(typeset -i n=3+4; local -a arr=(1 2); arr+=(3); echo $n $#arr); echo "$x [${n-u}] [${arr-u}]"
x=$(set -A arr a b; echo $arr[2]); echo "$x [${arr-u}]"

# P02: phase 3
--- P02
x=$(read -r a b <<< "1 2"; print -r -- "$b$a"); echo "[$x] [${a-u}]"
{ x=$(print -n one; print two >&2; print three); } 2>/dev/null; echo "[$x]"
x=$(for ((i = 0; i < 3; i++)); do print -n $i; done); echo "$x [${i-u}]"

# P03: phase 3
--- P03
v='$(echo run)'; x=$(print -r -- ${(e)v}); echo "[$x]"
x=$( (x=1; print in-$x); print out-${x-u} ); echo $x

# P04: phase 3
--- P04
x=$(cd /; print -r -- $PWD; cd /tmp; dirs -c 2>/dev/null; print -r -- ${PWD:t}); echo $x; [[ $PWD != / ]] && echo back



# ---- Q. #331 phase 4: functions, eval and dot in the layer; the lazy fork ----

# Q01: phase 4
--- Q01
f() { local -a arr=(1 2); arr+=($1); print -r -- $#arr; g=1 }
x=$(f a); echo "[$x] [${g-u}]"
x=$(eval 'typeset -i n=2*3; print $n'); echo "[$x] [${n-u}]"
x=$(h() { print def }; h); echo "[$x]"; (( $+functions[h] )) || echo no-h

# Q02: phase 4
--- Q02
f() { : }
x=$(a=1; print pre; f; ls -d /; print "post $a"); echo "[$x] [${a-u}]"
x=$(print -n a; print b | tr b B; print c); echo "[$x]"
x=$(print a; [[ -t 1 ]] && print tty || print pipe); echo "[$x]"

# Q03: phase 4
--- Q03
x=$(trap 'print T' EXIT; print body; /bin/echo ext); echo "[$x]"
x=$(print 1; (print 2; /bin/echo 3); print 4); echo "[$x]"



# ---- R. #331 phase 5: externals and pipelines spawned from the layer ----

# R01: phase 5
--- R01
x=$(a=1; export a; env | grep '^a='; print $a); echo "[$x] [${a-u}]"
x=$(local_dir=d; mkdir -p $local_dir; cd $local_dir && ls -a | grep -c .); echo "[$x]"; [[ -d d ]] && echo made
x=$(typeset -a arr=(1 2); print -r -- $#arr; ls -d /; print "${(j:,:)arr}"); echo "[$x]"

# R02: phase 5
--- R02
f() { : }
x=$(f; ls -d /; print -n a; print b | tr b B; print c); echo "[$x]"
x=$(setopt errexit; /usr/bin/false; print no); echo "[$x] $?"
x=$(path=(/nonexistent); ls 2>/dev/null; print $?); echo "[$x]"
x=$(for p in a/x b/y; do basename $p; done); echo "[$x]"


# ---- S. #331 phase 6: a `( )` in a script runs in a layer ----

# S01: phase 6 (arrays, options, cwd and the command that runs in it)
--- S01
mkdir -p d; : >d/inside
arr=(1 2 3); (arr[2]=8; arr+=(9); cd d && ls; print $#arr $arr[2]); print $#arr $arr[2]
(setopt shwordsplit; v='a b'; set -- $v; print $#); v='a b'; set -- $v; print $#
(path=(/nonexistent); ls 2>/dev/null; print $?); ls -d / >/dev/null && print back

# S02: phase 6 (exit, errexit, ZERR-free unwinds and the EXIT trap)
--- S02
(exit 3); print $?
(setopt errexit; /usr/bin/false; print no); print $?
e() { exit 5 }; (e; print no); print "fn $?"
(trap 'print T' EXIT; print body; /bin/echo ext); print after
(print a | tr a A; print b) | cat


# ---- T. #439: in a plain `( )` fd 1 is the shell's own ----

# T01: whence, which and print's fd-1 forms in the layer
--- T01
(whence -v cd; which cd; whence -w cd)
(print -u1 one; print -u 2 two) 2>&1
(print -c a b c)
x=$( (whence -v cd; print -u1 one) ); print "[$x]"

# T02: read -e and -E echo on fd 1
--- T02
(read -e v <<< echoed; print "[$v]")
(read -E w <<< both; print "[$w]")
(type cd; trap 'print t' USR1; trap) 2>&1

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
