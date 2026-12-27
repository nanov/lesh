# `#!sh`, an interpreter without a path (#347, zsh's A05execution). The kernel
# looks for it where the shell stands; zsh then looks along $PATH.

--- interpreter names: run by name, with an argument, and by path
mkdir t; print '#!sh\necho hi "$1"' >t/a; print '#!echo foo bar \necho' >t/b; chmod +x t/*
PATH=/bin:$PWD/t
a 1 2; b 3 | sed 's:/.*t/b:PATH:'
./t/a x; echo $?

--- interpreter names: in a subshell, a job, a substitution and a pipeline
mkdir t; print '#!sh\necho hi "$1"' >t/a; chmod +x t/a
PATH=/bin:$PWD/t
(a 1); a 2 & wait; x=$(a 3); echo $x; a 4 | cat
exec a 9

--- interpreter names: one that is nowhere
mkdir t; print '#!nosuch\n' >t/d; chmod +x t/d
PATH=/bin:$PWD/t
d 2>/dev/null; echo $?
