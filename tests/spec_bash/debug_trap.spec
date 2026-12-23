# bash's DEBUG trap (#428) under the bash preset, against bash: before each
# simple command, `for` iteration, `case`, `select`, `[[ ]]`, `(( ))` and
# `for (( ))` clause, with $BASH_COMMAND; not in a function body, a `.`
# script, a subshell or a command substitution (bash's `set -T` and
# `shopt -s extdebug` are not here).

--- before each simple command, with the status of the one before
trap 'echo "D$?:$BASH_COMMAND"' DEBUG; false; x=1; echo $x

--- the trap leaves $? alone
trap 'false' DEBUG; true; echo $?; (exit 3); echo $?

--- each operand of && and ||, under ! and time
trap 'echo "D:$BASH_COMMAND"' DEBUG; true && echo a || echo b; ! false; time true 2>/dev/null

--- the compound commands that have one
trap 'echo "D:$BASH_COMMAND"' DEBUG; for i in 1 2; do :; done; for i in; do :; done
[[ -n 1 ]]; (( 1 )); case a in a) :;; esac; if true; then :; fi; while false; do :; done

--- a for (( )) clause by clause
trap 'echo "D:$BASH_COMMAND"' DEBUG; for ((i=0;i<2;i++)); do :; done

--- not before a brace group, a subshell or a function definition
trap 'echo "D:$BASH_COMMAND"' DEBUG; { echo a; }; (echo b); f() { :; }; echo c

--- the call, not the body; the body does not list it
trap 'echo "D:$BASH_COMMAND"' DEBUG; f() { echo in; trap; }; f; echo out

--- a trap set in the body stays after it
f() { trap 'echo "FD:$BASH_COMMAND"' DEBUG; echo in; }; f; echo out

--- the caller's comes back after a body that reset it
trap 'echo "D:$BASH_COMMAND"' DEBUG; f() { trap - DEBUG; echo in; }; f; echo out

--- a dot script's commands do not run it, eval's do
echo 'echo s' > debug_trap_dot; trap 'echo "D:$BASH_COMMAND"' DEBUG; . ./debug_trap_dot
eval 'echo a; echo b'; rm debug_trap_dot

--- every stage of a pipeline, in the shell
trap 'echo "D:$BASH_COMMAND" >&2' DEBUG; echo a | cat; f() { echo in; }; f | cat
{ echo b; } | cat

--- not in a subshell or a command substitution, which list it all the same
trap 'echo "D:$BASH_COMMAND"' DEBUG; (echo s; trap); x=$(echo hi; trap); echo "$x"

--- a background command runs it in the shell
trap 'echo "D:$BASH_COMMAND"' DEBUG; true & wait

--- not inside itself, but inside another trap
trap 'echo "D:$BASH_COMMAND"' DEBUG; trap 'echo usr1' USR1; kill -USR1 $$; echo x

--- errexit holds inside the trap
set -e; trap 'false' DEBUG; echo a; echo b

--- return in the trap returns from the function with its status
f() { trap '[[ $BASH_COMMAND == "echo in" ]] && return 3' DEBUG; echo in; }; f; echo "st $?"

--- exit in the trap exits before the command
trap 'exit 4' DEBUG; echo a

--- LINENO is the command's
trap 'echo "L$LINENO"' DEBUG; echo a
echo b
