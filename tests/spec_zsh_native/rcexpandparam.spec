# rcexpandparam with flags and nested expansions (#347). Against `zsh -f`.

--- flags
setopt rcexpandparam; a=(1 2 '' 'b c'); print -l x${(q)a}y ${(o)a} x${(j:,:)a}y x${(u)a}y${(O)a}z

--- a hash
setopt rcexpandparam; typeset -A h=(a 1 b 2); print -l x${(k)h}y x${(ok)h}y=${(ov)h} ; b=(${(kv)h}); echo $#b

--- nested, and a loop
setopt rcexpandparam; a=(1 2); print -l x${(q)${a}}y x${${a}}y x${(o)$(echo b a)}y x${${(o)a}#1}y x${(q)a[2]}y x${(q)a[1,2]}y x${(e)a}y; for i in ${(on)a}; do echo $i; done

--- lists that a flag makes, and an empty one
setopt rcexpandparam; a=(1 2); e=(); print -l x${(q)e}y x${(P)${:-a}}y x${(f)"$(echo a; echo b)"}y x${(s:,:)${:-a,b}}y x${(q)a:#1}y

--- ^ and ^^ behind flags
a=(1 2); print -l x${^${(q)a}}y x${(q)^a}y; setopt rcexpandparam; print -l x${^^a}y x${(q)^^a}y

--- rcexpandparam in double quotes: text after the quotes
a=(1 2); print -l "${^a[@]}"text

--- rcexpandparam in double quotes: text on both sides
a=(1 2); print -l pre"${^a[@]}"text; print -l "x${^a[@]}y"; print -l "x${^a[@]}y"z

--- rcexpandparam in double quotes: the option
setopt rcexpandparam; a=(1 2); print -l "x${a[@]}y"; print -l "${a[@]}"text; print -l pre"${a[@]}" ; print -l "x$a[@]y"

--- rcexpandparam in double quotes: the arguments
setopt rcexpandparam; set -- p q; print -l "x$@y"; print -l "$@"z; print -l "x${@}y"; print -l "x${(@)argv}y"

--- rcexpandparam in double quotes: two lists
a=(1 2) b=(x y); print -l "${^a[@]}${^b[@]}"; print -l "${^a[@]}"-"${^b[@]}"; print -l "x${^a[@]}y${b[@]}z"

--- rcexpandparam in double quotes: an empty list
a=(); print -l "x${^a[@]}y"; print -l "x${^a[@]}"z; print -l q"${^a[@]}"; print $#

--- rcexpandparam in double quotes: flags and joined forms
a=(1 2); print -l "x${(@)^a}y"; print -l "${(@)^a}"text; print -l "x${^a}y"; print -l "x${^a[*]}y"

--- rcexpandparam in double quotes: operators and slices
a=(1 2 3); print -l "${^a[@]:#2}"t; print -l "x${^a[@]/2/}y"; print -l "x${^a[2,3]}y"; print -l "x${^a[@][2,3]}y"

--- rcexpandparam in double quotes: off, in for, an array, a value
setopt rcexpandparam; a=(1 2); print -l "x${^^a[@]}y"; for i in "x${a[@]}y"; do print "[$i]"; done; b=("x${a[@]}y"); print $#b; [[ "x${a[@]}y" = x* ]]; print $?; v="x${a[@]}y"; print $v

--- rcexpandparam in double quotes: whole words
setopt rcexpandparam; a=(1 2); f() { print $#: "$@"; }; f "$a[@]" ; f "${a[@]}"b"${a[@]}"; f $a[@]x; f "a${a[@]:1}b"

--- rcexpandparam in double quotes: quoted characters stay data, others are patterns
mkdir g; cd g; : >1a.c >2b.c >"3*.c"
a=(1 "3*"); print -l "${^a[@]}"*.c; setopt nullglob; print -l "x${^a[@]}"*; setopt rcexpandparam; print -l "${a[@]}".c
