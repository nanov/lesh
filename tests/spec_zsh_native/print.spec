# print and printf in the lesh preset - zsh's readings - against `zsh -f`. The
# options' finer cases: -R, -m, -o/-O/-i, -D, -c/-C/-a, -x/-X, -v and -f, and
# printf's zsh extensions (`%N$`, `%q`, `%n`, `\c` and `\x` in the format,
# arithmetic operands). tests/spec_zsh/print.spec has the basic option set and
# the escapes; zsh's own B03print scores the rest.

--- -R takes only -n and -e after it
print -R -n a -r b; echo '|'; print -R -e 'a\tb' -x; print -R -nx a; print -R -- -- a
print -R - a; print -R -en x; echo; print -rR '\t'; print -Rn -- -x; echo

--- -R stops -f and -v being options
print -R -f '%s\n' a; print -R -v x a

--- -m keeps what the pattern matches, and needs a pattern
print -m '[0-9]' one 2 three 4; print -l -m 'a*' ab xa ac; print -m 'a*'; echo "st=$?"
print -m 2>/dev/null; echo "st=$?"

--- -o -O and -i sort in byte order, zsh's under LC_ALL=C
(LC_ALL=C; print -o foo bar Baz; print -io a B c; print -O 10 9 b A a; print -on b a; echo)
(LC_ALL=C; print -o 1 -l)

--- -D abbreviates HOME
HOME=/tmp/home; print -D /tmp/home /tmp/home/x /x/tmp/home /tmp/homey; print -rD '/tmp/home/\t'

--- -c fills $COLUMNS down, -a across
COLUMNS=20 print -c aaaa bbbbbbbb c d e f g h
COLUMNS=20 print -ac aaaa bbbbbbbb c d e f g h
COLUMNS=0 print -c a b; COLUMNS=10 print -c aaaaaaaaaaaaaaaa b

--- -C sets the columns
print -C3 a b c d e f g h; print -aC3 a b c d e f g h; print -C3 -l a b c
print -C2 -N a b c | tr '\0' Z; echo; print -C2 -n a b c; echo '|'; print -C 2 '' b c
print -c; print -C 3; echo end

--- -C refuses a bad count
print -C 0 a 2>/dev/null; echo "st=$?"; print -C 2x a 2>/dev/null; echo "st=$?"
print -C 2>/dev/null; echo "st=$?"

--- -x expands leading tabs and -X every tab
print -X4 a$'\t'b $'\t'c | tr ' ' .; print -x4 $'\t'a $'\t'c | tr ' ' .
print -X4 -l ab$'\t'b $'\tc' | tr ' ' .; print -X4 -N ab$'\t'b $'\tc' | tr ' \0' .Z; echo
foo=$'one\ttwo\n\tone\ttwo\n\t\tone\t\ttwo'; print -x4 $foo | tr '\t ' T.; print -X4 $foo | tr '\t ' T.

--- -x and -X refuse a stop that is not positive, and do nothing beside -f and -c
print -X0 a 2>/dev/null; echo "st=$?"; print -x -1 a 2>/dev/null; echo "st=$?"
print -x 4 -f '\t%s\n' a | tr '\t' T; print -c -X 4 a$'\t'b c | tr '\t' T

--- -v assigns without the terminator
print -v x once more; echo "[$x]"; print -v x -l a b; echo "[$x]"; print -v x -n a; echo "[$x]"
print -v x -l; echo "[$x]"
print -v 2>/dev/null; echo "st=$?"

--- -v with -f assigns one element per pass to an array
typeset -a foo; print -f '%2$d %4s' -v foo one 1 two 2 three 3; print -l $foo; print ${(t)foo}
typeset -a foo; print -f '%s' -v foo string; print ${(t)foo} $foo
typeset -a foo; printf -v foo '%s|' a b; print -l $foo; unset foo; printf -v foo '%s|' a b; print $foo

--- -f reads the format as printf does and ignores -l, -n and -r
print -f 'arg: %b\n' -C2 '\x41' '\x42'; print -lf '%s' a b; echo; print -rf '\t%s|%b\n' 'a\tb' 'c\td' | tr '\t' T
print -f '%s\n' -- -x; print -Pf '%s|%%\n' '%%'; print -f 'x%sy\n'; print -m -f 'f %s.\n' z a b
print -f 2>/dev/null; echo "st=$?"

--- printf's options are -v and --, and any other word is the format
printf -; printf - -; printf -- -; printf -- --; printf -x -v foo; printf -vx -v y z; echo
printf -- 2>/dev/null; echo "st=$?"; printf -v 2>/dev/null; echo "st=$?"; printf -v foo 2>/dev/null; echo "st=$?"

