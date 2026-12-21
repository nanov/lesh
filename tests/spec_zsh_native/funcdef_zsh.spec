# zsh's `source`, an expanded function name, command_not_found_handler and
# FUNCNEST's words (#395, C04funcdef). Against `zsh -f`.

--- source runs a file as `.` does, its arguments the positional parameters
d=$(mktemp -d); print 'print -r -- $# $1' >$d/s; source $d/s a b; ( source /dev/null; print $? ); rm -rf $d

--- source looks in the current directory first
d=$(mktemp -d); cd $d; print 'print here' >s; PATH=/usr/bin:/bin source s; cd /; rm -rf $d

--- a function name is expanded
x=suffix; function f$x () { print called $0; }; fsuffix

--- command_not_found_handler runs for a missing command, its status the command's
command_not_found_handler() { print "handled $1 ($#)"; return 3; }
no_such_command_here a b; print $?
unfunction command_not_found_handler; no_such_command_here 2>/dev/null; print $?

--- FUNCNEST names the function entered, at its caller's line
( FUNCNEST=0; fn() { true; }; fn ) 2>&1 | sed -E "s/^[^:]*:[0-9]*: //"; ( FUNCNEST=0; fn() { true; }; fn ) 2>/dev/null; print $?
