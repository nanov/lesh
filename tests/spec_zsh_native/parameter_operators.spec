# zsh's parameter operators that no other shell has, and the errors of a
# parameter expansion, in the lesh preset against `zsh -f` (D04parameter).

--- ${x::=w} assigns whatever x holds
x=old; print ${x::=new} $x; y=; print ${y::=} "[$y]"

--- ${a:|b} and ${a:*b}: Array difference and intersection
a=(one '#foo' '(bar' two); b=('#foo' '(bar' three); print -- ${a:|b} / ${a:*b}

--- the right operand is an Array's name: a scalar or a hash is empty there
a=(x y z); s=y; typeset -A h; h=(y 1); print -- ${a:|s} / ${a:*s} / ${a:|h} / ${s:*a}

--- inside double quotes the left side is joined first
a=(two words); m=('one word' 'two words'); print -rl -- "${a:|m}" "${a:*m}" "${(@)a:*m}"

--- ${:*} and ${:|} are no words
f() { print $#; }; f ${:*}; f ${:|}

--- ${a:^b} zips to the shorter, ${a:^^b} repeats the shorter
a=(a b c d); b=(1 2); print -- ${a:^b} / ${a:^^b} / ${b:^^a}

--- a zip with an empty side
a=(a b c); e=(); print -- "<${a:^e}>" ${a:^^e} - ${e:^^a} - ${e:^e}.

--- a zip takes a scalar as one word
s=text; o=other; a=(x y); print -- ${s:^o} / ${s:^^a} / ${a:^^s}

--- a zip's words stay apart inside double quotes
a=('a a' b); b=(1 '2 2'); print -rl -- "${a:^b}" -- "${(@)a:^b}"

--- the right operand must be an identifier
a=(a b); (print ${a:^^^b}); print $?

--- a zip under nounset needs both sides set
a=(x); (setopt nounset; print ${a:^nope}); print $?; (setopt nounset; print ${nope:^a}); print $?

--- an error in an eval is zsh's error abort: the eval returns 1
f() { eval 'print ${(zZ+x+):-}'; print in-f $?; x='a "'; eval 'print ${(QX)x}'; print $?; }; f

--- a bad substitution in an eval returns 1
eval 'print ${x/}x${\"}'; print $?

--- ${x?} exits a script, status 1, from inside an eval too
f() { eval 'print ${unsetvar?gone}'; print not reached; }; (f); print $?

--- nounset is the error abort, status 1
(set -u; eval 'print $nope'; print in $?); print $?

--- an unbraced $+name, with a subscript, and $+ alone
foo=1; a=(x); print $+foo $+nope $+a[1] $+a[3] "$+foo" "$+nope" $+1 x$+fooy $+ "$+"

--- $#* and $#@ count the positional parameters, unbraced too
set -- a b c; print $(( $#*2 )) $#* $#@ "$#*" $#

--- the (b:i:) subscript flag starts a search at position i
a=(sping spang spong bumble); print ${a[(i)spong]} ${a[(ib.4.)spong]} ${a[(ib.10.)spong]} ${a[(Ib.2.)sp*]} ${a[(rb:2:)sp*]} ${a[(ib:-2:)*]}
s=thrimblewuddlefrong; print ${s[(ib.3.)w]} ${s[(ib.10.)w]} ${s[(ib.30.)w]} ${s[(Ib.10.)w]} ${s[(rb.10.)?]}

--- (P) of an Array names its first element's parameter, nested refuses more than one
s1=foo; s2=bar; v=(s1); print ${(P)v} ${${(P)v}[1,2]}; v=(s1 s2); print ${(P)v}; v=(); print x${(P)v}x
f() { eval 'print ${${(P)v}[1,3]}'; print $?; }; v=(s1 s2); f

--- ${^a} puts each element in a word with the text around it
arr=(a "" b); print -l ${^arr} . x${^arr}; print -l "${^arr}"; h=(); print -l a${^h}b .

--- ${^a} beside another array: the first field joins, two rc arrays multiply
a=(1 2); b=(p q); print a${^a}-${^b}z; print ${^a}${a}; print x${^a}"$b"; print c${a}d c${^^a}d

--- rcexpandparam: unbraced and with subscripts, ${^^a} turns it off, an empty Array takes the word
setopt rcexpandparam; arr=(a "" b); a=(1 2); print -l $arr .; print -l x$arr[2,3]y; e=(); print -l a ${e} b; s=""; print k$s v; print c${a}d c${^^a}d; x=$a; print $x

--- a search of a hash that finds nothing is no field in quotes
typeset -A hash; hash=(X x Y y); f() { print $#; }; f "${(@)hash[(I)Z]}"; f x "${hash[(I)Z][@]}"; f "${(@)hash[(I)?]}"

--- bash's case modification is a bad substitution here (#429)
for f in '${x^^}' '${x,}' '${x~~}' '${x^[a]}'; do (x=ab; eval "echo $f"; echo no) 2>/dev/null; echo "st=$?"; done

--- "${@:-x}" with arguments is a field each, and $[...] is $((...)) (#469)
n() { print $#; }; set -- a "b c"; n "${@:-x}"; n "${@-x}"; n "${*:-x}"; n "x${@:-x}y"; set --; n "${@:-x y}"; a=(3 4); i=2; print $[a[i]*2] "$[ (1+2)*3 ]" x$[1]y

--- ${1:=w} assigns a positional parameter
f() { : ${3:=x}; print $# "[$2]" $3; : ${1::=q}; print $1; : ${4:-no}; print $#; }; f a

--- $#a[2] is the length of an element or of a range
a=(aa bbb c); s=hello; typeset -A h=(k val); n=2; print $#a[2] $#a[n] $#a[2,3] $#s[2,3] $#h[k] $#a[-1] "$#a[1]"; (( $#a[2] > 2 )); print $?; print $(( $#a[2] + 1 ))

--- a pattern from a value has alternatives without a group (#488)
l=(aa bb cc 'a|b'); i=(aa 'b*'); p='aa|b*'; print -r ${l:#${~p}}; print -r ${l:#${(j:|:)~i}}; print -r ${l:#${~${(j:|:)i}}}; print -r ${l:#${(j:|:)i}}; print -r ${l:#$p}; print -r ${l:#x${~p}}; print -r ${${:-aabbcc}//${~p}/X} ${${:-aabbcc}#${~p}} ${(M)l:#${~p}}; [[ bb == ${(j:|:)~i} ]] && print yes; [[ bb == $p ]] || print no; case bb in ${~p}) print case;; esac; q='(aa|bb)'; print -r ${l:#${~q}}; f() { local w; for w in ${${(f)"$(print -rl aa .x _y)"}:#${(j:|:)~k}}; do print w $w; done; }; k=( .\* _\* zz ); f

--- and none in the sh emulation (#488)
emulate sh; p='a|b'; case a in $p) echo yes;; *) echo no;; esac; x='a|bc'; echo ${x#$p}

--- $#- and $#? are the lengths of $- and $? (#534)
set -- a b; [[ $#- == ${#-} && "$#-" == ${#-} && $#- != 2 ]]; print $?; print $#? "$#?" x$#?y $#?3 $#! ; (exit 130); print $#?; [[ $#-3 == ${#-}3 ]]; print $?; [[ $=#- == ${#-} && $~#? == 1 ]]; print $?; x=$#?; print $x; cat <<X
$#? $#!
X
[[ ${x:+$#-} == ${#-} ]]; print $?
setopt posixidentifiers; print "$#-" "$#?"

--- and not in the sh emulation (#534)
emulate sh; set -- a b; echo "$#-" "$#?" $#-3
