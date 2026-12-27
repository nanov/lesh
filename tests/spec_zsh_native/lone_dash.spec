# A lone `-` ends the options of a builtin that has any, as `--` does (#347).

--- a lone - ends the options
x=1 y=1; unset - x; echo "[$x]"; unset -v - y; echo "[$y]"
f() { :; }; unset -f - f; whence -w f
print l1 | { read - a; print $a }; print l1 | { read -r - a; print $a }
set -- 1 2 3; shift - 1; print $#; shift -; print $#
export - e=1; print $e; typeset -p - e
alias q=echo; alias - q; unalias - q; alias - q || print none
umask - 022; umask -; pwd - >/dev/null && print pwd
bindkey - '^A' up-line-or-history; bindkey - '^A'

--- - is taken once, and not after --
unset - - x 2>/dev/null || print refused

--- the value of an option may be -
print l1-l2 | { read -d - a; print $a }; print l1-l2 | { read -d - - a; print $a }

--- whence, type, which, where, command -v
whence - echo; whence -w - echo; type - echo; which - echo; command -v - echo

--- functions, unfunction, disable, enable, hash, emulate, dirs, zmodload
f() { :; }; typeset -f - f; unfunction - f; whence -w f
disable - echo; whence -w echo; enable - echo; whence -w echo
emulate - ksh; emulate; emulate zsh
dirs - /usr; dirs | grep -c /usr
zmodload - zsh/datetime; print $?

--- a builtin without options has - as its operand
f() { return - 3 }; f 2>/dev/null; print $?
wait - 2>/dev/null; print $?
cd /; cd /usr; cd - >/dev/null; pwd

--- exec - gives the command a login shell's name, builtin - lets go
(exec - /bin/sh -c 'echo $0'); (exec -a zz - /bin/sh -c 'echo $0')
echo() { print mine }; builtin - echo a; builtin echo a
