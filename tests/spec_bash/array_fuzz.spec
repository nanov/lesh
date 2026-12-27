# What tools/array_fuzz.py found (#297), made small. Against bash.

--- empty text beside an empty "$@" in the same quotes is no word
p() { echo $#; printf '<%s>\n' "$@"; }
a=; e=(); p "$a$@"; p "$@$a"; p "$a${e[@]}$a"; p "$(:)$@"; b=("$a$@"); p ${#b[@]}; for x in "$a$@"; do p in; done
p "$a""$@"; p ''"$a$@"; p "$a$*"; p "x$@"; b=(p ''); p "${b[@]}$@"; x="$a$@"; p "$x"
b=(''); p "${b[@]}$@"; p "$@${b[@]}"; p "$a${b[@]}$a$@"; p "${b[0]}$@"; p "${e[@]}$a${b[@]}"

--- declare -a keeps a scalar's value as element 0, an empty one too
s=a; declare -a s; declare -p s; s+=(b); declare -p s; e=; declare -a e; declare -p e; f() { declare -ga t; }; t=x; f; declare -p t
