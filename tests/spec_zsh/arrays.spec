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

# --- subscripts ---------------------------------------------------------------

--- an element index is 1-based and a negative one counts from the end
f=(a b c); echo $f[1] $f[3] $f[-1] $f[-3] "<$f[0]>" "<$f[4]>" "<$f[-4]>"

--- a braced subscript reads the same
f=(a b c); echo ${f[1]} ${f[2]} "<${f[0]}>" "<${f[9]}>"

--- a range selects a run of elements
f=(a b c d e); echo $f[2,4] / $f[2,-1] / $f[-2,-1] / "<$f[4,2]>" / $f[0,2] / $f[3,99] / "<$f[7,9]>"

--- a scalar's subscripts select characters
s=héllo; echo ${s[1]} ${s[2]} ${s[-1]} ${s[2,4]} ${s[2,-1]} "<${s[0]}>" "<${s[9]}>" "<${s[4,2]}>" ${s[0,2]} ${s[3,99]}

--- multibyte characters are counted whole
s=⢬⡥⡜⢣; echo ${s[1,2]} ${s[3,4]} ${#s}

--- the length of an array, an element and a range
f=(a "" c); echo $#f ${#f} ${#f[@]} ${#f[2]} ${#f[1]}; g=(a b c); echo ${#g[1,2]} ${#g[*]}

--- subscripts chain inside braces
f=(⢬⡥⡜⢣ ⢣⡜⡜⢣); i=2; echo ${f[i][1,2]} ${f[i][3,4]} ${f[1][-1]}

--- only one subscript binds without braces
f=(⢬⡥⡜⢣ ⢣⡜⡜⢣); i=2; echo "$f[i][1,2]"

--- a subscript chains on a range
f=(a b c); echo ${f[1,2][2]} ${f[2,3][1]}; s=hello; echo ${s[2,4][1]} ${s[2,4][2,3]}

--- a subscript is arithmetic
d=(.3 .15 .2); i=2; echo $d[i] $d[i+1] $d[$i] $d[$((i-1))] ${d[i*1]} $d[-i] ${d[ i ]} ${d[1 + 1]}

--- a subscript's side effects happen once
d=(a b c); i=1; echo $d[i++] $i $d[i]; echo $d[i=3] $i

--- subscripts nest
f=(2 b c); echo $f[2]foo $f[1]$f[2] $f[$f[1]] ${f[${#f}]} $f[$#f]

--- an element outside the array is unset, a character outside a scalar is not
f=(a "" c); echo "${f[9]-d}" "${f[2]-d}" "${f[2]:-d}" "${f[0]-d}" "${f[9]+set}" "${f[2]+set}" "${f+set}"
s=abc; echo "${s[9]-d}" "${s[2]+set}"

--- operators apply to one element
f=(abc "" c); echo ${f[1]#a} ${f[1]%c} ${f[1]/b/X} ${f[1]:1:1} ${f[2]:-dflt}

--- the eight ways to quote an array
n(){ printf '<%s>' "$@"; echo; }
f=("a b" "" c); n $f; n "$f"; n "$f[@]"; n "${f[@]}"; n "${f[*]}"; n $f[@]; n $f[*]; n "$f[*]"

--- the quoting forms under IFS=:
n(){ printf '<%s>' "$@"; echo; }
f=("a b" "" c); IFS=:; n "$f" "${f[*]}"; n "$f[@]"

--- an empty element vanishes unquoted under any IFS [divergence: zsh with shwordsplit keeps it as an empty field when IFS has no blank; an unquoted element follows lesh's `$@`, which drops it as dash does]
n(){ printf '<%s>' "$@"; echo; }
f=("a b" "" c); IFS=:; n $f
=== expect
<a b><c>

--- an empty array under each quoting
n(){ echo "argc=$#"; }
f=(); n "$f[@]"; n "$f"; n $f; n "${f[*]}"; n "$f[@]"x; n "${f[@]}"

--- empty elements under each quoting
n(){ echo "argc=$#"; }
f=("" ""); n $f; n "$f[@]"; n "$f"

--- a quoted array's fields take a prefix and a suffix
f=(a b); printf '<%s>' x"$f[@]"y; echo

--- a quoted range is one field unless it asks for many
n(){ echo "argc=$#"; }
f=(a b c d e); n "$f[2,4]"; n "${f[@][2,4]}"; n $f[2,4]

--- an unset name's subscript is empty
echo "<${nosuch[1]}>" "<${#nosuch[1]}>"

--- a subscript inside double quotes binds to an array
f=(a b c); i=2; echo "<$f[i]>" "<$f[2,3]>" "<${f[-1]}>"

--- a list can be built from ranges and elements
f=(a b c); h=("$f[@]" d); k=($f[2,3] "x y"); echo ${#h} ${#k} $k[3]

--- an element can feed arithmetic through the expansion
f=(3 4); echo $(( $f[1] + $f[2] ))

--- a set -u read of an element outside the array is fatal [divergence: zsh exits 1; an unset parameter under set -u is 2 in lesh, as in dash]
set -u; f=(a); echo "<$f[5]>"
echo not reached
=== expect [status: 2] [stderr]

--- an empty subscript is an error [divergence: zsh exits 1 for a bad math expression; lesh's arithmetic errors are 2 everywhere]
f=(a); echo $f[]
echo not reached
=== expect [status: 2] [stderr]

--- a malformed subscript is an error [divergence: zsh exits 1; 2 as above]
f=(a); echo $f[1x]
echo not reached
=== expect [status: 2] [stderr]

--- a whole-array pattern operator is refused [divergence: zsh trims each element; lesh has not built the whole-array operators and refuses rather than guess]
f=(abc abd); echo ${f#a}
echo not reached
=== expect [status: 2] [stderr]

--- a parameter flag is refused [divergence: zsh's `(@)` and the other flags are out of scope]
f=(a b); echo "${(@)f}"
echo not reached
=== expect [status: 2] [stderr]

--- an unbraced subscript on a scalar is text without set -o zsh [divergence: zsh selects the first character; in lesh's script mode an unbraced subscript on a scalar keeps its POSIX meaning]
s=xyz; echo $s[1]
=== expect
xyz[1]

--- an unbraced count of a scalar is text without set -o zsh [divergence: zsh prints 3; in lesh's script mode `$#s` is `$#` and then `s`]
s=xyz; echo $#s
=== expect
0s

--- an unbraced subscript of an unset name is text without set -o zsh [divergence: zsh prints nothing]
echo $nosuch[1]
=== expect
[1]

# --- element writes -------------------------------------------------------------

--- a write past the end fills the gap
f=(a b c); f[5]=e; echo $#f; printf '<%s>' "$f[@]"; echo

--- a negative write counts from the end
f=(a b c); f[-1]=z; echo $f; f[-3]=y; echo $f

--- a write by subscript creates an array
f[3]=x; echo $#f; printf '<%s>' "$f[@]"; echo

--- an element is assigned, emptied and given blanks
n(){ printf '<%s>' "$@"; echo; }
f=(a b c); f[2]=; n "$f[@]"; f[2]="x y"; n "$f[@]"
i=3; f[i]=Q; f[i-2]=P; f[$i]=R; echo $f

--- text is appended to an element
f=(a b c); f[2]+=X; echo $f; f[4]+=Y; echo $f $#f

--- a splice replaces, deletes and inserts
f=(a b c); f[2]=(); echo $#f $f
f=(a b c); f[2]=(x y z); echo $#f $f
f=(a b c d e); f[2,4]=(X); echo $#f $f
f=(a b c d e); f[2,5]=(); echo $#f $f
f=(a b c); f[5,6]=(x y); printf '<%s>' "$f[@]"; echo
f=(a b c); f[2,1]=(I); echo $f
f=(a b c); f[1,2]=z; echo $#f $f

--- unset blanks an element and keeps the count
f=(a b c); unset "f[2]"; echo $#f; printf '<%s>' "$f[@]"; echo
i=3; unset "f[i]" "f[9]"; echo $#f; printf '<%s>' "$f[@]"; echo

--- an element write is traced
f=(a b); set -x; f[2]=x; f[3]=(y z); set +x

--- element assignments interleave with scalars
a=2 f[a]=x b=$f[2]; echo $b

--- a write to index zero is refused [divergence: zsh exits 1; refused assignments exit 2 in lesh]
f=(a b); f[0]=z
echo not reached
=== expect [status: 2] [stderr]

--- a negative write before the start is refused [divergence: zsh prepends the element; lesh refuses, as the owner decided]
f=(y b z); f[-4]=q
echo not reached
=== expect [status: 2] [stderr]

--- an element write to a readonly array is refused [divergence: zsh exits 1; 2 in lesh]
f=(a); readonly f; f[1]=x
echo not reached
=== expect [status: 2] [stderr]

--- an element write to a scalar is refused [divergence: zsh assigns the scalar's characters; lesh has not built that and refuses]
s=abc; s[1]=X
echo not reached
=== expect [status: 2] [stderr]

--- an element write cannot prefix a command [divergence: zsh makes it temporary for the command; lesh refuses, as the owner decided]
f=(a b); f[1]=x true
echo not reached
=== expect [status: 2] [stderr]
