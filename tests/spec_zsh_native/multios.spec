# multios (#353), in the lesh preset, against `zsh -f`: a second target for
# one fd in the same direction does not replace the first. Output goes to every
# target in order, input is read from every source in order, and a pipeline
# stage's pipe counts as one of them. The command's status is reported only
# after the copy is done, so each case reads its files straight afterwards.
#
# racy-reference: zsh copies in a process of its own and does not always wait
# for it, so on a busy machine its files can still be empty when they are read.
#
# Each case works in a fresh directory, so the names it prints are its own.
# Not here: the sh and bash presets, where the last target wins - spec_dash and
# spec_bash run those.

# --- output ------------------------------------------------------------------------

--- a builtin writes to both files
d=$(mktemp -d); cd $d; echo hi >a >b; cat a b; rm -r $d

--- an external command writes to both files
d=$(mktemp -d); cd $d; /bin/echo hi >a >b; cat a b; rm -r $d

--- a function and a group write to both files
d=$(mktemp -d); cd $d; f() { echo f1; /bin/echo f2; }; f >a >b; cat a b
{ echo g1; /bin/echo g2; } >c >d; cat c d; rm -r $d

--- a subshell, a loop and an if write to both files
d=$(mktemp -d); cd $d; (echo sub) >a >b; for i in 1 2; do echo $i; done >c >d
if true; then echo yes; fi >e >f; cat a b c d e f; rm -r $d

--- three targets, and the order they are written in does not matter
d=$(mktemp -d); cd $d; echo hi >a >b >c; cat a b c; rm -r $d

--- append and truncate mix
d=$(mktemp -d); cd $d; echo old >b; echo new >a >>b; cat a b; rm -r $d

--- a duplication is a target
d=$(mktemp -d); cd $d; echo hi >a >&2 2>/dev/null; cat a; echo hi >a 3>b >&3; cat a b; rm -r $d

--- stderr joins after the multio, so it goes to every target
d=$(mktemp -d); cd $d; ls nonexistent_353 >a >b 2>&1; cat a b; rm -r $d

--- stderr taken before the second target stays with the first
d=$(mktemp -d); cd $d; ls nonexistent_353 >a 2>&1 >b; cat a; echo .; cat b; rm -r $d

--- fd 2 and fd 3 have multios of their own
d=$(mktemp -d); cd $d; ls nonexistent_353 2>a 2>b; cat a b
echo three 3>c 3>d >&3; cat c d; rm -r $d

--- two multios, one feeding the other
d=$(mktemp -d); cd $d; echo hi >a >b 2>c 2>d >&2; cat a b c d; rm -r $d

--- the fd's own pipe as a target writes every target twice
d=$(mktemp -d); cd $d; echo hi >a >&1; cat a; echo .; echo hi >a >b >&1; cat a b; rm -r $d

--- a brace target is several targets
d=$(mktemp -d); cd $d; echo hi >{a,b}; cat a b; rm -r $d

--- nothing written still creates every target
d=$(mktemp -d); cd $d; : >a >b; ls; rm -r $d

--- a command substitution is not a target
d=$(mktemp -d); cd $d; x=$(echo hi >a >b); echo "[$x]"; cat a b; rm -r $d

--- but a duplication of it is
d=$(mktemp -d); cd $d; x=$(echo hi >a >&1); echo "[$x]"; cat a; rm -r $d

--- more than a pipe holds reaches every target
d=$(mktemp -d); cd $d; yes | head -c 200000 >a >b; wc -c <a; wc -c <b; rm -r $d

--- the status is the command's
d=$(mktemp -d); cd $d; /bin/sh -c 'exit 3' >a >b; echo $?; false >a >b; echo $?; rm -r $d

--- a background job writes to both before wait returns
d=$(mktemp -d); cd $d; /bin/echo hi >a >b & wait; cat a b; rm -r $d

--- exec makes the shell's own output a multio
d=$(mktemp -d); cd $d; (exec >a >b; echo x; echo y); cat a b; rm -r $d

--- a failed second target runs nothing
# (Only that it failed: zsh says 1 for any redirection error, lesh 2.)
d=$(mktemp -d); cd $d; echo hi >a >/nonexistent_353/x 2>/dev/null || echo refused; cat a; rm -r $d

--- noclobber refuses an existing first target
d=$(mktemp -d); cd $d; setopt noclobber; echo 1 >a; echo hi >a >b 2>/dev/null || echo refused; cat a; ls; rm -r $d

