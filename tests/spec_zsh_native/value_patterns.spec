# Patterns that come from a value (#347): `|`, and zsh's "bad pattern".
# Against `zsh -f`.

--- a | in an array search
p='a|b'; l=(a b c); echo ${l[(r)$~p]} ${l[(i)$~p]} ${l[(r)$p]} ${l[(i)$p]}; p='x|b'; echo ${l[(I)$p]} ${l[(I)$~p]} ${l[(R)$p]} "${l[(R)$p]}" "${l[(r)a|b]}" ${l[(r)x|b]} ${l[(i)x|b]}

--- in a scalar and its words
s=xabc; p='z|b'; echo ${s[(i)$p]} ${s[(r)$p]} ${s[(I)z|b]} ${s[(R)$~p]} ${s[(r)z|bc]}; s='one two three'; echo ${s[(wr)x|t*]} ${s[(wi)x|t*]}

--- in a hash
typeset -A h=(aa 1 bb 2 'x|bb' 3); p='x|bb'; echo ${h[(i)$p]} ${h[(k)bb]} ${(o)h[(I)$p]} ${(ok)h[(I)$~p]} ${h[(r)9|2]} ${h[(e)$p]}

--- (e) and quoted ones
l=(a b 'a|b'); p='a|b'; echo ${l[(re)$p]} ${l[(ie)$p]} ${l[(ie)a|b]} ${l[(i)a\|b]} ${l[(i)'a|b']} ${l[(i)"$p"]}; print $l[(i)(a|b)] $l[(i)(x|b)]

--- with (b) and (n)
l=(a b c 'x|y'); echo ${l[(I)c|a]} ${l[(b:2:i)a|c]} ${l[(n:2:i)a|b|c]} $l[(i)x\|y]; l=(foo bar); echo ${l[(i)f*|z]} ${l[(i)(f*|z)]}

--- a bad pattern in a search finds nothing
setopt extendedglob; l=(a b); p='#a|b'; echo ${l[(r)$~p]}; echo "$?"; echo ${l[(i)$p]}; echo "$?"

--- ${x/bad}
{
setopt extendedglob; p='#a'; x=b; echo ${x/$~p/z}; echo no
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- ${x#bad} in a function
{
setopt extendedglob; p='#a'; x=b; f() { : ${x#$~p}; echo no; }; f; echo no2
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- ${x:#bad}, in a subshell and in eval
{
setopt extendedglob; p='#a'; x=(b c); (echo ${x:#$~p}; echo no); echo "s $?"; eval 'echo ${x%$~p}'; echo "e $?"
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- [[ == bad ]] ends the script with 2
{
( setopt extendedglob; p='#a|b'; [[ b == $~p ]]; echo no ); echo $?
( setopt extendedglob; p='#a'; [[ b != $~p ]] || echo no ); echo $?
eval 'setopt extendedglob; p="(#a|b)"; [[ b == $~p ]]'; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- case
{
setopt extendedglob; p='#a|b'; eval 'case b in $~p) echo y;; *) echo n;; esac'; echo $?
case x in x) echo fine;; $~p) ;; esac
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- the lines a good pattern takes
{
setopt extendedglob; p='a#|b'; x=(aa b c); [[ aa == $~p ]]; echo $? ${x:#$~p} ${x[(i)$~p]} ${x[(I)$~p]} ${x[1]#$~p}
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'
