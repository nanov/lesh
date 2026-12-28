# zsh's `set -x` (#395): PS4 is a prompt, `+%N:%i> ` by default, words are
# quoted as zsh's quotedzputs quotes them, and a `[[ ]]` traces what it
# evaluated. Against `zsh -f`.

--- the default PS4 names the function and counts its lines from the definition
f() {
  :
  print -r x
}
{ set -x; f; set +x; } 2>&1 | sed -E "s/^[+](zsh|lesh):/+SH:/"

--- an eval is (eval) and counts from its own first line
{ set -x; eval ':
: two'; set +x; } 2>&1 | sed -E "s/^[+](zsh|lesh):/+SH:/"

--- words are quoted only when they need it
{ PS4='+ '; set -x; : 'a b' c "d'e" '' 'x$y' "'" "a'" 'w#' x! 'y*' $'a\nb' $'\x01' é; set +x; } 2>&1

--- a line of assignments alone ends in a space, values quoted
{ PS4='+ '; set -x; a=1 b=(x 'y z') c='' d='p q'; set +x; } 2>&1

--- [[ ]] traces what it evaluated, patterns as the matcher reads them
{ PS4='+ '; set -x; [[ -n a || -z b ]]; [[ 'f o' == 'f x'* || 'b r' != 'z o' && 'sq a' < 'sq b' ]]; [[ -e /nonexistent || ( -z '' && -n x ) ]]; [[ ! a = (x|y)'*' ]]; x='a b'; [[ $x = $x ]]; [[ 3 -eq 4 ]]; set +x; } 2>&1

--- a dot script with arguments gets them as its positional parameters
d=$(mktemp -d); print 'print -r -- "$# $*"' > $d/s; set -- outer; . $d/s 'a b' c; print -r -- "$*"; rm -rf $d

--- %N and %i in a dot script name the file
d=$(mktemp -d); print 'print -P "%N:%i"' > $d/s; cd $d; . ./s; cd /; rm -rf $d

--- an anonymous function's call is traced as (anon)
{ PS4='+%N:%i> '; set -x; () { : in } a; set +x; } 2>&1 | sed -E "s/^[+](zsh|lesh):/+SH:/"

--- functions -T traces the anonymous functions inside and no named one
gn() { : gn; }
fn() {
  () { : anon }
  gn
}
functions -T fn
fn 2>&1

--- function -T defines a traced function, -- ends the options
function -T f { : traced; }
function -- -T { print literally -T; }
f 2>&1; -T; functions -- -T >/dev/null; print $?

--- a function whose body is not braced reports its caller's line
f() g
g() :
functions -t f
:
f 2>&1

--- eval's trace stays on the stderr eval was given, a function's follows it
d=$(mktemp -d); cd $d
f() { : in f; }
{ set -x; eval ': in eval' 2>log1; f 2>log2; set +x; } 2>&1 | sed -E "s/^[+](zsh|lesh):/+SH:/"; print --; cat log1; print --; cat log2; cd /; rm -rf $d

--- declarations trace as they are written
(
( setopt xtrace; f() { local x=1 y="a b" z; typeset -i n=3; local -a q=(1 "b c"); readonly r=$x; export E='q r' F; }; f )
( setopt xtrace; x="a b"; local "x=$x" 'y=1 2' $x )
( setopt xtrace; local a=1 b=$(echo hi) c=`echo x y`; noglob local z=3; command -v ls; builtin local q=1; builtin typeset "w=1 2" )
( setopt xtrace; typeset -a l=(1 2); typeset -a k=() m; typeset x='' y= )
( setopt xtrace; typeset a=2; typeset a[2]=x )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a NUL in a word
(
( setopt xtrace; print -r $'a\0b' >n; cat -v n )
( setopt xtrace; : $'\0'; x=$'a\0'; typeset q=$'\0c' )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- loops and case, with the line of the loop
(
( set -x; case a in b|c) :;; (x) :;; a*|q) echo y;; z) :;; esac )
( set -x; x='a b'; p='a*'; case "$x" in 'a b') :;& "q r") :;| $p) :;; $~p) echo;; esac )
( set -x; case zz in a) ;; b) ;; esac; echo $?; case '' in '') :;; esac; case a in *) :;; esac )
( set -x; for x in; do :; done; for x in 'a b' "" '*'; do :; done; for a b in 1 2 3; do :; done )
( set -x; for ((i=0; i<2; i++)); do :; done; for ((;0;)); do :; done; for (( ; ; )); do break; done )
( set -x; for ((i = 0 ; $i<1 ; i++ )); do :; done; j=2; for ((i=$j; i<3; i++)) echo $i )
( set -x; repeat 2 :; while (( i++ < 1 )); do :; done; until true; do :; done )
( set -x; f() { for i in 1; do case $i in 1) (( i++ ));; esac; done; }; f; echo $(for i in a; do :; done) )
( set -x; set -- p q; for i; do :; done; for 1 in z; do :; done; typeset -a a; for a in 1; do :; done )
( set -x; for x (a b) :; foreach y (c) :; end; case a { a) : ;; } )
( setopt extendedglob; set -x; case abc in (#b)(a)*) :;; esac; case a in a~b) :;; esac )
( PS4='+%i> '; set -x; case a in a) echo;; esac; for i in b; do :; done; (( 1 )) )
( set -x; case "a'b" in "a'b") :;; esac; for i in "a'b"; do :; done; case $'\e' in x) ;; $'\e'*) ;; esac )
( set -x; time :; { :; } always { :; }; ! :; [[ a == b ]] && : || :; (:); x[1]=2; x+=(3); y+=z )
( set -x; case a in (b|c|d) :;; (a|b) :;; esac )
( setopt xtrace; for i in 1 2 3
do
:
echo $i
done )
( setopt xtrace; for ((i=0;i<2;i++))
do
:
echo $i
done )
( setopt xtrace; while (( i++ < 2 ))
do
:
echo $i
done )
( setopt xtrace; case abc in
(x)
:;;
(a*)
echo 1;;
esac )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a case item's patterns
(
( set -x; case a in (b|c|d) :;; (a|b) :;; esac )
( set -x; case a in b|c|d) :;; a|b) :;; esac )
( set -x; case a in (b|c)|d) :;; ((a|b)) :;; esac )
( set -x; case ab in (b|c)*) :;; (b|c)b) :;; (a|b)b) :;; esac )
( set -x; x='b*'; case a in ($x|"c d"|e*) :;; (a) :;; esac )
( set -x; case a in (b|c) :;& (d) : ;| (a|e) :;; esac )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a trap keeps the line it ran on
(
( zmodload zsh/system; setopt xtrace; g() { trap 'echo t' USR1; kill -USR1 $sysparams[pid]
:
}
echo b
g )
) 2>&1 | sed -E 's/USR1 [0-9]+$/USR1 PID/; s/^([+]?)(zsh|lesh):/\1X:/'
