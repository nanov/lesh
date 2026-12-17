# printf (#299) where lesh deliberately is not dash, against zsh: `\e` and
# `-v VAR`. dash prints `\e` as written and has no options at all. The POSIX
# floor is tests/spec/printf.spec, against dash.

--- \e is ESC in the format
printf '\e[1m|\e|' | od -An -c

--- \e is ESC in %b
printf '%b|%5b|' '\e[0m' '\e' | od -An -c

--- \E is ESC as well [divergence: bash's reading; zsh and dash print `\E` as written]
printf '\E[0m|%b' '\E' | tr '\033' @; echo
=== expect
@[0m|@

--- -v assigns the whole output, format reuse and all
printf -v x '%s-%s\n' a b c; printf '[%s]' "$x"; echo

--- -v writes nothing to standard output
out=$(printf -v x '%s' hello); echo "[$out] [$x]"

--- -v takes -- before the format
printf -v x -- '%s' a; echo "st=$? [$x]"

--- -v assigns what came before a \c
printf -v x '%b%s' 'a\cb' c; echo "st=$? [$x]"

--- -v of a number is a number
printf -v n '%d' 0x10; echo $((n + 1))

--- -v keeps an escape
printf -v x '\e'; printf '%s' "$x" | od -An -c

--- -v assigns an exported variable in place
export x=old; printf -v x new; sh -c 'echo "$x"'

--- -v clustered with its name [divergence: bash's reading; zsh takes `-vx` as the format]
printf -vx 'y'; echo "st=$? [$x]"
=== expect
st=0 [y]
