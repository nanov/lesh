# Associative arrays (#365) in the lesh preset, against `zsh -f`. lesh lists a
# hash in insertion order and zsh in its hash order, which no script can rely
# on (ADR-0022), so a case that lists more than one entry sorts: `(o)` on the
# keys or values, or `| sort` on lines. A case with one entry needs neither.

--- typeset -A, a key write and a key read
typeset -A h; h[a]=1; h[b]=2; echo $h[a] ${h[b]} ${h[nokey]-unset}

--- the pairs form of a list
typeset -A h=(a 1 b 2 c 3); echo ${h[a]} ${h[c]} ${#h} ${#h[@]}

--- a plain list assignment to a hash takes pairs
typeset -A h; h=(x 10 y 20); echo ${(ok)h} ${(ov)h}

--- the [key]=value form of a list
typeset -A h=([a]=1 [b]="two words"); echo "${h[b]}" ${(ok)h}

--- += merges a list into a hash
typeset -A h=(a 1); h+=(b 2 a 9); h+=([c]=3); echo ${(ok)h} $h[a] $h[c]

--- (k), (v) and (kv), sorted
typeset -A h=(b 2 a 1); echo ${(ok)h}; echo ${(ov)h}; echo ${(okv)h}

--- "${(@kv)h}" is a word each
typeset -A h=(k 'v w'); for w in "${(@kv)h}"; do printf '<%s>' "$w"; done; echo

--- values without a flag, one field each
typeset -A h=(a 'x y' b z); for w in ${(o)h}; do printf '<%s>' "$w"; done; echo

--- ${+h[key]} and [[ -v ]]
typeset -A h=(a 1); echo ${+h[a]} ${+h[b]}; [[ -v h[a] ]] && echo yes; [[ -v h[b] ]] || echo no

--- an element with operators
typeset -A h=(a 1 e ''); echo ${h[a]:-d} ${h[e]:-d} ${h[x]-d} ${h[a]+alt} ${#h[a]}

--- a key is never arithmetic
typeset -A h; h[1+1]=x; i=1; echo ${(k)h} ${h[1+1]} ${h[2]-none}

--- a key from a parameter, with a blank or a pattern byte in it
typeset -A h; k='a b'; h[$k]=1; s='*'; h[$s]=star; echo ${h[$k]} ${h[$s]}; print -l "${(@ok)h}"

--- quotes in a subscript are part of the key
typeset -A h; h["x"]=q; h[x]=p; echo ${h["x"]} ${h[x]} ${#h}

--- unset of one key
typeset -A h=(a 1 b 2); unset 'h[a]'; echo ${(k)h} ${+h[a]}; unset 'h[nokey]'; echo $?

--- h[key]+=
typeset -A h=(a x); h[a]+=y; h[b]+=z; echo $h[a] $h[b]

--- unset of the hash
typeset -A h=(a 1); unset h; echo ${+h} ${(t)h}-

--- (t) of a hash and a local one
typeset -A h; echo ${(t)h}; f() { local -A l; echo ${(t)l}; }; f

--- typeset -p of a hash
typeset -A h=(k v); typeset -p h; typeset -A e; typeset -p e

--- typeset -p quotes keys and values
typeset -A h; h[k]='a b'; typeset -p h; typeset -A g; g[$'x y']=1; typeset -p g

--- typeset -p of a readonly hash
typeset -rA h=(k v); typeset -p h

--- declare -A and local -A in a function
f() { local -A l=(a 1); declare -A d=([b]=2); echo $l[a] $d[b]; }; f; echo ${+l} ${+d}

--- a local hash hides a global one and the global comes back
typeset -A h=(g 1); f() { local -A h=(l 2); echo ${(k)h}; }; f; echo ${(k)h} $h[g]

--- typeset -A turns an Array into an empty hash
a=(x y); typeset -A a; echo ${(t)a} ${#a}

--- typeset -A turns a scalar into an empty hash
x=5; typeset -A x; echo ${(t)x} ${#x}

--- a scalar write over a hash makes a scalar
typeset -A h=(a 1); h=x; echo ${(t)h} $h

--- an odd list is refused, status 1 under errorabort as in zsh
typeset -A h; (h=(a 1 b)) 2>/dev/null; echo $? ${#h}

--- a slice write is refused, status 1 under errorabort as in zsh
typeset -A h=(a 1); (h[*]=2) 2>/dev/null; echo $?

--- (r) and (R) match the values
typeset -A h=(a x1 b y2 c x3); echo ${h[(r)y*]} ${(o)h[(R)x*]} ${h[(r)q]-unset}

--- (i) and (I) match the keys
typeset -A h=(ab 1 ac 2 b 3); echo ${h[(i)b]} ${(o)h[(I)a*]} ${h[(i)q]-unset}

--- (k) and (K) take the keys as patterns
typeset -A h=('a*' 1 'b?' 2 c 3); echo ${h[(k)abc]} ${(o)h[(K)b1]} ${h[(k)zz]-unset}

--- (k) on a search result gives its key
typeset -A h=(a xstar); echo ${(k)h[(r)xstar]} ${(kv)h[(I)a]}

--- (e) compares exactly
typeset -A h=('*' star x ex); echo ${h[(ie)*]} ${h[(re)ex]}

--- a key with brackets, by parameter and escaped
typeset -A h; o='['; c=']'; h[$o]=ob; h[$c]=cb; h[\]]=cb2; echo $h[$o] $h[$c] ${h[\]]}

--- a hash element in arithmetic is not built, so it is read as text
typeset -A h=(n 5); echo $(( ${h[n]} + 1 ))

--- a hash in a function's local scope is freed on return
f() { local -A t; t[a]=1; }; for i in 1 2 3; do f; done; echo ok

--- for over the keys and values
typeset -A h=(a 1 b 2); for k in ${(k)h}; do echo "$k=$h[$k]"; done | sort

--- a 1000-key hash
typeset -A h; for ((i=0; i<1000; i++)); do h[k$i]=$i; done; echo ${#h} $h[k999] $h[k0]; for ((i=0; i<1000; i+=2)); do unset "h[k$i]"; done; echo ${#h} ${+h[k2]} $h[k3]

--- (e) alone takes the key as written
typeset -A h; h[(e)*]=star; h[\*]=back; echo $h[(e)*] ${h[\*]} ${(o)h}

--- a nested search in a key keeps its own brackets (#394)
typeset -A h=('[' obrack ']' cbrack); s='a[b]c'; echo $h[$s[(r)\[]] $h[(r)$s[(r)\]]]

--- a quoted typeset operand writes a key
typeset -A h; typeset -g "h[a\"b]"=QQ; typeset -g 'h[a\"b]'=qq; echo "$h[a\"b]" $h[a\"b]

--- inside double quotes a nested search's \" is a quote
typeset -A h; h[a\"b]=q; h[a\"b\"]=bs; h[a'"'b'"']=dq; print -r -- "$h[$h[(i)a\"b\"]]" $h[$h[(i)a\"b\"]]

--- (kv) of a key looked up is the value alone, of a search the pair
typeset -A h=(key val b c); print -rl -- "${(kv)h[key]}" ${(kv)h[key]} ${(k)h[key]} ${(kv)h[(i)k*]} ${(kv)h[(r)v*]} ${(kv)h[(e)key]} ${(kv)h[nope]:-none}; alias x=y; print ${(kv)aliases[x]} ${(kv)options[xtrace]}
