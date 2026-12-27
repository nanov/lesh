# zsh's parameter expansion flags, `${(flags)name}`, in the lesh preset,
# against `zsh -f`: the flags, the order zshexpn's Rules apply them in, and
# what double quotes and `(@)` do to the words.

--- (j) joins and (s) splits on a string
a=(x '' y); s='a::b:'; print -rl -- ${(j:,:)a} ${(s.:.)s}

--- inside double quotes an Array joins unless (@)
a=(b a c); print -rl -- "${(o)a}" "${(@o)a}"

--- a split inside double quotes drops its empty words unless (@)
s='a::b:'; print -rl -- "${(s.:.)s}" -- "${(@s.:.)s}"

--- (j) and (s) together: join first, then split
a=(ax1 bx1); print -rl -- ${(s/x/)a} -- ${(j/x/s/x/)a} -- ${(s/x/)a%%1*}

--- a split forces a join by the first character of IFS
a=(she sells z shells); (IFS=+; print ${(s.s.)a})

--- (@) splits each element without joining
set -- one:two buckle:shoe; print -rl -- ${(s.:.)@} -- ${(@s.:.)@}

--- (f) splits at newlines, (F) joins with them
s=$'1\n2\n3'; a=(x y); print -rl -- ${(f)s} "${(F)a}"

--- (f) on a quoted command substitution
print -rl -- ${(f)"$(print 'a b\nc')"}

--- (o) (O) (n) (a) sort
a=(b10 c a2 b9 a10); print -- ${(o)a} / ${(O)a} / ${(on)a} / ${(Oa)a}

--- (-) sorts signed numbers
a=(a-6 a117 a-17 b6 b-2); print -- ${(-)a} / ${(O-)a}

--- (u) keeps the first of equal words
print -- ${(u)=:-a b a c b}

--- (L) (U) (C) change case
s='hello wORLD foo-bar'; print -- ${(L)s} / ${(U)s} / ${(C)s}

--- (q) and its doubles quote
s="it's \$x \"y\""; print -r -- ${(q)s} / ${(qq)s} / ${(qqq)s} / ${(qqqq)s} / ${(q-)s}

--- (q) of an empty word is two quotes, and of an unprintable byte $'..'
print -r -- ${(q):-} ${(q)${:-$'a\tb'}} ${(q+):-two words}

--- (Q) removes one level of quotes
s="'a b' \"c\\\$d\" e\\ f X\$'\\x41'"; print -r -- ${(Q)s}

--- (b) escapes pattern characters only
s='a*b?[c] d'; print -r -- ${(b)s}

--- (V) makes control characters visible
s=$'a\x01b\x7fc\td'; print -r -- ${(V)s}

--- (g) processes escape sequences
s='a\tb\x41é'; print -r -- ${(g::)s}

