# A flagged expansion where one string is wanted, an assignment or a side of [[ ]]:
# zsh neither splits nor sorts there (#347). Answers from zsh 5.9.

--- x=(c a b c); y=${(o)x}; print $y; y="${(@o)x}"; print $y; y=${(On)x}; 
x=(c a b c); y=${(o)x}; print $y; y="${(@o)x}"; print $y; y=${(On)x}; print $y; y=${(uo)x}; print $y; y=(${(o)x}); print $y; print ${(o)x}

--- x=(c a b); (( ${(o)x} == 'c a b' )) && print one; case ${(o)x} in 'c a
x=(c a b); [[ ${(o)x} == 'c a b' ]] && print one; case ${(o)x} in 'c a b') print two;; esac; cat <<< ${(o)x}; typeset z=${(o)x}; print $z; print ${${(o)x}[1]}

--- s=c,a,b; y=${(s:,:)s}; print $y; y=${(@s:,:)s}; print $y; y=${(s:,:j:-
s=c,a,b; y=${(s:,:)s}; print $y; y=${(@s:,:)s}; print $y; y=${(s:,:j:-:)s}; print $y; y=${${(s:,:)s}[2]}; print $y; print ${(s:,:)s}

--- x=$'b\na'; y=${(f)x}; print -r -- $y; y=${(fo)x}; print -r -- $y; y=${
x=$'b\na'; y=${(f)x}; print -r -- $y; y=${(fo)x}; print -r -- $y; y=${(j:,:)${(fo)x}}; print $y; y=${=x}; print -r -- $y

--- s=c,a,b; q=; z=${q:-${(s:,:)s}}; print $z; print -l ${q:-${(s:,:)s}}; 
s=c,a,b; q=; z=${q:-${(s:,:)s}}; print $z; print -l ${q:-${(s:,:)s}}; h=(k ${(s:,:)s}); print $#h

--- a=(x 'b c' z); s='a:b'; x=${(s.:.)s}; y=(${(s.:.)s}); print $#y; local
a=(x 'b c' z); s='a:b'; x=${(s.:.)s}; y=(${(s.:.)s}); print $#y; local -a z; z=(${(f)"$(print 'q\nw')"}); print $#z; h=${(kv)a}; print $h; x=${(q)a}; print $x; x=${(qq)a}; print $x; x="${(qq)a}"; print $x; x=${(@qq)a}; print $x; x=${(l:3:)a}; print $x; x=${(e):-'$s'}; print $x; x=${(z):-a b}; print $x; x=${(L)${(f)s}}; print $x; x=${(pj:\n:)a}; print $x; x=${(F)a}; print $x; x=${(%):-%%}; print $x; x=${(Q)${(q)a}}; print $x; x=${(ou)a}; print $x

--- a=(3 1 2); print "${(@o)a}" "${(o)a}" "${${(o)a}}" "${(j:,:)${(on)a}}"
a=(3 1 2); print "${(@o)a}" "${(o)a}" "${${(o)a}}" "${(j:,:)${(on)a}}" "${(oj:,:)a}" ${(oj:,:)a} ${(j:,:o)a[@]}; x=${${(o)a}[1]}; print $x; x=${${(o)a}[1,2]}; print $x; x="${${(@o)a}[1]}"; print $x; [[ ${${(o)a}[1]} == 1 ]] && print y; (( ${${(o)a}[1]} == 1 )) && print z; x=${(e)a}; print $x; x=${(t)a}; print $x; x=${(P)${:-a}}; print $x

--- f() { emulate -L zsh; local list=${(j: :)${(u)@}}; print $list; local 
f() { emulate -L zsh; local list=${(j: :)${(u)@}}; print $list; local n=${(M)#${@:#a}}; print $n; local -a r=( ${(u)${(s:,:)1}} ); print $#r; }; f a,b,a b a

--- a=(x 'b c' x a); x=${(@qq)a}; print -r -- $x; x=${(@u)a}; print $x; x=
a=(x 'b c' x a); x=${(@qq)a}; print -r -- $x; x=${(@u)a}; print $x; x=${(@ou)a}; print $x; x=${(@U)a}; print $x; x=${(@C)a}; print $x; x=${(@j:-:)a}; print $x; x=${(@q)a}; print -r -- $x; x=${(@)a%x}; print $x; x=${(@M)a:#x}; print $x; IFS=:; x=${(@qq)a}; print -r -- $x; x=${(o)a}; print -r -- $x; x=${a:|a}; print "[$x]"; x=${(@Oa)a}; print -r -- $x
