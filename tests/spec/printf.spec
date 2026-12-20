# printf (#299), built in, against dash byte for byte. Where lesh is not dash -
# `\e`, `\E` and `-v` - the cases are in tests/spec_zsh/printf.spec instead.
# Bytes a pipe cannot carry as text (NUL, and anything past ASCII) go through
# `od -An -c`, which is the same program on both sides.

--- plain text, escapes and %%
printf 'a\tb\\c\n'; printf '%%\n'; printf '%d%%\n' 50; printf '%%%s%%\n' x

--- an unknown escape prints its backslash, and \c is not an escape in the format
printf 'q\qz\"x\n'; printf 'a\cb\n'; printf 'foo\'; echo

--- octal escapes in the format take one to three digits
printf '\101\0101\1010\n' | od -An -c

--- the format is reused until the arguments are consumed
printf '%s-%s\n' 1 2 3; printf '[%s]' a b c; echo

--- a format with no conversions is printed once whatever the arguments
printf 'none\n' a b c

--- an empty format prints nothing and succeeds
printf ''; echo "st=$?"; printf '' a b; echo "st=$?"

--- missing arguments are empty strings and zeros
printf '%s|%d|%x|%f|%b|\n'

--- a missing %c argument is a NUL byte
printf '%c|%c' '' | od -An -c

--- %c takes the first byte only
printf '%c%c|%5c|%-3c|\n' hello world a b

--- strings with width and precision, both directions
printf '%.3s|%5s|%-5s|%5.2s|%.0s|\n' abcdef ab ab abc gone

--- a star width and precision each take an argument
printf '%*d|%-*d|%.*d|%*s|\n' 5 1 4 2 3 7 -4 x

--- a star argument that is not a number
printf '%*s|\n' abc a; echo "st=$?"

--- integer flags
printf '%+d|% d|%05d|%-5d|%0-5d|%-+5d|\n' 3 3 3 3 3 3

--- octal and hex conversions with and without the alternate form
printf '%o %x %X %#o %#x %#X %#5.3x\n' 8 255 255 8 255 255 10

--- octal and hex arguments, signs and leading blanks
printf '%d\n' 0x1f 0X1F 010 -0x10 +3 ' 12' '	 -5'

--- a negative operand to an unsigned conversion wraps as C does
printf '%u %o %x\n' -1 -1 -1

--- the 'c and "c forms give a character's value
printf '%d %d %x %o\n' "'A" '"B' "'a" "'0"; printf '%d\n' "'"

--- a character's value is its first byte
printf '%d\n' "'é"

--- an invalid number still prints, with status 1
printf 'x%dy\n' abc; echo "st=$?"

--- a number with trailing characters prints what was read
printf '%d|%d|%d|%d\n' 12abc '12 ' 08 0x; echo "st=$?"

--- an invalid number does not stop the other arguments
printf '%d\n' 1 x 3; echo "st=$?"

--- a sign with no digits is not a number
printf '%d\n' - +; echo "st=$?"

--- an empty argument is zero without complaint
printf '%d|%u|%f\n' '' '' ''; echo "st=$?"

--- out of range clamps and fails
printf '%d\n' 99999999999999999999 -99999999999999999999; echo "st=$?"
printf '%u\n' 18446744073709551615 18446744073709551616; echo "st=$?"

--- the edges of the signed range
printf '%d\n' 9223372036854775807 -9223372036854775808 0x8000000000000000; echo "st=$?"

--- floating point conversions
printf '%f %e %g %E %G %F\n' 1.5 1.5 1.5 1.5 1.5 1.5
printf '%10.4f|%-10.2e|%G|%g\n' 3.14159 31415.9 1e-10 123456789

--- floating point from hex, a character and garbage
printf '%.2f %.1f\n' 0x1p3 "'a"; printf '%f\n' abc 1x; echo "st=$?"

--- a floating point overflow
printf '%e\n' 1e400; echo "st=$?"

--- %b expands escapes in its argument
printf '%b\n' 'a\tb\\c' 'q\qz' 'x\0101' '\101' '\01234'

--- %b leaves a trailing backslash and \x alone
printf '%b|' 'a\' 'b\\' '\x41'; echo

--- %b octal and NUL bytes
printf '%b|' '\0' '\00' '\000' '\0000' '\08' '\18' | od -An -c

--- %b takes width, precision and flags
printf '%5b|%-5b|%.2b|%05b|\n' ab cd efg hi

--- \c in %b ends all output, the rest of the format and every argument
printf '%s %b %s\n' a 'b\cc' d e f; echo "st=$?"

--- \c at the start of %b prints nothing
printf '%b' '\c'; echo after

--- \c keeps the status a bad number earned before it
printf '%d %b\n' x 'y\cz'; echo " st=$?"

--- an invalid directive stops with status 2 after what came before
printf 'ab%zcd'; echo " st=$?"

--- length modifiers are invalid directives
printf '%ld\n' 5; echo "st=$?"

--- positional arguments are invalid directives
printf '%2$s %1$s\n' a b; echo "st=$?"

--- a lone % at the end is a missing format character
printf 'a%'; echo " st=$?"
printf '%5'; echo " st=$?"

--- a refused directive is not fatal to the shell
printf '%z'; echo reached

--- no format is a usage error
printf; echo "st=$?"

--- options: -- ends them, a lone - is the format
printf -- '%s\n' a; printf -- --; echo; printf -; echo

--- an unknown option is refused
printf -x; echo "st=$?"
printf '-%s\n' a; echo "st=$?"

--- an argument that looks like an option is an argument
printf '%s\n' -v -x --

--- output interleaves with echo through the same buffer
printf a; echo b; printf 'c\n'

--- in a pipeline and a command substitution
printf '%s\n' a b c | cat; x=$(printf '%s-' 1 2 3); echo "$x"

--- trailing newlines of a substitution are stripped
printf '%s\n' "$(printf '\n\n')x"

--- the positional parameters
set -- a 'b c' ''; printf '[%s]' "$@"; echo

--- a closed standard output is an I/O error
printf '%s\n' a >&-; echo "st=$?"

# A refusal writes nothing of the conversion (#380). glibc's fprintf streamed two
# gigabytes of blanks before reporting the overflow, and the runner holding them
# was killed; every output here is counted rather than captured, so a regression
# is a wrong number or a timeout, never an unbounded read.
--- a width past INT_MAX is refused
printf '%*s\n' 2147483648 x >/dev/null; echo "st=$?"
n=$(printf 'a%*s\n' 2147483648 x | wc -c); echo "bytes=$((n))"

--- a negative width that cannot be negated, and a precision past INT_MAX, are refused
n=$(printf '%*s\n' -2147483648 x | wc -c); echo "bytes=$((n))"
n=$(printf '%+.2147483647d\n' 5 | wc -c); echo "bytes=$((n))"
