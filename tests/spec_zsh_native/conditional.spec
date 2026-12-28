# The conditional expression `[[ ... ]]` (#320), in the lesh preset (#329),
# against `zsh -f`. docs/adr/0017-conditional-expression.md records the lexing and the
# readings. tests/spec_bash/conditional.spec holds the half bash agrees with.
#
# A malformed `[[` is not here: zsh -c exits 1 for a parse error and lesh 2,
# which is lesh's status for every syntax error.

# --- strings and patterns -----------------------------------------------------

--- string equality and its negation
[[ a == a ]]; echo $?; [[ a = b ]]; echo $?; [[ a != b ]]; echo $?

--- the right side is a pattern and its quoted parts are literal
[[ foobar == foo* ]] && echo 1; [[ foobar == 'foo*' ]] || echo 2
[[ 'a*' == a\* ]] && echo 3; [[ abc == *'b'* ]] && echo 4; [[ abc = a?c ]] && echo 5

--- an expansion's value in a pattern is text without globsubst
p='a*'; [[ abc == $p ]] || echo literal; setopt globsubst; [[ abc == $p ]] && echo pattern

--- operands are neither split nor globbed
x='a b'; [[ $x == "a b" ]] && echo 1; [[ * == \* ]] && echo 2
[[ $(echo a b) == "a b" ]] && echo 3; [[ $((1+2)) == 3 ]] && echo 4

--- a lone operand is a non-empty test
[[ x ]]; echo $?; [[ '' ]]; echo $?; [[ $nosuch ]]; echo $?; x='a b'; [[ $x ]]; echo $?

--- a dash word alone or with an operand
[[ -foo ]]; echo $?; [[ -n -n ]]; echo $?; x=-f; [[ $x ]]; echo $?

--- strings order by byte
[[ abc < abd ]]; echo $?; [[ B < a ]]; echo $?; [[ 2 > 10 ]]; echo $?

--- an array and the positional parameters are one value
set -- a b; [[ $@ == "a b" ]] && echo 1; [[ $* == "a b" ]] && echo 2
f=(a b); [[ $f == "a b" ]] && echo 3; [[ $f[2] == b ]] && echo 4

# --- integers ---------------------------------------------------------------

--- integer operators
[[ 2 -lt 10 ]]; echo $?; [[ 10 -le 10 ]]; echo $?; [[ 3 -gt 4 ]]; echo $?
[[ 4 -ge 5 ]]; echo $?; [[ 5 -eq 5 ]]; echo $?; [[ 5 -ne 5 ]]; echo $?

--- each operand of an integer test is arithmetic
i=5; [[ i -eq 5 ]] && echo 1; [[ 1+1 -eq 2 ]] && echo 2; [[ 0x10 -eq 16 ]] && echo 3
[[ x -eq 0 ]] && echo 4; [[ 08 -eq 8 ]] && echo 5

# --- logic -------------------------------------------------------------------

--- not binds to the test after it
[[ ! a == b ]]; echo $?; [[ ! a ]]; echo $?; [[ ! ! a ]]; echo $?

--- and binds tighter than or
[[ a || b && '' ]]; echo $?; [[ '' && b || c ]]; echo $?; [[ -n a || -z '' && -z a ]]; echo $?

--- parentheses group
[[ ( a == a ) && ( b ) ]]; echo $?; [[ ( '' || b ) && '' ]]; echo $?; [[ (a == a) ]]; echo $?

--- the right side of and is not evaluated when the left decides
[[ '' && $(echo ran >&2) ]] 2>&1; [[ a || $(echo ran >&2) ]] 2>&1; echo done

--- newlines may stand between tokens
[[ a == a &&
   b == b
]] && echo yes

# --- files -------------------------------------------------------------------

--- file tests
[[ -e / && -d / && ! -f / ]]; echo $?; [[ -e /nonexistent ]]; echo $?
[[ -r / && -x / ]]; echo $?; [[ -s /etc/passwd ]]; echo $?; [[ -h /nonexistent ]]; echo $?
[[ -a / ]]; echo $?

--- file comparisons
[[ / -ef / ]]; echo $?; [[ / -nt /nonexistent ]]; echo $?; [[ /nonexistent -ot / ]]; echo $?

# --- options and variables -----------------------------------------------------

--- an option test reads every spelling
[[ -o errexit ]]; echo $?; set -e; [[ -o errexit ]]; echo $?; [[ -o ERR_EXIT ]]; echo $?
[[ -o noerrexit ]]; echo $?; set +e; [[ -o noerrexit ]]; echo $?

--- an option test reads a recorded option and an emulation
[[ -o extendedglob ]]; echo $?; setopt extendedglob; [[ -o extendedglob ]]; echo $?
[[ -o braceexpand ]]; echo $?; emulate sh; [[ -o shwordsplit ]]; echo $?; emulate zsh
[[ -o shwordsplit ]]; echo $?

--- an unknown option is status three
[[ -o nosuchoption ]] 2>/dev/null; echo $?

