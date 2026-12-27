# The conditional expression `[[ ... ]]` (#320) in lesh's bash preset -
# `--emulate bash` (#329) - against bash, where bash and lesh agree. lesh
# follows zsh where the two shells differ in the lesh preset
# (tests/spec_zsh_native/conditional.spec); in the bash preset the places
# they differ read as bash reads them, each an option: an unquoted expansion
# in a pattern is a pattern (globsubst), a quoted byte of a regex is literal
# (rematchquoteliteral), an existing file is newer than a missing one
# (newerthanmissing), and a bad regex is status 2 (rematcherrorstatus).
# ADR-0017, ADR-0018.
#
# Needs bash 4 or later (CMakeLists.txt checks): macOS's /bin/bash 3.2 has no
# `[[ -v` and exits on an `||`-tested `[[` under errexit. The preset sets
# bashrematch (#346), so `=~` fills BASH_REMATCH as bash does; it is an array,
# and its case is in arrays.spec. No case uses `<` between letters of two
# cases, which bash collates and lesh compares by byte.

--- string equality and its negation
[[ a == a ]]; echo $?; [[ a = b ]]; echo $?; [[ a != b ]]; echo $?

--- the right side is a pattern and its quoted parts are literal
[[ foobar == foo* ]] && echo 1; [[ foobar == 'foo*' ]] || echo 2
[[ 'a*' == a\* ]] && echo 3; [[ abc == *'b'* ]] && echo 4; [[ abc = a?c ]] && echo 5

--- an unquoted expansion in a pattern is a pattern
p='a*'; [[ abc == $p ]] && echo pattern; [[ abc == "$p" ]] || echo literal

--- operands are neither split nor globbed
x='a b'; [[ $x == "a b" ]] && echo 1; [[ * == \* ]] && echo 2
[[ $(echo a b) == "a b" ]] && echo 3; [[ $((1+2)) == 3 ]] && echo 4

--- a lone operand is a non-empty test
[[ x ]]; echo $?; [[ '' ]]; echo $?; [[ $nosuch ]]; echo $?; x='a b'; [[ $x ]]; echo $?

--- strings order by byte where bash agrees
[[ abc < abd ]]; echo $?; [[ b > a ]]; echo $?; [[ 2 > 10 ]]; echo $?

--- integer operators
[[ 2 -lt 10 ]]; echo $?; [[ 10 -le 10 ]]; echo $?; [[ 3 -gt 4 ]]; echo $?
[[ 4 -ge 5 ]]; echo $?; [[ 5 -eq 5 ]]; echo $?; [[ 5 -ne 5 ]]; echo $?

--- each operand of an integer test is arithmetic
i=5; [[ i -eq 5 ]] && echo 1; [[ 1+1 -eq 2 ]] && echo 2; [[ 0x10 -eq 16 ]] && echo 3
[[ x -eq 0 ]] && echo 4

--- not and parentheses
[[ ! a == b ]]; echo $?; [[ ! a ]]; echo $?; [[ ( '' || b ) && '' ]]; echo $?

--- and binds tighter than or
[[ a || b && '' ]]; echo $?; [[ '' && b || c ]]; echo $?

--- the right side of and is not evaluated when the left decides
[[ '' && $(echo ran >&2) ]] 2>&1; [[ a || $(echo ran >&2) ]] 2>&1; echo done

--- newlines may stand between tokens
[[ a == a &&
   b == b ]] && echo yes

--- file tests
[[ -e / && -d / && ! -f / ]]; echo $?; [[ -e /nonexistent ]]; echo $?
[[ -r / && -x / ]]; echo $?; [[ -s /etc/passwd ]]; echo $?; [[ -h /nonexistent ]]; echo $?

--- file comparisons
[[ / -ef / ]]; echo $?; [[ / -nt /nonexistent ]]; echo $?; [[ /nonexistent -ot / ]]; echo $?

--- an option test
[[ -o errexit ]]; echo $?; set -e; [[ -o errexit ]]; echo $?

--- a variable test
x=1; [[ -v x ]]; echo $?; [[ -v nosuch ]]; echo $?

--- a regex matches and its quoted parts are literal
[[ foo =~ ^f(o+)$ ]]; echo $?; [[ abc =~ "b." ]]; echo $?; [[ a.c =~ a"."c ]]; echo $?
re='a+'; [[ xaay =~ $re ]]; echo $?

--- a regex may hold groups with blanks and bars, and bars outside them
[[ "a b" =~ (a b) ]]; echo $?; [[ foo =~ ^(bar|foo)$ ]]; echo $?; [[ foo =~ fo|x ]]; echo $?

--- a conditional is a command in every list position
[[ a ]] && echo 1; ! [[ a ]] || echo 2; [[ a ]] | cat; if [[ a ]]; then echo 3; fi

--- errexit sees a false conditional
set -e; [[ a == b ]] || echo tested; [[ a == b ]]; echo not reached

--- [[ -v ]] of what is no name is false
[[ -v 'a b' ]]; echo $?; [[ -v 1a ]]; echo $?

--- [[ -v ]] of signs, numbers and the empty text (#499)
for x in '' @ '*' '?' '$' - '!' '#' _ % ' ' . = '~' '^' + : 0 1 1a '#a' '${a}' a=b; do [[ -v $x ]]; echo "$x $?"; done
set -- x y; for x in @ '*' 1 2 3 '1[1]' '@[2]' '*[1]'; do [[ -v $x ]]; echo "$x $?"; done

--- [[ -v ]] of an element, and of brackets that do not close (#499)
a=(1 2); s=x; for x in 'a[' 'a[1' 'a[]' 'a[1]' 'a[9]' 'a[1]x' 'a[1][1]' 'a[@]' 's[0]' 's[1]' 's['; do [[ -v $x ]]; echo "$x $?"; done

--- [[ -v ]] of a hash's [@] is the key @, and of a number with blanks (#347)
declare -A h=([k]=v) g=([@]=1 [*]=2); for x in 'h[@]' 'h[*]' 'g[@]' 'g[*]' 'h[k]'; do [[ -v $x ]]; echo "$x $?"; done
set -- x; for x in ' 1' '1 ' ' 1 ' +1 01 $'\t1\n' 2 ' 2' 0x1 1x ' ' '- 1' '+ 1'; do [[ -v $x ]]; echo "$x $?"; done
