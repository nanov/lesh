# `$[...]` arithmetic and a hash read through a nested level (#347).

--- $[...] is $((...))
a=1; x=$[a+1]; print $x $[3*2] "$[ 1 + 1 ]" $[ 1 + $[2*3] ] x$[1<<2]y; print '$[1]' $[a[1]]; : > $[1+1].t; ls *.t; if [[ $[1+1] == 2 ]]; then print ok; fi; (( $[1] )) && print t; cat <<X
$[1+2]
X
print $[1/0]

--- $[...] in subscripts and with a base
i=5; a=(x y z); print $a[$[1+1]] ${a[$[1+2]]}; print $[i++] $i; print $[ [#16] 255 ] $[1.5*2]

--- a hash reached by name keeps its keys
f() { local -A h=(a 1 b 2); local n=h; print ${(Pkv)n}; print ${${(P)n}[a]}; print ${#${(P)n}}; }; f
typeset -A h; h=(a 1 b 2); n=h; print "${(@kv)${(P)n}}" ${(k)${(P)n}} ${(v)${(P)n}}; print ${${h}[a]} ${${(P)n}[(r)2]}; print ${${(P)n}[zz]}x

--- an unclosed bracket fails its substitution alone, and "${@-x}" without arguments is no field
print $(echo [a) x; print $(echo [a; echo b) y; n() { print $# }; n "${@-u}"; n "${@:-u}"; n a"${@-u}"b; n "${*-u}"
