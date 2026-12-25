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
