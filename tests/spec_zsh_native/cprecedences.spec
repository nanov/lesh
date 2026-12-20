# cprecedences off (#340) - the lesh preset, what a plain lesh starts in -
# against `zsh -f`: arithmetic binds by zsh's own table, from tightest:
# unary, `<<` `>>`, `&`, `^`, `|`, `**`, `*` `/` `%`, `+` `-`, the
# comparisons, `==` `!=`, `&&`, `||`. With the option on - the sh and bash
# presets, or `setopt cprecedences` - the table is C's, as tests/spec asserts.

--- the shifts bind tighter than + and *
echo $((1 << 2 + 1)) $((1 + 2 << 1)) $((2 * 3 << 1)) $((1 << 2 * 2)) $((8 >> 1 & 3))

--- the bitwise operators bind tighter than arithmetic and comparison
echo $((5 & 3 + 1)) $((5 | 3 * 1)) $((5 ^ 3 - 1)) $((7 - 1 | 8 / 2)) $((1 + 2 & 3))
echo $((1 & 2 == 2)) $((3 & 1 == 1)) $((4 | 1 == 1)) $((1 < 2 & 3 > 2)) $((6 & 4 != 0))

--- among themselves the bitwise operators keep C's order
echo $((1 | 2 ^ 3)) $((6 & 3 | 8)) $((1 ^ 3 & 5)) $((1 | 2 & 3 ^ 4)) $((7 ^ 2 | 1 & 5))

--- ** binds looser than the bitwise operators, tighter than *
echo $((2 ** 3 | 1)) $((2 * 3 ** 2)) $((2 ** 3 ** 2)) $((-2 ** 2)) $((2 ** 1 << 2))

--- the levels C and zsh agree on
echo $((1 == 2 < 3)) $((3 > 2 == 1)) $((1 || 0 && 0)) $((0 && 1 || 1)) $((2 * 3 % 4))
echo $((1 ? 2 : 3)) $((x = 1 << 2 + 1)); echo $x; (( 1 << 2 + 1 == 5 )) && echo yes

--- setopt cprecedences switches to C's table, unsetopt back
setopt cprecedences; echo $((1 << 2 + 1)) $((1 & 2 == 2)) $((2 ** 3 | 1))
unsetopt cprecedences; echo $((1 << 2 + 1)) $((1 & 2 == 2)) $((2 ** 3 | 1))
