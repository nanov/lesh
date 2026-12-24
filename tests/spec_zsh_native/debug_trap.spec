# zsh's DEBUG trap (#428), in the lesh preset, against `zsh -f`: before each
# command of every list (DEBUG_BEFORE_CMD, on by default), after each one
# without it, TRAPDEBUG, $ZSH_DEBUG_CMD, skipping a command by setting
# ERR_EXIT, `return` and `exit` in the trap, and the subshells, functions and
# command substitutions it reaches.

--- before each command, with the status of the one before
trap 'echo "D$?"' DEBUG; false; echo a; echo b

--- the trap leaves $? alone
trap 'false' DEBUG; true; echo $?; (exit 3); echo $?

--- once per and-or list, and before a compound command and inside it
trap 'echo "[$ZSH_DEBUG_CMD]"' DEBUG; true && echo a || echo b; ! false
for i in 1 2; do :; done; [[ 1 ]]; (( 1 )); case a in a) :;; esac; if true; then :; fi

--- a brace group, a while loop and an assignment, as zsh prints them
trap 'echo "[$ZSH_DEBUG_CMD]"' DEBUG; { echo a; echo b; }; i=0
while (( i < 2 )); do i=$((i+1)); done

--- a function definition, and the body of the call
trap 'echo "[$ZSH_DEBUG_CMD]"' DEBUG; f() { echo in; echo in2; }; f; echo out

--- ZSH_DEBUG_CMD is set only inside the trap
trap 'echo "[$ZSH_DEBUG_CMD]"' DEBUG; echo "${ZSH_DEBUG_CMD-unset}"

--- a pipeline once, not per stage
trap 'echo "[$ZSH_DEBUG_CMD]"' DEBUG; echo a | cat; echo b | { read x; echo $x; }

--- inherited by a subshell, a command substitution and a background job
trap 'echo "[$ZSH_DEBUG_CMD]" >&2' DEBUG; (echo s1; echo s2); x=$(echo hi; echo there)
echo "$x"; { echo bg; } >debug_trap_bg 2>&1 & wait; cat debug_trap_bg; rm debug_trap_bg

--- $(<file) runs no command inside
echo hello > debug_trap_file; trap 'echo "[$ZSH_DEBUG_CMD]"' DEBUG; x=$(<debug_trap_file)
echo $x; rm debug_trap_file

--- not inside another trap
trap 'echo D' DEBUG; trap 'echo usr1; echo again' USR1; kill -USR1 $$; echo x

--- not inside a ZERR trap
trap 'echo D' DEBUG; trap 'echo zerr' ZERR; false; echo x

--- the trap lists, resets and ignores like any other
trap 'echo D' DEBUG; trap; echo a; trap - DEBUG; echo b; trap '' DEBUG; trap; echo c

--- TRAPDEBUG gets the condition's number, and unfunction ends it
TRAPDEBUG() { echo "TD ${1:+set}"; }; echo a; unfunction TRAPDEBUG; echo b

--- setting ERR_EXIT in the trap skips the command, and it is off again after
trap '[[ $ZSH_DEBUG_CMD == *skip* ]] && setopt errexit' DEBUG; echo skip; echo b
[[ -o errexit ]] && echo on || echo off

--- ERR_EXIT is off while the trap runs
set -e; trap 'false' DEBUG; echo a; echo b

--- return in the trap returns from the function, with its status
f() { trap '[[ $ZSH_DEBUG_CMD == *bar* ]] && return 2' DEBUG; echo foo; echo bar; }; f
echo "st $?"

--- return at the top level ends the script
trap 'return 3' DEBUG; echo a; echo b

--- exit in the trap exits before the command
trap 'exit 4' DEBUG; echo a

--- a TRAPDEBUG that returns non-zero ends the shell with that status
TRAPDEBUG() { return 5; }; echo a

--- a trap set in a function stays, unless LOCAL_TRAPS
f() { trap 'echo FD' DEBUG; echo in; }; f; echo out
trap - DEBUG; g() { setopt localtraps; trap 'echo GD' DEBUG; echo in; }; g; echo out

--- LINENO is the command's
trap 'echo "L$LINENO"' DEBUG; echo a
echo b

--- LINENO in any trap is the command's, in a function from its definition, in $( ) on from the command
trap 'echo "Z$LINENO $(echo $LINENO)"' ZERR; false
f() {
  false; echo $LINENO $(
    echo $LINENO)
}
f
trap - ZERR; trap 'echo "U$LINENO"' USR1; trap 'false; echo "E$LINENO"' EXIT
kill -USR1 $$
exit

--- eval's commands and a dot script's
echo 'echo s' > debug_trap_dot; trap 'echo "[$ZSH_DEBUG_CMD]"' DEBUG; eval 'echo a; echo b'
. ./debug_trap_dot; rm debug_trap_dot

--- without DEBUG_BEFORE_CMD: after each command, its status, no ZSH_DEBUG_CMD
setopt nodebugbeforecmd; trap 'echo "D$?:${ZSH_DEBUG_CMD-unset}"' DEBUG; echo a; false; echo b

--- without DEBUG_BEFORE_CMD: TRAPDEBUG after the definition too
setopt nodebugbeforecmd; TRAPDEBUG() { echo "TD$?"; }; echo a; unfunction TRAPDEBUG; echo b
