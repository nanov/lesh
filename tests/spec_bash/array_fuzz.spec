# What tools/array_fuzz.py found (#297), made small. Against bash.

--- empty text beside an empty "$@" in the same quotes is no word
p() { echo $#; printf '<%s>\n' "$@"; }
a=; e=(); p "$a$@"; p "$@$a"; p "$a${e[@]}$a"; p "$(:)$@"; b=("$a$@"); p ${#b[@]}; for x in "$a$@"; do p in; done
p "$a""$@"; p ''"$a$@"; p "$a$*"; p "x$@"; b=(p ''); p "${b[@]}$@"; x="$a$@"; p "$x"
b=(''); p "${b[@]}$@"; p "$@${b[@]}"; p "$a${b[@]}$a$@"; p "${b[0]}$@"; p "${e[@]}$a${b[@]}"

--- declare -a keeps a scalar's value as element 0, an empty one too
s=a; declare -a s; declare -p s; s+=(b); declare -p s; e=; declare -a e; declare -p e; f() { declare -ga t; }; t=x; f; declare -p t

--- @K quotes as declare -p does, and @a of an array with no element is nothing
p() { echo $#; printf '<%s>\n' "$@"; }
a=("a b" $'x\ty' '' "it's" $'\a' 'a"$b'); p "${a[@]@K}" "${a[*]@K}"
declare -A h=(["k 1"]="v 1"); p "${h[@]@K}"; declare -A h=(['$']=$'\n'); p "${h[@]@K}"; declare -A h=(); p "${h[@]@a}" "${h@a}" "${h[@]@K}"
a=(); p "${a[@]@a}"; p "${a[*]@a}"; p ${a[@]@a}; declare -a b; p "${b[@]@a}"

--- nothing is replaced in an unset name
p() { echo $#; printf '<%s>\n' "$@"; }
p "${u/#/x}" "${u/%/x}" "${u/*/x}" "${u//*/x}" "${u/*/[&]}"; p ${u/#/x}; a=(); declare -A h; p "${a/*/x}" "${h/*/x}" "${a[0]/*/x}" "${1/#/x}"; s=; p "${s/#/x}" "${s/*/[&]}"

--- ${s: -n} from before the start is empty
s=abc; printf '<%s>' "${s: -6}" "${s: -3}" "${s: -4}" "${s: -4:2}" "${s: -4:-1}" "${s: -2:1}"; set -- a; a=(abc d); printf '<%s>' "${1: -6}" "${a[0]: -6}" "${a: -3}"; echo ${s: -6}.

--- a subscript whose expansion is empty is 0
a=(p q); i=; echo "${a[$i]}" "${a[ ]}" ${#a[$j]}; a[$i]=z; echo "${a[@]}"; a[$j]+=y; echo "${a[@]}"; unset 'a[$i]'; declare -p a; declare 'a[$i]=x'; declare -p a

--- a quoted declare operand has its subscript expanded
i=1; declare 'a[$i]=x' 'a[$((i+2))]=z' 'a[i+1]=y'; declare -p a; f() { local i=2; local 'c[$i]=v'; declare -p c; }; f

--- $(( )) with nothing in it is 0
echo $(( )) "$((  $u ))" $[ ]

--- "${a[@]:+x}" of an Array with no element is no field
p() { echo $#; printf '<%s>\n' "$@"; }
a=(); declare -A h; x=; p "${a[@]:+x}"; p "${h[@]:+x}"; p "$x${a[@]:+x}"; p a "${a[@]:+-o "${a[@]}"}" b; p "z${a[@]:+x}"; p "${a[*]:+x}"
for i in "${a[@]:+x}"; do echo in; done; b=("${a[@]:+x}"); echo ${#b[@]}; v=a[@]; p "${!v:+x}"
a=(''); p "${a[@]:+x}"; a=('' ''); p "${a[@]:+x}"; a=(1 2); p "${a[@]:+"${a[@]}"}"

--- a slice: a negative length is an error for a list, and nothing outside the value is asked for
p() { echo $#; printf '<%s>\n' "$@"; }
for w in '${@:1:-1}' '${@::-1}' '${*: -1:-1}' '${a[@]:1:-1}' '${a[@]:9:-1}' '${@:9:-1}' '${@:4:1+}' '${@: -5:1+}' '${u::1+}' '${u:1+}' '${e[@]:1+}' '${s:4:1+}' '${s:3:-1}' '${s::-1}' '${s[@]:1}' '${n[@]:1}' '${n[@]:0}' '${s[@]:4}'; do
(set -- a b; a=(x y z); e=(); s=abc; n=; eval 'p "'$w'"' 2>/dev/null); echo "$? $w"; done

--- a slice of a hash counts from 1, and 0 is the first
declare -A h=([k]=v); for w in :0 :1 :2 ': -1' ': -2' ': -3' ::1 :1:1 :2:-1; do eval 'printf "<%s>" "${h[@]'"$w"'}"'; echo " $w"; done
declare -A h=([a]=1 [b]=2 [c]=3); a=("${h[@]:1}"); echo ${#a[@]}; a=("${h[@]:2}"); echo ${#a[@]}; a=("${h[@]: -1}"); echo ${#a[@]}; a=("${h[@]:3:5}"); echo ${#a[@]}

--- @A of a whole Array or of "$@" is a field for each word, of a scalar the plain form
p() { echo $#; printf '<%s>\n' "$@"; }
s=x; p "${s[@]@A}" ${s[*]@A}; a=(x 'y z'); p "${a[@]@A}"; p "${a[*]@A}"; x="${a[@]@A}"; p "$x"; e=(); p "${e[@]@A}"; declare -A h=([k]='v w'); p "${h[@]@A}"
declare -i i=3; p "${i[@]@A}"; set -- a 'b c'; p "${@@A}"; p "${*@A}"; set --; p "${@@A}"; unset u; p "${u[@]@A}"; (IFS=,; p "${a[@]@A}")
p "${s[@]@a}"; p "${s[*]@a}"; p "${a[@]@a}"; set -- a b; p "${@@a}"; eval "${a[@]@A}"; p "${a[@]}"

--- text that is no arithmetic, given to an integer, takes the line whoever writes it
declare -i a
declare a='*' 2>/dev/null; echo same
echo $?; printf -v a %s 1+ 2>/dev/null || echo same
echo $?; read a 2>/dev/null <<< '*'; echo same
echo $?; for a in 1+ 2; do echo in; done 2>/dev/null; echo same
echo $?; eval 'a="*"; echo in' 2>/dev/null; echo same
echo $?; f() { local -i b='1+'; echo in; }; f 2>/dev/null; echo same
echo $?; (declare a='*'; echo in) 2>/dev/null; echo same $?
: ${a:=1+} 2>/dev/null; echo same
echo $?; readonly r=1; printf -v r x 2>/dev/null; echo same $?; a='*' 2>/dev/null; echo same
echo $? "$a"

--- an element counted back from the end of an unset name is a bad subscript, and empty
u() { echo "${u[-1]}" "${u[-1]-d}" $?; }; u 2>&1 | sed 's/.*: u: /u: /'; echo "${u[-1]}" 2>/dev/null; echo $?

--- the length of an element of an unset name does not look at the subscript
echo ${#u[-1]} ${#u[i=3]} "$i"

--- an element of an integer Array: the subscript is looked at before the value
declare -i a; a=(1); printf -v 'a[-3]' %s 1+ 2>/dev/null; echo same $?
read 'a[-3]' 2>/dev/null <<< 1+; echo same; printf -v 'a[-1]' %s 1+ 2>/dev/null; echo same
echo $? "${a[@]}"; declare 'a[-3]=1+' 2>/dev/null; echo same $?
