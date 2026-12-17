# zsh arrays (#283) with `set -o zsh` ON - lesh's interactive default - against
# `zsh -f`: zsh's own defaults. The option is what makes an unquoted element
# exactly one field and drops an empty one; everything else about an Array is
# the same in both modes and lives in tests/spec_zsh.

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