# --- pipelines ---------------------------------------------------------------------

--- the pipe is a target too
d=$(mktemp -d); cd $d; echo hi >a | cat; cat a; rm -r $d

--- and goes first, before the files
d=$(mktemp -d); cd $d; echo hi >a >b | tr h H; cat a b; rm -r $d

--- a function or a group in a stage
d=$(mktemp -d); cd $d; f() { echo f1; /bin/echo f2; }; f >a >b | cat; cat a
{ echo in; } >c >d | cat; cat d; rm -r $d

--- the last stage has no pipe to add
d=$(mktemp -d); cd $d; echo hi | cat >a >b; cat a b; rm -r $d

# --- input -------------------------------------------------------------------------

--- sources are read in order
d=$(mktemp -d); cd $d; echo A >a; echo B >b; cat <a <b; rm -r $d

--- the same file twice
d=$(mktemp -d); cd $d; echo A >a; cat <a <a; yes | head -c 200000 >big; cat <big <big | wc -c; rm -r $d

--- the pipe is a source, read first
d=$(mktemp -d); cd $d; echo A >a; echo B >b; echo P | cat <a <b; rm -r $d

--- a here-document is a source
d=$(mktemp -d); cd $d; echo A >a; cat <a <<END
H
END
rm -r $d

--- a brace source is several sources
d=$(mktemp -d); cd $d; echo A >a; cat <{a,a}; rm -r $d

--- a reader that is over is not kept waiting for the next source
# (#524) The sleep holds the fifo open until the reader's line is over. Not here:
# a builtin, a function or a group in its place, where zsh waits for the source.
d=$(mktemp -d); cd $d; echo A >a; mkfifo p; hold() { /bin/sleep 1000 >p & }
hold; /usr/bin/true <a <p; echo $?; kill $!
hold; /usr/bin/head -1 <a <p; kill $!
hold; echo P | /usr/bin/head -1 <p; kill $!
hold; x=$(/usr/bin/head -1 <a <p); echo "[$x]"; kill $!
hold; (/usr/bin/head -1) <a <p; kill $!; rm -r $d

--- nor for a slow pipe
/usr/bin/head -1 <<<A < <(sleep 1; echo late); read x <<<B < <(sleep 1; echo late); echo $x

--- a source that comes late still arrives, in its place
d=$(mktemp -d); cd $d; echo A >a; mkfifo p; (sleep 0.2; echo late; sleep 0.2; echo later) >p &
cat <a <p <a; rm -r $d

--- a reader that stops early
d=$(mktemp -d); cd $d; yes | head -c 300000 >big; cat <big <big | head -c 5; echo; rm -r $d

--- input and output multios together
d=$(mktemp -d); cd $d; echo 1 >a; echo 2 >b; echo 0 >e; cat <a <b >c >>e; cat c e; rm -r $d

--- a command substitution reads every source
d=$(mktemp -d); cd $d; echo one >a; echo two >b; x=$(cat <a <b); echo "[$x]"; rm -r $d

# --- emulation ---------------------------------------------------------------------

--- emulate sh turns it off: the last target wins
d=$(mktemp -d); cd $d; emulate sh; echo hi >a >b; echo "a:$(cat a) b:$(cat b)"; rm -r $d

