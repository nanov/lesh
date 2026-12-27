# What tools/array_fuzz.py found (#297), made small. Against `zsh -f`; a case
# about ksharrays sets it.

--- a range that starts outside the elements is one empty element
p() { print -r -- $#; print -rl -- "$@"; }
a=(a b c); p ${a[-5,-1]}; p "${a[-5,-1]}"; p "${(@)a[-5,2]}"; p ${(q)a[-5,-1]}; p "${(@)a[7,9]}"
print ${#a[-5,-1]} ${#a[-5,-5]} ${#a[7,9]} ${#a[3,2]} ${#a[-3,-1]} ${+a[-5,-1]}
p ${a[-5,-1][1]}; p ${${a}[-5,-1]}; p ${a[-5,-1]-u}; p x${a[-5,2]}y; p ${a[-5,(r)b]}
e=(); print ${#e[1,2]} ${#e[2,1]}; s=abc; p ${s[-5,-1]} ${#s[-5,2]}

--- so is one of the positional parameters, and under ksharrays
p() { print -r -- $#; print -rl -- "$@"; }
set -- a b c; p $@[-5,-1]; p "$@[-5,-1]"; p $argv[-5,-1]; print ${#argv[-5,-1]} ${#@[-3,-1]}
setopt ksharrays; a=(a b c); p "${a[-5,2]}"; p ${a[-3,-1]}; print ${#a[-4,-1]}

--- a list written into a scalar's characters ends the script
s=abc; eval 's[2]=(b)'; print $? $s; eval 's[7]=()'; print $? $s; integer i=12; eval 'i[1]=(3)'; print $? $i
f() { local t; t[1]=(q); print in; }; f; print not reached

--- into an unset name it makes an Array
s[2]=(b c); typeset -p s

--- under ksharrays flags and operators on a name without a subscript read element 0
p() { print -r -- $#; print -rl -- "$@"; }
setopt ksharrays; a=(x/y z q); b=a
p ${(U)a}; p "${(U)a}"; p ${(@)a}; p ${(j:-:)a}; p ${(o)a}; p ${(P)b}; p ${a:h}; p "${a:u}"; p ${(q)a}; p ${^a}1
p ${(U)a[@]}; p "${(@U)a[@]}"; p ${${a}}; p ${(M)a:#x*}; p ${(c)#a}; e=(); p "${(U)e}"; b=(z); p ${a[@]:|b}

--- quoting or padding an Array with no element gives one word, not with [@] or (@)
p() { print -r -- $#; print -rl -- "$@"; }
a=(); p ${(q)a}; p x${(qq)a}y; p ${(q-)a[1,2]}; p ${(q)${a}}; p ${(l:3:)a}; p ${(r:2::-:)a}; p ${(qj:,:)a}
p ${(q)a[@]}; p ${(@q)a}; p ${(l:3:)a[@]}; p ${(q)^a}x; p ${(U)a}; p ${(q)@}; p ${(q)*}; p ${(q)argv}
b=(x); p ${(q)b:#x}; p ${(q)b:1}; p ${(@q)b:#x}; typeset -A h; p ${(kq)h}; p ${(@kvq)h}; p ${(q)a+d} ${(q)a:-d}

--- empty text before an empty "$@" in the same quotes is no word
p() { print -r -- $#; print -rl -- "$@"; }
a=; e=(); p "$a$@"; p "$a${e[@]}"; p "${a#x}$a$@"; p $a"$a$@"; b=("$a$@"); p $#b; for x in "$a$@"; do p in; done
p "$@$a"; p "$a""$@"; p ''"$a$@"; p "$(:)$@"; p "$a$*"; p "x$@"; b=(p ''); p "${b[@]}$@"; x="$a$@"; p "$x"

--- typeset -a empties a scalar and keeps an Array
s=a; typeset -a s; typeset -p s; s+=(b); typeset -p s; typeset -a s; typeset -p s
integer i=3; f() { typeset -ga i; i+=(x); local -a i; typeset -p i; }; f; typeset -p i; export e=1; typeset -a e; typeset -p e

--- under ksharrays a[*]+=v appends to element 0, as a+=v does
setopt ksharrays; a=(a b); a[*]+=q; typeset -p a; a[@]+=(r); typeset -p a; a[@]=x; typeset -p a; b[@]+=q; typeset -p b

--- a list is no whole of a scalar
s=ab; eval 's[@]=(x y)'; print $? $s; eval 's[*]+=(x)'; print $? $s

--- under ksharrays braces subscript $@ and $*, from 0, and an unbraced one takes none
p() { print -r -- $#; print -rl -- "$@"; }
setopt ksharrays; set -- x y; p ${*[1]} ${@[0,1]} ${@[-1]} "${@[1]}"; p "$@[1]"; print ${#@[1]}

--- a search is no key to write to
typeset -A h; h=(ab 1); for s in '(i)a*' '(r)1' '(k)ab' '(I)a*'; do eval "h[$s]=x"; print $?; done; typeset -p h
unset 'h[ab]'; h[(e)a]=2; typeset -p h; unset 'h[a]'; h[(Item)]=3; typeset -p h

--- (t) of a parameter named by a sign or a number
print ${(t)@} ${(t)*} ${(t)?} ${(t)1} ${(t)0} ${(t)-} ${(t)$}

--- character 0 of a scalar is unset
s=x; print -r -- ${s[0]-a} ${+s[0]} ${s[2]-a} ${+s[2]} ${+s[-2]} ${s[0]:-b}; s=; print -r -- ${s[0]-a} ${s[1]-a}; set -u; print $s[0]; print not reached

--- a refused ${name=word} is an error that eval contains, status 1
eval ': ${a[0]=x}'; print $?; readonly r; eval ': ${r:=x}'; print $?; s=ab; eval ': ${s[0]=x}'; print $? $s
f() { : ${r:=x}; print in; }; f; print not reached

--- (i) and (I) start no range, and end one
a=(a b c); s=abc
for w in '${a[(i)b,3]}' '$a[(Ie)b,-1]' '${#a[(i)b,(r)c]}' '${s[(i)b,3]}'; do eval "print $w"; print $?; done
print ${a[1,(i)b]} ${s[1,(I)b]} ${a[(r)b,3]}

--- unset of a range that starts outside the elements, from 0, and of the whole name
for s in -5,-1 -5,2 7,9 -5 7; do a=(a b c); unset "a[$s]"; print $?; typeset -p a; done
a=(a b c); unset 'a[0,2]'; typeset -p a; unset 'a[@]'; typeset -p a; s=abc; unset 's[-5,1]'; print $s; unset 's[*]'; print -r -- "<$s>"

--- a local element of an Array that is not local ends the script
a=(q); f() { local 'a[2]=x'; print in; }; eval f; print $?; typeset -p a; f; print not reached

--- (q) is given four times at most, and - or + once
a='x y'; for f in q-q qqqqq qq- q-+ bq; do eval 'print -r -- ${('$f')a}'; print $?; done; print -r -- ${(q-)a} ${(q+)a} ${(qqqq)a}

--- a split of no text is one word inside quotes
p() { print -r -- $#; print -rl -- "$@"; }
e=; a=(); p "${(s::)e}"; p "${(z)e}"; p "${(@s::)e}"; p "${(@z)e}"; p "${(@f)a}"; p "${(s::)a[@]}"; p "${(s:,:)a}"; p ${(s::)e}; p ${(f)a}

--- a slice behind flags takes elements inside quotes too
a=(abc de fg); print -r -- "${(U)a:1}"; print -r -- "${(j:-:)a:1}"; print -r -- "${(q)a:0:2}"; print -r -- "${(U)a[1,2]:1}"
print -r -- "${(U)a[*]: -1}"; print -rl -- "${(@U)a:1}" "${(U)${a}:1}" "${(s:e:)a:1}"; s=abc; print -r -- "${(U)s:1}"

--- an unset scalar has no character to leave out
eval 'print ${u::-1}'; print $?; eval 'print "${u:0:-1}"'; print $?; set --; eval 'print ${1::-1}'; print $?; print -r -- "<${u:1}${u:0:1}${u: -1}>"; f() { print ${u::-1}; }; f; print not reached

--- ksharrays: ${@:#pattern} is a word each
setopt ksharrays; p() { print -r -- $# "$@"; }; p "${@:#x}"; set -- x y z; p "${@:#x}"; p ${@:#x}; p "${*:#x}"; p "${(M)@:#x}"

--- ksharrays: a hash without a subscript is its first value
setopt ksharrays; typeset -A h; h=(a 1); p() { print -r -- $# "$@"; }; p $h; p "x${h}y" ${h:-n} ${#h} ${+h}; x=$h; p $x ${(k)h} "${(kv)h}" ${h/1/z} ${(k)h[@]} $((h + 1))
h=(); p $h; p "$h" ${h-n} ${h:-n}

--- a range with equal ends past the elements has none, and [0,0] is unset
for w in "" x "x y"; do a=(${=w}); for x y in 0 0 0 1 1 1 2 2 3 3 5 5 -5 -5 2 -1 5 6; do set -- "${(@)a[$x,$y]}"; print -r -- "$x,$y $# ${#a[$x,$y]} ${a[$x,$y]:-D} ${a[$x,$y]-D} ${+a[$x,$y]} ${a[$x,$y]:+s}"; done; done
setopt ksharrays; a=(a); for x y in 0 0 1 1 2 2 -1 -1 -3 -3; do set -- "${(@)a[$x,$y]}"; print -r -- "$x,$y $# ${#a[$x,$y]} ${a[$x,$y]:-D}"; done

--- a quoted typeset operand has arithmetic in its subscript
i=2; typeset 'a[i]=x' 'a[$i+1]=y' 'a[$((i+2))]=z'; typeset -p a; typeset 'a[$i]'; print $?; typeset -p a

--- unset of a range with a side that is no number leaves the elements alone
for s in ,1 ,2 'x y,2' '$u,2' , '$u'; do a=(a b c); s=abc; unset "a[$s]" 2>/dev/null; print -r -- $?; unset 's[,1]' 2>/dev/null; typeset -p a s; done

--- a subscript that unset gets is expanded, $#a too
for s in '$#a' '$#a,1' '2,$#a' '$#a-1,-1' '${#a}' '$((1+1))' '#a' '#a,1' '1,#a'; do a=(a b c); unset 'a['$s']'; print -r -- $? "$s"; typeset -p a; done
a=('' b); print $((#a)); a=(); print $((#a)); a=(é); print $((#a))

--- a Q takes a q back, and a q after q+ puts quotes round the value as it is
a="'x y'"; b="x'y"; for f in qQ Qq qqQ qqqQ QQqq qqqqQ QqQ qQqq q+Qq q-Qq- qQq- bQ q+q q+qqqqq; do eval 'print -r -- ${('$f')a} ${('$f')b}'; print $?; done
for f in Qq- Qb qQb bb q-q; do eval 'print -r -- ${('$f')a}'; print $?; done; e=(); set -- ${(qQ)e}; print $#

--- (v) makes (i) an element, which starts a range; (k) lets a range start with nothing
a=(x y z); print -r -- ${(v)a[(i)y]} ${(v)a[(i)y,3]} ${(v)a[(i)y,(i)z]} "<${(v)a[(i)q]}>"; s=xyz; print ${(v)s[(i)y]}
for w in '(k)a[2,3]' '(k)@[1,2]' '(kv)a[0,0]' '(kv)a[2,3]' '(v)s[(i)y,3]'; do eval 'print ${'$w'}'; print $?; done; print ${(k)a[@]} ${(k)a[*]}

--- a parameter in the subscript of an empty "$@[...]" is no text
p() { print -r -- $#; print -rl -- "$@"; }
n=0; p "${@[1,$#]}"; p "${@[1,$n]}"; p "$@[$n,1]"; p "x${@[1,$n]}"; p "${argv[@][1,$#]}"; p "$argv[1,$#]"
set -- a; p "${@[2,$#]}"; p "${@[1,$#]}"; p "$n${@[2,$#]}"; a=(); p "${(@)a[1,$#a]}"; p "${a[@][1,$n]}"

--- a group in a trim beside a character that is not ASCII
p() { print -r -- $#; print -rl -- "$@"; }
a=aéb; p "${a#(a|b)}" "${a#(a|é)}" "${a#(a|b)?}" "${a##*(é|c)}" "${a#(a)*}" "${a##(a|b)*}" "${a%(b|é)}" "${a%%(é|b)*}"
a=/tmp/é/x; p "${a#(/tmp|/var)}" "${a#(/tmp|/var)/*/}"; a=ab; p "${a#(a|é)}" "${a#(é|x)}"; a=(aé bé cé); p "${a[@]#(a|b)}"
typeset -A h; h=('(a|b)é' 1); p "${h[(k)bé]}" "${h[(k)cé]}"; s=xaéb; p "${s[(i)(a|b)]}" "${s[(r)(é|b)]}"
setopt extendedglob; a=AéB; p "${a#(#i)(a|b)}" "${a%(#i)(a|b)}"; unsetopt casematch; p "${a#(a|b)}"

--- a parameter named by a sign has no test
for w in '$+@' '"$+*"' '${+@}' '${+#}' '"$+?"' '${+1}' '${+0}' '${(U)+@}'; do eval 'print -r -- '$w; print $?; done

--- the value that (r) or (k) finds in a hash is an Array of one
p() { print -r -- $#; print -rl -- "$@"; }
typeset -A h; h=(k abc); p $#h[(k)k] ${#h[(r)a*]} "${#h[(re)abc]}" ${(c)#h[(k)k]} ${#h[(k)x]} ${#h[(i)k]} ${#h[k]}
p ${h[(k)k][1]} "${h[(r)a*][2]}" "${h[(k)k]:1}" "${h[(k)k]:0:1}" "${h[(k)k]#a}" "${${h[(k)k]}[1]}" a$h[(k)k]b; x=$h[(r)a*]; p $x ${(kv)h[(r)a*]}
h=(k ''); p $#h[(k)k] "${h[(k)k]}"; p ${h[(k)k]} ${h[(k)k]:-n} "${h[(k)k]:-n}"

--- (( a[(I)x] )): a subscript's flags in arithmetic
p() { print -r -- $#; print -rl -- "$@"; }
a=(x y x); p $((a[(I)x])) $((a[(i)y])) $((a[(I)q])) $((a[(i)q])) $((a[(Ie)y])) $((a[(in:2:)x])) $((a[(I)[xy]])) $((a[a[(I)y]-1] + 1))
k=y; (( a[(I)$k] )) && p yes; (( ! a[(I)z] )) && p no; let 'a[(I)y]' && p let; p ${a[a[(I)y]]} $((0 && a[(I)y]))
b=(3 5 7); p $((b[(r)5])) $((b[(R)<4->])) $((b[(r)q]+1)); (( b[(r)5]+=2 )); (( b[(i)3]++ )); (( b[(i)q]=1 )); p $b
typeset -A h; h=(k 3 j 4); p $((h[(i)k])) $((h[(r)3])) $((h[(k)k])) $((h[(e)k])); (( h[(e)k]=7 )); p $h[k] $#h
s="1 22 3"; p $((s[(w)2])) $((s[(I)2])) $((s[(wr)2*])); (( s[(i)3]=4 )); p $s; unset u; p $((u[(I)x]))
setopt ksharrays; p $((a[(I)y])) $((a[(i)y]))

--- a search of an empty value finds no character, and (R) finding none is unset
p() { print -r -- $#; print -rl -- "$@"; }
s=; p ${s[(i)x]} ${s[(I)x]} ${+s[(r)x]} ${+s[(R)x]} ${s[(i)*]} "${s[(r)x]-d}"; s=ab; p ${s[(i)x]} ${s[(I)x]} ${+s[(r)x]} ${+s[(R)x]} "${s[(r)x]-d}" "${s[(R)x]-d}"

--- an unquoted ${(e)s} keeps a backslash that escapes nothing
s='a\b \n \$x \\ \"'; print -r -- ${(e)s}; print -r -- "${(e)s}"; a=('\a' b); print -r -- ${(e)a}

--- typeset takes a lone - as the end of the options
typeset - s=1; typeset -i - n=1+1; f() { local - t=3; print $t; }; f; integer - m=4; print $s $n "$t" $m ${(t)n}

--- (n:expr:) counts by arithmetic
a=(x y x z x); n=2; print $a[(in:n:)x] $a[(in:n+1:)x] $a[(rn:n:)[xy]] $((a[(in:n:)x])); a[(in:n:)x]=q; print $a

--- under ksharrays set -A takes a -- after the name
setopt ksharrays; set -A a -- b -c; print $#a "${a[@]}"; set -A a -; print $#a "${a[@]}"; set -A a -- --; print "${a[@]}"; setopt noksharrays; set -A a -- b; print $a

--- a replacement in a joined Array of thousands of elements does not try every end
a=(1); a[9999]='xé'; b="${a//x/y}"; print ${#b} ${b[-2,-1]}; b="${(U)a//(1|x)}"; print ${#b} ${b[-1]}

--- unset 'a[-1]' of an empty Array makes one empty element
a=(); unset 'a[-1]'; print $#a; a=(x y); unset 'a[-1]'; print $#a "$a[1]"

--- [0,0] after another subscript is set: no element, or one empty one of a list with none
p() { print -r - $# "$@"; }
a=(x y); p "${a[@][0,0]}"; p "${a[@][0,0]-d}"; p "${+a[@][0,0]}"; p "${a[1,2][@][0,0]}"; p "${a[1,2][0,0]-d}"; p "${(@)a[1,2][0,0]-d}"; p "${a[@][0,0][1,2]}"; p "${a[@][0,0][1,1]}"
p "${a[0,0]-d}"; p "${(@)a[0,0]}"; a=(''); p "${a[@][0,0]}"; a=(); p "${a[@][0,0]}"; p "${a[@][0,0]-d}"; p "${+a[@][0,0]}"

--- a search backwards from past the end finds nothing
a=(a a); s=aba; print -r - "${a[(Ib:2:)a]}" "${a[(Ib:3:)a]}" "${a[(Rb:9:)a]-u}" "${a[(Ib:-1:)a]}" "${a[1,(Rb:9:)a]}" "${a[(Rb:9:)a,2]}" "${s[(Ib:3:)a]}" "${s[(Ib:4:)a]}" "${s[(Rb:9:)a]}" "${a[(ib:9:)a]}"
(: ${a[(Rb:3:)a]=z}; print on); a[(Rb:2:)a]=z; print -r - $a
