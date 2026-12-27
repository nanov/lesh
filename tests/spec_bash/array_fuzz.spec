# What tools/array_fuzz.py found (#297), made small. Against bash.

--- empty text beside an empty "$@" in the same quotes is no word
p() { echo $#; printf '<%s>\n' "$@"; }
a=; e=(); p "$a$@"; p "$@$a"; p "$a${e[@]}$a"; p "$(:)$@"; b=("$a$@"); p ${#b[@]}; for x in "$a$@"; do p in; done
p "$a""$@"; p ''"$a$@"; p "$a$*"; p "x$@"; b=(p ''); p "${b[@]}$@"; x="$a$@"; p "$x"
