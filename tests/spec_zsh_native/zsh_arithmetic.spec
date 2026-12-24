# zsh's arithmetic - the zsharithmetic option, on in the lesh preset -
# against `zsh -f`: floating point, the float and integer builtins, `let`,
# zsh's constants and output bases, `^^`, `**`, character codes, a variable
# whose value is an expression, and zsh's error messages. The sh and bash
# presets keep C's integer reading; tests/spec_bash/arithmetic.spec holds that.

--- floating-point constants and operators
echo $((1.5)) $((1.5 + 2)) $((3.0 / 2)) $((7 / 2)) $((7 / 2.)) $((1e3)) $((2.5e-1))
echo $((0.1 + 0.2)) $((10.0 % 3)) $((-1.5)) $((1. / 3))

--- division and comparison mix the two kinds
echo $((5 / 2.0 * 2)) $((1.5 < 2)) $((2 == 2.0)) $((1.5 && 0)) $((! 0.0))

--- Inf and NaN
echo $((1.0 / 0)) $((-1.0 / 0)) $((Inf)) $((-Inf + 1)) $((NaN)) $((nan == nan))

--- float and integer builtins
float f=3.25; integer n=7; echo $f $n; f=f*2; n=n/2; echo $f $n
typeset -F 3 g=2; typeset -E 4 e=1234.5; echo $g $e

--- typeset -F and -E print their forms
typeset -F x=1.5 y; typeset -E z=10; typeset -p x y z

--- an integer variable keeps the integer part
integer i; (( i = 7.9 )); echo $i $(( i = 2.5 * 3 ))

--- a name arithmetic creates takes the value's type
(( q = 1.5 )); (( r = 3 )); echo ${(t)q} ${(t)r} $q $r

--- the power operator
echo $((2 ** 10)) $((2 ** -1)) $((2.0 ** 0.5)) $((-2 ** 2)) $((3 ** 0))

--- logical xor and the logical compound assignments
echo $((1 ^^ 0)) $((1 ^^ 1)) $((0 ^^ 0))
a=1; (( a &&= 0 )); b=0; (( b ||= 5 )); c=1; (( c ^^= 1 )); echo $a $b $c

--- constants in other bases
echo $((0x1f)) $((0b101)) $((16#ff)) $((2#1010)) $((36#z)) $((1_000_000)) $((0x_ff))

--- output bases
echo $(( [#16] 255 )) $(( [##16] 255 )) $(( [#2] 5 )) $(( [#8] -8 ))
echo $(( [#_] 1234567 )) $(( [#16_4] 65535 ))
setopt cbases; echo $(( [#16] 255 )); setopt octalzeroes; echo $(( [#8] 8 ))

--- character codes
echo $(( #a )) $(( ##A )) $(( ##\n )) $(( ##^A )) $(( ##\\ ))
s=hello; echo $(( #s ))

--- a value that is not a number is read as an expression
x=1+2; y=x*2; echo $((x)) $((y)) $((y + 1))
z=3.5; echo $((z * 2))

--- a recursive value is refused
r=r+1; echo $((r)); echo after

--- the comma operator and empty arithmetic
echo $((1, 2, 3)) $(( )) $(( x = 4, x * 2 ))

--- let
let 'x = 3' 'y = x * 2'; echo $? $x $y
let 0; echo $?
let 'z = 1.5 * 2'; echo $z

--- (( )) status
(( 0 )); echo $?; (( 1.5 )); echo $?; (( 0.0 )); echo $?

--- forcefloat
setopt forcefloat; echo $((1 / 2)) $((3)); i=4; echo $((i / 8))

--- division by zero
echo $((1 / 0)); echo after

--- modulo by zero
(( 5 % 0 )); echo $?

--- errors are zsh's
echo $((1 +)); echo $((2 + * 3)); echo $(( (1 )); echo $(( 1 ? 2 ))

--- an operator where an operand was expected
echo $(( 3 4 ))

--- nounset in arithmetic
( set -o nounset; echo $(( nosuch + 1 )); echo never ); echo $?

--- array elements
a=(1 2 3); echo $(( a[2] * 10 )); (( a[3] += 4 )); echo ${a[3]}; (( a[1]++ )); echo $a

--- arithmetic in a subscript and a substring
x=hello; i=1; echo ${x:i+1:2} ${x[i*2]}

--- overflow wraps
echo $(( 9223372036854775807 + 1 )) $(( -9223372036854775807 - 2 ))

--- effects happen once when an integer expression turns out to need floats
i=1; (( i++, j = i * 1.5 )); echo $i $j
x=5; (( x += 1, y = 2 ** -1 )); echo $x $y
i=3; echo $(( i++ + 0.5 )) $i
a=(1 2); i=0; (( i++, a[2] += 5 )); echo $i $a
f=1.5; i=0; (( i++, f++ )); echo $i $f
i=0; (( i++, i++, i++, i++, i++, i++, i++, i++, i++, i++ )); echo $i
k=0; (( k++, k = k + 0.5 )); echo $k
export e=1; (( e++, z = 1. )); echo $e $(printenv e)

--- a value that names itself twice ends at the recursion limit, wherever it is read (#481)
for x in x+x 'x+=x' 'x+=(0||x)' 'x?x:x' 'x&&x||x' '(x)*(x)' '1/0+x+x'; do (( x )); echo $?; let x; echo $?; (echo $((x)); echo no); echo $?; (a=(1 2); echo ${a[x]}; echo no); echo $?; done

--- a chain of names is 254 deep
for ((i = 0; i < 254; i++)); do typeset "x$i=x$((i + 1))"; done; x254=5; echo $((x0)); x254=x255 x255=5; (echo $((x0))); x255=x256; echo $((x0)); echo no
