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