--- a target of several words 1
(
$TESTEE -fc 'cd $(mktemp -d)
echo hi >a; echo ho >b
cat <$(echo a b)'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
echo hi >$(echo a b); cat a b; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
echo hi >"$(echo a b)"; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
echo hi >x$(echo a b)y; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x="a b"; echo hi >$x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); echo hi >$x; ls; cat a
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x="a b"; echo hi >$=x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x="a:b"; echo hi >${(s/:/)x}; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a target of several words 2
(
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); echo hi >"${x[@]}"; ls; cat a
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); echo hi >"$x"; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); { echo hi } >$x; ls; cat <$x
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
unsetopt multios; x=(a b); echo hi >$x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
unsetopt multios; echo hi >$(echo a b); ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
setopt shwordsplit; x="a b"; echo hi >$x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(); echo hi >$x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
echo hi >$(true); ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a target of several words 3
(
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); echo hi >>$x; cat <<<$x
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); /bin/echo hi >$x; /bin/cat <$x
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
f() { cat; }; echo q >a; f <$(echo a a)
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
echo hi >a >$(echo b c); ls; cat c
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); echo hi | cat >$x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); echo hi &>$x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); exec 3>$x; echo z >&3; exec 3>&-; sleep .1; cat a b
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=a; echo hi >$x; echo ho >>${x}; cat a
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a target of several words 4
(
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=a; echo hi >${x}b$x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x="a b"; echo hi >${x/ /_}; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
unsetopt multios; echo hi >*.t; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
touch q.t; unsetopt multios; echo hi >*.t; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
touch q.t r.t; echo hi >*.t; cat q.t r.t
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
f() { echo in >$1; echo two >"$@"; }; f a b; ls; cat a b
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
f() { echo two >$@; }; f a b; ls; cat a b
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
typeset -A h=(k v1 l v2); echo hi >$h; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a target of several words 5
(
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b c); echo hi >$x[2]; ls; echo hi >${x[1]}; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b c); echo hi >$x[2,3]; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); echo hi >'\''$x'\''; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); echo hi >\$x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
$TESTEE -fc 'd=$(mktemp -d); cd $d
x=(a b); echo hi 2>$x; ls
r=$?; cd /; rm -r $d; exit $r'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a target of one variable is that value, whatever its type
(
d=$(mktemp -d); cd $d; typeset -u U=ab; typeset -L4 l=abcdef; typeset -Z5 z=12; s='a b*'
echo 1 >$U; echo 2 >$l; echo 3 >$z; echo 4 >$s; echo 5 >>$s; ls; cat <$s; x=$(<$U); echo $x
f() { echo f >$1; }; f n; cat n; echo no >$nope; echo $?
cd /; rm -r $d
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- targets read in one walk, plain and in quotes
(
( mkdir tg11; cd tg11; mkdir x; f=x/yy.c; echo 1 >$f:t; echo 2 >"$f:h/q"; echo 3 >${f:t}r; ls . x )
( mkdir tg12; cd tg12; e=; echo 1 >"$e"a$e; echo 2 >"$e"; echo $?; echo 3 >""; echo $?; ls )
( mkdir tg13; cd tg13; s='a b*'; echo 1 >"$s"q; echo 2 >$s-r; ls; setopt globsubst; touch 'a bcc-t'; echo 3 >$s-t; ls; echo 4 >"$s"-u; ls )
( mkdir tg14; cd tg14; setopt shwordsplit; s='a b'; echo 1 >$s; ls; echo 2 >"$s"; ls; echo 3 >"$s"$s; ls )
( mkdir tg15; cd tg15; a=(p q); echo 1 >"$a"z; echo 2 >"${a[@]}"y; echo 3 >x$a; ls; echo 4 >$a[1]-$a[2]; ls )
( mkdir tg16; cd tg16; set -- one two; echo 1 >$1; echo 2 >"$1-$2"; echo 3 >${1}x; echo 4 >$#; echo 5 >"$@"; ls )
( mkdir tg17; cd tg17; x=abc; echo 1 >${x%c}${x#a}; echo 2 >${x%?}-; echo 3 >${x%%*}n; echo 4 >${x%$x}m; ls; echo 5 >${x%y}; ls )
( mkdir tg18; cd tg18; set -u; echo 1 >a$nope; echo $?; ls )
( mkdir tg19; cd tg19; x=1; echo hi 2>&$x; exec 4>o; y=4; echo z >&$y; echo w >&"$y"; cat o; echo k >&${y}; cat o )
( mkdir tg110; cd tg110; mkdir d; x=d; echo 1 >$x/%n; echo 2 >$x/a+b,c; echo 3 >$x/~; echo 4 >$x/=; echo 5 >$x/@; echo 6 >'$x'; ls . d; cat <$x/%n <$x/= )
( mkdir tg111; cd tg111; foo() { local -A h=(k v); echo 1 >$h; echo 2 >"$h[k]"w; ls }; foo; typeset -T X x; X=a:b; echo 3 >$X; ls )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- targets read in one walk, trimmed
(
( mkdir tm11; cd tm11; x=a.b.c; echo 1 >1${x%.*}; echo 2 >2${x%%.*}; echo 3 >3${x#*.}; echo 4 >4${x##*.}; echo 5 >5${x%.c}; echo 6 >6${x#a}; echo 7 >7${x%%.c}; echo 8 >8${x%.x}; echo 9 >9${x%q*}; ls )
( mkdir tm12; cd tm12; x=a.b.c; echo 1 >"1${x%.*}"; echo 2 >"2${x%%.*}"; echo 3 >"3${x#*.}"; echo 4 >"4${x##*.}"; echo 5 >5${x%*}; echo 6 >6${x%%*}; echo 7 >7${x%.?}; echo 8 >8${x%}; ls )
( mkdir tm13; cd tm13; x='a%b%%c'; echo 1 >1${x%%%*}; echo 2 >2${x%%}; echo 3 >3${x%\%*}; echo 4 >4${x%b*c}; echo 5 >5${x%"%c"}; ls )
( mkdir tm14; cd tm14; x=aaa; echo 1 >1${x%a*}; echo 2 >2${x%%a*}; echo 3 >3${x#*a}; echo 4 >4${x##*a}; echo 5 >5${x%aa}; x=é.é; echo 6 >6${x%.*}; echo 7 >7${x#*.}; ls )
( mkdir tm15; cd tm15; x=/u/v/w.c; echo 1 >${x##*/}; echo 2 >"${x##*/}o"; mkdir u; cd u; echo 3 >..${x%/*/*/*}/t; ls . ..; setopt shwordsplit; x='a b/c'; echo 4 >"${x%/*}"; ls )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- targets read in one walk, with a default
(
( mkdir tq11; cd tq11; unset u; e=; s=S; a=(p q); echo 1 >1${u:-w}; echo 2 >2${e:-w}; echo 3 >3${e-w}; echo 4 >4${s:-w}; echo 5 >5${u-w}; echo 6 >6${u:-}; echo 7 >7${a:-w}; echo 8 >"8${u:-w x}"; echo 9 >9${s:-~}; b=(); echo 0 >0${b:-w}; ls )
( mkdir tq12; cd tq12; emulate ksh; a=(p q); echo 1 >${a:-w}; echo 2 >$a; ls; emulate zsh; setopt ksharrays; echo 3 >${a:-w}z; ls )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- targets made of computed parameters, which share one buffer
(
( mkdir tc11; cd tc11; c=$CPUTYPE; o=$OSTYPE; v=$VENDOR; m=$MACHTYPE
  k=0; mkdir d0; cd d0
  same() { local f=(*(DN)); [[ "$f" == "$*" ]] && echo same || echo "got $f, want $*"; mkdir ../d$((++k)); cd ../d$k; }
  echo 1 >$CPUTYPE$OSTYPE; same $c$o
  echo 1 >"$CPUTYPE$OSTYPE"; same $c$o
  /bin/echo 1 >$CPUTYPE$OSTYPE$VENDOR; same $c$o$v
  /bin/echo 1 >${CPUTYPE}-${OSTYPE%%[0-9]*}-$MACHTYPE; same $c-${o%%[0-9]*}-$m
  /bin/echo 1 >${CPUTYPE%64}${OSTYPE#darwin}; same ${c%64}${o#darwin}
  /bin/echo 1 >${CPUTYPE:-w}${nope:-$OSTYPE}${nope:-w}$VENDOR; same $c${o}w$v
  /bin/echo 1 >${nope:-w}$CPUTYPE${OSTYPE:-w}; same w$c$o
  /bin/ls nosuch >$OSTYPE 2>$CPUTYPE; same $c $o
  /bin/echo 1 >$OSTYPE >$CPUTYPE >$VENDOR; same $v $c $o
  /bin/echo 1 >{$OSTYPE,$CPUTYPE}; same $c $o
  /bin/echo 1 &>$CPUTYPE$OSTYPE; same $c$o
  x=$(/bin/echo 1 >$CPUTYPE$OSTYPE); same $c$o
  { /bin/echo 1; } >$CPUTYPE$OSTYPE; same $c$o
  ( /bin/echo 1 ) >$CPUTYPE$OSTYPE; same $c$o )
( mkdir tc12; cd tc12; setopt noclobber; c=$CPUTYPE; o=$OSTYPE
  echo 1 >$CPUTYPE$OSTYPE; { echo 2 >$CPUTYPE$OSTYPE } 2>err; echo $?; [[ "$(<err)" == *"file exists: $c$o" ]] && echo named; cat <$CPUTYPE$OSTYPE
  { /bin/echo 2 >$OSTYPE >$CPUTYPE$OSTYPE } 2>err2; [[ "$(<err2)" == *"file exists: $c$o" ]] && echo named )
( mkdir tc13; cd tc13; c=$CPUTYPE; o=$OSTYPE; PS4='$VENDOR$MACHTYPE '; { set -x; /bin/echo 1 >$CPUTYPE$OSTYPE 2>$OSTYPE$CPUTYPE; set +x } 2>/dev/null; [[ -s $c$o && -e $o$c ]] && echo both; ls | wc -l | tr -d ' ' )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'
