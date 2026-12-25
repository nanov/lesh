# What an abandoned command leaves undone, and the options and conditions that
# abandon it (#319). Against `zsh -f`.

--- an abort skips the EXIT trap of -c
trap 'echo bye' EXIT; readonly r=1; r=2; echo no

--- the EXIT trap of standard input runs after one [stdin]
trap 'echo bye' EXIT; readonly r=1; r=2; echo no

--- TRAPEXIT is skipped too, zshexit is not
TRAPEXIT() { echo bye }; zshexit() { echo hook }; readonly r=1; r=2; echo no

--- an abort skips the EXIT trap of every kind of child
readonly r=1
( trap 'echo bye' EXIT; r=2; echo no ); echo $?
x=$(trap 'echo bye' EXIT; r=2; echo no); echo "$? [$x]"
x=$(/bin/echo first; trap 'echo bye' EXIT; r=2; echo no); echo "$? [$x]"
{ trap 'echo bye' EXIT; r=2; echo no } | cat
{ trap 'echo bye' EXIT; r=2; echo no } & wait $!; echo $?
cat <(trap 'echo bye' EXIT; r=2; echo no)

--- an eval contains the abort, and the trap runs at the end
( trap 'echo bye' EXIT; eval 'readonly r=1; r=2'; echo in $? ); echo $?

--- ${x?word} is an exit and runs the trap
trap 'echo bye' EXIT; echo ${x?gone}; echo no

--- set cannot change the options that state a fact
for o in monitor interactive shinstdin singlecommand; do eval "set -o $o; echo no" 2>&1; echo $?; done
for o in m i t; do eval "set -$o; echo no" 2>&1; echo $?; done
set +m; echo $?; set +o monitor; echo $?; set -o nomonitor; echo $?
eval '( set -m; echo no )' 2>&1; echo $?

--- set -o nolog is histnofunctions
set -o nolog; [[ -o nolog ]]; echo $?; [[ -o histnofunctions ]]; echo $?; [[ -o log ]]; echo $?
set -o log; [[ -o histnofunctions ]]; echo $?; set +o log; [[ -o histnofunctions ]]; echo $?

--- an unknown condition abandons the script with status 2
echo before; [[ -f ]] || echo or; echo more

--- in an if, a function and a subshell
( if [[ -q a ]]; then echo y; else echo n; fi; echo more ); echo $?
( f() { [[ -f ]]; echo in }; f; echo more ); echo $?
( [[ ! -q a ]]; echo more ); echo $?

--- eval contains an unknown condition
eval '[[ -f ]]; echo no'; echo $?; eval '[[ a -foo b ]]'; echo $?; eval '[[ - ]]'; echo $?; echo more

--- a lone dash is no condition, and an operand it is
for c in - '- || a = a' '! -' '- a' 'a b' 'a -foo' 'a - b'; do
  eval "echo no; [[ $c ]]" 2>&1; echo $?
done
[[ -n - ]]; echo $?; [[ - = - ]]; echo $?; [[ '-' ]]; echo $?; x=-; [[ $x ]]; echo $?

--- getopts writes a readonly OPTIND and OPTARG
readonly OPTIND OPTARG; f() { getopts a:b n; echo $? $n $OPTIND $OPTARG }
f -a x -b; f -a x -b; f -a x -b; typeset -p OPTARG

--- a match makes MBEGIN and MEND integers
[[ abc =~ b ]]; echo $MBEGIN $MEND ${(t)MBEGIN} ${(t)MEND} ${(t)MATCH}
unset MBEGIN MEND; setopt extendedglob; [[ xabc = (#m)x* ]]; echo $MBEGIN $MEND ${(t)MBEGIN}

--- under ksharrays a match counts from 0
setopt ksharrays extendedglob
[[ abcabc =~ (b)(c)(x)? ]]; echo $MBEGIN $MEND ${mbegin[*]} ${mend[*]}
[[ xabc = x(#b)(a)* ]]; echo ${mbegin[*]} ${mend[*]}
case abc in (#m)a*) echo $MBEGIN $MEND;; esac

--- an empty replacement still sets what the match recorded
setopt extendedglob; x=abcabc; echo ${x/(#m)c/} $MBEGIN $MEND; echo ${x//(#b)(b)/} $mbegin $match

--- set -x shows =~ as the regex module's test, its pattern as written
{ set -x; [[ abc =~ ^a ]]; [[ abc =~ $HOME ]]; set +x } 2>&1 | sed 's/^[^>]*>//'

--- typeset -U on one side of a pair deduplicates the other
path=(/a /b /a); typeset -U PATH; echo $path $PATH
typeset -T FOO foo; typeset -U FOO; echo $#foo; foo=(a a b); echo $FOO; FOO=x:x; echo $foo

--- typeset -U said again deduplicates again
typeset -U path; PATH=/a:/b:/a; echo $path; typeset -U path; echo $path $PATH

--- an element unset in a -U array is the only empty one
typeset -U a; a=(x y z); unset 'a[1]'; echo "${(@qq)a}" $#a; unset 'a[2]'; echo "${(@qq)a}" $#a

--- an empty scalar that is tied is one empty element
FOO=; typeset -T FOO foo; echo $#foo; typeset -T NEW new; echo $#new

--- ${x:?} says what ${x?} says
( x=; echo ${x:?} ) 2>&1 | sed 's/^[a-z]*://'; ( echo ${x?} ) 2>&1 | sed 's/^[a-z]*://'

--- the status of an exit in a loop's condition is the shell's
( while exit 3; do :; done ); echo $?; ( until exit 4; do :; done ); echo $?
( while : ${x?no}; do :; done ) 2>/dev/null; echo $?

--- nothing in the word runs after it failed
{ ( echo ${x?no}$(echo ran >&2) ) 2>&1; ( set -u; echo $x$(echo ran >&2) ) 2>&1; ( y=${x:?no}$(echo ran >&2) ) 2>&1; ( : "${x?no}`echo ran >&2`" ) 2>&1; echo end } | sed -E 's/^(zsh|lesh)://'
