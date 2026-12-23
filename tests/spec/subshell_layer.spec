# Never-fork regression net, sh preset: the state a `( )` or `$( )` body must hand
# back, and the places it must still fork. Ported from ksh93u+m's tests/*.sh
# (docs/research/ksh93-tests-for-never-fork.md, #427) and translated to POSIX
# syntax. Each case's comment gives its ID, the ksh file:line it comes from and
# the phase of #331 it guards (4: `$( )` in-process, 5: `( )` in-process).
# dash is the reference.
#
# A case that needs a scratch directory takes it from `T=$PWD`: the runner gives
# every case its own empty directory. Nothing here nests deeper than 6 levels or
# forks in a loop more than a few dozen times, because spec_dash runs on the
# ASan binary (CLAUDE.md, "Never probe deep recursion on the DEBUG binary").


# ---- A. Variables, arrays, attributes, environment ----

# A01: ksh subshell.sh:1012-1033; phase 4,5
--- A01
v=main
got=$( (v=sub1; (v=sub2; (v=sub3; echo $v; unset v; echo "[${v-unset}]"); echo $v); echo $v); echo $v )
echo "$got"

# A02: ksh subshell.sh:793-805; phase 4,5
--- A02
c=0
set_ac() { a=1; c=1; }
set_abc() { ( set_ac; b=1 ); }
set_abc
echo "a=$a b=$b c=$c"

# A03: ksh variables.sh:255-265; phase 5
--- A03
foo=bar; (unset foo; echo "[$foo]"); echo $foo

# A09: ksh basic.sh:537-539; phase 4,5
--- A09
( fx() { export X=123; }; fx ); echo "[$X]"; /usr/bin/env | grep -c '^X=' || :

# A10: ksh subshell.sh:478-482; phase 4,5
--- A10
export H=outer; (H=inner; /usr/bin/env | grep '^H='); /usr/bin/env | grep '^H='

# A11: ksh attributes.sh:620-634; phase 4
--- A11
child() { /bin/sh -c 'echo "myvar=$myvar"'; }
proxy() { export myvar=bla; child; }
echo "$(child)"; echo "$(proxy)"; echo "$(child)"

# A12: ksh basic.sh:485; phase 5
--- A12
( readonly foo=bar ); foo=baz; echo $foo

# A13: ksh variables.sh:1131-1152; phase 5
--- A13
(readonly IFS PS4 OPTIND); IFS=:; PS4=x; OPTIND=1; echo ok

# A14: ksh variables.sh:1155-1166; phase 5
--- A14
# stderr silenced: dash diagnoses OPTIND=bug, lesh does not
for v in IFS PS4 OPTIND HOME CDPATH PS1 PPID; do
  eval "($v=bug)" 2>/dev/null; eval "[ \"\${$v}\" = bug ] && echo leak $v"
done; echo done

# A16: ksh subshell.sh:807-820; phase 5
--- A16
PATH=/dev/null/1; (PATH=/dev/null/2; readonly PATH); echo $PATH; PATH=/bin:/usr/bin; echo ok

# A17: ksh subshell.sh:976-1010 (translated: ${ } -> function); phase 4,5
--- A17
setv() { v=shared; }
v=main; (setv >/dev/null; echo $v); echo $v
v=main; (v=sub; (setv); echo $v); echo $v
v=main; d=$(setv; echo $v); echo $d $v


# ---- B. Functions, aliases, the command hash ----

# B01: ksh subshell.sh:661-664; phase 4,5
--- B01
func() { echo main; }
(unset -f func; func 2>/dev/null || echo gone); v=$(unset -f func; func 2>/dev/null || echo gone2); echo $v; func

# B02: ksh subshell.sh:667-670; phase 4,5
--- B02
func() { echo main; }
(func() { echo sub; }; func); v=$(func() { echo sub2; }; func); echo $v; func

# B03: ksh subshell.sh:675-684; phase 5
--- B03
true() { echo WRONG; }
(true() { echo ok; } && true && unset -f true && true) || false

# B04: ksh subshell.sh:686-710 (${ } dropped); phase 4,5
--- B04
func() { echo main; }
v=$( ( func() { echo sub1; }; ( func() { echo sub2; }; ( func() { echo sub3; }; func; unset -f func; func 2>/dev/null || echo gone ); func ); func ); func )
echo "$v"

# B05: ksh subshell.sh:712-723 (#228); phase 4
--- B05
fail() { echo Failure; }
got=$(foo() { true; }; ulimit -t unlimited 2>/dev/null; unset -f fail; fail 2>/dev/null || echo Success); echo $got

# B06: ksh subshell.sh:725-729; phase 4,5
--- B06
got=$( f() { echo WRONG; }; ( unset -f f; f 2>/dev/null || echo notfound ) ); echo $got

# B07: ksh subshell.sh:731-739 (#287); phase 4
--- B07
notafunc() { echo Failure; }
got=$(unset -f notafunc; command -v notafunc >/dev/null 2>&1 || echo Success); echo $got

# B08: ksh functions.sh:114-118; phase 5
--- B08
abc() { echo hi; }; ( unset -f abc ); abc

# B09: ksh alias.sh:281-286, subshell.sh:745-751; phase 4,5
--- B09
alias al='echo main'
(unalias al; alias al >/dev/null 2>&1 && echo leaked || echo gone)
v=$(unalias al; alias al >/dev/null 2>&1 && echo leaked || echo gone2); echo $v
eval al
(unalias -a); alias al >/dev/null && echo kept
(alias foo=bar); alias foo >/dev/null 2>&1 || echo nofoo

# B10: ksh subshell.sh:758-766; phase 4,5
--- B10
alias al='echo main'
(alias al='echo sub'; eval al); v=$(alias al='echo sub2'; eval al); echo $v; eval al

# B11: ksh alias.sh:288-293; phase 4
--- B11
alias foo='echo "$? $$"'
got=$(alias foo='echo "$? $$"'; eval foo); [ "$got" = "0 $$" ] && echo ok1
got=$(unalias foo; echo "$? $$"); [ "$got" = "0 $$" ] && echo ok2

# B12: ksh subshell.sh:771-791; phase 4,5
--- B12
hash -r; (hash ls); hash | grep -c /ls
hash -r; (ls / >/dev/null); hash | grep -c /ls
hash ls; (hash -r); hash | grep -c /ls
(PATH=$PATH); (unset PATH); hash | grep -c /ls

# B13: ksh path.sh:285-291; phase 4
--- B13
a=$(command -v ls); : $(PATH=/nonexistent); x=$(PATH=/nonexistent; command -v ls || echo none); b=$(command -v ls)
[ "$a" = "$b" ] && echo same $x

# B14: ksh path.sh:759-765 (translated: ${ } -> function in ( )); phase 4,5
--- B14
ls / >/dev/null; f() { PATH=/nonexistent; }; (f; command -v ls || echo notfound); command -v ls >/dev/null && echo found

