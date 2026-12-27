# posixidentifiers and posixbuiltins in zsh (#347).

--- posix options: flags with posixidentifiers
setopt posixidentifiers
(( number = 3 )); print ${(t)number} ${number}; x=abc; print ${#x} ${(U)x}

--- posix options: wait for no job
setopt posixbuiltins; wait %%; echo $?; sleep 0.01 & wait; wait %%; echo $?
