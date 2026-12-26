# `x+=value` grows a plain variable in place (#334); these are the variables that
# are not plain, and the scopes around one.

--- a readonly variable refuses
x=ab; readonly x; (x+=c) 2>/dev/null; echo "$x"

--- an exported one reaches the environment
export y=1; y+=2; env | grep '^y='

--- a value appended to itself
s=a; s+=$s; s+=$s$s; echo $s

--- a subshell keeps its own
q=1; r=$(q+=2; echo $q); echo $q $r; (q+=5; echo $q); echo $q

--- a local and the global under it
f() { local w=l; w+=m; echo $w; }; w=g; f; w+=h; echo $w

--- an integer adds, and an unset name is made
typeset -i n=4; n+=3; echo $n; unset u; u+=v; echo $u

--- under allexport
set -a; a=1; a+=2; env | grep '^a='

--- an array gets an element
a=(x y); a+=z; echo "${a[@]}" "${#a[@]}"

--- PATH is searched again
mkdir b; printf '#!/bin/sh\necho b\n' > b/cmd9; chmod +x b/cmd9; cmd9 2>/dev/null; PATH+=:$PWD/b; cmd9

--- a tied side and a case attribute
typeset -T LL ll; LL=a; LL+=:b; echo $ll; typeset -u up=a; up+=b; echo $up