--- numbers are arithmetic
printf '%d|' 123.45 1+2 '1<<3' 0x10 010 '' "'A"; echo; printf '%i|%x|%u|%o\n' 2.9 -1 -1 8
printf '%g %g\n' 123.45 678 90.1; printf '%f|%e\n' 1+1 abc

--- a bad expression prints 0 and fails with 1
printf '%d\n' 3a 2>/dev/null; echo "st=$?"; printf '%s %d\n' a 1+ b 2 2>/dev/null; echo "st=$?"

--- infinity constants come before variables
nan=0 inf=1 Infinity=2; printf '%.1f\n' -inf Infinity Inf nan NaN -Inf -0.0

--- explicit argument numbers
printf '%2$s %1$d\n' 1 2; printf '%3$.*1$d\n' 4 0 3; printf '%2$d%1$d\n' 1 2 3 4
printf '%1$*2$d' 1 2 3 4 5 6 7 8 9 10; echo .; printf '%1$0+.3d\n' 3
printf '%2$s %s %3$s\n' Morning Good World; printf '%*1$.*d\n' 1 2; print -f '%*.*1$d\n' 1 2 3
printf '%1$s %s|\n' a b c; printf '%s %s %1$s|\n' a b c d e; printf '%*1$.*d|\n' 5 2 3 4
printf '%1$'"'+- #-08.5dx\n" 123

--- an argument number past the arguments ends the command with 1
printf '%12$s' 1 2 3 2>/dev/null; echo "st=$?"; printf '%2$s\n' 1 2 3 2>/dev/null; echo "st=$?"
printf '%*0$d' 2>/dev/null; echo "st=$?"; printf '%*2$d|\n' 5 2 3 4 2>/dev/null; echo "st=$?"

--- a star with no argument is no width
printf '%*d|\n'; printf '%.*d|\n'; printf '%*d|\n' 3

--- invalid directives fail with 1
printf '%z' 2>/dev/null; echo "st=$?"; printf 'a%' 2>/dev/null; echo " st=$?"
printf '%5%' 2>/dev/null; echo "st=$?"; printf '%0$s' 2>/dev/null; echo "st=$?"
printf '%1$' a 2>/dev/null; echo "st=$?"; printf '%lld' 1 2>/dev/null; echo "st=$?"

--- one length modifier is ignored
printf '%ld|%hd|%Lf|%lx|%ls\n' 1 2 3 15 a

--- %q quotes as (q) does
printf '%q|' '=a=b \ c!' '' 'a~b' '~a' 'x=' $'\t' $'a\nb' $'\x7f' $'\x01'; echo
printf '%5q|%5.2q|\n' 'a b' abc

--- %n counts this pass's bytes
printf '%.10e%n\n' 1 count >/dev/null; echo $count; printf '%5b%n\n' abc count >/dev/null; echo $count
printf '%d%n' 123 val val val >/dev/null; echo $val; printf '%s%n|' ab x; echo $x

--- \c in the format ends all output
printf '1 2!\c3 4'; echo .; printf '%s %b!\c%s %s' 1 2 3 4; echo .
printf '%s %b!\c%s %s' '1\c' '2\n\c' 3 4; echo .; printf '%b %b\n' 1 2 3 '4\c' 5; echo .

--- \x and \u in the format are bytes, not directives
printf '\x25s|\x41é\n' arg; printf '%x\n' "'"$(printf '\xf0')

--- %b reads echo's escapes
printf '%b|' '\0123' '\101' '\x41' '\q' 'é'; echo; printf '%s!%5b!\n' abc

--- simple widths and flags, formatted without the C library
for f in '%5s|' '%-5s|' '%.2s|' '%5.2s|' '%010s|' '%05d|' '%-5d|' '%5d|' '%-05d|' '%5i|'; do
  printf "$f" abc 2>/dev/null; printf "$f" 42; printf "$f" -42; printf "$f" ''; printf "$f"; echo
done

--- print -P's operands are one text for the attributes (#486)
TERM=xterm-256color; print -P '%F{yellow}a' '%Bb%bc%f' | od -An -c | tr -d ' \n'

--- the unsigned conversions take 64 bits (#471)
printf '%u\n' 18446744073709551615 9223372036854775808 0xffffffffffffffff -1 010 1+1 0; echo $?
printf '%x %o %X|%22u|%-22u|%022u\n' 18446744073709551615 18446744073709551615 9223372036854775808 18446744073709551615 18446744073709551615 9223372036854775808
print -f '%u\n' 18446744073709551615
