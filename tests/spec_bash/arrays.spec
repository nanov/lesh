# Indexed arrays in lesh's bash preset (#345) against bash 5.3. The preset
# turns on ksharrays, which is bash's array model: subscripts count from 0 and
# a name without one is its first element, `$a` = `${a[0]}`. Only what bash
# and zsh's `-o ksharrays` agree on is here; where they differ lesh follows
# zsh, the option's owner (tests/spec_zsh_native/ksharrays.spec). The two
# differ on `unset 'a[i]'` (bash drops the element, zsh blanks it), a scalar's
# subscript (bash: the scalar is element 0; zsh: a character), a write past
# the end (bash leaves a hole, zsh fills it), and `${a[i,j]}`, which bash
# reads as arithmetic, the comma operator. ADR-0018 D6.

--- BASH_REMATCH counts from 0: the match, then each group (#346's case)
[[ ab =~ (a)b ]]; echo "${BASH_REMATCH[1]}"; echo "${BASH_REMATCH[0]}|$BASH_REMATCH"

--- subscripts count from 0
a=(x y z); echo "${a[0]}|${a[1]}|${a[2]}|${a[3]}|"

--- a name without a subscript is element 0
a=(x y z); echo "$a|${a}"; b="$a"; echo "$b"

--- every element is @ or *
a=(x y z); echo "${a[@]}|${a[*]}"; for i in "${a[@]}"; do printf '<%s>' "$i"; done; echo

--- counts and lengths
a=(x yy zzz); echo "${#a[@]} ${#a[*]} ${#a[0]} ${#a[2]} ${#a}"

--- negative subscripts count from the end
a=(x y z); echo "${a[-1]}|${a[-3]}"

--- arithmetic in a subscript
a=(x y z); i=1; echo "${a[i]}|${a[i+1]}|${a[$i]}"

--- an element write counts from 0
a=(x y z); a[0]=X; a[2]=Z; echo "${a[@]}"; a[3]=w; echo "${a[@]} ${#a[@]}"

--- a negative element write
a=(x y z); a[-1]=L; echo "${a[@]}"

--- an element of an empty array, and an element append
c=(); c[0]=only; echo "${c[@]} ${#c[@]}"; c[0]+=s; echo "${c[@]}"

--- an assignment without a subscript writes element 0
a=(x y z); a=Q; echo "${a[@]}|${#a[@]}"

--- appending a value without a subscript appends to element 0
a=(x y z); a+=s; echo "${a[@]}|${#a[@]}"

--- appending a list adds elements
a=(x y); a+=(z w); echo "${a[@]}|${#a[@]}"

--- for and read write element 0
a=(x y z); for a in q; do :; done; echo "${a[@]}"
a=(x y z); read a <<EOF
r
EOF
echo "${a[@]}"

--- arithmetic reads and writes element 0
a=(5 6); echo "$((a)) $((a+1))"; : $((a=9)); echo "${a[@]}"

--- operators on a name without a subscript take element 0
a=(x y z); echo "${a:-def}|${a[0]:+alt}|${a#x}|${a%x}"; e=(); echo "${e:-def}|${e-unset}"

--- an unquoted element is split, as bash splits every expansion
a=("a b" c); n(){ echo "argc=$#"; }; n $a; n "$a"; n ${a[0]}; n ${a[@]}

--- an unbraced name takes no subscript
a=(x y); echo $a[1]
