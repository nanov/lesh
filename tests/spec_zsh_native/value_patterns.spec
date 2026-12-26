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

--- half a bracket or a parenthesis from a value is a bad pattern
(
( p='['; [[ '[' == $~p ]]; echo $? ); echo =1 $?
( p=')'; [[ ')' == $~p ]]; echo $? ); echo =2 $?
( p='a)'; [[ 'a)' == $~p ]]; echo $? ); echo =3 $?
( p='a)'; [[ 'b)' == $~p ]]; echo $? ); echo =4 $?
( p='a|b)'; [[ 'a' == $~p ]]; echo $? ); echo =5 $?
( p='b|a['; [[ 'b' == $~p ]]; echo $? ); echo =6 $?
( p='[]a'; [[ ']' == $~p ]]; echo $? ); echo =7 $?
( p='[[:alpha:]'; [[ 'b' == $~p ]]; echo $? ); echo =8 $?
( p='[[:alpha:'; [[ 'b' == $~p ]]; echo $? ); echo =9 $?
( p='x[a'; [[ 'b' == $~p ]]; echo $? ); echo =10 $?
( p='<a'; [[ '<a' == $~p ]]; echo $? ); echo =11 $?
( p='<-'; [[ '<-' == $~p ]]; echo $? ); echo =12 $?
( x='a[b'; p='[*'; echo ${x%%$~p}; echo no ); echo =13 $?
( x='a(b'; p='(*'; echo ${x%%$~p}; echo no ); echo =14 $?
( l=('a[' b); p='a['; echo ${l:#$~p}; echo no ); echo =15 $?
( l=('a[' b); p='a['; echo ${(M)l:#$~p}; echo no ); echo =16 $?
( l=('a[' b); p='a['; echo ${l[(r)$~p]} ${l[(i)$~p]}; echo no ); echo =17 $?
( setopt nobadpattern; p='('; [[ '(' == $~p ]]; echo $? ); echo =18 $?
( setopt nobadpattern; p='('; echo ${p#$~p}; echo $? ); echo =19 $?
( setopt nobadpattern; p='['; echo ${p#$~p}; echo $? ); echo =20 $?
( setopt shglob; p='('; [[ '(' == $~p ]]; echo $? ); echo =21 $?
( setopt shglob; p='a['; [[ 'a[' == $~p ]]; echo $? ); echo =22 $?
( setopt extendedglob; p='a#('; [[ x == $~p ]]; echo $? ); echo =23 $?
( setopt extendedglob; p='(#i'; [[ x == $~p ]]; echo $? ); echo =24 $?
( setopt kshglob; p='@(a'; [[ x == $~p ]]; echo $? ); echo =25 $?
( p='a['; echo $~p; echo $? ); echo =26 $?
( p='a[*'; echo $~p; echo $? ); echo =27 $?
( setopt noglob; p='a['; [[ x == $~p ]]; echo $? ); echo =28 $?
( x=ab; p='(a'; echo ${x/$~p/X}; echo no ); echo =29 $?
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a search for half a bracket finds nothing
(
l=('a[' b); p='a['; print -r -- ${l[(r)$~p]} ${l[(i)$~p]} ${l[(I)$~p]} ${l[(I)$p]}
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'