# B15: ksh subshell.sh:1205-1216; phase 4
--- B15
echo 1; ( x=$(sh() { echo BADFUN; }; foo=BADOUTPUT exec sh -c 'echo $foo'; echo BADEXEC); echo "in=$x" ); echo x=$x 2


# ---- C. Special variables ----

# C01: ksh variables.sh:398-408, subshell.sh:1350-1355; phase 4,5
--- C01
x='a:b'; (IFS=:; set -- $x; echo $#); y=$(IFS=:; :); set -- $x; echo $#

# C02: ksh variables.sh:546-555 (BUG_KUNSETIFS); phase 5
--- C02
IFS=''; : ${foo-}; ( unset IFS; v="one two three"; set -- $v; echo $# ); v="a b"; set -- $v; echo $#

# C03: ksh subshell.sh:576-586; phase 4
--- C03
func2() { IFS=BAR; }
func1() { local IFS; : $(func2); echo END; }
func1; func1; x='a b'; set -- $x; echo $#

# C04: ksh subshell.sh:601-606; phase 5
--- C04
g() { IFS= ; }; f() { local IFS; (g); : $V; }; f; f; echo ok

# C05: ksh heredoc.sh:122-128; phase 4
--- C05
got=$(IFS=:; cat <<EOF
$IFS$(echo hi)$IFS
EOF
); echo "$got"

# C06: ksh variables.sh:770-781; phase 5
--- C06
x='a|b'; IFS='|'; ( IFS= ); set -- $x; echo $2

# C10: ksh variables.sh:1512-1524; phase 5
--- C10
(
	unset LINENO
	:
)
echo $LINENO

# C11: ksh functions.sh:888-900; phase 4,5
--- C11
sub() { ( OPTIND=1; while getopts :abc o "$@"; do echo OPTIND=$OPTIND; done ); }
sub -a; sub -a; echo $OPTIND

# C12: ksh builtins.sh:1393-1419; phase 5
--- C12
cd /usr; cd /usr/bin; (cd /etc; cd /bin; cd - >/dev/null); echo $OLDPWD $PWD $(pwd)

# C14: ksh variables.sh:783-785; phase 5
--- C14
: & pid=$!; ( : & ); [ $pid = $! ] && echo same; wait

# C15: ksh path.sh:1006-1011; phase 5
--- C15
(unset PWD; (cd /); :); echo ok

# C16: ksh variables.sh:1194-1219; phase 5
--- C16
(unset PATH IFS; (ulimit -t unlimited; [ -n "${PATH+x}" ] && echo PATHset); :); command -v ls >/dev/null && echo ok


# ---- E. Working directory ----

# E01: ksh functions.sh:126-146; phase 5
--- E01
f() { x=2; (x=3; cd /tmp; echo bar); echo $x; }
d=$PWD; x=1; f; [ "$PWD" = "$d" ] && [ "$(pwd)" = "$d" ] && echo samedir

# E02: ksh subshell.sh:951-960 (#153); phase 5
--- E02
T=$PWD
mkdir "$T/del"; cd "$T/del"; rmdir "$T/del"
(subshfn() { bad; }; cd ..; echo "sub: [${PWD#$T}]"); command -v subshfn >/dev/null || echo nofn; echo "main: [${PWD#$T}]"

# E03: ksh subshell.sh:962-965; phase 5
--- E03
T=$PWD
mkdir "$T/del"; cd "$T/del"; rmdir "$T/del"
(cd /; (cd /)); echo "PWD=[${PWD#$T}] status=$?"

# E04: ksh subshell.sh:966-972; phase 5
--- E04
T=$PWD
mkdir "$T/rec"; cd "$T/rec"; /bin/sh -c 'cd /; rmdir "$T/rec"; mkdir "$T/rec"'
(cd /); echo "PWD=[${PWD#$T}]"; (: > f) 2>/dev/null; [ -e "$T/rec/f" ] && echo new-dir || echo old-inode

# E05: ksh builtins.sh:719-731; phase 5
--- E05
T=$PWD
mkdir "$T/t1"; cd "$T"
( cd t1; : > real_t1; ( cd ..; mv t1 t2; mkdir t1 ); [ -f real_t1 ] && echo found || echo lost )

# E06: ksh builtins.sh:1012-1018; phase 4
--- E06
got=$({ a=$(cd; pwd); } >&-; echo "$a"); [ "$got" = "$HOME" ] && echo ok
got=$({ a=`cd; pwd`; } >&-; echo "$a"); [ "$got" = "$HOME" ] && echo ok

# E07: ksh subshell.sh:1231-1259 (fd leak via PWD fds); phase 4,5
--- E07
n0=$(/bin/sh -c 'ls /dev/fd' | wc -l)
m=$( (cd /; (cd /usr; (cd /tmp; (cd /bin; /bin/sh -c 'ls /dev/fd' | wc -l)))) )
[ $n0 = $m ] && echo nofdleak || echo "leak $n0 $m"


# ---- F. umask and ulimit ----

# F01: ksh basic.sh:215-219; phase 5
--- F01
umask 022; (umask 0777; : > a); : > b; ls -l b | cut -c1-10; umask

# F02: ksh subshell.sh:1060-1064 (#289); phase 4,5
--- F02
ulimit -S -t unlimited 2>/dev/null; (ulimit -S -t 100); ulimit -S -t
h=$(ulimit -H -n); (ulimit -S -n 100; ulimit -H -n 200; ulimit -H -n); [ "$(ulimit -H -n)" = "$h" ] && echo hard-restored

# F03: ksh subshell.sh:1264-1329 (bug 951); phase 4
--- F03
echo_devnull() { echo DEVNULL >/dev/null; }
func() { echo_devnull >&2; echo FUNC; }
OUT=$(func); echo "OUT: $OUT"
ul() { ulimit -c 0; }; func2() { ul >&2; echo FUNC2; }
OUT=$(func2); echo "OUT: $OUT"
OUT=$(ulimit -c 0 >&2; echo OK); echo "OUT: $OUT"


# ---- G. File descriptors and redirections ----

# G01: ksh io.sh:657-666; phase 5
--- G01
T=$PWD
exec 3>&-; (exec 3>"$T/f"); { echo bug >&3; } 2>/dev/null; [ -s "$T/f" ] && echo leaked || echo ok

# G02: ksh io.sh:290-297; phase 5
--- G02
exec <<EOF
foo
bar
EOF
(exec 0</dev/null)
read line; echo $line

# G03: ksh io.sh:1068-1076 (#161); phase 5
--- G03
exec 2>&1 9>&1; ( { exec 9>&1; } 6>&2 9<&- ); echo test >&9

# G05: ksh io.sh:1085-1090; phase -
--- G05
openfd() { exec 6>&1; }; openfd; echo test >&6

# G06: ksh subshell.sh:895-910 (rhbz1116072); phase 4
--- G06
get_value() { /dev/null/foo 2>/dev/null; exec 3>&-; echo return-value; }
a=$(get_value); echo $a; a=`get_value`; echo $a

# G07: ksh subshell.sh:912-936; phase 4
--- G07
T=$PWD
: > "$T/x"
gv() { exec 3< "$T/x"; exec 4< "$T/x"; exec 6< "$T/x"; /usr/bin/true; exec 3<&- 4<&- 6<&-; echo "return value"; }
got=$(gv); echo "$got"

# G08: ksh subshell.sh:1519-1531; phase 4
--- G08
got=$(
for i in a b c
do read A; printf %s "$A"; E=$(</dev/null)
done <<EOF
y
y
y
EOF
); echo $got

# G10: ksh subshell.sh:1544-1560 (>; -> >); phase 4,5
--- G10
T=$PWD
printf "one\ntwo\n" > "$T/in"
exec 0<<EOF
one
two
EOF
( X=$(0>"$T/out"); exec < "$T/in"; read B )
read A; echo $A

# G11: ksh io.sh:945-961, basic.sh:360-364; phase 4
--- G11
{ got=$(echo 'Foo bar' 2>/dev/null); } >&-; echo "$got"
exec 9>&1; exec 1>&-; x=$(echo hello); y=$( (/bin/echo sub) ); exec >&9; echo $x $y

# G12: ksh io.sh:1023-1034 (#416); phase 4
--- G12
x="$(ulimit -t unlimited >/dev/null 2>&1; echo "ok $$")"; [ "$x" = "ok $$" ] && echo ok

# G13: ksh io.sh:1037-1046; phase 4
--- G13
alias foo=bar; echo $(alias foo >/dev/null; echo line)

# G14: ksh io.sh:1049-1065 (#784); phase 4
--- G14
exec 2>&1; BugFunction() { { echo funA >&2; } >&2; echo A; }; Result=$(BugFunction); echo $Result

# G15: ksh subshell.sh:1195-1203; phase 4
--- G15
{ v=$(exec 2>&1 1>&9); } 9>&1; echo ok

# G16: ksh subshell.sh:1188-1192; phase 4
--- G16
{ got=$(eval 'echo some output | cat'); } >/dev/null; echo "$got"

# G17: ksh subshell.sh:1423-1435; phase 4
--- G17
got=$(exec 3>&1 2>/dev/null; for fd in 4 5 6 7 8 9; do /bin/sh -c 'echo hi' 2>&$fd || echo fail; done); echo $got

# G18: ksh subshell.sh:1437-1442; phase 4
--- G18
got=$(exec 2>&1; /bin/sh -c 'echo err >&2'; echo out; echo last >&2); echo $got

# G19: ksh subshell.sh:1139-1148; phase 4
--- G19
fun() { foo=$(/bin/echo foo); printf stdout=$foo; printf stderr=$foo >&2; }; x=$(fun 2>&1); echo $x

# G20: ksh subshell.sh:840-854 (rhbz1036802); phase 4
--- G20
exec 2>&1
foo() { /bin/echo hello >/dev/null 2>&1; /bin/echo aaa | /bin/cat; echo END1; echo END2 >&2; }
echo "$(foo)" >&2; echo END3 >&2

# G21: ksh subshell.sh:822-838 (#104); phase 4
--- G21
actual=$(
cat <<EOF
$(ls /dev/null)
`ls /dev/null`
EOF
); echo $actual; a=$(cat /dev/null | /bin/echo `ls /dev/null`); echo $a

# G22: ksh io.sh:1394-1397; phase 4
--- G22
{ got=$(/bin/sh -c 'kill -s KILL $$' 2>&1); } 2>/dev/null; [ -z "$got" ] && echo empty || echo "[$got]"

# G23: ksh io.sh:230-248 (/dev/fd/N must not truncate); phase 4
--- G23
got=$({ printf 1; printf 2 > /dev/fd/2; printf 3; printf 4 > /dev/fd/2; } 2>&1); echo $got

# G24: ksh subshell.sh:649-654; phase 4
--- G24
x=$(/usr/bin/tee /dev/stdout </dev/null 2>/dev/null) && echo ok1
x=$(echo hi > /dev/stdout); y=$(printf yo > /dev/fd/1); echo $x $y

# G25: ksh io.sh:183-188; phase 4
--- G25
printf 'read -r a; printf %%s "$a" >&$1\n' > mycat; chmod +x mycat
for i in 3 4 5 6 7 8 9; do eval "a=\$(echo foo | ./mycat $i $i>&1 >/dev/null | cat)"; printf %s "$a"; done; echo

# G27: ksh subshell.sh:643-647; phase 4
--- G27
echo $( ( dd if=/dev/zero bs=1 count=1 2>/dev/null | ( wc -c ) 3>&1 ) 3>&1)


# ---- H. Output capture: size, background writers, stdin ----

# H01: ksh subshell.sh:112-115; phase 4
--- H01
for n in 65535 65536; do x=$(head -c $n /dev/zero | tr '\0' x); echo ${#x}; done

# H02: ksh subshell.sh:117-145; phase 4
--- H02
set -- $(head -c 65536 /dev/zero | tr '\0' x | dd bs=1 2>/dev/null); echo ${#1}

# H03: ksh subshell.sh:497-506; phase 4
--- H03
x=$( ( i=0; while [ $i -lt 60000 ]; do echo $i; i=$((i+1)); done ) ); echo ${#x}
y=$( i=0; while [ $i -lt 60000 ]; do echo $i; i=$((i+1)); done ); echo ${#y}

# H04: ksh subshell.sh:556-573; phase 4,9
--- H04
foo() { echo foobar >&2; i=0; while [ $i -lt 8000 ]; do echo abcdefghijk; i=$((i+1)); done; echo done >&2; }
out=$(eval "foo | cat" 2>&1); echo ${#out}

# H05: ksh subshell.sh:874-892 (rhbz1062296, 1138751); phase 4
--- H05
H=`dd if=/dev/zero bs=1k count=117 2>/dev/null | tr '\0' x`; echo ${#H}

# H06: ksh subshell.sh:197-211, 1100-1113 (#316); phase 4
--- H06
i=0; while [ $i -lt 2048 ]; do eval "A$i=1234567890123456789012345678901234567890"; i=$((i+1)); done
b=`set 2>&1`; a=$(set 2>&1); [ ${#a} -gt 65536 ] && [ ${#b} -gt 65536 ] && echo ok

# H07: ksh basic.sh:526-536; phase 4
--- H07
got=`printf fore; (sleep .01; echo back)&`; echo $got
got=$(printf fore; (sleep .01; echo back)&); echo $got
abc() { sleep .01; echo back; }; abcd() { abc & }; got=$(printf fore; abcd); echo $got

# H08: ksh subshell.sh:1384-1421 (#124); phase 4
--- H08
got=$(echo "<$( ( (sleep .05; echo after) & ); echo now)>"); echo "$got"
got=$(echo "<$( /bin/sh -c '(sleep .05; echo after) &'; echo now)>"); echo "$got"
got=$(echo "<$( exec 2>&1; /bin/sh -c '(sleep .05; echo after >&2) &'; echo now)>"); echo "$got"
got=$(echo "<$( { /bin/sh -c '(sleep .05; echo after) >&5 &'; } 5>&1; echo now)>"); echo "$got"
got=$(echo "<$( eval '/bin/sh -c '\''(sleep .05; echo after) >&7 &'\' 7>&1; echo now)>"); echo "$got"

# H09: ksh subshell.sh:1444-1456; phase 4
--- H09
got=$(echo "<$( ( (sleep .05; got=$(echo "<$( ( (sleep .05; echo after) & ); echo now)>"); echo "$got"; echo after) & ); echo now)>"); echo "$got"
got=$(echo "<$( ( (sleep .05; echo not_after) & wait ); echo now)>"); echo "$got"

# H10: ksh subshell.sh:1150-1161; phase 4
--- H10
echo 'echo OK' | ( got=$(/bin/sh); echo $got )
echo 'echo OK' | ( out=$(/bin/sh 2>&1); echo "$out$?" )

# H11: ksh basic.sh:400-403; phase 1,9
--- H11
word=$(printf 'foo\nbar\n' | ( read line; cat )); echo $word

# H12: ksh io.sh:298-312; phase 5
--- H12
{
read -r line; echo "$line"
( read -r line; echo "$line" ) & wait "$!"
while read -r line; do echo "$line"; done
} <<EOF
line 1
line 2
line 3
EOF

# H13: ksh subshell.sh:1081-1097 (#305); phase 4
--- H13
i=0; while [ $i -lt 2048 ]; do echo $i; i=$((i+1)); done | ( foo=`: &`; while read -r line; do :; done; echo done )

# H14: ksh subshell.sh:512-525 (configure hang); phase 4
--- H14
i=0; while [ $i -lt 1000 ]; do eval "foo$i=$i"; i=$((i+1)); done
{ : $( (ac_space=' '; set | grep ac_space) 2>&1); } </dev/null | cat >/dev/null; echo ok


# ---- I. Traps, signals, exit status, options ----

# I01: ksh subshell.sh:240-244; phase 5
--- I01
(trap 'echo bar' EXIT; printf foo)

# I02: ksh basic.sh:990-1000; phase 4
--- I02
got="$(trap 'echo virtual EXIT trap okay' EXIT)"; echo $got
got="$(ulimit -t unlimited 2>/dev/null; trap 'echo forked EXIT trap okay' EXIT)"; echo $got

# I03: ksh exit.sh:66-75; phase 5
--- I03
trap 'code=$?; echo $code; trap - EXIT; exit $code' EXIT; ( trap - EXIT; exit 123 )

# I04: ksh exit.sh:66-68; phase 4
--- I04
x=$(trap 'code=$?; echo $code; trap - EXIT; exit $code' EXIT; exit 123); echo "$x $?"

# I05: ksh exit.sh:252-256; phase 5
--- I05
(trap 'false; exit' EXIT; exit 9); echo $?

# I06: ksh return.sh:151-163; phase 4
--- I06
x=$(set -e; false; echo bad); echo "[$x] $?"
x=$(set -e; trap 'exit 0' EXIT; false; echo bad); echo "[$x] $?"

# I07: ksh builtins.sh:291; phase 5
--- I07
( trap "" TERM ); kill $$; echo bad

# I09: ksh subshell.sh:938-948 (rhbz1117404); phase 5
--- I09
# ksh loops 300 times; 30 forks keep the ASan binary inside the runner timeout
trap "" HUP; i=0; while [ $i -lt 30 ]; do (trap ": foo" HUP); i=$((i+1)); done; echo ok

# I10: ksh basic.sh:803-815; phase 5
--- I10
trap ': main' EXIT; ( trap ': LEAK' EXIT ); trap; trap - EXIT

# I12: ksh subshell.sh:1164-1180; phase 4,5
--- I12
# stderr silenced: dash reports the signal that killed the child
exec 2>/dev/null
(:; /bin/sh -c 'kill -s USR1 $$'); echo $?
(trap : EXIT; /bin/sh -c 'kill -s USR1 $$'); echo $?
(:; exit 286); echo $?

# I14: ksh subshell.sh:1219-1228; phase 4,9
--- I14
x=$(fn() { return 9; }; echo ok | fn); echo exited $?

# I15: ksh subshell.sh:1182-1185; phase 5
--- I15
trap "echo OK" TERM; (kill -s TERM $$)

# I16: ksh signal.sh:782-791; phase 4
--- I16
n=0; trap 'n=$((n+1))' USR1; x=$(kill -s USR1 $$; sleep .1; echo value); echo "x=$x n=$n"

# I17: ksh signal.sh:826-833; phase 4
--- I17
n=0; trap 'n=$((n+1))' USR1; x=$(kill -s USR1 $$; ulimit -c 0; echo value); echo "x=$x n=$n"

# I18: ksh signal.sh:835-847; phase 5
--- I18
n=0; trap 'n=$((n+1))' USR1; (echo one; kill -s USR1 $$; echo two); echo n=$n

# I19: ksh signal.sh:450-467; phase 5
--- I19
trap 'echo SIGUSR1; exit 0' USR1; (trap "" USR1; kill -USR1 $$); echo done

# I20: ksh signal.sh:468-481; phase 5
--- I20
trap 'echo parent' USR1; (trap 'echo wrong' USR1; kill -USR1 $$); echo done

# I21: ksh signal.sh:529-539; phase 5
--- I21
trap "echo GNAW" URG; echo 1; ( sleep .1; kill -URG $$; sleep .1; echo S1 ); echo 2

# I22: ksh signal.sh:627-640; phase 5
--- I22
trap "echo OK" USR2; (kill -s USR2 $$); trap - USR2

# I25: ksh exit.sh:195-214; phase 4
--- I25
foo() { echo foo | read x; return 1; }; o=$(foo); echo $?
x=$({ sleep .1; false; } | true); echo $?

# I27: ksh subshell.sh:636-639; phase 2,5
--- I27
x=$( { trap "echo foobar" EXIT; ( /usr/bin/printf "" ); } & wait ); echo $x

# I28: ksh basic.sh:1103-1132; phase 2,4,5
--- I28
( trap 'echo T1' EXIT; /bin/echo x1 ); x=$(trap 'echo T2' EXIT; /bin/echo x2); echo $x
( trap 'echo T3' TERM; /bin/sh -c 'kill -TERM $PPID'; echo after3 )

# I29: ksh basic.sh:1071-1090 (#507); phase 2,5
--- I29
printf '( echo B1 ) | cat\n( echo B2 ) | cat\n' > B; printf '( echo C1 ) | cat\n( echo C2 ) | cat\n' > C
( . ./B; . ./C ) | cat

# I32: ksh leaks.sh:631-638 + 1054-1069 (functional half); phase 4,5
--- I32
trap ': long trap action' USR1; v=`echo a`; w=$(echo b); (echo c); ( trap "exit 0" 0; exit 1 ); echo "$v$w $?"
x=$(set -e; trap 'exit 1' ERR 2>/dev/null; false); echo $?


# ---- J. Jobs and process identity ----

# J03: ksh subshell.sh:1072-1078; phase 5
--- J03
( ( : & ) ); echo "this should be run once"

# J04: ksh subshell.sh:540-547; phase 4
--- J04
err() { return $1; }; ( err 12 ) & pid=$!; : $(/bin/date); wait $pid; echo $?

# J05: ksh basic.sh:418-442; phase 4,5
--- J05
for i in foo bar; do ( t=$(echo $i); echo $t ); done
o=foobar; for x in foo bar; do (o=save); echo $o; done

# J06: ksh subshell.sh:470-477; phase 5
--- J06
( sleep 3 </dev/null >/dev/null 2>&1 & ); echo quick

# J07: ksh (pid identity, cf. alias.sh:290, subshell.sh:810-820); phase 4,5
--- J07
[ "$(echo $$)" = "$$" ] && [ "$( (echo $$) )" = "$$" ] && echo same; p=$PPID; [ "$( (echo $PPID) )" = "$p" ] && echo ppid


# ---- K. exit, return, loop control ----

# K01: ksh return.sh:248-249; phase 5
--- K01
foo() { false; (exit); }; foo && echo bad || echo good

# K02: ksh functions.sh:100-110; phase 5
--- K02
f() { (return 3); echo "after $?"; }; f; g() { x=$(return 4; echo no); echo "g $? [$x]"; }; g

# K03: ksh functions.sh:120-127; phase 5
--- K03
( f() { exit 1; }; f; echo notreached ); echo $?

# K04: ksh subshell.sh:296-336; phase 4
--- K04
if $(expr NOMATCH : '.*Z' >/dev/null); then echo error; else echo ok; fi
if $( (false) ); then echo error; else echo ok; fi
if `false`; then echo error; else echo ok; fi
bar() { pipeout=$(printf Ok | tr O o); echo $pipeout; return 0; }; foo=$(bar) || foo="status $?"; echo $foo

# K05: ksh basic.sh:525, 537-541; phase 4
--- K05
foo=$(false) > /dev/null && echo bad1; x=$(/usr/bin/false) && echo bad2; $(false) > /dev/null && echo bad3; echo done

# K06: ksh (loop control, cf. posix_gaps.spec:1417); phase 4
--- K06
for i in 1 2; do x=$(continue; echo no); echo "[$x]"; done


# ---- M. Nesting, here-documents, eval, scripts ----

# M01: ksh subshell.sh:337-351 (att/ast#478); phase 4
--- M01
foo=$(echo `/bin/echo bar`); echo foo=$foo

# M02: ksh subshell.sh:628-635; phase 4,5
--- M02
x=$( (dot=$(cat <<EOF
$(ls -d .)
EOF
); echo $dot) ); echo $x

# M03: ksh heredoc.sh:560-581; phase 4
--- M03
f1() { cat <<EOF
	one
EOF
}
f3() { cat <<EOF
	$(f1)
EOF
}
f3

# M04: ksh subshell.sh:529-533; phase 4,5
--- M04
(eval 'true 2>&1
: $(true | true)
: $(true | true)
/usr/bin/true'); echo ok

# M06: ksh subshell.sh:489-495; phase 4
--- M06
eval 'for i in 1 2; do eval "/bin/echo x"; done'

# M07: ksh basic.sh:346-352 + posix.sh:80-90 (script without shebang); phase 4
--- M07
f() { echo leaked; }; v=inner; printf 'f 2>/dev/null || echo "fresh [$v]"\n' > s; chmod +x s
x=$(./s); echo $x; ( ./s ) | cat


# ---- N. Other ----

# N01: ksh subshell.sh:447-468; phase 4
--- N01
exec 5>/dev/null; echo "[$(eval ls -d . 2>&1 1>&5)]"


# ---- P. #331 phase 3: a `$( )` of shell code runs in a layer, no fork ----
#
# The body's stdout reaches the capture through output_sink, and a redirection
# of fd 1 inside it takes the sink aside for as long as it holds.

# P01: phase 3
--- P01
{ x=$(echo err >&2; echo out); } 2>/dev/null; echo "[$x]"
x=$(echo hi >/dev/stdout; echo there); echo "[$x]"
x=$({ echo inner; } >f; echo out); echo "[$x]"; cat f
x=$(echo hidden >/dev/null; echo shown); echo "[$x]"

# P02: phase 3
--- P02
x=$(echo a; exit 3; echo b); echo "[$x] $?"
x=$(set -e; false; echo no); echo "[$x] $?"
for i in 1 2; do x=$(echo a; break; echo b); echo "[$x]"; done

# P03: phase 3
--- P03
x=$( (echo n1; exit 2); echo "st=$?"; y=$(echo in; (echo deeper)); echo "$y" ); echo "$x"

# P04: phase 3
--- P04
T=$PWD; a=1; set -- p q r
x=$(a=2; cd /; set -- s t; shift; readonly ro=1; export EX=x; echo "$a $PWD $1 $#")
echo "$x"; echo "$a $# $1 ${ro-unset} ${EX-unset}"; [ "$PWD" = "$T" ] && echo home

# P05: phase 3
--- P05
x=$(trap 'echo T' EXIT; echo body); echo "$x"
x=$(trap 'echo T; exit 7' EXIT; echo body); echo "$x" $?
trap 'echo parent-exit' EXIT; x=$(echo body2); echo "$x"

# P06: phase 3
--- P06
x=$(while read l; do echo "<$l>"; done <<EOF
one
two
EOF
); echo "$x"

# P07: phase 3 (the shell writes no pipe of its own, so nothing blocks at 64 KiB)
--- P07
x=$(i=0; while [ $i -lt 20000 ]; do echo line$i; i=$((i+1)); done); echo ${#x}

# P08: phase 3
--- P08
cd /; cd "$OLDPWD"; x=$(cd -); [ "$x" = / ] && echo dash-printed; [ "$PWD" != / ] && echo back

# P09: phase 3 (refused: a question about fd 1 keeps the fork)
--- P09
x=$([ -t 1 ] && echo tty || echo pipe); echo $x
x=$(test -p /dev/stdout && echo pipe || echo other); echo $x

# P10: phase 3
--- P10
set -e; x=$(false); echo not-reached

# P11: phase 3
--- P11
x=$(if [ -n "$HOME" ]; then echo a; else echo b; fi; for i in 1 2 3; do printf %s $i; done; echo $((2+3)))
echo "$x [${i-unset}]"


# ---- Q. #331 phase 4: functions, eval and dot in the layer; the lazy fork ----
#
# A body starts in the layer and forks where it meets something the layer
# cannot carry - an external, a pipeline, a job, a question about fd 1 - and
# the child finishes it. What it printed before the fork comes first, and
# nothing it set reaches the shell.

# Q01: phase 4 (functions)
--- Q01
f() { echo "f $1-$2"; g=1; }
x=$(f a b); echo "[$x] [${g-unset}]"
r() { return 3; }; x=$(r; echo "r=$?"); echo "[$x]"
e() { exit 5; }; x=$(echo a; e; echo b); echo "[$x] $?"
x=$(h() { echo def; }; h); echo "[$x]"; command -v h >/dev/null || echo no-h

# Q02: phase 4 (eval and dot)
--- Q02
a=1; x=$(eval 'echo $a; a=2'); echo "[$x] $a"
echo 'echo small; v=1' >small.sh
x=$(. ./small.sh; echo "v=$v"); echo "[$x] [${v-unset}]"
x=$(eval 'f() { echo ev; }'; f); echo "[$x]"; command -v f >/dev/null || echo no-f

# Q03: phase 4 (a late fork keeps the order, and the state stays the child's)
--- Q03
T=$PWD; f() { :; }
x=$(a=1; echo pre; f; cd /; ls -d .; echo "post $a $PWD"); echo "[$x] [${a-unset}]"
[ "$PWD" = "$T" ] && echo home
x=$(echo a; /bin/sh -c 'exit 6'; echo "b $?"; exit 2); echo "[$x] $?"
x=$(echo a; echo b | tr b B; echo c); echo "[$x]"

# Q04: phase 4 (a `( )` and a nested `$( )` fork on their own)
--- Q04
x=$(echo 1; (echo 2; /bin/echo 3; echo 4); echo 5); echo "[$x]"
x=$(echo a; y=$(echo i; /bin/echo j); echo "$y"); echo "[$x]"
x=$({ echo in; /bin/echo ext; } >f; echo out); echo "[$x]"; cat f

# Q05: phase 4 (the EXIT trap is the child's once the body forked)
--- Q05
x=$(trap 'echo T; /bin/echo X' EXIT; echo body); echo "[$x]"
x=$(echo a; trap 'echo T' EXIT; /bin/echo e); echo "[$x]"
x=$(trap 'echo T' EXIT; /bin/echo e; exit 4); echo "[$x] $?"

# Q06: phase 4 (errexit in a function, and exec, in the forked child)
--- Q06
g() { echo in; /usr/bin/false; echo no; }; x=$(set -e; g; echo no); echo "[$x] $?"
x=$(echo a; exec /bin/echo b; echo c); echo "[$x] $?"
x=$(echo a; echo b 2>&1); echo "[$x]"

# Q07: phase 4 (read from the substitution's stdin, in a function)
--- Q07
rd() { read -r l; echo "got $l"; }
{ x=$(rd; /bin/echo after); echo "[$x]"; read -r m; echo "then $m"; } <<EOF
hello
world
EOF

# Q08: phase 4 (the fd the forked command sees is the capture)
--- Q08
f() { :; }; x=$(f; [ -t 1 ] && echo tty || echo pipe); echo $x
x=$(f; test -p /dev/stdout && echo pipe || echo other); echo $x



# ---- R. #331 phase 5: externals and pipelines spawned from the layer ----
#
# An external command or a pipeline of externals and pure builtins in a body
# that runs in the layer is spawned from there, with the capture on its fd 1,
# and the body goes on in the layer. It sees the layer's environment and
# directory; its output lands between what the body printed around it.

# R01: phase 5 (the layer's environment)
--- R01
x=$(a=1; export a; /usr/bin/env | grep '^a='; echo $a); echo "[$x] [${a-unset}]"
/usr/bin/env | grep -c '^a=' || :
export E=outer; x=$(E=inner; /usr/bin/env | grep '^E='); echo "[$x]"; /usr/bin/env | grep '^E='
x=$(b=2 /usr/bin/env | grep '^b='; echo "[${b-unset}]"); echo "$x"

# R02: phase 5 (the layer's directory)
--- R02
T=$PWD; mkdir d; : >d/inside
x=$(cd d && ls); echo "[$x]"
x=$(cd d; ls; cd ..; ls -d d); echo "[$x]"
[ "$PWD" = "$T" ] && echo home

# R03: phase 5 (order, stderr, and a body that starts with the external)
--- R03
f() { :; }
x=$(echo a; /bin/echo b; echo c; printf 'd\n' | tr d D; echo e); echo "[$x]"
x=$(/bin/echo first; echo second); echo "[$x]"
x=$(for p in a/x b/y; do basename $p; done); echo "[$x]"
x=$(f; /bin/sh -c 'echo out; echo err >&2' 2>&1; echo z); echo "[$x]"
x=$(f; { /bin/echo in; } >file; /bin/echo out); echo "[$x]"; cat file
x=$(f; /bin/sh -c '[ -t 1 ] && echo tty || echo pipe'); echo $x

# R04: phase 5 (status, errexit, a command not found)
--- R04
f() { :; }
x=$(f; /bin/sh -c 'exit 7'; echo "st=$?"); echo "[$x]"
# stderr silenced: dash reports the signal, lesh does not
{ x=$(f; /bin/sh -c 'kill -TERM $$'; echo "st=$?"); } 2>/dev/null; echo "[$x]"
x=$(set -e; /bin/echo a; /usr/bin/false; echo no); echo "[$x] $?"
x=$(a=1; printf '%s\n' x y | grep y; echo "$a $?"); echo "[$x]"
{ x=$(f; nosuch_command_331; echo "st=$?"); } 2>/dev/null; echo "[$x]"

# R05: phase 5 (a PATH the body sets is the one searched)
--- R05
mkdir a b
printf '#!/bin/sh\necho in-a\n' >a/tool; printf '#!/bin/sh\necho in-b\n' >b/tool
chmod +x a/tool b/tool
x=$(PATH=$PWD/a:$PATH; tool; echo $?); echo "[$x]"
x=$(PATH=$PWD/b:$PATH; tool; echo $?); echo "[$x]"
x=$(PATH=$PWD/a:$PATH; tool; PATH=$PWD/b; tool); echo "[$x]"
x=$(PATH=/nonexistent; tool 2>/dev/null; echo $?); echo "[$x]"
tool 2>/dev/null || echo "none $?"

# R06: phase 5 (output past a pipe's buffer)
--- R06
x=$(:; seq 1 30000; echo end); echo ${#x}
x=$(:; seq 1 30000 | tr 0 o; echo end); echo ${#x}

# R07: phase 5, #434 (a trap on a real signal: `kill $PPID` from a command in
# `$( )` ends the body as the subshell whose traps were reset died, and the
# trap does not run - spawned under a signal window, no fork since #434;
# yash's sigint1-p.tst "cmdsub ... command"). `eval "$TAKEN"`, here and below:
# the command waits until its parent took the signal - asleep again, or dead -
# since an exit before that hides who sent it (#445, #450)
--- R07
# stderr silenced: dash reports the signal, lesh does not
exec 2>/dev/null
TAKEN='while case $(ps -o state= -p ${p-$PPID}) in R*|U*) ;; *) false;; esac; do :; done'; export TAKEN
trap 'echo trapped; trap - INT' INT
x=$(/bin/sh -c 'kill -s INT $PPID; eval "$TAKEN"'; echo not printed); s=$?; echo "[$x] $s"
f() { :; }
x=$(f; /bin/sh -c 'kill -s INT $PPID; eval "$TAKEN"'; echo not printed); s=$?; echo "[$x] $s"
trap 'echo trapped-term' TERM
x=$(f; /bin/sh -c 'kill -s TERM $PPID; eval "$TAKEN"' | cat; echo not printed); s=$?; echo "[$x] $s"

# R08: phase 5, no trap: a spawned command's parent is the shell, so `kill
# $PPID` with default dispositions ends the shell itself
--- R08 [divergence: owner question on #331 phase 5 ($PPID in a layered body). dash, bash and zsh run the command under a subshell, so the kill ends the subshell, $? is 143 and `after 143` is printed; LESH_SPAWN=fork and LESH_SUBSHELL=fork do the same. -15: lesh dies of the SIGTERM]
x=$(/bin/sh -c 'kill -s TERM $PPID'; echo not printed); echo "after $?"
=== expect [status: -15]

# R09: #434 (the signal window's senders: a grandchild, one that outlives
# the command, a pipeline stage, a default-ignore signal, an ignored one,
# and a nested `( )`, whose dying subshell is the innermost)
--- R09
exec 2>/dev/null
TAKEN='while case $(ps -o state= -p ${p-$PPID}) in R*|U*) ;; *) false;; esac; do :; done'; export TAKEN
trap 'echo trapped-usr1' USR1
x=$(:; /bin/sh -c 'p=$PPID; export p; /bin/sh -c "kill -s USR1 $p; eval \"\$TAKEN\""; echo child'; echo not printed); s=$?; echo "[$x] $s"
x=$(:; /bin/sh -c 'p=$PPID; (kill -s USR1 $p; sleep 1) & sleep 0.3'; echo not printed); s=$?; echo "[$x] $s"
x=$(:; /bin/sh -c 'kill -s USR1 $PPID; eval "$TAKEN"' | cat; echo not printed); s=$?; echo "[$x] $s"
trap 'echo trapped-winch' WINCH
x=$(:; /bin/sh -c 'kill -s WINCH $PPID; eval "$TAKEN"'; echo printed); s=$?; echo "[$x] $s"
trap '' HUP
x=$(:; /bin/sh -c 'kill -s HUP $PPID; eval "$TAKEN"'; echo printed); s=$?; echo "[$x] $s"
trap 'echo trapped-term' TERM
x=$( (/bin/sh -c 'kill -s TERM $PPID; eval "$TAKEN"'; echo not printed); echo "inner $?"); s=$?; echo "[$x] $s"
echo end

# R10: #438 (a pipeline's stages had the subshell as their parent, in the
# #291 lane too: it died, no trap; the body's last command was exec'd in
# place, so its parent was the shell and the trap runs)
--- R10
exec 2>/dev/null
TAKEN='while case $(ps -o state= -p ${p-$PPID}) in R*|U*) ;; *) false;; esac; do :; done'; export TAKEN
trap 'echo trapped' INT
x=$(/bin/sh -c 'kill -s INT $PPID; eval "$TAKEN"' | cat); s=$?; echo "[$x] $s"
x=$(echo pre | /bin/sh -c 'cat; kill -s INT $PPID; eval "$TAKEN"'); s=$?; echo "[$x] $s"
x=$(/bin/sh -c 'kill -s INT $PPID; eval "$TAKEN"'); s=$?; echo "[$x] $s"
f() { :; }
x=$(f; /bin/sh -c 'kill -s INT $PPID; eval "$TAKEN"'); s=$?; echo "[$x] $s"
trap 'echo trapped-usr1' USR1
x=$(f; /bin/sh -c 'kill -s USR1 $PPID; eval "$TAKEN"; echo out'); s=$?; echo "[$x] $s"
x=$(f; true && /bin/sh -c 'kill -s USR1 $PPID; eval "$TAKEN"'); s=$?; echo "[$x] $s"
echo end


# ---- S. #331 phase 6: a `( )` in a script runs in a layer ----
#
# No terminal to hand over, so the `( )` is a layer of the shell's own process
# rather than a fork: its state comes back at the boundary, its unwinds stop
# there, and its commands are spawned from the layer (phase 5) or fork it
# where it stands (phase 4). Most cases above with a top-level `( )` run on it
# too; these are the shapes the phase names.

# S01: phase 6 (cd, and the command that runs where the body is)
--- S01
mkdir d; : >d/inside; T=$PWD
( cd d; ls ); ( cd /tmp && pwd )
[ "$PWD" = "$T" ] && echo home

# S02: phase 6 (status, exit, errexit and an exiting function stop at the boundary)
--- S02
( exit 3 ); echo $?
( exit 300 ); echo $?
( set -e; false; echo no ); echo $?
e() { exit 5; }; ( e; echo no ); echo "fn $?"
f() { ( return 7 ); echo "ret $?"; }; f
for i in 1 2; do ( break ); echo "i=$i"; done
( false ) || echo or-ok
! ( true ); echo "neg $?"

# S03: phase 6 (the body's EXIT trap runs at its boundary; the shell's does not run there)
--- S03
( trap 'echo t' EXIT; : ); echo after
( trap 'echo T; exit 7' EXIT; echo body ); echo $?
trap 'echo parent-exit' EXIT
( echo inside ); echo outside

# S04: phase 6 (nested, and the state each level hands back)
--- S04
x=1; ( x=2; ( echo $x; x=3; ( echo $x; exit 4 ); echo "inner $?" ); echo $x ); echo $x
( ( echo nested; exit 4 ); echo "inner $?" ); echo "outer $?"
a=1; set -- p q r
( a=2; set -- s t; shift; readonly ro=1; export EX=x; g() { :; }; echo "$a $1 $#" )
echo "$a $# $1 ${ro-unset} ${EX-unset}"; command -v g >/dev/null || echo no-g

# S05: phase 6 (exec's redirections last until the boundary)
--- S05
( exec >file; echo x ); echo "file: $(cat file)"
( exec 3>f3 ); { echo hi >&3; } 2>/dev/null || echo fd3-closed
( exec 2>/dev/null; ls /nonexistent ); echo "st=$?"

# S06: phase 6 (externals and pipelines spawned from the layer; #306's last command)
--- S06
( /bin/echo ext; echo b | tr b B ); echo "pipe $?"
( sh -c 'exit 6' ); echo $?
( printf 'a\nb\n' | while read l; do echo "<$l>"; done )
( a=1; export a; /usr/bin/env | grep '^a=' ); /usr/bin/env | grep -c '^a=' || :
( exec /bin/echo exec-ok; echo no )
( echo a; /bin/echo b; echo c ) >out; cat out
( x=$(/bin/echo in-cs; echo more); echo "[$x]" )
( PATH=/nonexistent; ls 2>/dev/null; echo "ls $?" ); ls / >/dev/null && echo ls-back

# S07: phase 6, #434 (under a trap, a command signalling its parent signals the
# subshell the layer stands for; an outsider's signal runs the trap after it)
--- S07
exec 2>/dev/null
TAKEN='while case $(ps -o state= -p ${p-$PPID}) in R*|U*) ;; *) false;; esac; do :; done'; export TAKEN
trap 'echo trapped-int' INT
trap 'echo trapped-term' TERM
( /bin/sh -c 'kill -s INT $PPID; eval "$TAKEN"'; echo not printed ); echo "int $?"
( :; /bin/sh -c 'kill -s TERM $PPID; eval "$TAKEN"' | cat; echo not printed ); echo "pipe $?"
( ( /bin/sh -c 'kill -s TERM $PPID; eval "$TAKEN"'; echo not printed ); echo "inner $?" ); echo "outer $?"
me=$$
( sleep 0.2; kill -s TERM $me ) &
( :; sleep 0.6; echo printed ); echo "outsider $?"
wait
trap - INT TERM
( trap 'echo sub-int' INT; /bin/sh -c 'kill -s INT $PPID; eval "$TAKEN"'; echo after-kill ); echo "subtrap $?"

# S08: phase 6, no trap: R08's divergence for `( )`
--- S08 [divergence: #331 phase 5's accepted $PPID divergence, for `( )`. dash, bash and zsh run the command under a subshell, so the kill ends the subshell, $? is 143 and `after 143` is printed; LESH_SPAWN=fork and LESH_SUBSHELL=fork do the same. -15: lesh dies of the SIGTERM]
( /bin/sh -c 'kill -s TERM $PPID'; echo not printed ); echo "after $?"
=== expect [status: -15]

# S09: phase 6 (what forks the body where it stands: ulimit, a job, an
# alias; and what it hands back)
--- S09
( ulimit -n 64; ulimit -n ); ulimit -n | grep -qv '^64$' && echo ulimit-back
( sleep 0.1 & ); echo bg-ok
( alias q='echo aliased'
q ) 2>/dev/null; q 2>/dev/null || echo no-alias
m=$(umask); ( umask 077; umask ); [ "$(umask)" = "$m" ] && echo umask-back

# S10: phase 6 (an `exec` inside a command whose own redirection holds the same
# fd: the command puts the fd back, and the layer's boundary leaves it so - G03
# in a `$( )`, and a second `exec` on the fd before it)
--- S10
exec 2>&1 9>&1
x=$( { exec 9>&1; } 6>&2 9<&-; echo in >&9 ); echo "[$x]"; echo test >&9
( exec 9>/dev/null; { exec 9>&1; } 9<&-; echo hidden >&9 ); echo shown >&9

# S11: phase 6 (a SIGINT the body sends to `$$` from a lazily forked child is
# the parent's: its trap runs after the `( )`, which goes on, with `$?` the
# kill's - yash's macOS `kill() ( ... )` wrapper, exit-p.tst:89)
--- S11
trap 'echo trapped $?' INT
k() (trap 'sleep 0' EXIT; (trap 'sleep 0' EXIT; command kill "$@"))
(exit 1)
k -INT $$
echo "st=$?"
trap '(exit 2); exit' INT
(exit 1)
k -INT $$
echo not reached


# ---- L. leshnici's builtins in a `$( )` (#433) ----
#
# Under `set -o leshnici` cat, head, tail and ls are lesh's own builtins and run
# in the layer, writing through the builtin context into the capture; dash runs
# the system's utilities in a fork. `command` keeps dash's refusal of the option
# from ending the script.

# L01: here-documents, here-strings and redirected stdin read by a builtin in
# the layer; phase 4 (#433)
--- L01
command set -o leshnici 2>/dev/null
printf 'one\ntwo\nthree\n' >f
x=$(cat <<EOF
h1
h2
EOF
); echo "[$x]"
x=$(head -n 1 <<EOF
first
second
EOF
); echo "[$x]"
x=$(head -n 2 f); echo "[$x]"
x=$(tail -n 1 f); echo "[$x]"
x=$(cat - <f; echo end); echo "[$x]"
x=$(head -n 1 <f); echo "[$x]"

# L02: a builtin in a pipeline inside `$( )`, first stage and later; phase 4,5
# (#433)
--- L02
command set -o leshnici 2>/dev/null
printf 'one\ntwo\nthree\n' >f
x=$(cat f | wc -l | tr -d ' '); echo "[$x]"
x=$(echo piped | cat); echo "[$x]"
x=$(cat f | head -n 2 | tail -n 1); echo "[$x]"
i=0; while [ $i -lt 3000 ]; do echo line$i; i=$((i+1)); done >big
x=$(cat big | tr l L | tail -n 1); echo "[$x]"
x=$(cat big); echo ${#x}

# L03: ls inside `$( )` sees no terminal: one name per line, no colour, no
# columns; the working directory a body changes comes back; phase 4 (#433)
--- L03
command set -o leshnici 2>/dev/null
mkdir d; : >d/a; : >d/b; : >d/c
x=$(ls d); echo "[$x]"
x=$(CLICOLOR=1 ls d); echo "[$x]"
x=$(cd d && ls); echo "[$x]"
x=$(ls d | wc -l | tr -d ' '); echo "[$x]"
x=$(ls nosuch 2>/dev/null || echo failed); echo "[$x]"
ls d >out; cat out


# ---- T. #439: in a plain `( )` fd 1 is the shell's own ----
# A builtin that writes fd 1 directly, or asks about it, runs in the layer;
# inside a `$( )` - one in the `( )` too - it forks, and the output is the same.

# T01: describing a name
--- T01
echo a; (type cd; command -v cd; command -V cd); echo b
(command -v no_such_cmd_x || echo none)
x=$( (type cd; command -v cd) ); echo "[$x]"
(x=$(command -v cd); echo "[$x]")
(type cd; exit 3); echo "st $?"

# T02: listings
--- T02
myv=1; export MYX=2; alias ll='ls -l'
(set) >f; grep -c '^myv=' f
(set +o) >f; grep -c 'noglob' f
(export -p) >f; grep -c MYX f
(alias ll; alias q=r; alias q); alias q 2>/dev/null || echo no-q
(umask 022; umask; umask -S); (ulimit -n) >f; [ -s f ] && echo limit
(kill -l 9)

# T03: the trap listing. No trap in the parent: lesh lists the parent's in a
# subshell, as bash does and dash does not, forked or layered alike.
--- T03
(trap); (trap 'echo sub' EXIT; trap); echo after
x=$( (trap 'echo s' EXIT; trap) ); echo "[$x]"

# T04: questions about fd 1, and paths to it
--- T04
(test -t 1 && echo tty || echo notty)
([ -t 1 ] && echo tty || echo notty) >f; cat f
(echo k >/dev/stdout; echo l >/dev/fd/1)
(echo before; type cd >&2) 2>&1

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
