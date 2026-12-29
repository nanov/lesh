# zsh's traps beyond POSIX's, in the lesh preset, against `zsh -f`: ZERR and
# its bash spelling ERR, the TRAPxxx functions, an EXIT trap set in a function
# running when that function returns, LOCAL_TRAPS and POSIX_TRAPS, `trap`'s
# listing, `return` from a trap, and `wait` cut short by a trapped signal.

--- ZERR runs after a failing command, with its status
trap 'echo "zerr $?"' ZERR; false; echo after $?; (exit 3); echo end

--- ERR is the same condition, and lists under the name it was set by
trap 'echo e' ERR; false; trap; trap - ERR; trap 'echo z' ZERR; trap

--- not where errexit would not look: conditions, && and || operands, !
trap 'echo zerr' ZERR; if false; then :; fi; false && true; ! true; false || true
while false; do :; done; true && false; echo end

--- once per failure, not again from the brace group, if, loop or call it is in
trap 'echo zerr' ZERR; { false; }; if true; then false; fi
for i in 1; do false; done; f() { false; }; f; echo end

--- a function's later commands reset it: the call's own status fails again
trap 'echo "zerr $?"' ZERR; f() { false; echo in; return 3; }; f; echo $?

--- not inside a function called where the status is tested
trap 'echo zerr' ZERR; f() { false; echo in; }; f || echo no; echo end

--- a subshell fails inside and then as a command
trap 'echo zerr' ZERR; (false); echo end

--- not from inside its own body
trap 'echo zerr; false' ZERR; false; echo end

--- ZERR before errexit, once
trap 'echo zerr' ZERR; set -e; echo before; false; echo not reached

--- return in a ZERR trap returns from the function, with its status
trap 'echo trap; return 42' ZERR; f() { false; echo broken; }; f; echo "st $?"

--- return 0 in the trap is still a return
trap 'echo trap; return 0' ZERR; f() { false; echo broken; }; f; echo "st $?"

--- a TRAPZERR that returns 0 lets the function go on
TRAPZERR() { echo trap; return 0; }; f() { false; echo goes on; }; f; echo "st $?"

--- a TRAPZERR that returns non-zero ends the shell with that status
TRAPZERR() { echo trap; return 42; }; f() { false; echo no; }; f; echo no

--- a TRAPZERR in a subshell ends only the subshell
f() { TRAPZERR() { echo trap; return 42; }; false; echo no; }; (f); echo "working $?"

--- ZERR on a failing return, in the function
trap 'echo "zerr $?"' ZERR; f() { return 3; }; f; echo "st $?"

--- TRAPZERR gets the condition's number
TRAPZERR() { echo "arg ${1:+set}"; }; false

--- defining TRAPxxx sets the trap, and unfunction takes it away
TRAPZERR() { echo tz; }; false; unfunction TRAPZERR; false; trap; echo end

--- trap - removes the TRAPxxx function
TRAPZERR() { echo tz; }; trap - ZERR; functions TRAPZERR; echo "st $?"

--- a trap command replaces the TRAPxxx function
TRAPUSR1() { echo fn; }; trap 'echo cmd' USR1; functions TRAPUSR1 >/dev/null; echo "st $?"
kill -USR1 $$; echo end

--- TRAPUSR1 runs on the signal, with its number
TRAPUSR1() { echo "got $1"; }; kill -USR1 $$; echo end

--- the listing shows a TRAPxxx as its definition
TRAPINT() { print INT1; }; trap

--- the listing quotes only what needs quoting
trap int INT; trap 'echo a b' TERM; trap quit 3; trap '' USR2; trap

--- trap - alone resets every trap
trap int INT; trap x EXIT; trap 'echo z' ZERR; trap -; trap; echo end

--- an EXIT trap set in a function runs when the function returns
f() { trap 'echo f-exit' EXIT; echo in f; }; f; echo after; trap

