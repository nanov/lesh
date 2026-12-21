# The last stage of a pipeline runs in the shell (#399), in the lesh preset,
# against `zsh -f`: `echo x | read v` sets v, a loop at the end of a pipeline
# keeps what it counted, and a builtin, a function or a brace group there
# changes the shell. An external command there forks as before. lesh's own
# option `lastpipe` holds it: on in the zsh and lesh presets, off under
# `emulate sh` and `emulate bash` - spec_dash and spec_bash run those. Not
# while the shell hands an interactive job the terminal; no case here has one.

# --- state reaches the shell --------------------------------------------------------

--- read sets a variable, and REPLY with no name
echo x | read v; echo $v; print y | read; echo $REPLY

--- a loop at the end keeps its count
n=0; printf 'a\nb\nc\n' | while read l; do n=$((n+1)); done; echo $n

--- a function and a brace group change the shell, a subshell does not
f() { g=1; }; echo a | f; echo ${g-unset}
echo a | { h=2; }; echo ${h-unset}; echo a | ( k=3 ); echo ${k-unset}

--- cd, eval and a bare assignment
echo a | cd /; pwd; echo a | eval 'q=9'; echo $q; echo a | x=2; echo $x

--- a prefix assignment stays the command's
x=1; echo a | x=2 true; echo $x

--- a function defined there is the shell's
echo a | f() { echo defined; }; f

--- a three-stage pipeline
seq 1 3 | tail -1 | read v; echo $v

--- a pipeline inside the last stage has a last stage of its own
echo a | read v | read w; echo "[$v][$w]"; echo b | { read v | read w; echo "[$w]"; }

--- in a command substitution and a subshell
x=$(echo a | read v; echo $v); echo $x; (echo b | read v; echo "[$v]"); echo "[${v-}]"

# --- control flow ------------------------------------------------------------------

--- exit there exits the shell
echo a | exit 3; echo after

--- exit runs the EXIT trap
trap 'echo T' EXIT; echo a | exit 2

--- exit in a group there
echo a | { read v; exit 5; }; echo after

--- return returns from the function
f() { echo a | return 3; echo inside; }; f; echo after $?

--- break and continue leave the loop
for i in 1 2; do echo a | break; echo no; done; echo out
for i in 1 2; do echo a | continue; echo no; done; echo out
echo a | while read l; do break; done; echo ok

--- set -e on a failing last stage
set -e; echo a | false; echo notreached

--- set -e inside a group there
set -e; echo a | { false; echo x; }; echo after

--- ZERR runs once
trap 'echo ZERR' ZERR; echo a | false; echo $?

# --- status ------------------------------------------------------------------------

--- the status is the last stage's
true | false; echo $?; false | true; echo $?; echo a | read v; echo $?; : | read v; echo $?

--- pipefail takes the rightmost failure
setopt pipefail; false | true; echo $?; (exit 3) | read v; echo $?; echo a | (exit 3) | read v; echo $?

--- a writer the shell stops reading from dies of SIGPIPE
yes | read v; echo $v $?; setopt pipefail; yes | head -1 | read v; echo $v $?

--- negated
! echo a | read v; echo $? $v

--- the last background pid is not touched
sleep 0 & p=$!; echo a | read v; [ $p = $! ] && echo same

# --- redirections and fds ----------------------------------------------------------

--- a redirection on the last stage
echo a | read v 2>/dev/null; echo $v; echo b | { read w; } 2>/dev/null; echo $w

--- under multios the pipe is read before a here-string
echo a | read v <<<b; echo $v

--- the shell's stdin is back afterwards
{ echo a | read v; read w; echo "[$v][$w]"; } <<EOF
L1
EOF

--- the shell's stdin is back after a loop and a function
f() { read v; echo "f:$v"; }
{ echo z | f; echo a | while read l; do echo "in:$l"; done; read w; echo "[$w]"; } <<EOF
L1
EOF

--- exec of a command replaces the shell
echo a | exec cat; echo after

--- exec of a redirection stays
echo a | exec 3>/dev/null; echo hi >&3 && echo fd3open

--- no descriptor is left behind
echo a | read v; echo a | exec ls /dev/fd

# --- external commands -------------------------------------------------------------

--- an external last stage forks as before
echo a | cat; echo $?; echo b | /bin/cat; echo a | sleep 0; echo $?

--- an external command's words expand in the shell, its globs and redirections do not
echo a | cat ${x:=1} 2>/dev/null; echo ${x-unset}; echo a | /bin/cat $((y=5)) 2>/dev/null; echo ${y-unset}
echo a | cat >${z:=/dev/null}; echo ${z-unset}; echo a | v=3 cat >/dev/null; echo ${v-unset}
echo a | cat "$(w=1)" 2>/dev/null; echo ${w-unset}; echo a | cat *.none_399; echo after $?

--- a failed expansion in an external command's words stops the shell
set -u; echo a | cat $nosuch; echo after $?

--- so does ${x:?} there
echo a | cat ${x:?nope}; echo after $?

--- a builtin's failed glob stops the shell
echo a | echo *.none_399; echo after $?

--- an external command started there is the shell's child
f=$(mktemp); echo a | sh -c 'echo $PPID' >$f; [ "$(cat $f)" = $$ ] && echo ppid-is-shell; rm $f

# --- presets -----------------------------------------------------------------------

--- emulate sh forks the last stage again
emulate sh; echo x | read v; echo "[$v]"; emulate zsh; echo y | read v; echo "[$v]"

--- emulate sh -c forks it inside
emulate sh -c 'echo x | read v; echo "[$v]"'; echo y | read v; echo "[$v]"

--- unsetopt lastpipe forks it [divergence: lastpipe is lesh's own option (#329); zsh has none and refuses the name]
unsetopt lastpipe; echo x | read v; echo "[$v]"; setopt lastpipe; echo y | read v; echo "[$v]"
=== expect
[]
[y]

# --- where lesh differs ------------------------------------------------------------

--- the pipe is on fd 0 before the words expand [divergence: zsh expands the last stage's words before it connects the pipe, so a substitution there reads the shell's own input - and hangs on a terminal; lesh keeps #50's order]
echo a | echo $(cat)
=== expect
a

--- exec 0< in the last stage is undone with the pipe [divergence: zsh restores a stray copy of the pipe on fd 0 and reads `a` from it afterwards; lesh gives the shell its own stdin back]
{ echo a | exec 0</dev/null; read w; echo "[$w]"; } <<EOF
L1
EOF
=== expect
[L1]

--- a bare assignment's status is its own [divergence: zsh answers the status of the stage before it, here 1; an assignment with no substitution is 0 everywhere else in both shells]
false | v=1; echo $? $v
=== expect
0 1
