# zsh/zutil's `zparseopts` and `zformat` (#347).

--- zparseopts: specs, -a, -A, -D, -E, -F and -M
args() { local -a spec; spec=("${(@s: :)1}"); shift; print -r -- "== $spec // $*"; local -a o a b c; local -A A; zparseopts $spec; print -r -- "$? o:${(j:|:)o} a:${(j:|:)a} b:${(j:|:)b} c:${(j:|:)c} A:${(j:|:)${(@kv)A}} argv:${(j:|:)argv}"; }
(args 'a=a b:=b c+:=b' -a -bx -c y -cz baz -cend)
(args '-E -D b:=b' -a x -b y -c z arg1 arg2)
(args '-A A -M a=a b+: c:=b' -a -bx -c y -cz baz -cend)
(args 'a b' -a)
(args '-a o' -a)
(args '-a o -x' x)
(args '-a o x::' -x y)
(args '-a o x::' -x -y)
(args '-a o x::' -xy z)
(args '-a o x:-' -x y)
(args '-a o x:-' -xy)
(args '-a o x+' -x -x -xx)
(args '-a o x' -x -x -xx)
(args '-a o x+::' -x -x1 -x 2)
(args '-a o x+:-' -xq -x1 -x 2)
(args '-a o x:' -x)
(args '-a o x:' -x -y)
(args '-a o x:' -x --)
(args '-a o -A A x: y' -x 1 -y -x 2)
(args '-a o -A A x+: y' -x 1 -y -x 2)
(args '-A A y' -y)
(args '-D -a o y' -y - z)
(args '-D -a o y' -y -- z)
(args '-D -E -a o y' a -y b -- -y)
(args '-D -E -a o y' a -y b - -y)
(args '-a o -long: -other' --long=foo --other --long bar)
(args '-a o -long=a -longer=b' --longer --long)
(args '-F -a o y' -y -z)
(args '-F -a o y' -y foo -z)
(args '-F -E -a o y' -y foo -z)
(args '-F -a o y' -yz)
(args '-F -a o y' -y --)
(args '-K -a o y=a x' -x)
(args '-a o y=nosuch' -y)
(args '-A')
(args '-a')
(args '-DE -a o y' -y)
(args '-a o y y:=a' -y z)
(args '-a o y=' -y)
(args '-a o =a' -y)
(args '-a o' x)
(args '')
(args '-Q' x)
(args '-D -D -a o y' -y a)
(args '-a o -a a y' -y a)
(args '-- -a o y' -y)
(args '- y=a' -y)
(args '-a o -- y' -y)
(args '-a o y\:=a' -y:)
(args '-a o y\=x=a' -y=x -y)
(args '-M -a o a=b b=c c=a' -a -b -c)
(args '-M -a o a=x x=a' -a)
(args '-M -a o a+=x x+' -a -x -a)
(args '-M -A A h=-help -help v+=-verbose -verbose+' -h -v -v)
(args '-a o ab a b' -ab)
(args '-a o ab a b' -ba)
(args '-a o a:: b' -ab)
(args '-a o a:: b' -a b)
(args '-a o y' '')
(args '-E -D -a o y' '' -y '')
(args '-a o y' -)
(args '-D -K -A A y' -y)
(args '-a o y+=a y=b' -y -y)
f() { local -a aa=(1 2) o=(x); zparseopts -K -a o y=aa; print $? $aa $o; set -- -y; zparseopts -D -K -a o y=aa;print $? $aa $o $#; zparseopts y=aa; print $? ${#aa}; }; f -z
f() { local -A H=(k v); zparseopts -A H y; print ${(kv)H}; zparseopts -K -A H y; print ${(kv)H} }; f -z
f() { local h; zparseopts h=h -help=h; print $? "$h" ${(t)h} }; f -h
f() { local -a h; zparseopts -D -E -- h=h -help=h; print $? "$h" ${(t)h} $@ }; f a -h b --help
f() { zparseopts -D -E -- q=q; print $? "$q" ${(t)q} $@ }; f a -q b; print $q
set -- -q 1 2; zparseopts -D q=q; print $argv $q
f() { local -A H; zparseopts -D -A H - k:: n:; print ${(kv)H} }; f -k1 -n 2 ; f -k

--- zparseopts: odd specs and clusters
f() { foo=(z); zparseopts -M a=foo b=foo; print $? "[$foo]" }; f
f() { foo=(z) bar=(y); zparseopts -M a=foo b=bar bar=b; print $? "[$foo][$bar]" }; f -a
f() { foo=(z) bar=(y); zparseopts -M a=foo b=bar bar=foo; print $? "[$foo][$bar]" }; f -b
f() { typeset -A h; h=(1 2); zparseopts -A h x=foo; print $? "[$foo] ${(kv)h}" }; f -x
f() { zparseopts '' ; print $? }; f -x
f() { zparseopts -a o 'x:y' ; print $? }; f -x
f() { zparseopts -a o 'x+y' ; print $? }; f -x
f() { zparseopts -a o 'x::-' ; print $? $o }; f -x 5
f() { zparseopts -a o 'x:-:' ; print $? $o }; f -x 5
f() { zparseopts -a o '+' ':' ; print $? $o }; f -+:
f() { zparseopts -a o 'x\' ; print $? $o }; f '-x\'
f() { zparseopts -ao x ; print $? $o }; f -x
f() { zparseopts -Ah x; print $? ${(kv)h} }; f -x
f() { zparseopts -a o -A h -A h x; print $? }; f -x
f() { zparseopts -a o -M -foo=foo ; print $? "$foo" $o }; f --foo
f() { zparseopts -E -D -a o a b: ; print $? "$o" "$@" }; f x -ab1 y -zab -b z -az w -- -a
f() { zparseopts -E -F -D -a o a b: ; print $? "$o" "$@" }; f x -ab1 y -q; f x -ab1 y - -q
f() { zparseopts -K -a o a b:=x ; print $? "$o" "$x" }; o=1 x=2; f ; f -a; f -b 3
f() { zparseopts -a o -foo -foobar; print $? "$o" $@ }; f --foobar; f --foo; f --fo
f() { zparseopts -D -a o -- -foo; print $? "$o" $@ }; f --foo; 
f() { zparseopts -D -E -a o x: ; print $? "$o" $@ }; f a -x; 
zparseopts -a o y; print $? $o

--- zparseopts: rings of -M
f() { zparseopts -M a=b b=c c=a; }; f
f() { zparseopts -M a=c b=a c=b; }; f
f() { zparseopts -M a=c c=b b=a; }; f
f() { zparseopts -M b=c a=b c=b; }; f
f() { zparseopts -M a=b b=c c=d d=b; }; f
f() { zparseopts -M a=a b; }; f
f() { local -a a; zparseopts -M a=a b=a; print $? $a }; f -a

--- zformat -f and -F
f() { local v; zformat "$@"; print -r -- "$? [$v]" }
f -f v 'a%xb%%c%)%q' x:hi
f -f v '%5x|%-5x|%.1x|%5.1x|%-5.1x|%x' x:hi
f -f v '%3(x.yes.no) %(x.a.b) %-3(x.yes.no)' x:3
f -f v '%(x.%(y.1.2).3)' x:0 y:1
f -F v '%(x.yes.no) %(z.yes.no) %(-x.yes.no) %2(x.long.short) %1(x.long.short)' x:ab z:
f -f v '%x' x:'%y' y:2
f -f v '%x' 5:1
f -f v '%x' -:1
f -f v '%x' xx:1
f -f v '%x' x
f -f v ''
f -f v
f -f
f
f -q v x
f f v x
f -fx v x
() { zformat -f 1 "%x" x:ab; print $1 } q; zformat -f "v[2]" "%x" x:ab; print $v
zformat -F v '%-2(x.yes.no) %-3(x.yes.no) %3(x.yes.no) %1(x.yes.no)' x:; print -r -- $v

--- zformat -a
f() { local -a v; zformat "$@"; print -l -- $? $v }
f -a v ' -- ' a:b ccc:d e 'g\:h:i' longname
f -a v ''
f -a v
f -a v ' ' ''

--- a nested (P) of an array or of a positional parameter
typeset -A g=(k vw); arr=(p q r) a=arr
print -r -- ${${(P)a}[2]} "${${(P)a}[2]}" "${${(P)a}[2,3]}" "${${(P)a}[-1]}" "${${(P)a}}"
set -- g k; print -r -- "${${(P)1}[$2]}" ${${(P)1}[$2]} ${(k)${(P)1}}; set -- arr; print -r -- "${${(P)1}[2,3]}"
