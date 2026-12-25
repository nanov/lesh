# command_not_found_handle (#384). Against bash.

--- it runs in a child, with the command's words
command_not_found_handle() { echo "${FUNCNAME[0]} $# $* $BASH_SUBSHELL"; x=1; return 3; }
nosuch 'a b' c; echo $? "[$x]"

--- the command's redirections and assignments are its own
command_not_found_handle() { echo "A=$A"; env | grep '^A='; cat; echo err >&2; }
d=$(mktemp -d); A=1 nosuch <<< in >$d/o 2>$d/e; echo $? "[$A]"; cat $d/o $d/e; rm -r $d

--- in a pipeline, a substitution, a job, a subshell and process substitution
command_not_found_handle() { echo "h $*"; return 5; }
echo a | nosuch 1 | cat; echo ${PIPESTATUS[@]}
x=$(nosuch 2); echo "$? $x"; x=$(echo a; A=1 nosuch 3; nosuch 4 2>&1; echo b); echo "$? $x"
nosuch 5 & wait $!; echo $?; (nosuch 6); echo $?; cat <(nosuch 7)
f() { nosuch 8; }; f; echo $?; eval nosuch 9; echo $?; command nosuch 10; echo $?

--- the last command of -c
command_not_found_handle() { echo "h $*"; return 5; }; nosuch last

--- exec and a pathname do not run it, an empty name does
command_not_found_handle() { echo "h $*"; return 5; }
( exec nosuch a ) 2>/dev/null; echo $?; /nosuch/file 2>/dev/null; echo $?; ''; echo $?

--- zsh's name is an ordinary function
command_not_found_handler() { echo no; }; nosuch 2>/dev/null; echo $?

--- one that does not find its own command runs again, up to FUNCNEST
FUNCNEST=4; command_not_found_handle() { echo "h $*"; nosuch2; echo "st $?"; }
nosuch 2>/dev/null; echo $?
