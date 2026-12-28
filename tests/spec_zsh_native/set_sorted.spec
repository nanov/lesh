# zsh's `set -s` and `set +s` (#319): the operands sorted.

--- set -s sorts the operands as strings, set +s downwards
p() { print -rl -- "$@" }; set -s 10 9 B a b A z 'x y' ''; p "$@"; set +s 10 9 B a b A z 'x y' ''; p "$@"

--- it sorts what the call gives and nothing else
set -- c b a; set -s; echo $@ $?; set +s; echo $@; set -s d c; echo $@; set -s --; echo $#; set -- b a; set -s -; echo $#

--- it stands with other letters
set -es c a; echo $@; [[ -o errexit ]]; echo $?; set -s +e b a; echo $@; [[ -o errexit ]] || echo off; set -ss b a; echo $@; set -s -- c a b; echo $@

--- with -A it sorts what the array is given
set -s -A x b a c; echo $x; set +sA x a c b; echo $x; set -A x b a c; set -s +A x z y; echo $x; set -As x b a; echo $s; set -A x -s; echo $x

--- it is no option
set -s b a; [[ -o shinstdin ]]; echo $?; f() { set -s b a; echo $@ }; f x; echo $@