--- nested function EXIT traps, innermost first, each restoring the one before
f1() { trap 'print EXIT1' EXIT; f2() { trap 'print EXIT2' EXIT; }; f2; echo between; }; f1

--- TRAPEXIT in a function is the same
f1() { TRAPEXIT() { print EXIT1; }; f2() { TRAPEXIT() { print EXIT2; }; }; f2; }; f1

--- trap - EXIT in an inner function leaves the outer one's
f1() { trap 'print EXIT1' EXIT; f2() { trap - EXIT; }; f2; echo back; }; f1

--- the shell's own EXIT trap stays the shell's
trap 'echo shell-exit' EXIT; f() { trap 'echo f-exit' EXIT; }; f; echo after

--- $? in a function's EXIT trap is the function's status, and stays so
f() { trap 'echo "trap $?"; true' EXIT; return 3; }; f; echo "st $?"

--- return in a function's EXIT trap returns from the caller
inner() { trap 'return 3' EXIT; return 2; }; outer() { inner; return 1; }; outer; echo "st $?"

--- exit runs each function's EXIT trap on the way out
(f1() { trap 'echo f1 going' EXIT; exit; echo no; }; f2() { trap 'echo f2 going' EXIT; f1; echo no; }; f2)

--- errexit leaves without them
(f() { trap 'echo f going' EXIT; set -e; false; echo no; }; f); echo "st $?"

--- a top-level TRAPEXIT runs at the shell's exit
TRAPEXIT() { echo "exited $1"; }; echo body

--- under POSIX_TRAPS an EXIT trap set in a function is the shell's
setopt posixtraps; f() { trap 'echo shell-exit' EXIT; }; f; echo after

--- a POSIX EXIT trap is saved under a native one set in a function
emulate sh -c 'trap "echo posix exit" EXIT'; f() { trap 'echo native' EXIT; echo in; }; f; echo out

--- localtraps puts a signal's trap back when the function returns
trap 'echo outer' USR1; f() { setopt localtraps; trap 'echo inner' USR1; kill -USR1 $$; }; f
kill -USR1 $$

--- localtraps puts back a TRAPxxx function the call removed
TRAPZERR() { echo err; }; f() { setopt localoptions localtraps; unfunction TRAPZERR; false; echo in; }
f; false; unfunction TRAPZERR; echo end

--- localtraps removes a TRAPxxx the call defined
f() { setopt localtraps; TRAPUSR2() { echo no; }; }; f; f; functions TRAPUSR2 >/dev/null; echo "st $?"

--- exit takes arithmetic
f() { exit $?+8; }; trap f EXIT; (exit 7); exit

--- return takes arithmetic
f() { return 2+4; }; f; echo $?

--- wait returns when a trapped signal arrives, and the trap runs
trap 'echo got' USR1; { sleep 1; kill -USR1 $$; sleep 1; exit 7; } & p=$!
wait $p; echo "first $?"; wait $p; echo "second $?"

--- an empty then or else body runs nothing
false; if true; then fi; echo $?; if false; then else echo else; fi

--- a loop that ends on a short-circuited body does not fail under errexit
set -e; i=0; while (( ! i++ )); do false && true; done; echo ok

# --- TRAPEXIT and substitutions (#482) -------------------------------------------

--- a TRAPEXIT runs at the end of every $( ), its output captured
TRAPEXIT() { print bye; }
y=$(print z); print $y; y=$(/bin/echo z); print $y; y=$(print z | cat); print $y; y=$(); print "[$y]"
y=`print q`; print "$y $(print w)"; y=$( (print a) ); print $y; y=$(print $(print b)); print $y

--- and of <( ), >( ) and =( )
TRAPEXIT() { print bye; }
cat <(print x); cat <(/bin/echo x); print x > >(cat); cat =(print q)

