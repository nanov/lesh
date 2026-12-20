# zsh's modifiers on a parameter and its nested expansion (#372), in the lesh
# preset, against `zsh -f`.

--- :h :t :r :e on a path
p=/one/two/three.tar.gz; echo ${p:h} ${p:t} ${p:r} ${p:e} ${p:r:r} ${p:t:r:e}

--- :h and :t with a count keep that many components
p=/one/two/three/four; echo ${p:h1} ${p:h2} ${p:h9} ${p:t2} ${p:t4} ${p:t5} ${p:h0} ${p:t0}

--- :h and :t treat a run of slashes as one and ignore trailing ones
p=//a//b//c//; echo ${p:h} ${p:t} ${p:h2} ${p:t2}; q=/; echo ${q:h} "[${q:t}]"; r=name; echo ${r:h} ${r:t}

--- :e of a name with no extension is empty
p=/a/b.c/d; echo "[${p:e}]" "[${p:r}]"; q=.rc; echo "[${q:r}]" "[${q:e}]"

--- :u and :l
x='Hello, World'; echo ${x:u} ${x:l} ${x:l:u}

--- :q quotes for the shell and :Q takes one level off
x='a b*$c'"'"; echo ${x:q}; y=${x:q}; echo ${y:Q}; z="'a b'\"c\"\\d"; echo ${z:Q}

--- :q writes control bytes as $'...'
x=$'a\tb\nc'; echo ${x:q}

--- :s replaces the first match and :gs every one, literally
x=a.b.c; echo ${x:s/./-/} ${x:gs/./-/} ${x:s/?/X/} ${x:s/x/y/}

--- & in the replacement is the match, and \& an ampersand
x=one/two; echo ${x:s,/,X&Y,} ${x:s,/,X\&Y,}

--- a delimiter escaped in an operand is a byte
x=foo/bar; y=oof+rab; echo ${x:s/\//+/} ${y:s/+/\//} "${x:s/\//+/}"

--- the operands of :s are expanded
x=aaa; y=Q; echo ${x:s/a/${y}/} ${x:gs/a/${y}/}

--- :& repeats the last substitution
x=bcb; echo ${x:s/b/X/:&} ${x:gs/b/X/:s/X/Y/}

--- f repeats until nothing changes and F:N: N times
p=/one/two/three/four; echo ${p:fh} ${p:F:2:h} ${p:F.1.h} ${p:F(3)h} ${p:F<4>h}

--- w applies the modifier to each word
x='/a/b /c/d e.f'; echo ${x:wh} ${x:wt} ${x:wr}; y='a b'; echo ${y:wq}

--- modifiers chain
x=/usr/local/lib/libfoo.so.1; echo ${x:t:r:r:s/lib/LIB/:u}

--- after a slice
x=/one/two/three; echo ${x:1:3:u} ${x::4:h} ${x: -5:r}

--- on an Array each element, joined first inside double quotes
a=(/x/y.c /z/w.h); echo ${a:t} ${a:r} ${a:e}; echo "${a:t}" "${a[@]:t}"; echo ${a[2]:h}

--- on the positional parameters
set -- /a/b /c/d; echo ${@:t} "${*:h}" $1:h

--- without braces, as zsh reads them
p=/a/b/c; echo $p:h $p:h:t $p:t:u "$p:h" $p:h2 $p:x ${p}:h

--- without braces a substitution ends at its delimiter or the word
x=abc; echo $x:s/b/X/y $x:gs/b/X; a=(aaa bab); b=d; echo $a:gs/a/${b}/

--- an unset parameter is empty to a modifier
unset u; echo "[${u:h}]" "[${u:t}]" "[${u:e}]" "[${u:u}]" "[${:h}]"

--- an empty name with a default
echo ${:-word} ${:-a b} "[${:+x}]" ${${:-one/two}:t}

--- an unknown modifier is an error
x=a; echo ${x:z}
echo not reached

--- an unknown modifier after a known one is an error
x=a; echo ${x:hz}
echo not reached

--- an empty length is an unknown modifier
x=abc; echo ${x:1:}
echo not reached

--- :& with no substitution before it changes nothing
x=a; echo ${x:&}

--- :s with an empty left side and no substitution before it is an error
x=a; echo ${x:s//b/}
echo not reached

--- nested: the inner result is what the outer operator sees
x=abcdef; echo ${${x#ab}%ef} ${${x:u}[2,4]} ${#${x}} ${${x}:#abc*}

--- nested: an inner Array stays an Array
a=(ab cd ef); echo ${#${a}} ${${a}[2]} ${${a}#?} ${${a}:u}; echo "${${a}[2,4]}" "${#${a[@]}}"

--- nested: a nested result is always set
unset u; echo ${${u}-default}x ${${u}:-default} ${${u}+alt}

--- nested: command substitution
echo ${$(echo hi there)} ${#$(echo a b c)} ${$(echo a b c)[2]}; echo "${$(echo hi there)}" "${#$(echo hi there)}"; echo ${"$(echo hi)"#h}

--- nested: the length of a modified value
x=/a/b; a=(p/q r/s); echo ${#x:h} ${#a:h} ${#x:1}

--- modifiers after flags, and flags on a nested level
a=(x/y z/w); x=/a/b/c; print ${(@)${a}:t} "${(@)${a}:t}" ${(U)a:t} ${(j:,:)a:h} ${(U)x:h} ${(L)${x:u}:t}

--- an indirection through a nested level
foo=bar bar=baz; print ${(P)${:-foo}} ${(P)${foo:+foo}} ${(P)"${:-foo}"}

--- a slice of the positional parameters counts from $1, flagged or modified
set -- a/x b/y c/z; printf '<%s>' "${*:1:2}" "${@:2:2:u}" "${(j:-:)@:2}" ${(@)@:1:1} ${@:1:1:t}; echo

--- a slice's operands are evaluated once when modifiers follow
x=abc; i=0; print ${x:$((i++)):h} $i ${x:1:1:u}

--- nested: an unbraced inner expansion is refused [divergence: zsh exits 1; a bad substitution is 2 in lesh, as in dash]
x=abc; echo ${$x}
echo not reached
=== expect [status: 2] [stderr]

--- nested: a name after the inner expansion is refused [divergence: zsh exits 1; a bad substitution is 2 in lesh, as in dash]
x=abc; echo ${${x}x}
echo not reached
=== expect [status: 2] [stderr]
