# bash's posix mode, `set -o posix` (#469): what it changes for a script.

--- posix: a special builtin keeps what is assigned before it, and scripts have aliases
f() { :; }; set -o posix; shopt -o posix; x=1 :; x=2 eval 'echo $x'; echo $x; x=3 f; x=4 true; echo $x
alias a='echo al'
a; alias; echo $POSIXLY_CORRECT; set | grep -c '^f '; set +o posix; x=9 :; echo $x ${POSIXLY_CORRECT-unset}

--- posix: the errors that end a shell
set -o posix; readonly r=1
(r=2 :; echo no); echo $?; (r=2 true; echo no); echo $?; (. ./nosuch; echo no); echo $?
(eval 'if'; echo no); echo $?; (for r in 1; do :; done; echo no); echo $?; (unset r; echo no); echo $?
(: </nosuch; echo no); echo $?; (export 1a; echo no); echo $?; (eval 'export() { :; }'; echo no); echo $?

--- posix: the errors that do not
set -o posix; (shift 9; echo yes); (true </nosuch; echo yes); (cd /nosuch; echo yes); (readonly r=1; read r <<<x; echo yes)
