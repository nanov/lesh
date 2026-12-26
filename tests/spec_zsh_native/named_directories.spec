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
