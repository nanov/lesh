# zsh's parameter operators that no other shell has, and the errors of a
# parameter expansion, in the lesh preset against `zsh -f` (D04parameter).

--- ${x::=w} assigns whatever x holds
x=old; print ${x::=new} $x; y=; print ${y::=} "[$y]"

--- ${a:|b} and ${a:*b}: Array difference and intersection
a=(one '#foo' '(bar' two); b=('#foo' '(bar' three); print -- ${a:|b} / ${a:*b}

--- the right operand is an Array's name: a scalar or a hash is empty there
a=(x y z); s=y; typeset -A h; h=(y 1); print -- ${a:|s} / ${a:*s} / ${a:|h} / ${s:*a}

--- inside double quotes the left side is joined first
a=(two words); m=('one word' 'two words'); print -rl -- "${a:|m}" "${a:*m}" "${(@)a:*m}"

--- ${:*} and ${:|} are no words
f() { print $#; }; f ${:*}; f ${:|}

--- ${a:^b} zips to the shorter, ${a:^^b} repeats the shorter
a=(a b c d); b=(1 2); print -- ${a:^b} / ${a:^^b} / ${b:^^a}

--- a zip with an empty side
a=(a b c); e=(); print -- "<${a:^e}>" ${a:^^e} - ${e:^^a} - ${e:^e}.

--- a zip takes a scalar as one word
s=text; o=other; a=(x y); print -- ${s:^o} / ${s:^^a} / ${a:^^s}

--- a zip's words stay apart inside double quotes
a=('a a' b); b=(1 '2 2'); print -rl -- "${a:^b}" -- "${(@)a:^b}"

--- the right operand must be an identifier
a=(a b); (print ${a:^^^b}); print $?

--- a zip under nounset needs both sides set
a=(x); (setopt nounset; print ${a:^nope}); print $?; (setopt nounset; print ${nope:^a}); print $?

--- an error in an eval is zsh's error abort: the eval returns 1
f() { eval 'print ${(zZ+x+):-}'; print in-f $?; x='a "'; eval 'print ${(QX)x}'; print $?; }; f

--- a bad substitution in an eval returns 1
eval 'print ${x/}x${\"}'; print $?

--- ${x?} exits a script, status 1, from inside an eval too
f() { eval 'print ${unsetvar?gone}'; print not reached; }; (f); print $?

--- nounset is the error abort, status 1
(set -u; eval 'print $nope'; print in $?); print $?
