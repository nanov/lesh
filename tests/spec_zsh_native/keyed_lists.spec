# zsh 5.9's `[key]=value` elements in an array assignment's list, and writes
# to subscripts outside an Array or a scalar, in the lesh preset against
# `zsh -f` (D04parameter).

--- [i]=v sets an element and a plain word the one after it
a=(first [2]=second third [6]=sixth seventh [5]=fifth new_sixth); print -rl -- "${a[@]}"

--- the gaps are empty elements
a=([1]=one [3]=three); print -rl -- "${a[@]}"; print $#a

--- += starts after the Array's end
a=(1 2 3); a+=([5]=5 [7]=7); a+=([4]=4 [6]=6); print $#a $a

--- [i]+=v appends to the element
a=(1 2 3); a+=([1]+=a [2]=b); print $a; b=([1]=who [2]=anyway [1]+=is [1]+=that); print -rl -- "${b[@]}"

--- under ksharrays the keys count from 0
(setopt ksharrays; a=(first [1]=second third); a+=([4]=fifth); print -rl -- "${a[@]}")

--- the plain words glob, the values do not
mkdir kl.d && touch kl.d/KVA1one kl.d/KVA2two; a=(kl.d/KVA* [4]=*); print -rl -- "${a[@]}"

--- a key is arithmetic
i=1; a=([i+1]=x [i]=y); print -rl -- "${a[@]}"

--- a key at 0 or below is refused, status 1
f() { eval 'a=(x [-1]=y)'; print $?; eval 'a=([0]=y)'; print $?; }; f

--- a hash's [k]+=v appends to the key's value
typeset -A h; h=([a]=a [b]=b [c]=c); h+=([a]+=yee [b]=ee); for k in ${(ok)h}; do print $k $h[$k]; done

--- a hash list must be keyed throughout
typeset -A h; f() { eval 'h=(1 one [2]=two 3 three)'; print $?; }; f

--- a scalar's subscripts are its characters
x=sprodj; x[-10]=scrumf; print $x; y=abcdef; y[2]=Z; y[-3,-2]=Q; print $y; z=abc; z[10]=y; z[2]+=X; print $z
