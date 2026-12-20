# Associative arrays (#365) in lesh's bash preset, against bash 5.3. lesh
# lists a hash in insertion order and bash in its hash order (ADR-0021), so a
# case that lists more than one entry sorts its lines, and a `declare -p` case
# has one entry. The preset turns on basharrays: a subscript's quotes are
# removed, an odd list gives its last key an empty value, an indexed and an
# associative array do not convert, and `declare -p` prints bash's form.

--- declare -A, a key write and a key read
declare -A h; h[a]=1; h[b]=2; echo "${h[a]} ${h[b]} ${h[nokey]-unset}"

--- the [key]=value form of a list
declare -A h=([a]=1 [b]="two words"); echo "${h[a]}|${h[b]}|${#h[@]}"

--- the key value form of a list
declare -A h=(a 1 b 2); echo "${h[a]} ${h[b]}"

--- an odd list gives its last key an empty value
declare -A h=(a 1 b); echo "${#h[@]} [${h[b]}] ${h[b]+set}"

--- ${!h[@]} lists the keys
declare -A h=([x]=1 [y]=2 [z]=3); printf '%s\n' "${!h[@]}" | sort

--- ${h[@]} lists the values
declare -A h=([x]=1 [y]=2); printf '%s\n' "${h[@]}" | sort; echo "${#h[@]}"

--- += merges into a hash
declare -A h=([a]=1); h+=([b]=2 [a]=9); for k in "${!h[@]}"; do echo "$k=${h[$k]}"; done | sort

--- h[key]+= appends text
declare -A h=([a]=x); h[a]+=y; h[b]+=z; echo "${h[a]} ${h[b]}"

--- quotes in a subscript are removed
declare -A h; h["a b"]=1; h['c d']=2; k='e f'; h[$k]=3; echo "${h[a b]} ${h["c d"]} ${h[$k]} ${h[e f]}"

--- a key is never arithmetic
declare -A h; h[1+1]=x; echo "${!h[@]} ${h[1+1]} ${h[2]-none}"

--- unset of one key
declare -A h=([a]=1 [b]=2); unset 'h[a]'; echo "${!h[@]} ${h[a]-gone}"

--- unset of a key with a blank in it
declare -A h; h["a b"]=1; unset 'h[a b]'; echo "${#h[@]}"

--- [[ -v ]] on a key
declare -A h=([a]=1); [[ -v h[a] ]] && echo yes; [[ -v h[b] ]] || echo no

--- an element with operators
declare -A h=([a]=1 [e]=); echo "${h[a]:-d} ${h[e]:-d} ${h[x]-d} ${h[a]+alt} ${#h[a]}"

--- a name without a subscript is key 0
declare -A h=([0]=zero [a]=1); echo "$h ${h} ${#h}"

--- declare -p of a hash
declare -A h=([k]=v); declare -p h

--- declare -p quotes keys and values
declare -A h; h["a b"]='x"y$z'; declare -p h

--- declare -p of a declared hash with nothing in it
declare -A e; declare -p e; declare -A f=(); declare -p f

--- declare -p of a readonly hash
declare -rA h=([k]=v); declare -p h

--- declare -p of a scalar and an indexed array
x=3; declare -p x; a=(p q); declare -p a; declare -i n=4; declare -p n

--- declare -A keeps a scalar's value as key 0
x=5; declare -A x; declare -p x

--- an indexed array does not become a hash
a=(1 2); declare -A a 2>/dev/null; echo $?; declare -p a

--- a hash does not become an indexed array
declare -A h=([k]=v); declare -a h 2>/dev/null; echo $?; declare -p h

--- local -A in a function
f() { local -A l=([a]=1); declare -p l; echo "${l[a]}"; }; f; echo "${l[a]-unset}"

--- a scalar write to a hash is key 0
declare -A h=([a]=1); h=z; echo "${h[0]} ${h[a]}"

--- iterating over the keys
declare -A h=([one]=1 [two]=2 [three]=3); for k in "${!h[@]}"; do echo "$k ${h[$k]}"; done | sort

--- a 1000-key hash
declare -A h; for ((i=0; i<1000; i++)); do h[k$i]=$i; done; echo "${#h[@]} ${h[k999]} ${h[k0]}"; for ((i=0; i<1000; i+=2)); do unset "h[k$i]"; done; echo "${#h[@]} ${h[k2]-gone} ${h[k3]}"
