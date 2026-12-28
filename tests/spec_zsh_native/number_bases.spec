# The base an integer is shown in (#319), in the lesh preset against `zsh -f`. An
# integer with no base takes that of the last constant that names one, of those read
# in the same evaluation by the time it is written. It then keeps it, whatever is
# written, until it is unset or its type changes.

--- a constant with a base gives it to the integer the evaluation makes
( (( x = 0xff )); echo $x; typeset -p x; echo ${(t)x} )
( (( x = 0b101 )); echo $x; typeset -p x )
( (( x = 36#zz )); echo $x; typeset -p x )
( (( x = 1 )); echo ${(t)x}; typeset -p x; x=2+3; echo $x )
( (( x = 1 + 0xff )); echo $x; (( y = 0xff + 8#1 )); echo $y; (( z = 0xff + 1)); echo $z )
( (( x = [#8] 0xff )); echo $x; typeset -p x )

--- the last constant read before the write is the one that counts
( (( x = 0xff, y = x )); echo $y; typeset -p x y )
( (( y = 1, x = 0xff )); echo $x $y; typeset -p x y )
( (( x = 0xff + (y = 3) )); echo $x $y; typeset -p x y )
( (( x = (y = 0xff) + 1 )); echo $x $y; typeset -p x y )
(( x = 1 ? 2 : 0xff )); typeset -p x; (( y = 0 && 0xff )); typeset -p y

--- one in a subscript, in a value or from an earlier evaluation does not
a=(1 2); (( x = a[0x1] )); typeset -p x; s=0xff; (( y = s )); typeset -p y; : $(( 0x1 )); (( z = 3 )); typeset -p z; (( w = 0xff )); (( v = w )); typeset -p v

--- it stays through every later write
(( x = 0x1f )); x=9; echo $x; (( x++ )); echo $x; x+=5; echo $x; for x in 1 200; do echo $x; done; read x <<< 17; echo $x; printf -v x 18; echo $x; f() { (( x = 8#7 )) }; f; echo $x; : ${x::=33}; echo $x; integer x=3; echo $x

--- unset and another type drop it
(( x = 0x1f )); unset x; (( x = 31 )); typeset -p x; (( y = 0x1f )); typeset -F y; typeset +F y; typeset -i y; typeset -p y

--- typeset -i N gives one, 10 too, and only that changes it
( typeset -i 16 x=255; echo $x; typeset -p x )
( typeset -i16 x=255; typeset -i 8 x; echo $x; typeset -p x )
( typeset -i16 x=255; typeset -i 10 x; echo $x; typeset -p x )
( typeset -i10 x=255; echo $x; typeset -p x; x=0xff; echo $x )
( typeset -i 2 x=-5; echo $x; typeset -p x )
( typeset -i 16 x=-255; echo $x; echo $((x)) ${#x} $x[1,3] )

--- typeset -i 1 and 37 are refused
(typeset -i 1 x=255); echo $?; (typeset -i 37 x=255); echo $?

--- a scalar and an element have none
( x=5; (( x = 0x1f )); echo $x; typeset -p x; echo ${(t)x} )
( a=(1 2); (( a[1] = 0xff )); echo $a; typeset -p a )
( typeset -A h; (( h[k] = 0xff )); echo $h[k]; typeset -p h )

--- [#N] gives it only to a variable the write makes, and [##N] without the prefix
( (( [#16] x = 255 )); echo $x; typeset -p x )
( (( [##16] x = 255 )); echo $x; typeset -p x )
( integer x; (( x = [#16] 255 )); echo $x; typeset -p x )

--- cbases and octalzeroes decide how it is shown, at any time
( setopt octalzeroes; (( x = 010 )); echo $x; typeset -p x )
( setopt octalzeroes cbases; (( x = 010 )); echo $x; typeset -p x )
( setopt cbases; (( x = 0xff )); echo $x; typeset -p x )
( (( x = 0xff )); setopt cbases; echo $x; typeset -p x )
(( x = 0xff )); f() { setopt localoptions cbases; echo $x }; f; echo $x

--- a local has its own
( (( x = 0xff )); f() { local x; x=3; echo $x; typeset -p x }; f; echo $x )
( (( x = 0xff )); f() { local -i x; x=3; echo $x; typeset -p x }; f; echo $x )
( f() { local -i x; (( x = 0xff )); echo $x; typeset -p x }; f; echo ${x-unset} )

--- let, for (( and what a child sees
( let x=0xff; echo $x; typeset -p x )
( for (( i = 0x0; i < 3; i++ )); do echo $i; done; typeset -p i )
( for (( i = 0; i < 0x3; i++ )); do echo $i; done; typeset -p i )
( export X; (( X = 0xff )); /usr/bin/env | grep ^X= )
( typeset -ix16 X=255; /usr/bin/env | grep ^X= )

--- a subshell keeps it and leaves the shell's alone
(( x = 0xff )); echo $(x=16; echo $x; unset x; (( x = 8#7 )); echo $x); echo $x; ( x=1; echo $x )