--- but not of $(<file), a subshell, a pipeline stage, a job or an exec
TRAPEXIT() { print bye; }; d=$(mktemp -d)
print hi >${d%%[[:space:]]*}/f; print "[$(<${d%%[[:space:]]*}/f)]"; rm -r ${d%%[[:space:]]*}
( print a; print $(print b) ); print c | cat; { print $(print d) } & wait; y=$(exec /bin/echo e); print $y

--- nor where a function hides it, unless posixtraps
f() { y=$(print z); print $y; }; TRAPEXIT() { print bye; }; f
setopt posixtraps; TRAPEXIT() { print bye; }; f

--- one that a function set runs for the function's own substitutions
f() { TRAPEXIT() { print bye; }; print $(print z); print in; }; f; print $(print w)

--- the body may change it
TRAPEXIT() { print bye; }
print $(TRAPEXIT() { print other; }; print z); print $(trap - EXIT; print z); print $(unset -f TRAPEXIT; print z)

--- a return in it is the status, unless exit gave one
TRAPEXIT() { return 7; }
y=$(true); print $?; y=$(exit 3); print $?; unset -f TRAPEXIT
( TRAPEXIT() { return 7; }; true ); print $?; ( TRAPEXIT() { return 7; }; exit 3 ); print $?
( trap 'return 7' EXIT; exit 3 ); print $?; ( trap 'false' EXIT; true ); print $?; ( TRAPEXIT() { false; }; true ); print $?

--- under -c too
TRAPEXIT() { return 7; }; true

--- ${x?word} ends a subshell without its EXIT trap
( trap 'print bye' EXIT; print ${x?gone} ); print $?; y=$(trap 'print bye' EXIT; print ${x?gone}); print "$? [$y]"

