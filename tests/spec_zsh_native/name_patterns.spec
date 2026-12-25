# A builtin's `-m` reads its pattern as `[[ == ]]` does (#347), in the lesh
# preset against `zsh -f`.

--- groups and ranges
f1(){}; f2(){}; g1(){}; functions +m '(f|g)1'; functions +m 'f<2->'; alias a1=1 a2=2; alias -m '(a|b)<2-3>'; unalias -m 'a<1-1>'; print $+aliases[a1] $+aliases[a2]

--- extended globs
setopt extendedglob; print -m 'a#b' aab b c; x1=1 x2=2 y1=3; typeset -m '(x|y)1'; unset -m '[xy]<2->'; print $+x2 $+x1; unset -m '(#i)X*'; print $+x1 $+y1

--- unfunction -m
f1(){}; f2(){}; g(){}; unfunction -m 'f<1-1>' 'zz*'; print $? ${(ok)functions}; unfunction -m '*'; print $? $#functions; { unfunction -x; unfunction; unfunction nope } 2>&1 | sed 's/^[^:]*://'

--- enable, disable and hash -d
setopt extendedglob; disable -m 'l(#c0,1)imit'; print ${(k)dis_builtins}; enable -m '*(limit)'; print $#dis_builtins; hash -d q1=/usr q2=/bin; hash -dm 'q<1-1>'; unhash -dm 'q<2->'; hash -d

--- whence -m looks in every table
whence -m 'ech?'; whence -vm 'ech?' 'i[fn]'; whence -wm 'ech?' 'fol?'; which -m 'ech?'; where -m 'ech?'; type -m 'ech?'; whence -pm 'ech?'; whence -m 'chdi?' 'push?'

--- whence -m and what each name is
f1() { :; }; alias ech2=x; alias -g f=1; f() { print hi; }; hash qqq=/bin/ls; whence -m 'f[0-9]' 'ech?'; whence -cm f; whence -fm f; whence -vm qqq; whence -wm qqq; whence -pm f ls; echo $?

--- whence -m's status
whence -m zz; echo $?; whence -m zz echo; echo $?; whence -m echo zz; echo $?; whence -m; echo $?
