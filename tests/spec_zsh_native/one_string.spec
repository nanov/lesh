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