--- the EXIT trap is the shell's own: no pipeline stage lists it
(
( zmodload zsh/system; trap 'echo x' EXIT; trap | cat ); echo =1
( zmodload zsh/system; trap 'echo x' EXIT; trap | cat; trap ); echo =2
( zmodload zsh/system; trap 'echo u' USR1; trap | cat; echo -; trap ); echo =3
( zmodload zsh/system; trap 'echo i' INT; trap | cat; echo -; (trap); echo -; echo $(trap) ); echo =4
( zmodload zsh/system; trap 'echo x' EXIT; { trap 'echo y' EXIT; trap; } | cat; trap ); echo =7
( zmodload zsh/system; trap 'echo x' EXIT; trap 'echo d' DEBUG; trap | cat ); echo =8
( zmodload zsh/system; trap 'echo x' EXIT; trap & wait; trap ); echo =10
( zmodload zsh/system; f() { trap 'echo x' EXIT; trap | cat; echo in; }; f ); echo =11
( zmodload zsh/system; TRAPEXIT() { echo fe; }; trap | cat; echo -; trap ); echo =12
( zmodload zsh/system; TRAPUSR1() { echo fe; }; trap | cat; echo -; trap; (trap) ); echo =13
( zmodload zsh/system; trap 'echo x' EXIT; trap >/dev/null; trap 2>&1 | cat ); echo =15
( zmodload zsh/system; setopt posixtraps; trap 'echo x' EXIT; trap | cat; (trap) ); echo =16
( zmodload zsh/system; trap 'echo a' 0; echo $(trap; echo b) $(trap 'echo c' EXIT; trap) ); echo =17
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a TRAPxxx has a status only from return
(
( zmodload zsh/system; TRAPUSR1() { false; }; kill -USR1 $sysparams[pid]; echo e $? ); echo =$?
( zmodload zsh/system; TRAPUSR1() { return 0; }; kill -USR1 $sysparams[pid]; echo e $? ); echo =$?
( zmodload zsh/system; TRAPUSR1() { h() { return 4; }; h; }; kill -USR1 $sysparams[pid]; echo e $? ); echo =$?
( zmodload zsh/system; TRAPUSR1() { nope; }; f() { kill -USR1 $sysparams[pid]; echo in $?; }; f; echo e $? ); echo =$?
( zmodload zsh/system; TRAPINT() { false; }; kill -INT $sysparams[pid]; echo e $? ); echo =$?
( zmodload zsh/system; TRAPINT() { return 2; }; kill -INT $sysparams[pid]; echo e $? ); echo =$?
( zmodload zsh/system; TRAPINT() { return $(( 128 + $1 )); }; f() { kill -INT $sysparams[pid]; echo in; }; f; echo e $? ); echo =$?
( zmodload zsh/system; TRAPZERR() { return 2; }; false; echo e $? ); echo =$?
( zmodload zsh/system; TRAPZERR() { false; }; f() { false; echo in $?; }; f; echo e $? ); echo =$?
( zmodload zsh/system; TRAPZERR() { return 2; }; f() { false; echo in $?; }; f; echo e $? ); echo =$?
( zmodload zsh/system; TRAPDEBUG() { false; }; echo a; echo b $? ); echo =$?
( zmodload zsh/system; trap 'return 3' USR1; f() { kill -USR1 $sysparams[pid]; echo in $?; }; f; echo e $? ); echo =$?
( zmodload zsh/system; trap 'false' USR1; f() { kill -USR1 $sysparams[pid]; echo in $?; }; f; echo e $? ); echo =$?
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- exit and return in a trap give the last command's status
(
( zmodload zsh/system; trap 'false; return' USR1; f() { kill -USR1 $sysparams[pid]; echo in $?; }; f; echo e $? ); echo =$?
( zmodload zsh/system; trap '(exit 4); exit' USR1; f() { kill -USR1 $sysparams[pid]; echo in $?; }; f; echo e $? ); echo =$?
( zmodload zsh/system; TRAPUSR1() { (exit 4); exit; }; kill -USR1 $sysparams[pid]; echo e $? ); echo =$?
( zmodload zsh/system; trap '(exit 4); exit' EXIT; (exit 3) ); echo =$?
( zmodload zsh/system; TRAPEXIT() { (exit 4); exit; }; (exit 3) ); echo =$?
( zmodload zsh/system; TRAPEXIT() { (exit 4); return; }; (exit 3) ); echo =$?
( zmodload zsh/system; TRAPEXIT() { return 6; }; (exit 3) ); echo =$?
( zmodload zsh/system; f() { trap '(exit 4); return' EXIT; (exit 3); }; f; echo $? ); echo =$?
( zmodload zsh/system; f() { TRAPEXIT() { return 6; }; (exit 3); }; f; echo $? ); echo =$?
( zmodload zsh/system; f() { TRAPEXIT() { (exit 5); }; (exit 3); }; f; echo $? ); echo =$?
( zmodload zsh/system; f() { TRAPEXIT() { return 0; }; (exit 3); }; f; echo $? ); echo =$?
( zmodload zsh/system; f() { TRAPEXIT() { return; }; (exit 3); }; f; echo $? ); echo =$?
( zmodload zsh/system; f() { TRAPEXIT() { return 6; }; return 2; }; f; echo $? ); echo =$?
( zmodload zsh/system; f() { trap 'return 6' EXIT; return 2; }; f; echo $? ); echo =$?
( zmodload zsh/system; trap 'exit' EXIT; (exit 3) ); echo =$?
( zmodload zsh/system; f() { TRAPEXIT() { return 6; }; (exit 3); }
f
echo $? ); echo =$?
( zmodload zsh/system; x=$(f() { TRAPEXIT() { return 6; }; :; }; f; echo no); echo $? $x ); echo =$?
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a TRAPxxx whose last command fails is no interrupt, only `return N` is
TRAPUSR1() { false; }; TRAPZERR() { false; }; f() { kill -USR1 $$; false; echo in; }; f; echo after

--- nor is the return of a function it calls
g() { return 3; }; TRAPUSR1() { g; }; f() { kill -USR1 $$; echo in; }; f; echo after

--- a TRAPDEBUG whose last command fails lets the command run
TRAPDEBUG() { false; }; echo in; echo after

--- a CHLD trap that starts a program ends
TRAPCHLD() { /usr/bin/true; }; /usr/bin/true; echo end

# A SIGNAL IGNORED WHEN THE SHELL STARTED (#495). POSIX's shells leave it alone
# whatever `trap` says; zsh takes the trap like any other. `trap '' SIG` and a
# second shell set it up.

--- a trap on a signal that was ignored at the start takes effect
trap '' INT HUP TERM; for s in INT HUP TERM; do "$TESTEE" -fc "trap 'echo got' $s; trap; kill -$s \$\$; echo end"; done
trap '' USR1; "$TESTEE" -fc "trap '' USR1; trap; kill -USR1 \$\$; trap 'echo now' USR1; kill -USR1 \$\$; echo end"

--- a TRAPxxx function does too
trap '' INT TERM; "$TESTEE" -fc 'TRAPINT() { echo fn $1 }; trap; kill -INT $$; echo end'
"$TESTEE" -fc 'zmodload zsh/system; (TRAPTERM() { echo fn $1; return 0 }; trap; kill -TERM $sysparams[pid]; echo on); echo end'

--- trap - gives it the default action, which ends the shell
trap '' INT; "$TESTEE" -fc 'trap - INT; kill -INT $$; echo no' 2>/dev/null; echo $?
"$TESTEE" -fc 'trap "echo x" INT; trap - INT; trap; kill -INT $$; echo no' 2>/dev/null; echo $?
"$TESTEE" -fc 'TRAPINT() { echo x }; unfunction TRAPINT; kill -INT $$; echo no' 2>/dev/null; echo $?
"$TESTEE" -fc 'trap "echo x" INT; trap -; kill -INT $$; echo no' 2>/dev/null; echo $?

--- a command inherits what the trap left
trap '' INT; c='"$TESTEE" -fc "kill -INT \$\$; echo ignored"; echo $?'; export c
"$TESTEE" -fc 'eval $c'; "$TESTEE" -fc "trap '' INT; eval \$c"; "$TESTEE" -fc 'trap "echo x" INT; eval $c' 2>/dev/null
"$TESTEE" -fc 'trap - INT; eval $c' 2>/dev/null

--- a subshell of such a trap has the default action, and may set its own
trap '' INT; "$TESTEE" -fc 'zmodload zsh/system; trap "echo x" INT; (kill -INT $sysparams[pid]; echo no) 2>/dev/null; echo $?'
"$TESTEE" -fc 'zmodload zsh/system; (trap "echo sub" INT; trap; kill -INT $sysparams[pid]; echo on); echo $(trap "echo cs" INT; trap; kill -INT $sysparams[pid]; echo on)'

--- a trap set before emulate sh stays, and can still be changed
trap '' INT; "$TESTEE" -fc 'trap "echo x" INT; emulate sh; trap; kill -INT $$; trap - INT; kill -INT $$; echo no' 2>/dev/null; echo $?

--- the ignore of a signal nobody trapped goes on in a subshell [divergence: zsh's `( )` and `$( )` put it back at its default, so a hangup ends the subshells of a script that nohup started; lesh keeps it, as sh and bash do]
trap '' HUP; "$TESTEE" -fc 'zmodload zsh/system; (kill -HUP $sysparams[pid]; echo kept); echo $(kill -HUP $sysparams[pid]; echo kept)'
=== expect
kept
kept

--- a substitution lists the TRAPEXIT that runs at its end (#319)
TRAPEXIT() { echo hi }; x=$(trap); echo "<$x>"; x=`trap`; echo "<$x>"; x=$(:; eval trap); echo "<$x>"; echo "$( (trap); trap )"; cat <(trap | grep hi)

--- a function lists none its caller set, unless posixtraps
TRAPEXIT() { echo hi }; f() { trap; echo "$(trap)" }; f; g() { TRAPEXIT() { echo ho }; trap; f }; g; unfunction TRAPEXIT; setopt posixtraps; TRAPEXIT() { echo hi }; f

# WHAT A CHLD TRAP HEARS OF (#531): one job that is not in the foreground, not a
# process and not a signal.

--- a CHLD trap hears of no foreground command, pipeline, subshell or substitution
trap 'echo chld' CHLD
/usr/bin/true; /usr/bin/true; echo 1; x=$(/usr/bin/true); x=$(:); echo 2; /bin/echo a | /bin/cat; echo a | read x; echo 3
( : ); ( /usr/bin/true ); echo 4; for i in 1 2 3; do /usr/bin/true; done; echo 5; ! /usr/bin/true; echo 6
/bin/cat <(echo b); kill -CHLD $$; echo 7

--- once of each background job, a pipeline or a group being one
trap 'echo chld' CHLD
/bin/sleep .1 & /bin/sleep .4; echo 1
/bin/sleep .1 & /bin/sleep .1 & /bin/sleep .4; echo 2
/bin/sleep .1 | /bin/sleep .1 & /bin/sleep .4; echo 3
{ /usr/bin/true; /usr/bin/true; } & /bin/sleep .3; echo 4
coproc /bin/sleep .1; /bin/sleep .4; echo 5

--- of none in a subshell, and of none that was disowned
trap 'echo chld' CHLD
x=$(/bin/sleep .1 & wait); ( /bin/sleep .1 & wait ); echo 1; /bin/sleep .1 & disown; /bin/sleep .3; echo 2
( trap 'echo own' CHLD; /bin/sleep .1 & wait ); echo 3

--- in wait at once, and wait goes on
trap 'echo chld' CHLD
/bin/sleep .1 & { /bin/sleep .5; echo last; } & wait; echo "s $?"
{ /bin/sleep .5; echo last; (exit 7) } & p=$!; /bin/sleep .1 & wait $p; echo "s $?"
trap 'echo "in $?"' CHLD; { /bin/sleep .1; (exit 7) } & (exit 3); wait $!; echo "s $?"

--- the trap may wait for, or disown, the job that is waited for
trap 'echo c; wait %2; echo d' CHLD; /bin/sleep .1 & /bin/sleep .5 & wait; echo r
trap 'echo c; disown %2; echo d' CHLD; /bin/sleep .1 & /bin/sleep .5 & wait %2; echo r

--- once for a stop and once for the end, not for the start after it
trap 'echo chld' CHLD
/bin/sleep 1 & p=$!; /bin/sleep .1; echo 1; kill -STOP $p; /bin/sleep .3; echo 2; kill -CONT $p; /bin/sleep .1; echo 3; wait; echo 4

--- of no job that had ended before the trap was set, nor while the trap runs
/bin/sleep .1 & /bin/sleep .3; trap 'echo chld' CHLD; /usr/bin/true; echo 1
trap 'echo chld; [[ -n $n ]] || { n=1; /bin/sleep .5 }' CHLD; /bin/sleep .1 & /bin/sleep .3 & /bin/sleep .2; echo 2; wait; echo 3

--- a job that ends while the trap waits for a program is dropped, one that ends before or after that is not
zmodload zsh/zselect; r() { /bin/sleep .1 & /bin/sleep .25 & wait; echo end; }
trap 'echo chld; zselect -t 40' CHLD; r
trap 'echo chld; /bin/sleep .4' CHLD; r
trap 'echo chld; zselect -t 40; /usr/bin/true' CHLD; r
trap 'echo chld; /usr/bin/true; zselect -t 40' CHLD; r
f() { zselect -t 40; }; trap 'echo chld; f' CHLD; r

--- TRAPCHLD the same, with the signal in $1
TRAPCHLD() { echo "fn $(kill -l $1)"; }; /usr/bin/true; echo 1; /bin/sleep .1 & wait; echo 2
"$TESTEE" -fc 'TRAPCHLD() { echo c; return 1; }; /bin/sleep .1 & /bin/sleep .3 & wait; echo no'; echo end

--- exit and return in a trap that wait runs
"$TESTEE" -fc 'trap "exit 3" CHLD; /bin/sleep .1 & /bin/sleep .3 & wait; echo no'; echo $?
f() { /bin/sleep .1 & /bin/sleep .3 & wait; echo no; }; trap 'echo c; return 3' CHLD; f; echo $?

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

--- a trap that fails there is tested, as the left side is, and TRAPUSR1 decides with its status
"$TESTEE" -fc 'set -e; trap "false; echo T" USR1; kill -USR1 $$ && echo x; echo end'; echo $?
trap 'echo Z' ZERR; trap 'false; echo T' USR1; kill -USR1 $$ && echo x
TRAPUSR1() { echo T; return 0; }; kill -USR1 $$ && echo x
"$TESTEE" -fc 'TRAPUSR1() { echo T; return 1; }; kill -USR1 $$ && echo no; echo no' || :; echo end

--- a hang-up ends the script with 1, after its EXIT trap
trap 'echo "T $?"' EXIT; (exit 3); kill -HUP $$; echo after

--- or as the trap says
trap 'echo T; exit 7' EXIT; kill -HUP $$; echo after

--- TRAPEXIT and zshexit as well
zshexit() { echo Z }; TRAPEXIT() { echo "T $1" }; kill -HUP $$; echo after

--- in a function the function's EXIT trap is the one
trap 'echo T' EXIT; f() { trap 'echo "F $?"' EXIT; kill -HUP $$; echo in }; f; echo after

--- with none outside it
f() { trap 'echo "F $?"' EXIT; kill -HUP $$; echo in }; f; echo after

--- and no always list
trap 'echo T' EXIT; { kill -HUP $$; echo in } always { echo al }; echo after

--- a subshell's
{ trap 'echo I' EXIT; sleep 5 } & sleep .3; kill -HUP $!; wait $!; echo $?

--- no other signal runs it
trap 'echo T' EXIT; kill -TERM $$; echo after

--- under set -e a signal's trap is a part of the condition
set -e; trap false USR1; if kill -USR1 $$; :; then echo y; fi; echo z

--- the shell's EXIT trap runs for a hang-up in a function as well [divergence: zsh puts the outer EXIT trap aside in a function, so a script's cleanup is skipped if the signal comes there (#536)]
trap 'echo T' EXIT; f() { kill -HUP $$; echo in }; f; echo after
=== expect [status: 1]
T

--- a TRAPxxx that interrupts a builtin leaves with the builtin's status, one that interrupts a program with its own (#535)
for c in 'kill -USR1 $$' 'f() { kill -USR1 $$; echo in; }; f' 'false; kill -USR1 $$ 99999999 2>/dev/null' '/bin/sh -c "kill -USR1 \$PPID; exit 9"' 'kill -INT $$' '/bin/sleep .3 & p=$!; { /bin/sleep .1; kill -USR1 $$; } & wait $p' '{ /bin/sleep .1; kill -USR1 $$; } & /bin/sleep .3 | read x' '{ /bin/sleep .1; kill -INT $$; } & /bin/sleep .3 | read x'; do "$TESTEE" -fc "TRAPUSR1() { return 4; }; TRAPINT() { return 5; }; $c; echo no"; echo "$? $c"; done

--- the shell's EXIT trap runs after a TRAPxxx that interrupts [divergence: zsh runs none then, so a script's cleanup is skipped (#535)]
trap 'echo cleaned' EXIT; TRAPUSR1() { return 4; }; kill -USR1 $$; echo no
=== expect
cleaned
