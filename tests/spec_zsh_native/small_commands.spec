# Positional loop names, `?` in arithmetic, pathdirs, and $_ after an anonymous
# function (#347).

--- a loop's name may be a positional parameter
for 1 in a b; do print $1; done; f() { for 1 2 in $@; do print "$1-$2"; done; print $#; }; f a b c d
for 3 in x; do print $3 $#; done; argv=(a b); for 1; print -rl -- $1 && print

--- ? is the last status in arithmetic
(exit 3); repeat "$?" echo x;  (exit 2); repeat '?' echo y; (exit 4); print $(( ? + 1 )) $(( 1 ? 2 : 3 ))

--- pathdirs looks for dir/cmd below $path
mkdir -p t/s; print 'print sourced' > t/s/lib; print -l '#!/bin/sh' 'echo lower' > t/s/fm; chmod +x t/s/fm
s/fm; setopt pathdirs; path=($PWD/t $path); s/fm; whence s/fm | sed 's:.*/t/:t/:'; . s/lib; source s/lib; ./s/fm; t/s/fm; command s/fm
unsetopt pathdirs; s/fm

--- $_ after an anonymous function is its last argument
: One; function { : Two; echo $_; print -l $argv; } $_ Three; print -l $_ Four; : One; () { : Two; echo $_; }; print -l "$_" Four

--- exec of a function or a builtin 1
(
$TESTEE -fc 'cat() { echo F $1; }; (exec cat x; echo no); echo $?'
echo "= $?"
$TESTEE -fc 'f() { echo F $1; return 3; }; (exec f x; echo no); echo $?'
echo "= $?"
$TESTEE -fc '(exec echo hi; echo no)'
echo "= $?"
$TESTEE -fc '(exec true; echo no); echo $?'
echo "= $?"
$TESTEE -fc 'f() { echo $0 $#; }; (setopt posixbuiltins; exec f a) 2>&1; echo $?'
echo "= $?"
$TESTEE -fc 'f() { :; }; trap '\''echo bye'\'' EXIT; exec f'
echo "= $?"
$TESTEE -fc 'f() { echo f; }; (exec -c f; echo no); echo $?'
echo "= $?"
$TESTEE -fc 'f() { echo f; }; (exec >&2 f; echo no) 2>&1; echo $?'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- exec of a function or a builtin 2
(
$TESTEE -fc 'f() { echo f; }; (A=1 exec f; echo no); echo $?'
echo "= $?"
$TESTEE -fc 'f() { exit 4; }; (exec f); echo $?'
echo "= $?"
$TESTEE -fc 'f() { echo f; }; x=$(exec f; echo no); echo $x'
echo "= $?"
$TESTEE -fc 'f() { echo f; }; exec f | cat'
echo "= $?"
$TESTEE -fc 'f() { cat; }; echo hi | exec f; echo $?'
echo "= $?"
$TESTEE -fc 'f() { return 0; }; zshexit() { echo ze; }; exec f'
echo "= $?"
$TESTEE -fc 'exec [ a = a ]'
echo "= $?"
$TESTEE -fc '(exec nosuchcmd; echo no) 2>/dev/null; echo $?'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- exec of a builtin 1
(
$TESTEE -fc 'trap '\''echo bye'\'' EXIT; exec eval '\''echo a; echo b'\''; echo no'
echo "= $?"
$TESTEE -fc '(exec print a; echo no); echo $?'
echo "= $?"
$TESTEE -fc 'exec true; echo no'
echo "= $?"
$TESTEE -fc '(exec . /dev/null; echo no); echo $?'
echo "= $?"
$TESTEE -fc '(exec false); echo $?'
echo "= $?"
$TESTEE -fc '(exec exit 3); echo $?'
echo "= $?"
$TESTEE -fc '(exec return 3); echo $?'
echo "= $?"
$TESTEE -fc '(exec shift 9); echo $?'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- exec of a builtin 2
(
$TESTEE -fc 'f() { echo $FOO; /usr/bin/env | grep FOO; }; FOO=1 exec f'
echo "= $?"
$TESTEE -fc 'exec builtin echo hi; echo no'
echo "= $?"
$TESTEE -fc 'exec command echo hi; echo no'
echo "= $?"
$TESTEE -fc 'echo() { print F; }; exec echo hi'
echo "= $?"
$TESTEE -fc 'echo() { print F; }; exec builtin echo hi'
echo "= $?"
$TESTEE -fc 'echo() { print F; }; exec command echo hi'
echo "= $?"
$TESTEE -fc 'disable print; (exec print hi) ; echo $?'
echo "= $?"
$TESTEE -fc 'exec '\''if'\'' 2>/dev/null; echo $?'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- exec of a builtin 3
(
$TESTEE -fc 'f() { print -r - "$@"; }; exec f "a b" '\''$x'\'' "it'\''s" '\'''\'''
echo "= $?"
$TESTEE -fc 'exec test 1 = 2'
echo "= $?"
$TESTEE -fc 'f() { trap '\''echo in'\'' EXIT; echo f; }; exec f; echo no'
echo "= $?"
$TESTEE -fc 'f() { exec 3>&1; echo x >&3; }; exec f'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'
