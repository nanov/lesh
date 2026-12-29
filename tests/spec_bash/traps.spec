# bash's trap (#469), where the Oils cases and debug_trap.spec do not look:
# RETURN, what `set -E` and `set -T` let through, $BASH_COMMAND, and the
# statuses of trap itself.

--- traps: RETURN set in a body stays; its $? is the one before `return`
g() { echo g; }
f() { trap 'echo RET $?' RETURN; g; echo f; return 3; }
f; echo $?; trap -p; g
f2() { false; trap 'echo RET2 $?; false' RETURN; (exit 4); }
f2; echo $?
f3() { trap 'return 9' RETURN; trap - RETURN; }; f3; echo $?

--- traps: RETURN after a dot script, and in functions under set -T
printf 'echo src\nreturn 5\n' >s
trap 'echo R $?' RETURN
g() { echo g; }
g; . ./s; echo $?
set -T; g; (g); x=$(g); echo "$x"
f() { trap - RETURN; }; f; g

--- traps: set -T takes DEBUG into calls, once before each body
f() { echo in f; g; }
g() { echo in g; }
trap 'echo "D $LINENO [$BASH_COMMAND]"' DEBUG
f
set -T
f
(echo sub)
x=$(echo cs); echo "$x"
set +T

--- traps: what ERR sees, and once per command that failed
set -E
trap 'echo "E $LINENO $? [$BASH_COMMAND]"' ERR
f() { return 3; }
f
g() { false; return 4; }
g
h() { f; }
h
eval 'false; true'
{ f; }
if true; then false; fi
true | false
x=$(exit 3)
( exit 3 )
f || true; ! f

--- traps: BASH_COMMAND in EXIT and signal traps
trap 'echo "X $? [$BASH_COMMAND]"' EXIT
trap 'echo "U $? [$BASH_COMMAND]"' USR1
kill -USR1 $$
echo "[$BASH_COMMAND]"
exit 5

--- traps: trap's own listing and statuses
trap 'a b' int SigTerm err; trap '' return; trap
trap -p TERM QUIT ERR; trap -P INT RETURN QUIT; echo $?
trap -P 2>/dev/null; echo $?
trap -pP INT 2>/dev/null; echo $?
trap - 2>/dev/null; echo $?
trap nosuch 2>/dev/null; echo $?
trap 'x' NOSUCH USR1 2>/dev/null; echo $?; trap -p USR1

--- traps: errexit after an eval and a dot script that end in a failed &&
echo 'false && true' >s
(set -e; eval 'false && true'; echo no); echo $?
(set -e; . ./s; echo no); echo $?
(set -e; eval 'false && true' || echo yes)

--- a signal ignored when the shell started cannot be trapped, and trap lists it so
ln -s "$TESTEE" bash; trap '' INT USR1
./bash -c 'trap; trap "echo got" INT; trap; kill -INT $$; echo end; trap -p INT; trap -P INT; trap "" INT; trap -p INT TERM'
./bash -c '(trap "echo got" INT; trap; kill -INT $BASHPID; echo on); echo $(trap "echo got" USR1; kill -USR1 $BASHPID; echo on)'
./bash -c 'trap "echo got" INT; ./bash -c "kill -INT \$\$; echo kept"; trap - INT; ./bash -c "kill -INT \$\$; echo kept"'

--- trap - of a signal ignored at the start changes nothing [divergence: bash 5.3 then dies of the signal, which POSIX says must stay ignored, while it goes on listing it as ignored]
ln -s "$TESTEE" bash; trap '' INT; ./bash -c 'trap - INT; kill -INT $$; echo alive'
=== expect
alive

--- a CHLD trap runs once for each process that ended (#531)
trap 'echo chld' CHLD
/usr/bin/true; echo 1; x=$(/usr/bin/true); echo 2; x=$(:); echo 3; ( : ); echo 4; echo a | read x; echo 5
/bin/echo a | /bin/cat | /bin/cat; echo 6; kill -CHLD $$; echo 7; x=$(</etc/shells); echo 8
/bin/sleep .1 & /bin/sleep .4; echo 9; /bin/sleep .1 | /bin/sleep .1 & /bin/sleep .4; echo 10
/bin/cat <(echo b); /bin/sleep .2; echo 11; /bin/sleep .1 & disown; /bin/sleep .3; echo 12

--- in wait at once, and wait goes on
trap 'echo chld' CHLD
/bin/sleep .1 & { /bin/sleep .5; echo last; } & wait; echo "s $?"
{ /bin/sleep .5; echo last; exit 7; } & p=$!; /bin/sleep .1 & wait $p; echo "s $?"
/bin/sleep .1 & /bin/sleep .4 & wait -n; echo "n $?"; wait; echo end

--- under posix it ends wait with 128 and the signal
set -o posix; trap 'echo chld' CHLD; s=$((128 + $(kill -l CHLD)))
{ /bin/sleep .1; exit 7; } & wait $!; [ $? = $s ]; echo $?; wait $!; echo $?
/bin/sleep .1 & /bin/sleep .4 & wait; [ $? = $s ]; echo $?; wait; echo $?

--- a trap runs before the right side of && and || (#533)
trap 'echo T' USR1; kill -USR1 $$ && echo x; ! kill -USR1 $$ || echo y; true && kill -USR1 $$ && echo "z $?"
{ kill -USR1 $$; false; } || echo "f $?"; kill -USR1 $$ && false || echo g; if kill -USR1 $$ && echo c; then echo i; fi
kill -USR1 $$ && trap - USR1; echo end

--- the left side's status decides, not the trap's, unless the trap leaves
trap '(exit 7)' USR1; kill -USR1 $$ && echo "x $?"
"$TESTEE" -c 'trap "exit 5" USR1; kill -USR1 $$ && echo no'; echo $?
trap 'echo T; break' USR1; for i in 1 2; do kill -USR1 $$ && echo no; echo no; done
trap 'echo T; continue' USR1; for i in 1 2; do kill -USR1 $$ && echo no; echo no; done; echo end

--- also before an external command, exec, a subshell and one in a subshell
"$TESTEE" -c 'trap "echo T" USR1; kill -USR1 $$ && /bin/echo x'
"$TESTEE" -c 'trap "echo T" USR1; kill -USR1 $$ && exec /bin/echo x'
trap 'echo T' USR1; kill -USR1 $$ && (echo s)
x=$(trap 'echo U' USR1; /bin/sh -c 'kill -USR1 $PPID' && echo x; :); echo $x
(trap 'echo U' USR1; /bin/sh -c 'kill -USR1 $PPID' && /bin/echo x; :)
