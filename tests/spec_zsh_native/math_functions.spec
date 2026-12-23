# zsh's user math functions (#444): `functions -M`, and `name(args)` wherever
# arithmetic is read.

--- defining and listing
functions -M; functions -M f; functions -M g 1 2 h; functions -Ms s 1 1 sf; functions -M v 2; functions -M z 0 -1; functions -Ms t; functions -M

--- written over, taken away, matched
functions -M a; functions -M ab 1 1; functions -M b 0 0 c; functions -M a 2; functions -Mm 'a*'; echo $?; functions +M b nosuch; echo $?; functions +Mm 'ab*'; echo $?; functions -M a

--- counts, names and options that are wrong
functions -M f x; echo $?; functions -M f 1 x; echo $?; functions -M f 2 1; echo $?; functions -M f -1; echo $?; functions -M f 1 2 h e; echo $?; functions -M 1f; echo $?; functions -M f-g; echo $?; functions -Ms f 0 1; echo $?; functions -Ms f 1 2; echo $?; functions -M -t f; echo $?; functions -M

--- a call, wherever arithmetic is
functions -M dbl 1 1; dbl() { (( $1 * 2 )) }; echo $((dbl(3) + dbl(dbl(1)))); (( x = dbl(2.5) )); echo $x; let 'y = dbl(4)'; echo $y; for ((i=0; i<dbl(1); i++)); do echo $i; done; integer n; n='dbl(9)'; echo $n; s=abcdef; echo ${s: dbl(1)}; a=(p q r); echo ${a[dbl(1)]}; v='dbl(8)'; echo $((v))

--- the arguments
functions -M f; f() { echo "[$*][$0][$#]"; ((4)) }; (( f(1.5, 2**3, 7/2, 1e10 ,a=3) )); echo $a; (( f( ) )); (( f(1,) )); (( f((1,2),3) )); set -- p q; (( f(1) )); echo $* $?

--- a string argument
functions -Ms f; f() { echo "[$1][$#]"; ((4)) }; echo $((f( a (b) c, d ))); echo $((f())); echo $((f( )))

--- what a call answers
functions -M f; f() { :; }; echo $((5)) $((f(9))); f() { return 3 }; echo $((f())) $?; f() { ((7)); integer q=2; }; echo $((f())); f() { ((1.5)); false }; echo $((f() + 1)); f() { ((7)); return 2; }; echo $((f())) $?

--- a call is a value in an expression
functions -M f; f() { ((4)) }; echo $((-f() ** 2)) $((!f())) $((f() ? 1 : 2)) $((f()*f()+f())) $(( (f()) )); f=9; echo $((f + f()))

--- not called in the operand that is skipped, not even to find it unknown
functions -M f 0 0; f() { ((n++)) }; n=1; echo $((0 && f(1))) $((1 || f())) $((1 ? 2 : f(1,2))) $((0 && nosuch(1))) $n

--- recursion
functions -M fact; fact() { (( $1 <= 1 ? 1 : $1 * fact($1-1) )) }; echo $((fact(5))) $((fact(20)))

--- an unknown function
echo $((nof(1))); echo no

--- one that is only a shell function
nof() { ((4)) }; (( nof(1) )); echo $?; let 'nof(1)'; echo $?

--- one whose shell function is missing
functions -M f 0 1 g; f() { ((4)) }; echo $((f(1))); echo no

--- too few and too many arguments
functions -M f 1 2; f() { ((4)) }; (( f() )); (( f(1,2,3) )); echo $?

--- too many, in a word
functions -M f 1 2; f() { ((4)) }; echo $((f( 1, 2 ,3 ))); echo no

--- arguments that do not parse
functions -M f; f() { echo ran; ((4)) }; (( f(,1) )); (( f(1 2) )); (( f(1;2) )); (( f(1)(2) )); (( f (1) )); (( f(1)=3 )); (( f()++ )); echo $?

--- a failure inside the function
functions -M f; f() { echo $((1/0)); ((4)) }; echo $((f())); echo after

--- exit from inside it
functions -M f; f() { exit 4 }; trap 'echo bye $?' EXIT; eval 'echo $((f()))'; echo no

--- exit from inside it, in a subshell
functions -M f; f() { exit 4 }; x=$(echo a; echo $((f())); echo b); echo "$x $?"; (( 1 )); (echo $((f())); echo no); echo $?; exit 3

--- errexit inside it
functions -M f; f() { false; ((4)) }; set -e; echo $((f())); echo here

--- $? and $pipestatus are the caller's
functions -M f; f() { true | false; ((4)) }; false | true; echo $((f())) $pipestatus; x=$((f())); echo $?

--- output and commands of its own
functions -M f; f() { echo out; x=$(/bin/echo 5); (( x )) }; echo "$((f()))"; y=$(echo $((f()))); echo "<$y>"; y=$(/bin/echo $((f()))); echo "<$y>"

--- a subshell's functions and writes are its own
functions -M f; f() { ((y++)) }; y=1; x=$(echo $((f())); functions -M g; functions +M f; functions -M); echo $x $y; functions -M; (functions -M h; functions -M); functions -M

--- printf's operands, and only the subshell's variables
functions -M f; f() { ((y++)) }; y=1; x=$(printf %d 'f()'); echo $x $y; x=$(printf %d 'y=5'); echo $x $y; v='y=7'; x=$(printf '%s %d' a v); echo $x $y; printf '%d\n' 'f()'; echo $y

--- in a subscript's range
functions -M sub; sub() { (( $2 - $1 )) }; s=abcdef; a=(p q r s); echo ${s[1,sub(1,4)]} ${s[sub(1,3),(1,4)]} ${a[1,sub(1,4)]} ${s[(1,2),(4)]}; a[sub(1,3),(1,3)]=(X); echo $a
