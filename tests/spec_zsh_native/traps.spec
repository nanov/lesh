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

--- a TRAPxxx whose last command fails is no interrupt, only `return N` is
TRAPUSR1() { false; }; TRAPZERR() { false; }; f() { kill -USR1 $$; false; echo in; }; f; echo after

--- nor is the return of a function it calls
g() { return 3; }; TRAPUSR1() { g; }; f() { kill -USR1 $$; echo in; }; f; echo after

--- a TRAPDEBUG whose last command fails lets the command run
TRAPDEBUG() { false; }; echo in; echo after

--- a CHLD trap that starts a program ends
TRAPCHLD() { /usr/bin/true; }; /usr/bin/true; echo end
