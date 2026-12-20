# Arithmetic under the bash preset: zsh's reading - floating point,
# `#c`, `[#16]` and `^^` - is the zsharithmetic
# option, off here, so bash's integer arithmetic is unchanged. Diagnostics go
# to /dev/null: the wording is lesh's, and only the refusal is compared.

--- integers, bases and the C operators
echo $((7 / 2)) $((2 ** 10)) $((16#ff)) $((2#101)) $((0x1f)) $((010)) $((1, 2))
echo $((5 % 3)) $((1 << 4)) $((-7 / 2)) $((3 > 2 && 1)) $((x = 4, x * 2))

--- a float constant is an error
(echo $((1.5))) 2>/dev/null || echo refused

--- zsh-only operators are refused
(echo $((1 ^^ 0))) 2>/dev/null || echo refused
(echo $(( [#16] 255 ))) 2>/dev/null || echo refused

--- let and (( ))
let 'a = 2 * 3' 'b = a + 1'; echo $? $a $b; let 0; echo $?
(( 0 )); echo $?; (( 5 )); echo $?

--- division by zero
(echo $((1 / 0))) 2>/dev/null || echo refused
