# zsh's hash and rehash over the command table, what whence says of an entry,
# and zcompile's arguments (it writes no file here, so none is listed).

--- rehash
rehash; print $? ${+commands[ls]}; rehash -f; print $?; rehash -d; print $?; rehash foo=/x; print $? $commands[foo]; rehash -r; print $?

--- hash fills, lists and empties
hash -f; print $? ${+commands[ls]}; hash -r; hash; print $?; hash ls; hash | grep ls=; hash -rf; print $?; hash -r foo; print $?

--- hash refuses what it cannot find
hash nosuchcmd; print $?; hash print; print $?; f() { :; }; hash f; print $?; hash /bin/ls; print $?; hash -z; print $?; hash =x 2>/dev/null; print $?

--- hash name=path, -L, -m and -v
hash foo=/x fob=/y 'a b=/c d'; hash; hash -L; hash -m 'fo*'; hash -Lm 'fo*'; hash -m nosuch; print $?; hash -v aa=/q ls; hash -- -q=/z; hash -Lm '*q'; hash a=; print "[$commands[a]]"

--- hash runs what it names, and a subshell's entry stays there
hash foo=/bin/echo; foo hi; print $?; (hash zy=/bin/echo; zy in); x=$(hash zx=/bin/echo; zx in; whence -v foo); print $x ${+commands[zy]} ${+commands[zx]}; whence -v foo

--- whence and a hashed name
hash foo=/bin/ls; whence foo; whence -v foo; whence -c foo; whence -w foo; which foo; type foo; command -v foo; command -V foo; whence -p foo; hash cat=/bin/ls; whence -a cat; whence -va cat; whence -s cat; hash -r; whence foo; print $?

--- a new PATH empties the table
hash foo=/bin/ls; path=($path /nosuch); whence foo; print $?; hash

--- hash -d beside it
hash -d nn=/tmp mm=/usr; print ~nn; hash -d; hash -dL; hash -dm 'n*'; hash -dLm 'n*'; hash -dv zz=/z; hash -d nosuch; print $?; hash -d 'a b=/x'; print $?; hash -dr; hash -d

--- zcompile takes what zsh takes
print : > a; print : > b; mkdir d; zcompile a; print $?; zcompile -U a; print $?; zcompile -R -- a; print $?; zcompile o a b; print $?; f() { :; }; zcompile -c o f; print $?; zcompile -ca o; print $?; zcompile -cam o 'f*'; print $?

--- zcompile refuses what zsh refuses
print : > a; mkdir d; zcompile; print $?; zcompile -t; print $?; zcompile nosuch; print $?; zcompile o a nosuch; print $?; zcompile d; print $?; zcompile -t a; print $?; zcompile -x a; print $?; zcompile -RM a; print $?; zcompile -zk a; print $?; zcompile -m a; print $?

--- zcompile and functions
print : > a; f() { :; }; zcompile -c o nosuchf; print $?; zcompile -a o f; print $?; zcompile -cU o f; print $?; autoload nosuchfile; zcompile -c o nosuchfile; print $?; zcompile -a o nosuchfile; print $?; zcompile -cm o 'zz*'; print $?; zcompile /nosuch/x a; print $?

--- zrecompile
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz zrecompile; print : > a; print : > b; zrecompile; print $?; zrecompile -t; print $?; zrecompile -pq a; print $?; zrecompile -q -p b -- -R a --; print $?; zrecompile -pq nosuch -- a 2>/dev/null; print $?; zrecompile -x; print $?

--- whence -s and -S, a link anywhere in the path
mkdir real d; ln -s real link; : >real/x1; chmod +x real/x1; ln -s x1 real/x2; ln -s ../link/x2 d/x3; ln -s $PWD/./d//x3 x4; ln -s .. d/up; w=$PWD; path=($w/link $w/d/.. $w/d $path); for n in x1 x2 x3 x4 $w/d/up/x4 $w/real/x1 ./x4; do for o in s S vs aS pas; do print -r -- "$o: ${"$(whence -$o $n)"//$w/W}"; done; done

--- whence -s and an entry of the table
mkdir real; ln -s real link; : >real/x1; chmod +x real/x1; hash foo=$PWD/link/x1; for o in s S vs ps as pas pa; do print -r -- "$o: ${"$(whence -$o foo)"//$PWD/W}"; done
