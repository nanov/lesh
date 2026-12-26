# `$^name`, `"${^a[@]}"` and modifiers after an unbraced switch (#347).

--- $^name is ${^name}
set -- a b; a=(1 2 3); print x$^@y x$^a x$^*y; print $^a$^@ $^a-$a; print -l "x$^@y" "x$^a"
print x$^^a; setopt rcexpandparam; print x$^^a; f() { print -l $^@:t $^*:h ; print $^argv; }; f a/b c/d
print $^1 $^# $^?

--- a field each in double quotes
set -- a 'b c' ''; a=(a 'b c' ''); print -l "x${^@}y" "x${^@}y$@z" "${^@}" x"$^@" "x$^*y"
print -l "x${^a[@]}y" "x${(@)^a}y" "${(@)^a}/bin" "x${^a}y" "x$^a[@]y" "x${(@)a}y"
set --; print -l "x${^@}y" 1; a=(); print -l x$^a 2 x${^a}y "x${(@)^a}"
a=(x y); b=(1 2); print "${(@)^a}${(@)^b}"

--- modifiers after $=name and $~name
a=(x/b y/c); print $~a:t $=a:t $=a[1]:t; echo "$a[1]:t $=a[1]:t"

--- the flag (*) is extendedglob for one expansion
print -r -- ${(*)=${(@s.+.):-A+B}/(#b)(?)/-${(L)match[1]} ${match[1]}}; x=aaab; print ${(*)x##a#} ${x##a#}

--- (( $#$ -gt 1 && $#$ = ${#$} )) && print pid; x="a$#$b"; (( $x = a${#$}
[[ $#$ -gt 1 && $#$ = ${#$} ]] && print pid; x="a$#$b"; [[ $x = a${#$}b ]] && print quoted

--- set -- a b; print $#$x > /dev/null; print $# $#1 $#x; setopt posixiden
set -- a b; print $#$x > /dev/null; print $# $#1 $#x; setopt posixidentifiers; print $#$
