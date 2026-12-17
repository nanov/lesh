# zsh arrays (#283), in lesh's script mode - `set -o zsh` OFF - against
# `zsh -f -o shwordsplit -o globsubst +o nomatch`: zsh with sh's reading of an
# unquoted expansion, which is the reading lesh gives an Array's elements when
# the option is off. tests/spec_zsh_native holds the option-ON half against
# zsh's own defaults.
#
# Every case here is one where the two agree; the divergences lesh chose carry
# their own expectations at the end, and docs/adr/0014-arrays.md says why.

# --- assignment and whole-array reads -----------------------------------------

--- an unquoted array is a field per element, each split
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=("a b" "" c); n $f

--- a double-quoted array is one field joined by a space
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
f=("a b" "" c); n "$f"

--- the join is IFS's first character
f=("a b" "" c); IFS=:; printf '<%s>' "$f"; echo

--- an empty IFS joins with nothing
IFS=; f=(a b c); printf '<%s>' "$f"; echo

--- an empty array is no field unquoted and one quoted
n(){ echo "argc=$#"; }
f=(); n $f; n "$f"

--- empty elements vanish unquoted
n(){ echo "argc=$#"; }
f=("" ""); n $f; n "$f"

--- a prefix and a suffix join the first and last elements
f=(a b); printf '<%s>' x${f}y; echo

--- two arrays side by side join at the seam
f=(a "" b); printf '<%s>' $f$f; echo

--- the length of an array is its element count
f=(a "" c); echo ${#f}

--- the words of a list are expanded, split and counted
f=(a b c); g=($f); h=($f d); e=(); z=($(echo 1 2 3)); q=("$(echo 1 2 3)")
echo ${#g} ${#h} ${#e} ${#z} ${#q}

--- a list may span lines and hold a comment
m=(a
b # a comment
c)
echo ${#m} $m

--- a list word is globbed
touch ze1 ze2 other; f=(ze*); echo ${#f} $f; g=("ze*"); echo $g

--- a list word that matches nothing stays itself
f=(nomatch*); echo ${#f} $f

--- an empty list is an empty array, not a function
f=(); echo ${#f}; echo "<$f>"

--- appending a list grows the array
f=(a b); f+=(c d); echo ${#f} $f; f+=(); echo ${#f}

--- appending a value adds one element
f=(a b); f+=e; echo ${#f} $f

--- appending a list to a scalar makes an array
s=x; s+=(y z); echo ${#s} $s

--- appending a value to a scalar concatenates
s2=x; s2+=y; echo $s2; u+=q; echo $u

--- appending a list to an unset name makes an array
u+=(q); echo ${#u} $u

--- a scalar assignment over an array makes it a scalar
f=(a b); f=c; echo ${#f} $f

--- a scalar assigned from an array joins it
f=(a b); g=$f; echo "<$g>"; g="$f"; echo "<$g>"; IFS=:; g=$f; echo "<$g>"

--- assignments apply left to right
a=1 f=($a 2) g=$f; echo "$g"

--- a list assignment's status is its last command substitution
f=($(exit 3)); echo st=$?; f=(); echo st=$?

--- an array is set, even when empty
f=(); echo "<${f-unset}>" "<${f:-empty}>" "<${f+set}>"

--- one empty element counts as empty under a colon
f=(""); echo "[${f:-x}]" "[${f:+y}]"; f=("" ""); echo "[${f:-x}]"

--- a set array substitutes itself under a default
f=(a b); echo ${f-x} ${f:-x} ${f:+y}

--- unset removes an array
f=(a b); unset f; echo "<${f-gone}>"

--- an exported array is never in the environment
f=(a b); export f; echo "st=$?"; env | grep "^f="; echo "grep=$?"

--- an array cannot be assigned once readonly [divergence: zsh exits 1; lesh's status for a refused assignment is POSIX's variable assignment error, 2, as it is for a scalar]
f=(a); readonly f; f+=(c)
echo not reached
=== expect [status: 2] [stderr]

--- reassigning a readonly array is refused [divergence: zsh exits 1; 2 as above]
f=(a); readonly f; f=(b c)
echo not reached
=== expect [status: 2] [stderr]

--- the elements are copied in, not referenced
f=(a b); g=($f); f=(x); echo $g

--- a for loop iterates over an unquoted array
f=(a b c); for i in $f; do echo "<$i>"; done
