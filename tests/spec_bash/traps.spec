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

--- a signal runs the EXIT trap, and the shell dies of it
trap 'echo "T $?"; exit 7' EXIT; kill -TERM $$; echo after

--- a hang-up the same
trap 'echo "T $?"' EXIT; kill -HUP $$; echo after

--- SIGINT, SIGUSR1, SIGALRM and SIGPIPE too
exec 2>/dev/null; for s in INT USR1 USR2 ALRM PIPE XCPU XFSZ VTALRM; do (trap "echo T $s" EXIT; kill -$s $BASHPID; echo no); echo $?; done

--- in a function, a loop and an and-or list
trap 'echo T' EXIT; f() { for i in 1 2; do true && kill -TERM $$ && echo in; done; echo f; }; f; echo after

--- in eval and a dot script
trap 'echo T' EXIT; eval 'kill -TERM $$; echo in'; echo after

--- while a program runs, which goes on
trap 'echo T' EXIT; (sleep .3; kill -TERM $$) & sleep 2; echo after

--- while the shell computes, reads and waits
(trap 'echo T1' EXIT; while :; do :; done) & sleep .3; kill $!; wait $!; echo $?
(trap 'echo T2' EXIT; sleep 5 | read x; echo no) & sleep .3; kill $!; wait $!; echo $?
(trap 'echo T3' EXIT; sleep 5 & wait; echo no) & sleep .3; kill $!; wait $!; echo $?

--- the trap may run anything
trap 'echo T; echo $(echo sub); /bin/echo ext; (echo s); echo p | cat; echo end' EXIT; kill -TERM $$

--- a second signal ends the trap
trap 'echo T; kill -TERM $$; echo no' EXIT; kill -TERM $$; echo after

--- one in the trap of a shell that ends by itself
trap 'echo T; kill -TERM $$; echo no' EXIT; echo end

--- no EXIT trap any more
trap 'echo T' EXIT; trap - EXIT; kill -TERM $$; echo after

--- a trap or an ignore of the signal wins
trap 'echo T' EXIT; trap 'echo term' TERM; trap '' USR1; kill -TERM $$; kill -USR1 $$; trap - TERM; kill -TERM $$; echo after

--- a subshell's own EXIT trap
{ trap 'echo I' EXIT; sleep 5; } & sleep .3; kill $!; wait $!; echo $?

--- SIGQUIT is the shell's to ignore and not its commands'
exec 2>/dev/null; trap 'echo T' EXIT; kill -QUIT $$; sh -c 'kill -QUIT $$; echo no'; echo $?; x=$(sh -c 'kill -QUIT $$; echo no'); echo $? $x; { sh -c 'kill -QUIT $$; echo no'; echo $?; } | cat

--- without an EXIT trap it is not ignored [divergence: bash ignores it from the start; that is a sigaction in every start (#536)]
(kill -QUIT $BASHPID; echo on) 2>/dev/null; echo $?
=== expect
131

--- under set -e a signal's trap fails in a condition as well
set -e; trap false USR1; if kill -USR1 $$; :; then echo y; fi; echo z

--- and in a loop's condition, a negation and an and-or list
(set -e; trap false USR1; while kill -USR1 $BASHPID; :; do echo y; break; done; echo z); echo $?
(set -e; trap false USR1; ! { kill -USR1 $BASHPID; :; }; echo z); echo $?
(set -e; trap 'false; echo t' USR1; { kill -USR1 $BASHPID; :; } || echo o; echo z); echo $?

--- but not in a condition of its own
set -e; trap 'if false; then :; fi; echo t' USR1; if kill -USR1 $$; :; then echo y; fi; echo z

--- a Ctrl-C ends the script if the program that ran died of it
trap 'echo "T $?"' EXIT; sh -c 'kill -INT $PPID; sleep .1; kill -INT $$'; echo after

--- and not if the program took it for itself
trap 'echo "T $?"' EXIT; sh -c 'trap "exit 4" INT; kill -INT $PPID; sleep .1; kill -INT $$'; echo $?; echo after

--- in a wait it ends the script at once
trap 'echo "T $?"' EXIT; (sleep .1; kill -INT $$; sleep .2) & wait; echo after

--- and in a wait -n
trap 'echo "T $?"' EXIT; (sleep .1; kill -INT $$; sleep .2) & wait -n; echo after

--- a signal that a crash sends does not run it [divergence: bash catches ILL, TRAP, ABRT, EMT, FPE, BUS, SEGV and SYS too; a lesh that crashed runs no shell code (#536)]
(trap 'echo T' EXIT; kill -ABRT $BASHPID; echo on) 2>/dev/null; echo $?
=== expect
134

--- a SIGINT in a command substitution ends the script
trap 'echo "T $?"' EXIT; (exit 3); x=$(kill -INT $$; echo in); echo "a$x"

--- also where the program in it lives on
trap 'echo "T $?"' EXIT; echo "$(sh -c "sleep .1; kill -INT $$; sleep .1")"; echo after
