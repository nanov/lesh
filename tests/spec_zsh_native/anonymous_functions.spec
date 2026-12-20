# zsh's anonymous functions, `() { ... } args` and `function { ... } args`,
# and the localloops option they meet in a loop, in the lesh preset, against
# `zsh -f`.

--- an anonymous function runs at once with its arguments
() { echo "$0 $# $*"; } a 'b c'

--- function with no name is one too
function { echo "kw $1"; } z

--- its body may be any command
() echo simple

--- locals stay in it
x=out; () { local x=in; echo $x; }; echo $x

--- its status is the call's
() { return 3; }; echo $?; () { false; } || echo failed

--- redirections apply around the call
() { echo hidden; } >/dev/null; () { echo shown; } 2>/dev/null

--- it leaves no function behind
() { :; }; print -r -- ${(k)functions}

--- nested, each is its own call
() { () { echo inner $1; } x; echo outer $1; } y

--- printed back inside a function
f() { () { echo body; } arg; }; whence -f f

--- ( ) with a blank is an empty subshell
( ); echo st=$?

--- a break in a function breaks the caller's loop
for i in 1 2 3; do () { echo $i; break; }; done; echo out

--- localloops keeps a break inside the call
setopt localloops; for i in 1 2; do () { echo $i; break; }; done 2>&1 | sed "s|^[^:]*:|X:|"; echo out
