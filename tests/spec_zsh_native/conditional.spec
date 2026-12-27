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