--- a variable test
x=1; [[ -v x ]]; echo $?; [[ -v nosuch ]]; echo $?; a=(1 2); [[ -v a ]]; echo $?

# --- regular expressions -----------------------------------------------------

--- a match sets MATCH MBEGIN and MEND
[[ xfoo =~ f(o+) ]]; echo $? $MATCH $MBEGIN $MEND

--- groups set match mbegin and mend
[[ foo =~ ^f(o+)(x)?$ ]]; echo "${match[1]}|${match[2]}|${mbegin[@]}|${mend[@]}|${#match}"

--- without groups match is left alone
match=(z); [[ a =~ a ]]; echo ${#match} $match

--- a failed match changes nothing
[[ abc =~ b ]]; [[ abc =~ x ]]; echo $? $MATCH

--- quotes in a regex are only removed
[[ abc =~ "b." ]]; echo $?; [[ a.c =~ a"."c ]]; echo $?; re='a+'; [[ xaay =~ $re ]]; echo $MATCH

--- a group may hold blanks and bars
[[ "a b" =~ (a b) ]]; echo $?; [[ foo =~ ^(bar|foo)$ ]]; echo $? $match

--- offsets count characters
[[ aé =~ é ]]; echo $MBEGIN $MEND; [[ é =~ . ]]; echo $MATCH

--- casematch off makes a regex case-blind
[[ Ab =~ a ]]; echo $?; setopt nocasematch; [[ Ab =~ a ]]; echo $?

--- bashrematch fills BASH_REMATCH instead
setopt bashrematch; [[ abc =~ b(c) ]]; echo $? "${BASH_REMATCH[@]}" ${MATCH-unset}

--- a regex that will not compile is status one
[[ x =~ '(' ]] 2>/dev/null; echo $?

# --- in the grammar ------------------------------------------------------------

--- a conditional is a command in every list position
[[ a ]] && echo 1; ! [[ a ]] || echo 2; [[ a ]] | cat; if [[ a ]] then echo 3; fi
while [[ $i != xxx ]]; do i=x$i; done; echo $i

--- a conditional takes redirections
[[ a ]] >/dev/null && echo yes

--- double brackets as an argument are words
echo '[[' ']]'

--- errexit sees a false conditional
set -e; [[ a == b ]] || echo tested; [[ a == b ]]; echo not reached

--- -v of a subscript is zsh's issetvar
str=string; [[ -v str[3] ]]; echo $?
arr=(1 2 3 4) empty=()
for c in 'arr[1,4]' 'arr[-4]' 'arr[(i)3]' 'arr[(i)x]' 'arr[(I)x]' 'arr[0]' 'arr[5]' 'arr[-5]' 'arr[2][1]' 'arr[3]extra' 'empty[1]'; do
  [[ -v $c ]]; echo "$c $?"
done
typeset -A assoc=(key val num 4)
for c in 'assoc[key]' 'assoc[(i)*]' 'assoc[(I)*]' 'assoc[x]' 'assoc[key][1]'; do
  [[ -v $c ]]; echo "$c $?"
done

--- no text is 0 in an integer comparison (#486)
[[ $x -eq 0 ]]; echo $?; [[ "" -eq 1 ]]; echo $?; [[ " " -lt 1 && 0 -le $x ]]; echo $?; x=; [[ $x -ne 0 ]]; echo $?

--- test ! -a !; echo $?; test ! -o !; echo $?; test ! -a ! -a !; echo $?;
test ! -a !; echo $?; test ! -o !; echo $?; test ! -a ! -a !; echo $?; test ! -a ''; echo $?; test '' -o !; echo $?; [ ! = ! ]; echo $?; [ ! ! ]; echo $?; [ ! '' -a ! '' ]; echo $?; [ ! -a -f ]; echo $?; [ ! -f ]; echo $?

--- [[ -v ]] of what is no name is false
[[ -v 'a b' ]]; print $?; [[ -v 1a ]]; print $?; a=1; [[ -v a% ]]; print $?

--- [[ -v ]] of signs, numbers and the empty text (#499)
for x in '' @ '*' '?' '$' - '!' '#' _ % ' ' . = '~' '^' + 0 1 2 01 1a '${a}' a=b '(P)a'; do [[ -v $x ]]; print -r -- "$x $?"; done
set -- x y; for x in @ '*' 1 2 3 '1[1]' '@[2]' '@[3]' '@[-1]' '@[1,2]' '*[1]' 'argv[2]'; do [[ -v $x ]]; print -r -- "$x $?"; done

--- [[ -v ]] of whole arrays, hashes and scalars (#347)
a=(x y z) e=() s=str; typeset -A h=(k v) g; set -- p q
for x in 'a[@]' 'a[*]' 'e[@]' 'e[*]' 'h[@]' 'h[*]' 'g[@]' 'g[*]' 's[@]' 's[*]' '@[@]' '@[*]' '*[@]' '*[*]' 's[1]' 's[1,2]'; do [[ -v $x ]]; print -r -- "$x $?"; done

--- [[ -v ]] of a range asks for its end
a=(x y z); set -- p q
for x in 'a[1,2]' 'a[5,6]' 'a[2,1]' 'a[-1,1]' 'a[1,0]' 'a[1,-3]' 'a[1,-4]' 'a[1,(r)q]' '@[5,6]' '@[2,1]' '*[1,2]' '*[1,3]'; do [[ -v $x ]]; print -r -- "$x $?"; done
setopt ksharrays; for x in 'a[0,2]' 'a[1,3]' 'a[1,-1]'; do [[ -v $x ]]; print -r -- "$x $?"; done

--- [[ -v ]] of an index a search gives
for o in '' ksharrays; do [[ -n $o ]] && setopt $o; a=(p q r); set -- p q r
for x in 'a[(i)p]' 'a[(i)r]' 'a[(i)z]' 'a[(I)z]' 'a[(r)z]' '@[(i)q]' '@[(i)r]' '@[(i)z]' '@[(I)z]' '*[(i)z]'; do [[ -v $x ]]; print -r -- "$x $?"; done; done

--- [[ -v ]] of a hash's search is whether it found a key
typeset -A h=(k v 'a*' w); for x in 'h[(r)v]' 'h[(r)q]' 'h[(R)w*]' 'h[(R)q]' 'h[(i)k]' 'h[(I)q]' 'h[(k)abc]' 'h[(k)b]' 'h[(K)abc]' 'h[(e)k]' 'h[(e)q]' 'h[(ie)a*]'; do [[ -v $x ]]; print -r -- "$x $?"; done

--- [[ -v ]] of brackets that do not close: an error of a set name only
{
a=(x y) s=str; typeset -A h=(k v)
for x in 'nope[' 'nope[]' 'nope[1' 'a[' 'a[1' 'a[]' 'a[]]' 's[' 'h[k' '@[1' 'a[1,]' 's[1+]'; do ( [[ -v $x ]]; print -r -- "$x $?" ); done
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- after =~ a | outside parentheses is a parse error (#319)
eval '[[ abc =~ a|b ]]'; echo $?; eval '[[ abc =~ x|(b) ]]'; echo $?; eval '[[ abc =~ a\|b ]]'; echo $?; [[ abc =~ (a|b) ]]; echo $?; r='x|b'; [[ abc =~ $r ]]; echo $?; [[ abc =~ 'x|b' ]]; echo $?; [[ abc =~ x || a = a ]]; echo $?

--- and names the token it stops at
for c in 'a =~ a|b' 'a == a&b' 'a =~ a;b' 'a -eq a<b' 'a ) ' '-n a > b' 'a && | b'; do eval "[[ $c ]]" 2>&1 | sed 's/^[^ ]* //'; done

--- a number that does not evaluate leaves the text (#319)
f() { [[ 1 -eq '1+' ]]; echo in }; ( f; echo out ); echo $?; eval "[[ ! 1 -eq '1+' ]]; echo in"; echo $?

--- and a loop it was in with 1
( for x in 1; do [[ -q a ]]; done ); echo $?; ( while true; do [[ -q a ]]; done ); echo $?; ( repeat 2 do [[ -q a ]]; done ); echo $?; ( for (( i = 0; i < 2; i++ )); do [[ 1 -eq '1+' ]]; done ); echo $?

--- as a loop's condition with 1 [divergence: zsh -c leaves with 0 there and with 1 from a file, and 0 is success for a script that did not run to its end]
while [[ -q a ]]; do :; done
=== expect [status: 1] [stderr]

--- -v of a subscript zsh has no reading for (#347)
a=(1 2 3 4); [[ -v a[1,2,3] ]]; echo $?; [[ -v a[1,2] ]]; echo $?; typeset -A h; h=(c 2); [[ -v h[(w)c] ]]; echo $?; [[ -v h[(k)c] ]]; echo $?; [[ -v h[(i)z] ]]; echo $?

--- test -v answers as [[ -v ]] does (#347)
a=(1 2 3 4); for s in 1,2 1,2,3 7 '(r)3' '(w)1' '(i)9' '*' '@'; do test -v "a[$s]"; echo "$s $?"; done; typeset -A h; h=(c 2); for s in c z '(i)c' '(r)2' '(r)z' '@'; do test -v "h[$s]"; echo "$s $?"; done; set -- pq r; for n in '?' '#' '$' '!' - _ 0 '*' @ 1 3 '0[1]' '1[2]' '1[9]' '@[2]' '*[3]' 'a b' ''; do test -v "$n"; echo "$n $?"; done

--- and ends as it does where the subscript does not evaluate
a=(1); ( test -v 'a[1+]'; echo in ); echo $?; eval "test -v 'a[1+]'"; echo $?; test a = a -o -v 'a[1+]'; echo $?

--- a regex may have more than 64 groups
p=${(l:210::(a):):-}; [[ ${(l:70::a:):-} =~ $p ]]; echo $? $#match $#mbegin $mbegin[70] $mend[70]
