# bash's history and fc in a script (#469), where the Oils cases do not look:
# the list, the files, and what `set -o history` records.

--- history: storing, listing and deleting
history; echo $?
history -s echo a b; history -s 'echo   c'; history -s d; history
history 1; history 0; history 99 | wc -l
history -d 2; history -d -1; history
for i in 1 2 3 4 5; do history -s c$i; done
history -d 2-3; history -d -2--1; history
history -c; history; echo $?

--- history: what is refused, and with which status
history -s a
for args in '-Z' '-a -r' '-d' '-d 0' '-d 9' '-d x' '-d 1-9' '-w' '-a' '-r' '-n' '-r nofile' '-w no/dir'; do
  history $args 2>/dev/null; echo "$args $?"
done
history x 2>/dev/null; echo $?
history 1 2 2>/dev/null; echo same line
echo "next $?"

--- history: -r, -n, -a and -w, and what -n has read already
printf '%s\n' a b c > f
history -r f; echo d >> f; history -n f; history
history -s x; shopt -s histappend; history -a f; tail -2 f
echo e >> f; history -n f; history 2
history -c; history -s y; history -a f; tail -1 f; history -a f; tail -1 f; wc -l < f
history -w g; cat g
HISTFILE=h; history -a; ls h 2>/dev/null; history -w; cat h; ls -l h | cut -c1-10
rm f g h

--- history: times
printf '%s\n' '#1700000000' 'cmd one' '#1700000060' 'cmd two' 'line two' > f
history -r f; history; history -c
HISTTIMEFORMAT='%Y %s  '; history -r f; history; history -w g; cat g
HISTTIMEFORMAT='%s|'; history 1
unset HISTTIMEFORMAT; history -w g; cat g; rm f g

--- history: HISTSIZE and HISTFILESIZE cut what is there
printf '%s\n' 1 2 3 4 5 > f
history -r f; HISTSIZE=2; history | cut -c6-; HISTSIZE=-1; history -s x; history | wc -l; HISTSIZE=0; history
HISTFILE=f; HISTFILESIZE=3; cat f; HISTFILESIZE=junk; wc -l < f; HISTFILESIZE=0; wc -c < f; rm f

--- history -p: events, words and modifiers
history -s 'echo aa bb cc /x/y.tar.gz'; history -s 'ls -l foo'; history -s 'cat q'
for a in '!!' '!-2' '!1' '!ls' '!?foo?' '!ls:$' '!ls$' '!1:2-3' '!1:2*' '!1:2-' '!1*' '!1^' \
  '!1:$:h' '!1:$:t' '!1:$:r' '!1:$:e' '!!:s/cat/dog/' '!!:gs/a/b/' '!!:q' '!1:x' 'a!' 'a! b' \
  "'!!'" '"!!"' 'a\!!' '!=' '!(' '^cat^dog^' 'a b !#:1' '!99' '!zz' '!1:9' 'x${!a}' '$!' 'a!!b'; do
  history -p "$a" 2>/dev/null; echo "$a=$?"
done
history -p '!nope' '!!' 2>/dev/null; echo $?; history | wc -l

--- set -o history: what a script records, and the controls
set -o history
echo one
HISTCONTROL=ignorespace
 echo two
echo three; echo four
HISTCONTROL=ignoredups
echo q
echo q
history 3; echo $HISTCMD
HISTCONTROL=erasedups
echo one
HISTCONTROL= HISTIGNORE=
HISTIGNORE='ls*:& :echo z*'
echo zz
set +o history
echo off; echo $HISTCMD
history

--- set -o history: a command of several lines is one, unless shopt says otherwise
set -o history
cat <<X
a
X
echo a \
 b
if true
then echo y
fi
f() {
  echo hi
}
echo 'multi
line'
# a comment
case x in
  x) echo c;;
esac
for i in 1; do
  echo $i &&
    echo 2 |
    cat
done
shopt -s lithist
for i in 1
do echo $i
done
shopt -u cmdhist
for i in 1
do echo $i
done
history

--- set -o history: not in an eval, a dot script or a $( )
set -o history
eval 'echo a
echo b'
. /dev/stdin <<<'echo c'
x=$(echo e; history | wc -l); echo $x
(history -s sub; history | wc -l); history

--- fc: listing
for i in {1..20}; do history -s "c$i"; done
fc -l | head -1; fc -l | wc -l; fc -l c3 c5; fc -l 18; fc -lr 3 5; fc -l 5 3; fc -lr 5 3; fc -ln 2 2; fc -l 19 -1; fc -l 0
fc -l nope 2>/dev/null; echo $?; fc -Z 2>/dev/null; echo $?; fc -e 2>/dev/null; echo $?

--- fc: -s runs a line again, every old replaced, and keeps what ran
history -s 'echo aba'; history -s 'echo z'
fc -s 2>/dev/null; fc -s b=c 'echo a' 2>/dev/null; fc -s a=x 1 2>&1; history
fc -s nope 2>/dev/null; echo $?

--- fc: an editor changes the lines, and one that fails runs nothing
for i in 1 2 3; do history -s "echo c$i"; done
printf '#!/bin/sh\nsed s/c/d/2 "$1" > "$1.x"; mv "$1.x" "$1"\n' > ed; chmod +x ed
fc -e ./ed 1 2 2>/dev/null; history; FCEDIT=./ed fc 1 2>/dev/null; history; rm ed
fc -e /usr/bin/false 1; echo $?

--- fc: in a function, with set -e and in a pipeline
set -e; history -s 'echo again'; history -s 'false'
f() { fc -s echo 2>/dev/null; history | tail -1; }; f
fc -s false 2>/dev/null; echo unreached
