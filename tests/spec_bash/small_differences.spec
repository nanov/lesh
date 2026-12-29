# What #511 changed for zsh, and bash has its own way.

--- time runs what it stands before
TIMEFORMAT=; time x=1; echo "$? $x"; time (( 0 )); echo $?; time [[ a == b ]]; echo $?; time { y=1; }; echo $y

--- an assignment as the last stage has a status
false | x=5; echo "$? ${PIPESTATUS[*]}"; (exit 3) | $nothing; echo "$? ${PIPESTATUS[*]}"

--- an assignment in the background
x=5 & wait; echo $?; echo a | x=5 & wait; echo $?

--- an open bracket is text
[[ '[a' == [a ]]; echo $?; case '[a' in [a) echo y;; esac; v='[ab'; echo "${v#[a}" "${v/[a/x}"

--- $# before a - or a ? is the number of arguments (#534)
set -- a b c; echo $#-$1 "$#-$1-$3" "$#?" ${#}-$1 $(( $#-1 ))
