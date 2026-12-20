# octalzeroes off (#339) - the lesh preset, what a plain lesh starts in -
# against `zsh -f`: a leading zero does not make an arithmetic constant
# octal, in `$(( ))`, `(( ))`, `[[ -eq ]]`, an integer's value or a variable
# read as a number. `0x` is still hex. With the option on - the sh and bash
# presets, or `setopt octalzeroes` - `010` is eight, as tests/spec asserts.

--- a leading zero is decimal
echo $((010)) $((08)) $((0x10)) $((010 + 1)) $((-010)) $((00012)) $((0)) $((00))
(( 012 == 12 )) && echo twelve

--- a variable's leading zero is decimal too
x=010; echo $((x)) $((x + 1)); y=' 017'; echo $((y)); z=-010; echo $((z))

--- [[ -eq ]] and an integer read it the same way
[[ 010 -eq 10 ]] && echo ten; [[ x -eq 10 ]] || echo not; typeset -i n=010; echo $n

--- setopt octalzeroes makes it octal, unsetopt goes back
setopt octalzeroes; echo $((010)) $((017)) $((-010)); x=010; echo $((x))
[[ 010 -eq 8 ]] && echo eight; unsetopt octalzeroes; echo $((010)) $((x))
