# zsh arrays (#283) in the lesh preset - what a plain lesh starts in (#329) -
# against `zsh -f`: zsh's own defaults. shwordsplit and globsubst off is what
# makes an unquoted element exactly one field and drops an empty one;
# everything else about an Array is the same either way and lives in
# tests/spec_zsh.

--- an unquoted array is exactly one field per element
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=("a b" "" c); n $f

--- an element holding a glob character is not globbed
touch ze1 ze2; f=('ze*' b); n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }; n $f

--- empty elements are dropped
n(){ echo "argc=$#"; }
f=("" ""); n $f; f=(); n $f; n "$f"

--- a prefix and a suffix join the first and last elements
f=("a b" "" c); printf '<%s>' x${f}y; echo

--- two arrays side by side join at the seam
f=(a "" b); printf '<%s>' $f$f; echo

--- a list built from an array keeps its elements whole
f=("a b" c); g=($f); echo ${#g}

--- the join of a quoted array is unchanged
f=("a b" "" c); printf '<%s>' "$f"; echo

--- a for loop sees one element at a time
f=("a b" c); for i in $f; do echo "<$i>"; done

# --- subscripts ---------------------------------------------------------------

--- an element is one field and an empty one none
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=("a b" "" "c*"); n $f[1] $f[2] $f[3]

--- a range is one field per element
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=("a b" "" c d); n $f[1,3] $f[@]

--- a glob character in an element is data
touch zz1 zz2; f=('z*' b); n(){ printf '<%s>' "$@"; echo; }; n $f[1]

--- a scalar takes an unbraced subscript
s=héllo; echo $s[1] $s[2,4] $s[-1] "<$s[0]>" "<$s[9]>"

--- an unbraced count of a scalar is its length
s=héllo; echo $#s

--- an unset name's unbraced subscript and count are empty
echo "<$nosuch[1]>" "<${nosuch[1]}>" $#nosuch

--- an unbraced subscript inside double quotes
s=héllo; f=(a b); echo "$s[2]x" "$f[2]x"

--- the motivating line, one pass and no sleep, with \033 where it says \e because macOS printf has no \e
f=(⢬⡥⡜⢣ ⢣⡜⡜⢣ ⡜⢣⢬⡥); d=(.3 .15 .2)
for i in 1 2 3; do printf '\r%s\n\r%s\033[1A' ${f[i][1,2]} ${f[i][3,4]}; echo " $d[i]"; done

--- a positional parameter takes no unbraced subscript, so the word is a pattern (nomatch, #338)
set -- a b; eval 'echo $1[1]'; echo "st=$?"

--- a set -u count of an unset name is fatal
set -u; echo $#nosuch
echo not reached

# --- slices (#348) ----------------------------------------------------------
# `${f[@]:offset:length}` counts the offset from 0 whatever ksharrays says; a
# name without a subscript is the whole array here, so `${f:1:2}` slices it too.

--- a slice takes elements from a 0-based offset
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=(a b c d e); n "${f[@]:1:2}"; n "${f[@]:0:2}"; n "${f[@]:2}"; n "${f[@]:1:100}"; n "${f[@]:0:0}"

--- a negative offset counts from the end and clamps to the start
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=(a b c d e); n "${f[@]: -2}"; n "${f[@]: -2:1}"; n "${f[@]: -9}"; n "${f[@]: -9:2}"

--- a negative length counts from the end
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=(a b c d e); n "${f[@]:1:-1}"; n "${f[@]:1:-4}"; n "${f[@]:0:-5}"

--- a negative length that ends before the offset is an error, status 1 as in zsh (#372)
f=(a b c d e); echo "${f[@]:3:-3}"
echo not reached

--- past the end is nothing, even inside quotes
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=(a b c); n "${f[@]:5}"; n "${f[@]:3}"; n "x${f[@]:5}y"; n "${f[*]:5}"; e=(); n "${e[@]:0}"

--- `[*]` and a name without a subscript join inside quotes
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=(a b c d e); n "${f[*]:1:2}"; n "${f:1:2}"; n ${f:1:2}; IFS=-; n "${f[*]:1:2}"; x=${f[@]:1:2}; n "$x"

--- unquoted, an element is one field and an empty one none
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=("x y" "" z w); n ${f[@]:0:3}; n "${f[@]:0:3}"; n ${f:0:3}; n x${f[@]:1:2}y

--- an empty element at either end still makes the field the text beside it starts
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=("" z) g=(a "") h=("" ""); n x${f[@]}y; n ${g[@]}y; n x${h[@]}y; n ${h[@]}; n ""${f[@]}

--- the operands are arithmetic
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=(a b c d e); i=1; n "${f[@]:$i:2}"; n "${f[@]:$((i+1))}"; n "${f[@]:(1)}"; n "${f[@]: i}"

--- a slice of a range, and a substring of an element
f=(a b c d e) g=(abc def); echo "${f[2,4]:1}|${f[2]:0:1}|${g[2]:1}|${g[-1]: -2:1}"

--- a slice in a list, a loop and the positional parameters
f=(a b c d e); g=("${f[@]:1:3}" "${f[@]:0:1}"); echo ${#g} $g
for x in "${f[@]: -2}"; do echo $x; done; set -- "${f[@]:3}"; echo $# $1

--- a negative write before the start goes in front
t() { f=(y b z); eval $1; print -r -- "$1 -> ${#f}:<${(j:|:)f}>"; }
for w in 'f[-4]=q' 'f[-9]=q' 'f[-4]=(p q)' 'f[-6]=()' 'f[-9,-7]=(p q)' 'f[-9,-3]=(p q)' 'f[-9,2]=q' 'f[-4]+=q' 'f[-2,-7]=q' 'f=(); f[-1]=q' 'unset f; f[-2,-1]=(a b)' '((f[-4]=7))'; do t $w; done
typeset -U u; u=(a b); u[-5]=b; print $u; u[-7]=c; print $u; set -- a b; argv[-5]=z; print $@
typeset -T PP pp; pp=(a b); pp[-3]=z; print $PP
