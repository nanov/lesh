# functionargzero (#343) - on in the lesh preset, what a plain lesh starts in -
# against `zsh -f`: `$0` inside a function is the function's name and inside a
# dot script the operand as written. It is read when the call starts: with the
# option off the caller's `$0` carries through, a caller's name included. The
# sh and bash presets leave it off, as tests/spec asserts. A case never prints
# the top level's `$0`, which names the shell under test.

--- a function's $0 is its name, nested calls too
f(){ echo "f:$0"; g; }; g(){ echo "g:$0"; }; f
function h { echo "h:$0"; }; h
top=$0; f2(){ [[ $0 == f2 ]] && echo named; }; f2; [[ $0 == $top ]] && echo restored

--- a subshell and a command substitution inside see it
f(){ (echo "sub:$0"); x=$(echo "cs:$0"); echo $x; echo "${@:0:1}"; }; f

--- a dot script's $0 is the operand, a function inside it its own name
echo 'echo "p:$0"; pf(){ echo "pf:$0"; }; pf' > p.sh; . ./p.sh
mkdir d; cp p.sh d/q.sh; PATH=$PWD/d:$PATH; . q.sh

--- with the option off, the caller's $0 carries through
top=$0; f(){ [[ $0 == $top ]] && echo "f:top" || echo "f:$0"; }
f3(){ echo "$0"; unsetopt functionargzero; echo "$0"; f; }; f3
f; setopt functionargzero; f
emulate sh -c f

--- localoptions puts it back on return
top=$0; f(){ setopt localoptions; unsetopt functionargzero; [[ $0 == f ]] && echo named; g; }
g(){ echo "g:$0"; }; f; g
