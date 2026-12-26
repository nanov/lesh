# Indexed arrays in lesh's bash preset (#345) against bash 5.3. The preset
# turns on ksharrays, which is bash's array model: subscripts count from 0 and
# a name without one is its first element, `$a` = `${a[0]}`. What bash and
# zsh's `-o ksharrays` agree on is here; where they differ - gaps, a scalar's
# subscript, `${a[i,j]}` - the preset follows bash (sparse.spec, #349) and the
# option zsh (tests/spec_zsh_native/ksharrays.spec). ADR-0018 D6.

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

# --- slices and indices (#348) ----------------------------------------------
# Where bash and zsh agree: a non-negative offset counts from 0, a length past
# the end clamps, a negative offset within the array counts from its end. They
# part on a negative length (zsh counts it from the end, bash refuses it) and an
# offset before the start (zsh clamps, bash substitutes nothing); lesh follows
# zsh, tests/spec_zsh_native/arrays.spec.

--- a slice takes elements from a 0-based offset
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
a=(a b c d e); n "${a[@]:1:2}"; n "${a[@]:0:2}"; n "${a[@]:2}"; n "${a[@]:1:100}"; n "${a[@]:0:0}"

--- a negative offset counts from the end
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
a=(a b c d e); n "${a[@]: -2}"; n "${a[@]: -2:1}"; n "${a[@]: -5:2}"

--- past the end is nothing, even inside quotes
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
a=(a b c); n "${a[@]:5}"; n "${a[@]:3}"; n "x${a[@]:5}y"; n "${a[*]:5}"; e=(); n "${e[@]:0}"

--- `[*]` joins inside quotes, and a name without a subscript is element 0
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
a=(abc b c); n "${a[*]:1:2}"; IFS=-; n "${a[*]:1:2}"; n "${a:1}" "${a: -1}"

--- unquoted, each element is split
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
a=("x y" "" z w); n ${a[@]:0:3}; n "${a[@]:0:3}"; n x${a[@]:2:2}y

--- the operands are arithmetic
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
a=(a b c d e); i=1; n "${a[@]:$i:2}"; n "${a[@]:$((i+1))}"; n "${a[@]:(1)}"; n "${a[@]: i}"

--- a slice in a list and a loop
a=(a b c d e); b=("${a[@]:1:3}" "${a[@]:0:1}"); echo ${#b[@]} "${b[@]}"
for x in "${a[@]: -2}"; do echo $x; done; set -- "${a[@]:3}"; echo $# $1

--- the indices of an array
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
a=(x y z); n "${!a[@]}"; n "${!a[*]}"; n ${!a[@]}; IFS=:; n "${!a[*]}"

--- the indices of an empty array, a scalar and an unset name
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
e=(); s=v; n "${!e[@]}"; n "${!e[*]}"; n "${!s[@]}"; n "${!u[@]}"; n ${!u[*]}

--- the indices in a loop
a=(x y z); for i in "${!a[@]}"; do echo "$i=${a[i]}"; done

--- export and readonly take array assignments, global in a function too (#469)
f() { export a=(1 "2 3") b=4; readonly c=(5); }; f; declare -p a b c
export -a d=(1); readonly -A h=([k]=v); export -n a=(6); declare -p d h a

--- += in a declaration
a=(1); declare a+=(2); export a+=(3); echo "${a[@]}"; f() { local a+=(9); echo "${a[@]}"; }; f
declare -A h=([a]=1); declare h+=([b]=2); echo ${h[a]}${h[b]}; v='x y'; export s+=$v; export s+=z; echo "$s"
declare -i n=1; declare n+=2; echo $n

--- a refused list ends the line, a refused value does not
readonly a=(1) s=1
readonly a=(2); echo no
export s=2; echo $?

--- an element is no name for export
export a[1]=x; echo $?

--- arrays: blanks in a subscript that is assigned to
declare -A A=([k e]=v [x]=2 ["a ]b" c]="1 2"); for k in "k e" x "a ]b c"; do echo "${A[$k]}"; done
A+=([q r]=s); A[t  u]=w; echo "${A[q r]}|${A[t  u]}"; declare A[m n]=o 2>/dev/null; echo "$? ${A[m n]}"
i=1; b[i + 1]=x; b[ 2 ]+=y; echo "${b[2]}"; c=(a [ d ] [e f]g); echo "${#c[@]}" "${c[3]}"
echo a[1 2]=3 | cat; eval 'd=([a b)' 2>/dev/null || echo refused

--- -i, -u and -l act on every element written, not on those there (#469)
declare -ia a=(1+1 2); a[0]+=5; a+=(2*4); a+=1; read -ra b <<< "1+1"; declare -p a; b=(1+1 2+2); declare -i b; b[0]=3+3; declare -p b; declare +i b; b[1]=1+1; declare -p b
declare -ua u=(ab); u[1]=cd; u[1]+=x; declare -p u; declare -l u; u+=(QQ); declare -p u; declare -Ai h=([x]=1+1); h[x]+=1; h[x]+=2*2; declare -p h
s=1+1; declare -i s; echo $s; s+=3; echo $s; declare +i s; s+=1; echo $s; declare -i n=5; n[1]=1+1; declare -p n

--- a quoted list in a declaration (#469)
b=B; declare -a 'a=(5 "x y" $(echo $b) [7]=z)'; declare -p a; declare a='(7 8)'; declare -p a; v='(p q)'; declare -a c=$v; declare -p c; declare -a c+='(r)'; declare -p c
declare 's=(5 6)'; declare -p s; declare -a t='(a); (b)'; declare -p t; declare -A 'h=([k]="v w")'; declare -p h; declare -ra 'r=(1)'; declare -p r; declare -a '1x=(1)' 2>/dev/null; echo $?

--- names declared without a value (#469)
f() { local b c; b[-1]=x; declare -p b; local -a l; declare -p l; unset 'c[3]' 2>/dev/null; echo $?; l+=(1); declare -p l; }; f
declare -a d; declare -p d; [[ -v d ]] || echo "unset ${d-none}"; unset 'd[3]'; echo $?; declare -a d; d=v; declare -p d; (set -u; declare -a e; echo ${#e[@]}) 2>/dev/null; echo $?

--- what goes between "$@" as one value, and unquoted fields with a visible $IFS (#469)
p() { printf '<%s>' "$@"; echo; }; IFS=,; set -- a "" c; v="$@"; p "$v"; v=$@; p "$v"; v="$*"; p "$v"; v="${@:2}"; p "$v"; v="${@#a}"; p "$v"; b=(1 2); v="${b[@]}"; p "$v"; v="${b[@]:0}"; p "$v"
p $@; p $*; p =$@=; for i in "${@:-x}"; do echo "[$i]"; done; v="${@-x}"; p "$v"; set --; for i in "${@:-x y}"; do echo "[$i]"; done; p "${*+set}"; set -- "${@+z}"; echo $#

--- an operator on every element where one string is wanted (#347)
a=(ab cb d); x=${a[@]#a}; echo "$x"; IFS=:; x=${a[@]#a}; echo "$x"; x=${a[*]%b}; echo "$x"

--- the same in a test, a here-string and under an empty IFS
a=(ab cb d); [[ ${a[@]%b} == 'a c d' ]] && echo same; cat <<< ${a[@]%b}; IFS=; x=${a[@]%b}; echo "$x"; x=${a[*]%b}; echo "$x"; declare y=${a[@]%b}; echo "$y"
