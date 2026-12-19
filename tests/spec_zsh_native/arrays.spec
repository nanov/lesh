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

--- a positional parameter takes no unbraced subscript [divergence: zsh globs the word and reports no match; lesh leaves it as text]
set -- a b; echo $1[1]
=== expect
a[1]

--- a set -u count of an unset name is fatal [divergence: zsh exits 1; 2 in lesh, as in dash]
set -u; echo $#nosuch
echo not reached
=== expect [status: 2] [stderr]
