# A `[` nothing closes is text (POSIX 2.13.1), where zsh calls it a bad pattern
# (#511); and a last stage of assignments has a status of its own.

--- case and a trim
case a in [a) echo y;; *) echo n;; esac; v=ab; echo "${v#[a}" "${v%b[}"; v='[ab'; echo "${v%b[}"

--- an assignment as the last stage
false | x=5; echo $?; false | $nothing; echo $?

--- an assignment in the background
x=5 & wait; echo $?
