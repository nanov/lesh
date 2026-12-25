# command_not_found_handler (#384). Against `zsh -f`.

--- it runs in a child, with the command's words and its name as $0
command_not_found_handler() { echo "$0 $# $*"; x=1; cd /; return 3; }
nosuch 'a b' c; echo $? "[$x]"; [[ $PWD = / ]] && echo moved

--- the command's redirections and assignments are its own
command_not_found_handler() { echo "A=$A"; env | grep '^A='; cat; echo err >&2; }
d=$(mktemp -d); A=1 nosuch <<< in >$d/o 2>$d/e; echo $? "[$A]"; cat $d/o $d/e; rm -r $d

--- in a pipeline, a substitution, a job, a subshell and process substitution
command_not_found_handler() { echo "h $*"; return 5; }
echo a | nosuch 1 | cat; echo $pipestatus
x=$(nosuch 2); echo "$? $x"; x=$(echo a; A=1 nosuch 3; nosuch 4 2>&1; echo b); echo "$? $x"
nosuch 5 & wait $!; echo $?; (nosuch 6); echo $?; cat <(nosuch 7)
f() { nosuch 8 }; f; echo $?; eval nosuch 9; echo $?; command nosuch 10; echo $?

--- the last command of -c
command_not_found_handler() { echo "h $*"; return 5; }; nosuch last

--- exec runs it and ends with its status
command_not_found_handler() { echo "h $*"; return 5; }
( exec nosuch a; echo no ); echo $?; exec nosuch b; echo no

--- a pathname, a file that cannot run and an empty name are not its to handle
command_not_found_handler() { echo "h $*"; return 5; }
for c in /nosuch/file ./nofile /dev/null ''; do eval "'$c'" 2>/dev/null; echo $?; done
PATH=/nosuch nosuch; echo $?

--- one that does not find its own command runs again, up to FUNCNEST
FUNCNEST=4; command_not_found_handler() { echo "h $*"; nosuch2; echo "st $?"; }
nosuch; echo $?

--- a builtin, a wait, a subshell and a pipeline inside it
command_not_found_handler() { : & wait; (echo sub); x=$(echo y); echo $x | cat; trap 'echo inner' EXIT; exit 2; }
nosuch; echo $?
