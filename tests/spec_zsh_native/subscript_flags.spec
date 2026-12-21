# zsh's subscript flags, `${(P)name}`, `${+name}` and `${name:#pattern}`
# (#368), in the lesh preset, against `zsh -f`. add-zsh-hook needs all four.

--- (i) and (I) find the first and last matching element
a=(x y z y); echo ${a[(i)y]} ${a[(I)y]}

--- (i) is one past the end and (I) zero when nothing matches
a=(x y); echo ${a[(i)q]} ${a[(I)q]}

--- (r) and (R) give the first and last matching element
a=(x1 y2 x3); echo ${a[(r)x*]} ${a[(R)x*]}

--- (r) that matches nothing is unset
a=(x y); echo ${a[(r)q]-unset} ${a[(I)q]+set}

--- a parameter in the subscript is a pattern
fn='*'; a=(x '*'); echo ${a[(i)$fn]} ${a[(I)$fn]}

--- (e) compares instead of matching
a=(x1 'x*' y); echo ${a[(ie)x*]} ${a[(re)x*]} ${a[(Ie)x1]}

--- (n:N:) takes the Nth match, a negative N from the end
a=(x1 x2 x3); echo ${a[(n:2:r)x*]} ${a[(n:2:i)x*]} ${a[(n:-1:r)x*]}

--- on a scalar the flags search positions
s=hello; echo ${s[(i)e]} ${s[(i)ll]} ${s[(I)l]} ${s[(r)l*]} ${s[(R)l*]} ${s[(i)x]} ${s[(I)x]}

--- on a scalar (I) can find the empty end
s=hello; echo ${s[(i)*]} ${s[(I)*]} ${s[(R)?]} ${s[(r)x]}-

--- under ksharrays an index counts from zero
setopt ksharrays; a=(x y); echo ${a[(i)y]} ${a[(I)y]} ${a[(i)q]} ${a[(I)q]}

--- a found index takes an operator, and a length
a=(a b c); echo ${a[(i)b]:-z} ${#a[(r)b]} "${a[(r)b]}"

--- a parenthesised subscript that is not flags is arithmetic
a=(x y); echo ${a[(1+1)]}

--- (P) names the parameter a value holds
x=y; y=5; echo ${(P)x}

--- (P) reaches an Array, its count and whether it is set
x=arr; arr=(p q r); echo ${(P)x} ${(P)#x} ${(P)+x}; echo "${(P)x}"

--- (P) on a value naming an element or a positional parameter
x='arr[2]'; arr=(p q r); y=1; set -- one; echo ${(P)x} ${(P)y}

--- (P) binds the subscript to the name it is written on
x=arr; arr=(p q r); r=got; echo ${(P)x[3]}

--- (P) with an operator after the name
x=nosuch; echo ${(P)x:-dflt} ${(P)+x}

--- (P) on a value that names nothing substitutes nothing
x='a b'; echo "[${(P)x}]"; x='a[$(echo hi)]'; echo "[${(P)x}]"

--- a nested expansion of a name is that name
a=(p q r); h=a; echo ${${(P)h}[(I)q]} ${${a}[2]} ${${h}}

--- ${+name} says whether it is set
arr=(); echo ${+nosuch} ${+arr} ${+arr[1]} ${+PATH}; arr=(z); echo ${+arr[1]} ${+arr[2]}

--- ${a:#pat} removes the matching elements
a=(ab ac b); echo ${a:#a*}; p='a*'; echo ${a:#$p} ${a:#${~p}}

--- quoted, the Array is joined first; with [@] it is not
a=(ab ac b); echo "[${a:#a*}]" "[${a[@]:#a*}]"

--- on a scalar ${s:#pat} is the value unless the whole of it matches
s=abc; echo ${s:#abc}- ${s:#ab}- ${s:#a*}-

--- set -A assigns an Array and set +A only its first elements
set -A a 1 2 3; echo $a; set +A a x; echo $a; set -A a; echo ${#a}

--- (w) reads a scalar in words, clamped to the words there are (#394)
x='a  b c'; echo ${x[(w)2]} ${x[(w)-1]} ${x[(w)9]} ${x[(w)0]}

--- (f) reads a scalar in lines, an empty line skipped
y=$'l1\nl2\n\nl4'; echo ${y[(f)1]} ${y[(f)3]} ${#y[(f)1,(f)2]}

--- (s:x:) splits the words on x, and (p) reads escapes in it
x='a:b::c'; echo ${x[(ws.:.)3]} ${x[(ws.:.)2,(ws.:.)3]}; z=$'a\tb c'; echo ${z[(pws.\t.)2]}

--- the search flags on words: the word, or the character it starts at
t='one two  three'; echo ${t[(wr)t*]} ${t[(wR)t*]} ${t[(wi)t*]} ${t[(wn:2:r)t*]} ${t[(wi)zz]}

--- on an Array the word flags read nothing
a=(one 'two three'); echo ${a[(w)2]} ${a[(f)1]}

--- each side of a range takes its own flags
s=foobarbaz; echo ${s[(r)b,(r)z]} ${s[2,(r)b?]} ${s[2,(R)b?]} ${s[(R)x,3]} ${s[2,(r)x]}-

--- a range end lands where the match ends, shortest forward and longest back
s=aXbXc; echo ${s[1,(r)X*]} ${s[1,(R)X*]} ${s[(r)X*,-1]}

--- a range of words, and a word to a character position
t='one two  three'; echo ${t[1,(w)2]} ${t[(w)2,(w)3]} ${t[(w)2,-1]} ${t[(wr)t*,(wR)t*]}

--- an Array range between searches, a missing end past either end
a=(a b c d); echo ${a[(r)b,(r)c]} ${a[(r)b,(r)x]} ${a[(R)x,(r)x]} ${a[(r)x,(R)x]}-

--- a pattern's backslash escapes a pattern character and is a byte before any other
a=('x"y' 'x\"y' 'x*y' 'x\*y' 'x$y' 'xay' 'x\ay'); echo ${a[(i)x\"y]} ${a[(i)x\*y]} ${a[(i)x\$y]} ${a[(i)x\ay]} ${a[(ie)x\*y]}

--- doubled backslashes in a pattern
a=('1' ']' '?' '\2' '\]' '\?' '\\3'); print -R ${a[(i)\\\\?]} ${a[(i)\\\\\?]} ${a[(i)\]]} ${a[(i)\\\\\]]}

--- an assignment through flags
a=(a b c d); a[2,(r)c]=(M); echo $a; a[(r)z]=e; a[(i)M]=N; echo $a; s='one two three'; s[(w)2]=X; s[(r)t*]=Y; echo $s

--- a range from 0 starts at 1, and the searches that miss replace the whole Array
s=abc; s[0,1]=Z; a=(x y z); a[0,2]=(P); echo $s $a; a[(R)q,(r)q]=(n e w); echo $a

--- kshzerosubscript makes element 0 the first
a=(one two); s=Why; setopt kshzerosubscript; echo ${a[0]} ${s[0]} ${a[(R)zz]}; a[0]=ONE; echo $a

--- a refused element write is an error eval contains
a=(x); eval 'a[0]=y'; echo $? $a; s=abc; eval 's[0]=!'; echo $? $s

--- ${name[sub]=word} assigns the element or the key
a=(1 2); echo ${a[3]:=x} $a; s=abc; echo ${s[5]:=Q} $s; typeset -A h; echo ${h[k]=v} ${h[k]::=w} $h[k]
