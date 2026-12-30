# zsh's named directories (#444): `hash -d`, `unhash -d`, `~name`, and the
# places a path is shortened back to its name.

--- naming, using and listing
hash -d a=/x b=/y/z; echo ~a ~a/b ~b/ ~a:~b "~a" \~a x~a; hash -d; hash -dL; hash -d a; hash -dv b

--- the listing is sorted and quoted
hash -d z=/z e= sp='/a b' q="/it's" -- -m=/m; hash -d; hash -dL

--- a trailing slash, and an entry written over
hash -d a=/x/; hash -d a=/y/ r=/; echo ~a/b ~r; hash -d

--- a value's own leading tilde
hash -d a=/x; hash -d b=~a/y h=~/src; echo ~b; [[ ~h = $HOME/src ]] && echo home

--- names that are not names
hash -d 'a b=/x' a+b=/x a/b=/x ok=/ok; echo $?; hash -d

--- a missing name, bad options, too many operands
hash -d nosuch; echo $?; hash -dx; echo $?; hash -dr a; echo $?

--- patterns
hash -d a1=/1 a2=/2 b1=/3; hash -dm 'a*'; echo $?; hash -dm 'c*'; echo $?; unhash -dm 'a*'; hash -d; unhash -dm 'c*'; echo $?

--- unhash, and hash -r
hash -d a=/x b=/y; unhash -d a; hash -d; unhash -d a; echo $?; hash -dr; hash -d; echo $?; unhash -d; echo $?

--- unhash of commands, functions and aliases
f() { :; }; alias al=x; unhash -f f; unhash -a al; f; alias al; echo $?; hash ls; unhash ls; hash | grep -c '^ls='; unhash ls; echo $?

--- every place a tilde is read
hash -d a=/x; x=~a y=p:~a/q; echo $x $y; case /x in ~a) echo case;; esac; [[ /x/b == ~a/b ]] && echo cond; r=(~a ~a/1); echo $r; echo ${n:-~a/d}; typeset t=~a/t; echo $t; export e=~a; echo $e

--- a tilde a value holds, under globsubst
hash -d a=/x; i='~a/f'; echo $i ${~i} "${~i}" x${~i}; case /x/f in ${~i}) echo m;; esac; [[ /x/f = ${~i} ]] && echo m; setopt globsubst; echo $i $i/g "$i"

--- a parameter holding an absolute path
foo=/usr/lib; echo ~foo ~foo/x; hash -d; hash -d foo=/named; echo ~foo; unhash -d foo; foo=/other; echo ~foo

--- a named directory comes before a user
hash -d root=/named; echo ~root/x; unhash -d root; [[ ~root != /named ]] && echo user

--- the prompt's path
mkdir -p d/e/f; hash -d n=$PWD/d; cd d/e/f; print -P '%~ %1~ %2~ %-1~ %-2~ %c %(3~.y.n)'; hash -d deep=$PWD; print -P '%~'; unhash -d deep; cd ..; print -P '%~'; cd ..; print -P '%~'; [[ $(print -P %/) = $PWD ]] && echo full

--- a name longer than its path is no shortening
cd /usr; hash -d longername=/usr; print -P '%~'; hash -d u=/usr; print -P '%~'

--- dirs, print -D and ${(D)x}
hash -d u=/usr; cd /usr; dirs; dirs -l; print -D /usr/lib /usrx; x=/usr/lib; echo ${(D)x}

--- cd by name under cdablevars
hash -d u=/usr; setopt cdablevars; cd u; pwd; cd u/lib; pwd

--- a subshell's names are its own
hash -d a=/x; x=$(hash -d a=/y b=/z; echo ~a ~b; unhash -d a; hash -d); echo $x; (hash -dr; hash -d c=/c; hash -d); hash -d; x=$(hash -d); echo $x

--- a name nobody has
eval 'echo ~nosuch444'; echo $?; eval 'x=a:~nosuch444'; echo $?; eval 'echo ~99'; echo $?
echo ~= ~@x a=~nosuch444; setopt nonomatch; echo ~nosuch444

--- ~+, ~- and the entries of the directory stack
cd /tmp; cd /usr; echo ~- ~+ ~-/x ~+/y; pushd /; echo ~1 ~+1 ~-0 ~0/x ~-1; x=~-:~+; echo $x; a='~-/x'; echo $~a ${~a}; cd ~-; echo $PWD; setopt pushdminus; echo ~1 ~+1 ~-1 ~0; echo "~-" a~-

--- a ~ with an expansion or a quote behind it, or with nothing before it (#471)
v=root; e=; echo ~$v ~$v/x ~${v}/"a b" ~"root" ~ro\ot ~""/x; echo ""~root/x $e~/x "$e"~ $(true)~root "a"~ a$e~ ""\~
echo ""{~,~root}/x; v=(root daemon); echo ~$v; v=("" x); echo ~$v; for i in ""~; do echo $i; done; a=(""~root x); echo $a
v=root; x=~$v; echo $x; x=~$v/y:~/z; echo $x; x=~"root"; echo $x; typeset y=~$v; echo $y; [[ ~$v = ~root ]]; echo $?
v='x y'; echo ~$v; v=nosuchx; (echo ~$v) 2>/dev/null; echo $?; HOME=$PWD/'a*'; mkdir -p a\* ab; touch a\*/f ab/f; x=(""~/*); echo ${x#$PWD/}
echo $(( ~"1" )) ${${:-x}:-~$v} "~$v"

--- a ~ or = that comes out of a value stays what it is (#471)
x='~/a' y='=ls' e= r='~root'; echo $x "$x" ${x} $y "$y" $e$r ""$r ""$y $r/b; set -- "$r" $y; echo "$@" $@ $* "$1"$2; for i; do echo $i; done
mkdir q; cd q; touch '~root' '=ls'; echo *; for i in *; do echo $i; done; echo ?root [=]ls; echo hi >$r; cat ./$r; cd ..
printf '~root\n=ls\n' | { read -r a; read -r b; echo $a $b; }; echo $(echo '~root') `echo '=ls'`; echo '~root' \~root \=ls
v='a:~root:~/b'; w=$v; echo $w; w=q:$v; echo $w; export Z=$v; echo $Z; w=a:$r; echo $w; w=a:$y; echo $w; w=$e$r; echo $w; typeset t=$r; echo $t
v='root:~root'; w=~$v; echo $w; w=a:~$v; echo $w; v=root; w=a:~$v:$r:~"root"/x:""~root; echo $w; typeset t=a:~$v; echo $t
setopt shwordsplit; v='root ~root'; echo ~$v; v='a ~root =ls'; for i in $v; do echo $i; done; setopt globsubst; echo $r "$r" a$r
