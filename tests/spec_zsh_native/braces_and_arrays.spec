# Braces beside arrays and command substitutions (#347): zsh expands first and
# reads the braces of each field then. And ${^a} beside a glob: what an element
# holds is data to it.

--- foo=(a b c); arr=(foo bar baz); print ${^foo}.{jpg,png}; print $foo{1,
foo=(a b c); arr=(foo bar baz); print ${^foo}.{jpg,png}; print $foo{1,2}; print {x,y}$foo; print {$foo,z}; print ${^foo}{1,2}${^arr}; print "$foo"{1,2}; print {1..3}$foo; print -l a{$^foo,q}b; print $foo{1,2}$arr

--- d=(src lib); print ${^d}/{a,b}.c; mkdir src lib; touch src/{a,b}.c lib
d=(src lib); print ${^d}/{a,b}.c; mkdir src lib; touch src/{a,b}.c lib/a.c; print ${^d}/{a,b}.c(N); print ${^d}/*.{c,h}(N); print -l ${^d}/{*.c,'*'}

--- n=0; f() { ((n++)); print x$n; }; print $(f; echo q >> log){1,2,3}; ca
n=0; f() { ((n++)); print x$n; }; print $(f; echo q >> log){1,2,3}; cat log; print $((n++)){a,b} $n; print ${u:=v}{1,2} $u; print "$(echo r >> log)"{1,2}; cat log

--- a=('x y' 'p,q' '{1,2}' '~' '$HOME' '*' 'a\b' "it's" '..' ''); print -l
a=('x y' 'p,q' '{1,2}' '~' '$HOME' '*' 'a\b' "it's" '..' ''); print -l $a{1,2}; print -l ${^a}{1,2}; print -l {${^a},z}; print -l "${a[@]}"{1,2}

--- a=($'l1\nl2' '=ls' '`x`' 'é中' '#c' '!h' '&;' '"'); print -rl -- ${^a}{
a=($'l1\nl2' '=ls' '`x`' 'é中' '#c' '!h' '&;' '"'); print -rl -- ${^a}{1,2}; print -rl -- {1,2}${^a}; print -rl -- {,x}${^a}

--- a=(1 5); print {$a(1)..$a(2)}; print {1..$a(2)}; print {1..$#a}; print
a=(1 5); print {$a[1]..$a[2]}; print {1..$a[2]}; print {1..$#a}; print {01..$a[2]}; b=5; print {1..$b}{x,y}; print {1..$(echo 3)}; print {1..$((b-1))}

--- a=(); print x{1,2}$a; print $a{1,2}; print ${^a}{1,2}y; print {$a,z}; 
a=(); print x{1,2}$a; print $a{1,2}; print ${^a}{1,2}y; print {$a,z}; print "$a"{1,2}

--- set -- p q; print $@{1,2}; print "$@"{1,2}; print $*{1,2}; print "$*"{
set -- p q; print $@{1,2}; print "$@"{1,2}; print $*{1,2}; print "$*"{1,2}; print ${^@}{1,2}; print $1{1,2}; print {$1,$2}/x

--- f=x.c; print ${f%.c}.{o,d}; print ${f:r}{1,2}; print ${f}.{gz,bz2}; pr
f=x.c; print ${f%.c}.{o,d}; print ${f:r}{1,2}; print ${f}.{gz,bz2}; print ${(U)f}{1,2}; print ${(s:.:)f}{1,2}; print ${^${(s:.:)f}}{1,2}; print ${=f}{1,2}; print ${#f}{1,2}

--- setopt rcexpandparam; a=(1 2); print x$a{a,b}; print $a{a,b}$a; print 
setopt rcexpandparam; a=(1 2); print x$a{a,b}; print $a{a,b}$a; print {$a,z}

--- setopt shwordsplit; x='a b'; print $x{1,2}; print {$x,z}; print "$x"{1
setopt shwordsplit; x='a b'; print $x{1,2}; print {$x,z}; print "$x"{1,2}

--- setopt noglob; a=('*' b); print $a{1,2} *{1,2}$a
setopt noglob; a=('*' b); print $a{1,2} *{1,2}$a

--- a=(x y); for i in ${^a}{1,2}; do print -n "$i "; done; b=(${^a}.{c,h})
a=(x y); for i in ${^a}{1,2}; do print -n "$i "; done; b=(${^a}.{c,h}); print $#b $b; print -l "${a[1]}"{1,2} ${a[2]}{3,4} $a[1]{5,6} ${a[1,2]}{7,8} "${a[*]}"{9,0}

--- typeset -A h; h=(k v); print $h{1,2} $h(k){1,2} ${h(k)}{1,2} ${(k)h}{1
typeset -A h; h=(k v); print $h{1,2} $h[k]{1,2} ${h[k]}{1,2} ${(k)h}{1,2}

--- setopt braceccl; a=(x y); print ${^a}{abc}; print $a{a-c}; print {abc}
setopt braceccl; a=(x y); print ${^a}{abc}; print $a{a-c}; print {abc}$a

--- setopt extendedglob; a=(aa ab); touch aa1 ab2 aa2; print ${^a}{1,2}(N)
setopt extendedglob; a=(aa ab); touch aa1 ab2 aa2; print ${^a}{1,2}(N) ; print ${^a}#{1,2}(N); print ${^a}{<1-2>,z}(N); print (${(j:|:)~a}){1,2}

--- a=(x y); eval 'print ${^a}{a..c}'; print $a{3..1} $a{1..10..4}; print 
a=(x y); eval 'print ${^a}{a..c}'; print $a{3..1} $a{1..10..4}; print ${^a}{,.bak}; print ${^a}{'a b',"c$a[1]"}

--- nope=1; print zz*{1,2}$nope; echo no
nope=1; print zz*{1,2}$nope; echo no

--- nope=(1 2); print zz*{1,2}$nope; echo no
nope=(1 2); print zz*{1,2}$nope; echo no

--- unset x; print ${x}{1,2} $x{1,2} ${x:-d}{1,2} ${x:-}{1,2}; print ${x?g
unset x; print ${x}{1,2} $x{1,2} ${x:-d}{1,2} ${x:-}{1,2}; print ${x?gone}{1,2}; echo no

--- print <(echo hi){a,b} | wc -w; print `echo a b`{1,2} "`echo a b`"{1,2}
print <(echo hi){a,b} | wc -w; print `echo a b`{1,2} "`echo a b`"{1,2}

--- mkdir src; touch 'src/(x)1.o' src/x1.o src/a.o; a=('src/(x)' src/a); p
mkdir src; touch 'src/[x]1.o' src/x1.o src/a.o; a=('src/[x]' src/a); print -l ${^a}*.o; b=(src); print -l ${^b}/'*' ${^b}/\[x]*; print src/'[x]'${^:-1.o}*; print 'src/[x]'${^:-1}*; c=('src/[x]'); print ${^~c}*; print ${~^c}1*; print ${^${(@)a}}*.o; print x\*${^a} "*"${^b}"*" ${^b}'*'"$a"; setopt globsubst; print ${^a}*.o

--- a=('p*' 'q?'); touch pp qq; print ${^a}{1,2}; print ${^~a}{,x}(N); pri
a=('p*' 'q?'); touch pp qq; print ${^a}{1,2}; print ${^~a}{,x}(N); print ${^a}{,x}*(N) ${^a}\*{1,2}

--- a=(b c); print $a/{~,y}; print x{a,b}{c,d}$a $a{a} {$a} {a,b}"{c,d}"$a
a=(b c); print $a/{~,y}; print x{a,b}{c,d}$a $a{a} {$a} {a,b}"{c,d}"$a

--- set -- p q; print $@{1,2} "$@"{1,2} $*{1,2} "$*"{1,2} ${^@}{1,2} {$1,$
set -- p q; print $@{1,2} "$@"{1,2} $*{1,2} "$*"{1,2} ${^@}{1,2} {$1,$2}/x

--- a=($'\xff\xfe{' b); print -r -- {x}${a}
{ a=($'\xff\xfe{' b); print -r -- {x}${a}; } | od -An -tx1

--- a=($'\xff\xfe{' $'\xff'); print -r -- ${^a}{x,y}$'\xff'
{ a=($'\xff\xfe{' $'\xff'); print -r -- ${^a}{x,y}$'\xff'; } | od -An -tx1

--- a=($'\xff\xfe' $'\xff\xfe{1,2}' $'\xff\xfe,' $'\xff'); s=$'\xff\xfe}';
{ a=($'\xff\xfe' $'\xff\xfe{1,2}' $'\xff\xfe,' $'\xff'); s=$'\xff\xfe}'; print -rl -- ${a}{1,2} {x,$s}$a "$s"{a,b}${^a}; } | od -An -tx1

--- a=(1 2); print -r -- .$#a{h,c}
a=(1 2); print -r -- .$#a{h,c}

--- a=(1 2); s=xyz; print -r -- "$#a"{h,c} .$a(1){h,c} .$#a(1){h,c} $#a{,h
a=(1 2); s=xyz; print -r -- "$#a"{h,c} .$a[1]{h,c} .$#a[1]{h,c} $#a{,h} ${#a}{h,c} $~s{h,c} $=s{h,c} $^a{h,c} x#a{h,c} x#s{h,c}

--- setopt nonomatch; a=(1 2); s=xyz; print -r -- .$#s{h,c} $#a{1..2} {$#a
setopt nonomatch; a=(1 2); s=xyz; print -r -- .$#s{h,c} $#a{1..2} {$#a,b}x {$+a,b}x .$+a{h,c} .$+s{h,c} $#{h,c} $#a{[1],[2]} \$#a{h,c}

--- a=(1 2); x=($$$#a{h,c}); print -r -- ${x(@)#$$}
a=(1 2); x=($$$#a{h,c}); print -r -- ${x[@]#$$}

--- a=(1 2); print -r -- $$a{h,c} | tr -d 0-9
a=(1 2); print -r -- $$a{h,c} | tr -d 0-9

--- : >a.h; : >a.c; : >b.h; setopt nullglob; a=('=ls' '#c'); print -rl -- 
: >a.h; : >a.c; : >b.h; setopt nullglob; a=('=ls' '#c'); print -rl -- [ab]*${(j:,:)a}${(o)a}${^a}

--- setopt nonomatch; a=('*' '?'); print -r -- *Q${^a}${^a}
setopt nonomatch; a=('*' '?'); print -r -- *Q${^a}${^a}

--- setopt nonomatch; a=('*' '?'); b=(p q); print -r -- '*'$b${^a}${^a}*
setopt nonomatch; a=('*' '?'); b=(p q); print -r -- '*'$b${^a}${^a}*

--- setopt nonomatch; a=('*' '?'); b=(p q); print -r -- ${^a}'*'$b${^a}
setopt nonomatch; a=('*' '?'); b=(p q); print -r -- ${^a}'*'$b${^a}

--- setopt nonomatch; a=('*' '?'); b=(p q); print -r -- *${^a}'*'$b${^a}
setopt nonomatch; a=('*' '?'); b=(p q); print -r -- *${^a}'*'$b${^a}

--- setopt nonomatch; a=('*' x); b=(p q); print -r -- *${^a}'*'$b${^a}.h
setopt nonomatch; a=('*' x); b=(p q); print -r -- *${^a}'*'$b${^a}.h

--- a=(1 2); b=(p q); print -r -- ${^a}${^a}$b
a=(1 2); b=(p q); print -r -- ${^a}${^a}$b

--- a=(1 2); b=(p q); print -r -- $b${^a}${^a}$b
a=(1 2); b=(p q); print -r -- $b${^a}${^a}$b

--- a=(1 2); b=(p q); print -r -- ${^a}$b${^a}
a=(1 2); b=(p q); print -r -- ${^a}$b${^a}

--- a=(1 2); b=(p q); print -r -- ${^a}$b${^a}$b${^a}
a=(1 2); b=(p q); print -r -- ${^a}$b${^a}$b${^a}

--- a=(1 2); b=(p q); print -r -- ${^a}${^b}$b${^a}{x,y}
a=(1 2); b=(p q); print -r -- ${^a}${^b}$b${^a}{x,y}

--- a=(1 2); b=(p q); print -r -- ${^a}"${b(@)}"${^a}
a=(1 2); b=(p q); print -r -- ${^a}"${b[@]}"${^a}

--- a=(1 2); b=(p q); print -r -- "${^a(@)}$b(@)${^a(@)}"
a=(1 2); b=(p q); print -r -- "${^a[@]}$b[@]${^a[@]}"

--- a=(1 2); b=(p q); print -r -- "${^a(@)}${^b(@)}$b(@)"
a=(1 2); b=(p q); print -r -- "${^a[@]}${^b[@]}$b[@]"

--- a=(1 2); print -r -- ${^a}~ ${^a}~/x ${^a}=ls x${^a}~
a=(1 2); print -r -- ${^a}~ ${^a}~/x ${^a}=ls x${^a}~

--- a=(1 2); print -r -- ${^a}~{a,b} ${^a}{~,=ls}
a=(1 2); print -r -- ${^a}~{a,b} ${^a}{~,=ls}

--- setopt rcexpandparam nonomatch; s='*.h'; b=(p q); print -rl -- x$~s${^
setopt rcexpandparam nonomatch; s='*.h'; b=(p q); print -rl -- x$~s${^b}

--- setopt nonomatch; s='*.h'; b=(p q); print -rl -- x$~s${^b}
setopt nonomatch; s='*.h'; b=(p q); print -rl -- x$~s${^b}

--- setopt nonomatch; s='*.h'; b=(p q); print -rl -- x$b$~s${^b}
setopt nonomatch; s='*.h'; b=(p q); print -rl -- x$b$~s${^b}

--- setopt rcexpandparam nonomatch; s='*.h'; b=(p q); print -rl -- x$b$~s
setopt rcexpandparam nonomatch; s='*.h'; b=(p q); print -rl -- x$b$~s

--- setopt rcexpandparam nonomatch; s='*.h'; b=(p q); print -rl -- x$b${~s
setopt rcexpandparam nonomatch; s='*.h'; b=(p q); print -rl -- x$b${~s}y

--- print -r -- {,x}='{q,r}'
print -r -- {,x}='{q,r}'

--- setopt extendedglob nonomatch; b=(p q); print -r -- *${^b}~x
setopt extendedglob nonomatch;  b=(p q); print -r -- *${^b}~x

--- a=(a '' b); print -rl -- ${^a}${^a} . x${^a}${^a} . ${^a}${^~a}; setop
a=(a '' b); print -rl -- ${^a}${^a} . x${^a}${^a} . ${^a}${^~a}; setopt nonomatch; print -rl -- *${^a}${^a} ${^a}${^a}*

--- setopt rcexpandparam nonomatch; a=('*' x); print -rl -- x${~a}y $~a z$
setopt rcexpandparam nonomatch; a=('*' x); print -rl -- x${~a}y $~a z$~a[1]z w$a$~a

--- a=('=ls' '#c'); print -r -- ,${(j:,:)a}{a,{b,c}}
a=('=ls' '#c'); print -r -- ,${(j:,:)a}{a,{b,c}}

--- setopt extendedglob nonomatch; : >pa >pb >pax; b=(p); print -r -- ${^b
setopt extendedglob nonomatch; : >pa >pb >pax; b=(p); print -r -- ${^b}*~pa ${^b}~x*

--- a=(1 2); print -r -- a${^a}~*b{x,y}
a=(1 2); print -r -- a${^a}~*b{x,y}

--- a=(1 2); b=(p q); e=(); print -rl -- 1 x${^e}$b 2 x${^e}y 3 ${^a}${^e}
a=(1 2); b=(p q); e=(); print -rl -- 1 x${^e}$b 2 x${^e}y 3 ${^a}${^e} 4 ${^a}${^e}$b 5 ${^e}${^a} 6 $b${^e}$b 7 ${^a}x${^e}y$b 8 "x${^e[@]}$b[@]"

--- setopt shwordsplit; a=(1 2); b=(p q); e=(); print -rl -- 1 x${^e}$b 2 
setopt shwordsplit; a=(1 2); b=(p q); e=(); print -rl -- 1 x${^e}$b 2 x${^e}y 3 ${^a}${^e} 4 ${^a}${^e}$b 5 ${^e}${^a} 6 $b${^e}$b 7 "x${^e[@]}y"

--- setopt globsubst nonomatch; : >x1; a=('*' '?'); print -r -- ${^a}"${^a
setopt globsubst nonomatch; : >x1; a=('*' '?'); print -r -- ${^a}"${^a[@]}" ${^a}

--- a=(ls); s=ls; e=(); print -rl -- {,x}=$a {,x}=$(echo ls) {,x}=ls$a(9) 
a=(ls); s=ls; e=(); print -rl -- {,x}=$a {,x}=$(echo ls) {,x}=ls$a[9] {x=,}=$a; print -rl -- y{,x}=$a y{,x}~$a

--- HOME=/hh; a=(ls); print -rl -- {,x}~$(echo) {,x}~/$a {,x}~$a(9)
HOME=/hh; a=(ls); print -rl -- {,x}~$(echo) {,x}~/$a {,x}~$a[9]

--- setopt shwordsplit; s='{m,n}'; print -rl -- {,x}=$s
setopt shwordsplit; s='{m,n}'; print -rl -- {,x}=$s

--- setopt globsubst nonomatch; a=('\' "'"); print -rl -- (ab)*{1..2}$bx${
setopt globsubst nonomatch; a=('\' "'"); print -rl -- [ab]*{1..2}$bx${(j:,:)a}

--- setopt globsubst nonomatch; a=('\*' 'a*'); print -rl -- ${^${(o)a}}$a{
setopt globsubst nonomatch; a=('\*' 'a*'); print -rl -- ${^${(o)a}}$a{x} ${^a}{1,2}'*' "${a[1]}"*$a{1,2}

--- setopt nonomatch; a=('\*' 'a\\*' '\'); print -rl -- $a*{1,2} "$a"*{1,2
setopt nonomatch; a=('\*' 'a\\*' '\'); print -rl -- $a*{1,2} "$a"*{1,2} ${^a}{1,2}'\'* *'\*'$a{1,2}'\\'

--- setopt globsubst nonomatch; a=('\*' 'a\\*' '\'); print -rl -- $a*{1,2}
setopt globsubst nonomatch; a=('\*' 'a\\*' '\'); print -rl -- $a*{1,2} "$a"*{1,2} ${^a}{1,2}'\'* *'\*'${^a}{1,2}'\\'

--- setopt globsubst nonomatch; : >'*1' >ab1; a=('\*'); print -rl -- $a{1,
setopt globsubst nonomatch; : >'*1' >ab1; a=('\*'); print -rl -- $a{1,2} ${^a}{1,2}
