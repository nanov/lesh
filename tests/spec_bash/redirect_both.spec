# bash's `&>file`, `&>>file` and `>&file`, which lesh's bash preset shares with
# zsh's (A01grammar), and `builtin`, which bypasses a function.

--- &> sends both streams to the file
{ echo out; echo err >&2; } &>f; cat f; rm -f f

--- &>> appends both
echo one >f; { echo out; echo err >&2; } &>>f; cat f; rm -f f

--- >& with a file name sends both
{ echo out; echo err >&2; } >&f; cat f; rm -f f

--- >& with a number is a dup
{ echo out; echo err >&2; } 2>&1 >&2 | cat

--- builtin bypasses a function
cd() { echo function cd; }; builtin cd /; pwd

--- command -v names a builtin by its name
command -v echo; command -V cd | head -1

--- N>&M- moves a descriptor
exec 5>f.$$; exec 6>&5-; echo a >&6; { echo b >&5; } 2>/dev/null; cat f.$$; rm f.$$
