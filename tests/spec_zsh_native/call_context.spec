# Where the shell is: $funcstack and its traces, $ZSH_EVAL_CONTEXT,
# $ZSH_SUBSHELL and $SHLVL (#347).

--- a call, an eval, a dot script and an anonymous function
# The shell's own name, of a -c text, as S.
own() { print -r -- ${(@)argv/#*(zsh|lesh):/S:}; }
show() { own $funcstack \| $functrace \| $funcfiletrace \| $funcsourcetrace; print -r -- "$ZSH_EVAL_CONTEXT $zsh_eval_context[-1] $#funcstack $ZSH_SUBSHELL"; }
show
f() {
  show
  eval 'show
show'
}
f
print '
g() {
 show
}
show; g; f; print "$funcstack[1]"
[[ $ZSH_EVAL_CONTEXT == *:file ]] && print sourced; [[ $zsh_eval_context[-1] == file ]] && print again' > x.src
. ./x.src
h() { . ./x.src; }
h
x=$(show); print $x
(show)
eval 'eval show'
() { show; }
() own "$funcstack" $functrace
echo a | show | cat
print "[$funcstack]" $#funcstack $+funcstack ${(t)funcstack}

--- a trap and the substitutions
TRAPUSR1() { print $ZSH_EVAL_CONTEXT $funcstack }; kill -USR1 $$
trap 'print $ZSH_EVAL_CONTEXT $funcstack' USR2; kill -USR2 $$; print $ZSH_EVAL_CONTEXT
cat <(print $ZSH_EVAL_CONTEXT $ZSH_SUBSHELL) =(print $ZSH_EVAL_CONTEXT)
print `print $ZSH_SUBSHELL $ZSH_EVAL_CONTEXT $zsh_eval_context` $(ls $ZSH_SUBSHELL 2>&1)

--- $ZSH_SUBSHELL counts subshells, forked or not
echo $ZSH_SUBSHELL; (echo $ZSH_SUBSHELL; (echo $ZSH_SUBSHELL; echo $(echo $ZSH_SUBSHELL)))
echo $(echo $ZSH_SUBSHELL); echo $(ls / >/dev/null; echo $ZSH_SUBSHELL); echo a | echo $ZSH_SUBSHELL
echo $ZSH_SUBSHELL | cat; { echo $ZSH_SUBSHELL; } & wait; (/bin/echo x; echo $ZSH_SUBSHELL)
(print $ZSH_SUBSHELL) & wait; (print $ZSH_SUBSHELL)|cat; (print $ZSH_SUBSHELL) 2>/dev/null | cat; ((print $ZSH_SUBSHELL) | cat; ( (print $ZSH_SUBSHELL) ) )
echo $ZSH_SUBSHELL

--- $SHLVL is one more than the caller's, and one less for exec
n=$SHLVL; bash -c 'echo $(( SHLVL - $1 ))' _ $n; (exec bash -c 'echo $(( SHLVL - $1 ))' _ $n)
SHLVL=x; bash -c 'echo $SHLVL'; SHLVL=5; bash -c 'echo $SHLVL'; exec bash -c 'echo $SHLVL'
