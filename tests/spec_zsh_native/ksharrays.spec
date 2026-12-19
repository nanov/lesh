# ksharrays (#345) against `zsh -f`: each case turns it on itself, with
# `setopt ksharrays` or through `emulate ksh` and `emulate sh`, which set it.
# Subscripts count from 0, for reads, writes, ranges, `unset` and a scalar's
# characters alike; a negative one still counts from the end; and a name
# without a subscript is its first element wherever it is read or written.
# The bash preset's cases are tests/spec_bash/arrays.spec. ADR-0018 D6.

--- subscripts count from 0
setopt ksharrays; a=(x y z w); echo "${a[0]}|${a[1]}|${a[3]}|${a[4]}|"

--- a name without a subscript is element 0
setopt ksharrays; a=(x y z); echo "$a|${a}|${a[@]}|${a[*]}"

--- counts and lengths
setopt ksharrays; a=(x yy zzz); echo "${#a[0]} ${#a[2]} ${#a} ${#a[@]} ${#a[*]}"

--- negative subscripts count from the end
setopt ksharrays; a=(x y z w); echo "${a[-1]}|${a[-4]}|${a[-5]}|"

--- a range counts from 0 at both ends
setopt ksharrays; a=(m n o p); echo "${a[1,2]}|${a[0,-1]}|${a[2,1]}|"

--- a scalar's characters count from 0
setopt ksharrays; s=hello; echo "${s[0]}|${s[1]}|${s[-1]}|${s[1,3]}"

--- an element write counts from 0, and one past the end fills the gap
setopt ksharrays; a=(x y z w); a[0]=X; echo "${a[@]}"; a[5]=Q; echo "${a[@]} ${#a[@]}"

--- a negative element write and a range write
setopt ksharrays; a=(x y z); a[-1]=L; echo "${a[@]}"; a[0,1]=(M N O); echo "${a[@]}"

--- unset blanks an element counted from 0
setopt ksharrays; a=(x y z); unset 'a[0]'; echo "${a[@]}|${#a[@]}|${a[0]}|"
a=(x y z); unset 'a[-1]'; echo "${a[@]}|${#a[@]}"

--- an assignment without a subscript writes element 0
setopt ksharrays; a=(x y z); a=Q; echo "${a[@]}|${#a[@]}"

--- appending without a subscript appends to element 0, a list adds elements
setopt ksharrays; a=(p q); a+=(r); a+=s; echo "${a[@]}|$a"

--- for, read and arithmetic write element 0
setopt ksharrays; a=(x y z); for a in q; do :; done; echo "${a[@]}"
a=(5 6); echo "$((a)) $((a+1))"; : $((a=9)); echo "${a[@]}"

--- typeset writes an element counted from 0
setopt ksharrays; a=(p q); typeset a[1]=Z; echo "${a[@]}"; typeset a[0,1]=(k); echo "${a[@]}"

--- a local element is named as written
setopt ksharrays; f(){ local a[0]=x; }; f 2>&1 | sed 's/^[^:]*:[^:]*: //'

--- operators on a name without a subscript take element 0
setopt ksharrays; a=(x y z); echo "${a:-def}|${a[0]:+alt}|${#a}"
e=(); echo "${e:-def}|${#e}|${e[0]-unset}"

--- an unquoted element is one field, as without the option
setopt ksharrays; a=("a b" c); n(){ echo "argc=$#"; }; n $a; n "$a"; n ${a[0]}; n ${a[@]}

--- an unbraced name takes no subscript
setopt ksharrays; a=(k l); echo "$a[0]"

--- emulate ksh and emulate sh turn it on
emulate ksh; a=(x y z); echo "${a[0]}|$a|${#a[@]}"
emulate sh; b=(p q); echo "${b[1]}|$b"

--- unsetopt ksharrays counts from 1 again
a=(x y z); setopt ksharrays; echo "${a[0]}"; unsetopt ksharrays; echo "${a[1]}|$a"
