# bash's rules for indexed arrays in lesh's bash preset (#349): an array has
# gaps, a scalar is its own element 0, and a comma in a subscript is
# arithmetic's. ADR-0018.

--- a write past the end leaves a gap
a[5]=x; a[2]=y; declare -p a; echo "[$a] [${a-un}] ${#a} ${#a[@]} ${!a[@]} [${a[@]}] [${a[-1]}] [${a[3]-un}]"
a+=(z); a+=w; a[-2]=X; declare -p a

--- unset takes the element away
a=(0 1 2 3 4); unset 'a[2]' 'a[0]' 'a[9]'; declare -p a; unset 'a[-1]'; declare -p a; a+=(n); declare -p a
unset 'a[1]' 'a[3]' 'a[4]'; declare -p a; a+=(n); declare -p a; unset 'a[@]'; declare -p a

--- a subscript before the start
a=([2]=x [4]=y); echo "[${a[-6]}]"; echo $?
a[-6]=z; echo no
echo $?; unset 'a[-6]'; echo $?; (( a[-6] = 1 )); echo $?
declare -p a

--- slices count from an index
a=([1]=a [3]=b [5]=c [9]=d); printf '<%s>' "${a[@]:0}" - "${a[@]:2:2}" - "${a[@]:3:1}" - "${a[@]: -1}" - "${a[@]: -5:1}" - "${a[@]: -20}" - "${a[*]:3}"; echo

--- lists that name their indices
b=(1 2 3); b+=([1]=x y [9]=z w); declare -p b; b=(p [4]=q r [2]=s t [2]+=u); declare -p b
b=([1]=${b[4]} [0]="${b[*]}" [i=5]=y [i]+=z); declare -p b i
s=q; s+=([3]=x); declare -p s

--- a refused subscript ends the list
b=(q [-5]=x y); echo no
declare -p b

--- declare and local
declare -a a=([3]=x y); declare a+=([8]=n m); declare a+=(k); declare a[20]=t; declare -p a
f() { local a[3]=4 b=([2]=l); declare -a c[7]; b[4]=m; declare -p a b; echo ${#c[@]}; g; }; g() { unset 'b[2]'; declare -p b; }; f
declare -p a; x=$(declare -p a); unset a; eval "$x"; declare -p a

--- a subshell and a command substitution work on a copy
a=([2]=x [5]=y); echo "$(a[7]=z; unset 'a[2]'; a+=(w); declare -p a; echo "$(unset 'a[5]'; declare -p a)")"
(a[8]=q; declare -p a); declare -p a

--- arithmetic
a=([2]=5 [4]=6); (( a[4]++, a[9]+=3 )); echo $(( a[3] )) $(( a[2]+a[-1] )) $(( a )); let 'a[1]=4'; declare -p a

--- set -u
a=([3]=x); (set -u; echo "${a[3]} ${#a[2]} $(( a[2] ))"; echo "${a[2]}"; echo no); echo $?; (set -u; echo "$a"; echo no); echo $?

--- the tests
a=([2]=x [5]=); for i in 0 2 3 5 -1 -4 @; do [[ -v a[$i] ]]; echo -n $?; test -v "a[$i]"; echo -n "$? "; done; [[ -v a ]]; echo $?

--- mapfile, read, printf
m=(0 1 2); printf 'x\ny\n' > f; mapfile -t -O 5 m < f; declare -p m; unset m; mapfile -t -O 4 m < f; declare -p m
read 'm[9]' <<< hi; printf -v 'm[7]' %s p; declare -p m; read -a m <<< 'a b'; declare -p m

--- huge indices
a=(1); a[9223372036854775807]=big; echo "${!a[@]} [${a[-1]}]"; a+=(more); echo no
echo "${#a[@]}"; unset 'a[9223372036854775807]'; a[1099511627776]=t; a+=(u); echo "${!a[@]}"

--- namerefs and indirect names
a=([4]=foo); foo=bar; declare -n r='a[4]'; echo $r; r=new; unset -n r; declare -n r='a[7]'; echo "${r-un}"; r=seven; declare -p a
r2='a[4]'; echo "${!r2}"; r2='a[3]'; echo "[${!r2-un}]"; r2='a[@]'; echo "${!r2}"

--- a scalar is element 0
s=hello; echo "[${s[0]}] [${s[1]}] [${s[1]-un}] ${#s[0]} ${#s[1]} ${#s[@]} ${!s[@]} ${s[0]:1:2} ${s[@]:1:2} ${s[0]/l/L}"
[[ -v s[0] ]]; echo $?; [[ -v s[1] ]]; echo $?; n=5; echo $(( n[0]+1 )) $(( n[1] ))
echo "[${s[-1]}]"
(set -u; echo "${s[1]}"; echo no); echo $?

--- a scalar written by subscript is an array
s=hello; s[2]=y; declare -p s; s=hello; t=hello; t[0]=x; declare -p s t; u=ab; u[0]+=c; declare -p u; v=q; v[1]=$v; declare -p v

--- unset of a scalar's elements
s=hello; unset 's[1]'; echo $? $s; unset 's[@]'; echo $? $s; unset 's[0]'; echo $? "${s-un}"

--- the comma operator
a=(a b c d e); i=1; echo ${a[1,3]} ${a[0,1,2]} ${#a[1,3]} ${a[i++,i]} ${a[(i)]} ${a[i=0,i+=2]}; a[1,3]=X; a[4,0]+=Y; (( a[0,2]=7 )); echo $(( a[2,2]+1 ))
unset 'a[0,1]'; declare -p a; [[ -v a[0,1] ]]; echo $?; declare -n r='a[1,3]'; echo $r

--- a list is no element
a=(1 2); a[1]=(x y); echo no
declare -p a
