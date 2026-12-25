# zsh/zpty (#347): commands on terminals of their own. Against `zsh -f`.

--- the module
{
zmodload zsh/zpty; echo $?; zmodload -lF zsh/zpty; whence -w zpty
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a line there and back
{
zmodload zsh/zpty; zpty cat cat; echo $? ${REPLY//[0-9]/N}; zpty -w cat a line; zpty -r cat l; echo $?; print -r -- ${(qqqq)l}; zpty -d cat; echo $?; zpty -d cat; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- every line, and the status after the last
{
zmodload zsh/zpty; zpty p 'echo one; echo two; echo three; exit 3'; sleep 0.5; while zpty -r p l; do print -r -- ${(qqqq)l}; done; echo $?; sleep 0.5; zpty -t p; echo $?; zpty -r p; echo $?; zpty; zpty -d p; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- without waiting
{
zmodload zsh/zpty; zpty -b p 'read x; echo got $x; read y'; zpty -r p l; echo $?; zpty -rt p l; echo $? "[$l]"; zpty -w p hello; sleep 0.3; zpty -rt p l; echo $? ${(qqqq)l}; zpty -t p; echo $?; zpty -w p x; sleep 0.3; zpty -t p; echo $?; zpty -r p l; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- wrong calls
{
zmodload zsh/zpty; zpty; echo $?; zpty -d nosuch; echo $?; zpty -r nosuch; echo $?; zpty -w nosuch x; echo $?; zpty -t nosuch; echo $?; zpty x; echo $?; zpty a cat; zpty a cat; echo $?; zpty -x; echo $?; zpty -r; echo $?; zpty -dr a; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- from standard input, and without a newline
{
zmodload zsh/zpty; zpty c cat; echo from stdin | zpty -w c; zpty -r c l; print -rn -- $l; zpty -w -n c abc; zpty -w c d; zpty -r c l;print -r -- ${(qqqq)l}; zpty -n -w c 1; zpty -w c 'a b' c; zpty -r c l; print -r -- ${(qqqq)l}
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a function, the shell's variables, and a terminal on all three descriptors
zmodload zsh/zpty; f() { echo in f $1 $v; [[ -t 0 && -t 1 && -t 2 ]] && echo tty }; v=val; zpty p f arg
while zpty -r p l; do print -rn -- $l; done; zpty q 'print -r -- $1 $# $ZSH_SUBSHELL' a b; zpty -r q l; print -rn -- $l

--- until a pattern
zmodload zsh/zpty; zpty p 'echo hello world; echo more; cat'; zpty -r p l '*wor'; print -r -- $? ${(qqqq)l}
zpty -r p l '*more*'; print -r -- $? ${(qqqq)l}; zpty -d

--- echo
zmodload zsh/zpty; zpty -e p 'read x; echo got $x'; zpty -w p a; zpty -r p l; print -r -- ${(qqqq)l}; zpty -r p l; print -r -- ${(qqqq)l}

--- a list
zmodload zsh/zpty; zpty p 'sleep 5'; zpty -b q sleep 6; zpty | sed 's/[0-9][0-9]*/N/' | sort; zpty -L | sort; zpty -d p q; zpty -L
