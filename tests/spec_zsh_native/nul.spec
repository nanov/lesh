# A NUL byte is a byte of a value in zsh (#347, #319), in the lesh preset against
# `zsh -f`: `$'\0'`, `$( )`, the `(0)` flag, `read -d ''` and what the builtins
# get of it. A program's arguments still end at one.

--- (0) splits a command substitution
x=$(printf 'a\0b c\0d'); print -r -- ${#x}; print -rl -- ${(0)x}

--- (ps:\0:) splits on one
x=$'a\0b\0c'; print -rl -- ${(ps:\0:)x}

--- read -d '' ends at one
printf 'a b\0c\0' | while IFS= read -r -d '' f; do print -r -- "[$f]"; done
printf 'a b\0c\0' | while IFS= read -r -d $'\0' f; do print -r -- "[$f]"; done

--- typeset -T joins with one
typeset -T FOO foo $'\0'; foo=(a b c); print -r -- "$FOO" ${#FOO}

--- print -N and (pj)
a=(x y z); print -rN -- $a; print -r -- ${(pj:\0:)a}

--- length, patterns, subscripts
x=$'a\0b'; print ${#x}; print -r -- "$x"; [[ $x == a?b ]] && print yes
x=$'a\0b'; print -r -- $x[2] $x[3]; print $(( #x[2] ))

--- arithmetic and -n
x=$'\0'; print $(( #x )); [[ -n $x ]] && print nonempty

--- the quoting flags
x=$'a\0b'; print -r -- ${(q)x} ${(qq)x} ${(qqqq)x} ${(V)x} ${(q+)x} ${(q-)x}

--- substitution and trimming
x=$'a\0b\0c'; print -r -- ${x//$'\0'/ } ; print -r ${x#*$'\0'} ${x%%$'\0'*}

--- (0) into an Array
a=(${(0)"$(printf 'z\0a\0')"}); print $#a "$a[1]"
a=("${(@0)"$(printf 'z\0a\0')"}"); print $#a "$a[1]"

--- a NUL in IFS
IFS=$'\0'; x=$'a\0b'; print -l ${=x}

--- a here-string
cat <<< $'a\0b' | od -c

--- $(<f) and "$(cat f)"
printf 'a\0b\0' > f; x=$(<f); print ${#x}; x="$(cat f)"; print ${#x}

--- printf %s, -v and typeset -p
printf '%s|' $'a\0b'; printf -v v 'x\0y'; print ${#v}; typeset -p v

--- sorting
a=($'b\0a' $'b' $'a\0z'); print -r -- ${(qqqq)${(o)a}}

--- case
x=$'\0'; case $x in ($'\0') print nul;; (*) print other;; esac

--- a hash key
typeset -A h; h[$'a\0b']=1; h[a]=2; print ${#h} ${(qqqq)${(ok)h}}

--- padding with it
x=${(l:3::\0:)a}; print ${#x}; print -rn -- "$(printf 'a\0b')" | od -c

--- echo
echo 'a\0b' | od -c; echo $'a\0b' | od -c

--- a function's argument, not a program's
f() { print ${#1}; }; f $'a\0b'; /bin/echo $'a\0b'

--- an exported value ends there for a program
export X=$'a\0b'; printenv X; print ${#X}

--- sysread
zmodload zsh/system; printf 'a\0b' | { sysread v; print ${#v} }

--- typeset, local, export, set, [ and test
typeset x=$'a\0b' ; local y=$x; export z=$x; readonly w=$x; print ${#x} ${#y} ${#z} ${#w}; typeset -a l=($x b); print ${#l[1]}; set -- $x; print ${#1}; [ $x = $'a\0c' ] || echo ne; test -n $'\0' && echo n; h[1]=$x; print ${#h[1]}

--- an unquoted $( ) splits at one
a=($(printf 'a\0b\0\0c d')); print $#a "${(j:|:)a}"; for f in $(printf 'x\0y z\0'); do print "<$f>"; done

--- functions calling functions
f() { print ${#1} ${#@}; g "$@" }; g() { print ${#1} ${#2}; print -rn -- "$*" | od -An -c }; f $'a\0b' $'\0\0'

--- eval, (l), (i), (U) and (s)
x=$'a\0b'; eval "y=${(q)x}"; print ${#y}; eval 'z=$x'; print ${#z}; print -r - ${(l:5::\0:)x} | od -An -c; print ${x[(i)$'\0']} ${(U)x} ${(s:\0:)x}; print -rl - "${(@ps:\0:)x}"

--- read -A and (f)
print -rN a b | while read -d $'\0' x; do print "[$x]"; done; IFS=$'\0' read -A arr <<< $'a\0b\0c'; print $#arr; print -l ${(f)"$(print -rN x y)"} | od -An -c

--- a hash from a NUL list
x="$(printf 'k\0v\0k2\0v 2\0')"; typeset -A h; h=("${(@0)${x%$'\0'}}"); print ${(k)h[(r)v]} ${#h} "$h[k2]"

--- a here-document
x=$'a\0b'; cat <<E | od -An -c
$x
E

--- posixstrings ends $'...' at one
setopt posixstrings; print -r a$'b\0c'd | od -c | head -1; x=$'b\0c'; print $#x; print $'a\x00b'z$'c'

--- posixstrings ends with the function that set it
f() { setopt localoptions posixstrings; print -r $'a\0b' | od -An -c }; f; print -r $'a\0b' | od -An -c

--- sorting with a NUL in every place, folded and in reverse
a=($'b\0a' b $'a\0z' $'b\0' B $'B\0a' $'b\0A' bb a $'\0'); print -r -- ${(qqqq)${(o)a}}; print -r -- ${(qqqq)${(O)a}}; b=($'B\0b' $'b\0A' $'a\0z' $'A'); print -r -- ${(qqqq)${(oi)b}}; print -r -- ${(qqqq)${(on)a}}; print -oN -- $a | od -c

--- IFS=$'\0'; a=(one two); x="$a"; print ${#x}; x="${a(*)}"; print ${#x};
IFS=$'\0'; a=(one two); x="$a"; print ${#x}; x="${a[*]}"; print ${#x}; set -- p q r; x="$*"; print ${#x}

--- IFS=; a=(one two); x="$a"; print ${#x}; set -- p q r; x="$*"; print ${
IFS=; a=(one two); x="$a"; print ${#x}; set -- p q r; x="$*"; print ${#x}
