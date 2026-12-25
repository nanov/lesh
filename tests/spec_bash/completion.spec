# bash's complete, compgen and compopt (#469), where the Oils cases do not
# look: what a specification prints as, and `compgen` in the places completion
# files call it from.

--- complete: every part of a specification prints in a form that reads back
complete -o nospace -o default -abcdefgjksuv -A shopt -A signal -G '*.c' -W "it's \$(x)" -P p -S 's t' -X '!*.x' -C 'c d' -F _f many
complete -p many
eval "$(complete -p many | sed 's/many$/copy/')"; complete -p copy
complete -F _d -D; complete -W 'a b' -E; complete -C c -I; complete -p -D; complete -p -E; complete -p -I
complete -W '' "a b" '*' '' '#x'; complete -p 'a b'; complete -p '*'; complete -p ''; complete -p '#x'

--- complete: what is refused, and with which status
complete -F f 2>/dev/null; echo $?
complete -F 'a b' x 2>/dev/null; echo $?
complete -A nosuch x 2>/dev/null; echo $?
complete -o nosuch x 2>/dev/null; echo $?
complete -W 2>/dev/null; echo $?
complete -p nosuch 2>/dev/null; echo $?
complete -r nosuch 2>/dev/null; echo $?
complete -r; echo $?
complete -Z 2>/dev/null; echo $?

--- complete: a change in a subshell stays there
complete -W a x
( complete -W b x; complete -p x )
y=$(complete -W c x; complete -p x); echo "$y"
complete -p x; complete -W q z | cat; complete -p z 2>/dev/null; echo $?

--- compopt: options by name, and none outside a completion
complete -W a q; compopt -o nospace -o default +o default q; echo $?; complete -p q
compopt -o nospace 2>/dev/null; echo $?
compopt -o nospace nosuch 2>/dev/null; echo $?
compopt -o junk q 2>/dev/null; echo $?

--- compgen: -W expands words, but no pathnames, and is split by $IFS
touch f1 f2; a=1
compgen -W '$a "d e" {x,y}z $((a+1)) $(echo q r) f*'
compgen -W 'a\ b ac' -- 'a\ '
IFS=:; compgen -W 'a:b\ c:"d:e":f;g&h|i(j)<k>#l'
compgen -W '#a:[b]=c:~x'; echo $?
rm f1 f2

--- compgen: -W leaves no variable and no trace, and an error in it is status 1
compgen -W 'a $((1/0)) b' 2>/dev/null; echo $?
set -x; compgen -W '"a b"' 2>/dev/null; { set +x; } 2>/dev/null
compgen -v __; echo $?

--- compgen: in a function, with set -e and set -u, in a pipeline
set -eu
_c() { local cur=ch; COMPREPLY=($(compgen -W 'checkout cherry add' -- "$cur")); }
_c; echo "${COMPREPLY[@]}"
x=$(compgen -W a b) || echo none
compgen -W 'a b c' | sort -r
if compgen -W 'a b' -- z; then echo yes; else echo no; fi
compgen -W a b; echo unreached

--- compgen: -X with !, & and an escaped &
shopt -s extglob
compgen -W 'one two bin' -X '@(two|bin)'; echo -
compgen -W 'one two bin' -X '!@(two|bin)'; echo -
compgen -W 'abc a b' -X '&' a; echo -
compgen -W 'a&b a' -X 'a\&*' -P '<' -S '>'

--- compgen: -F is told of no line, and its variables are gone afterwards
f() { echo "$#:$1:$2:$3:${#COMP_WORDS[@]}:$COMP_CWORD:$COMP_LINE:$COMP_POINT"; COMPREPLY=(x y); compopt -o nospace 2>/dev/null; echo $?; }
compgen -F f w 2>/dev/null; echo $?
echo "${COMPREPLY-gone} ${COMP_CWORD-gone} ${COMP_LINE-gone}"
f() { COMPREPLY=(a); return 124; }; compgen -F f 2>/dev/null; echo $?
compgen -F nosuch 2>/dev/null; echo $?
f() { local COMPREPLY=(a); }; compgen -F f 2>/dev/null; echo $?

--- compgen: an expansion error in the function ends the line
f() { COMPREPLY=(a); echo $((1/0)); echo in; }
g() { compgen -F f; echo in g; }
g 2>/dev/null; echo same line
echo "next $?"

--- compgen: -C gives a match per line
c() { echo "$1:$2:$3"; printf 'a\\\nb\n\nlast\n'; }
compgen -C c w 2>/dev/null; echo $?
compgen -C 'env | grep -c ^COMP_ #' 2>/dev/null

--- compgen: -V stores, in the function's own array too
compgen -V r -W 'a b c'; declare -p r
f() { local r; compgen -V r -W 'x y'; echo "${r[@]}"; }; f; echo "${r[@]}"
compgen -V r -W 'x' z; echo "$? ${#r[@]}"
compgen -V 1x -W a 2>/dev/null; echo $?
declare -A h; compgen -V h -W a 2>/dev/null; echo $?
declare -r ro=1; compgen -V ro -W a 2>/dev/null; echo $?

--- compgen: files and directories, as typed
mkdir -p d1/in; touch d1/file .hid 'sp ace' f1
compgen -f d1/ | sort; compgen -d; compgen -f .h; compgen -f 'sp\ '; compgen -G 'd1/*' | sort
x=$PWD; compgen -d '$x/d'
compgen -o plusdirs -W 'da b' d; compgen -o dirnames -W 'da b' d; compgen -o default -W 'da' f
rm -r d1 .hid 'sp ace' f1

--- compgen: names the shell knows
alias zzal=1; zzfn() { :; }; zzvar=1; declare -a zzarr=(1); export zzexp=1
compgen -a zz; compgen -A function zz; compgen -v zz; compgen -e zz; compgen -A arrayvar zz
compgen -k; compgen -A shopt glob; compgen -A setopt no; compgen -A signal SIGT; compgen -b comp; compgen -c zz
sleep 5 & compgen -j; compgen -A running; compgen -A stopped; kill $!