--- (#) evaluates each word as a character code
print -- ${(#):-65} ${(#)=:-97 98}

--- (D) abbreviates the home directory
HOME=/home/u; s=/home/u/x; print -- ${(D)s}

--- (t) names the type
a=(x); s=y; integer i=1; f() { local l; print -- ${(t)l}; }; print -- ${(t)a} ${(t)s} ${(t)i} x${(t)nosuch}x; f

--- (c) (w) (W) count
a=(characters in an array); s='colon::bolon::solon'; print -- ${(c)#a} ${(w)#a} ${(ws.:.)#s} ${(Ws.:.)#s}

--- (l) and (r) pad and truncate
w=obfuscatory; print -r -- "!${(l.16.)w}!" "+${(r.16.)w}+" ${(l:5:)w} ${(r:5:)w}

--- (l) and (r) with a fill and a first string, and both together
a=(resulting words padded); print -r -- ${(l.6..X..A.r.6..Y..B.)a} / ${(r.5..!..?.)a}

--- (p) reads escapes and a $name in the arguments
sep=: val=a:b:c; print -- ${(ps.$sep.)val} / ${(pj.\t.)=:-x y}

--- (S) searches for a substring
s='where is the white windmill'; print -- ${(S)s#h*e} / ${(S)s##h*e} / ${(S)s%h*e} / ${(S)s%%h*e}

--- (M) (R) (B) (E) (N) say what a match gives back
s=aXbXc; print -- "${(SBEMNR)s#X}" / ${(M)s#a} / ${(SBE)s%X*}

--- (I) takes the nth match
s='aXbXcX'; print -- ${(SI:2:)s#X*} ${(SI:2:)s%X*} ${(I:2:)s/X/_} ${(I:2:)s//X/_}

--- (S) on a replacement takes the shortest match
s=abab; print -- ${s/*b/_} ${(S)s/*b/_} ${(S)s//*b/_}

--- (M) keeps the elements a filter matches
a=(apple banana cherry); print -- ${(M)a:#*an*} / ${a:#*an*}

--- (e) re-evaluates, a command substitution splitting unquoted
x='$(print hi there)'; print -rl -- ${(e)x} -- "${(e)x}"

--- (P) with a nested expansion and nested subscripts
a=(bar baz); n=a; print -- ${(P)n} "${(@)${a}[1]}" ${(j:-:)${(P)n}}

--- (A) assigns an Array, split by =
print -rl -- ${(A)=b=one two} ${(t)b} ${#b}

--- (A) without = assigns one element
print -rl -- ${(A)b=one two} ${#b}

--- (z) splits as the lexer would
c="foo=(1 2) && echo 'a b' \$(x y)|wc"; print -rl -- ${(z)c}

--- (z) keeps a descriptor with its redirection, and a process substitution whole
for r in 'a 2>b' 'a 12>b' '2<<<b' 'a 2>&1' '2>&-' 'a 2 >b' 'a2>b' '2>>b;c' '2&>b' '3<<-E' 'a >(x)|b' 'a <(x y) c' '2<(x)y' '2'; do w=("${(z)r}"); print -r -- "${(j:|:)w}"; done
f() { print -r -- $# $*; }; r='f a 2>/dev/null'; w=("${(z)r}"); eval "$w"

--- (z) keeps a numeric pattern in its word, and spells redirections as zsh does
for r in 'a <1-5>' 'a <1-5>x <->' 'a<5->y' '2<-5>;b' '<1-5>>b' '<1-5' '<a-5>' 'a <<<1-5>' 'x=(<1-2> b)' '<1-2><3-4>'; do w=("${(z)r}"); print -r -- "${(j:|:)w}"; done
for r in 'a 2>!f' 'a >>!f' 'a &>>f' 'a >>&f' 'a >&|f' 'a &>!f' 'a 2>&|f' 'a &>>!f' 'a 2&>f' 'a &! b' 'a &>f ((1))'; do w=("${(z)r}"); print -r -- "${(j:|:)w}"; done

--- (z) takes a parenthesis in an argument for a pattern, and one where a command starts for a subshell
for r in 'a (b|c d)e (f)' 'a ((1)) ((2)' '((1) )' 'a ( (1))' 'x=((1) b) (c)' 'a (b)((1))' '>f (a) (b)' 'if ((1)) (a)' 'a >f ((1))' 'for ((i=0;i<1;i++)) (a)' 'for x (a (b)) (c)' 'for x in (a|b); do (c); done' 'f() { a (b) }' '[[ (a) && b = (c|d) ]] (e)' 'case x in (a|b) c (d);; esac' 'a (b;c)' 'a$((1)) ((2))'; do w=("${(z)r}"); print -r -- "${(j:~:)w}"; done

--- (Z) keeps or drops comments, and reads a newline as a blank
l=$'one # two\nthree'; print -rl -- ${(Z+c+)l} -- ${(Z+C+)l} -- ${(Z+n+)l}

--- (k) and (v) on an ordinary Array are the values
a=(x y); print -- ${(k)a} ${(v)a}

--- a pattern operator on a whole Array applies to each element
a=(xa xb ''); print -rl -- ${a#x} -- "${a#x}" -- "${a[@]/x/y}" -- ${(j:,:)a#x}

--- ${:-word} has no name
print -rl -- ${:-a b} x${(U):-q}y

--- shwordsplit splits the result, keeping its edges apart
setopt shwordsplit; f() { print $#: "$@" }; foo2='bar bar'; f x${:- foo }y; f x${:- $foo2 }y

--- an unknown flag is an error in flags
(print ${(Y)a}); print after

--- a padding width that is empty is 0, and a minus sign is dropped (#486)
f() { :; }; e=; a=xyz; echo "[${(l.$(f)..-.)a}]" "[${(l.$e..-.)a}]" "[${(l..)a}]" "[${(r. ..-.)a}]" "[${(l.-5..-.)a}]" "[${(l.0..-.)a}]"; a=xyzxx; echo "[${(I..)a#x}]"

--- ^ behind the flags gives every element the text around it (#486)
typeset -A H=(b 1 a 2 c 3); print -l F\ ${(ok)^H}; a=(b a); print -l F${(o)^a}x; b=(1 2); print -l ${(o)^a}-${(O)^b}; print -l F\ ${^${(ok)H}}; print -l q${(kv)^H}q | sort

--- ^ behind the flags keeps an empty element, and an empty Array takes the word
a=(x '' y); print -l F${(o)^a}G F${(@)^a}G "F${(@)^a}"; a=(); print -l q${(o)^a}q z

--- ^ behind flags with arguments that hold one
a=(x y); print -l q${(j:^:)a}q q${(j:)^:)a}q q${(U)a:#(X|Y)^x}q q${(l:5::^:)^a}q ${(r:3::-:)^a}q; s=a,,b; print -l q${(s:,:)^s}q q${(@s:,:)^s}q; s="a b"; print -l q${(U)=^s}q q${(U)^=s}q

--- foo=("|" "?"); (( "|" = ${(j.|.)foo} )) && print 1; (( "|" = ${(j.|.)~
foo=("|" "?"); [[ "|" = ${(j.|.)foo} ]] && print 1; [[ "|" = ${(j.|.)~foo} ]] && print 2; [[ "|" = ${(~j.|.)foo} ]] && print 3; [[ "|" = ${(~~j.|.)foo} ]] && print 4; [[ "|" = ${(j.|.~)foo} ]] && print 5
[[ "x" = ${(j.|.)foo} ]] && print 6; [[ "x" = ${(j.|.)~foo} ]] && print 7; [[ "x" = ${(~j.|.)foo} ]] && print 8;  [[ "x" = ${(~~j.|.)foo} ]] && print 9; [[ "x" = ${(j.|.~)foo} ]] && print 10

--- a=(b\* c); (( bx == ${(~j.|.)a} )) && print 1; (( 'b*' == ${(~j.|.)a} 
a=(b\* c); [[ bx == ${(~j.|.)a} ]] && print 1; [[ 'b*' == ${(~j.|.)a} ]] && print 2; [[ c == ${(~j.|.)a} ]] && print 3; case c in ${(~j.|.)a}) print 4;; esac; case bq in ${(~j.|.)a}) print 5;; esac; case bq in ${(~j.|.)~a}) print 6;; esac; print ${${:-bx}:#${(~j.|.)a}}

--- a=(foo 'b*r' baz); for x in foo bar 'b*r' baz qux; do (( $x == (${(~j:
a=(foo 'b*r' baz); for x in foo bar 'b*r' baz qux; do [[ $x == (${(~j:|:)a}) ]] && print "$x"; done; print ${(M)${(s: :)${:-foo bar b*r qux}}:#(${(~j:|:)a})}; y=${(~j:|:)a}; print -r -- $y

--- touch a1 a2 b1; x=(a b); print (${(~j:|:)x})1; print ${(~j:*:)x(1)}; x
touch a1 a2 b1; x=(a b); print (${(~j:|:)x})1; print ${(~j:*:)x[1]}; x=(a 1); print ${(~j:*:)x}; x=(a 2); print ${(~j:?:)x} ; print ${(~j::)x}; x=(b a b); print (${(~j:|:ou)x})1; setopt extendedglob; print ^(${(~j:|:)x})*(N)

--- x=(); (( '' == ${(~j:|:)x} )) && print e; x=(one); (( one == ${(~j:|:)
x=(); [[ '' == ${(~j:|:)x} ]] && print e; x=(one); [[ one == ${(~j:|:)x} ]] && print o; set -- p q; [[ q == ${(~j:|:)@} ]] && print q; [[ Q == ${(U~j:|:)@} ]] && print Q; s=u,v; [[ v == ${(~j:|:s:,:)s} ]] && print v; typeset -A h=(k 1 l 2); [[ l == ${(k~j:|:)h} ]] && print l
