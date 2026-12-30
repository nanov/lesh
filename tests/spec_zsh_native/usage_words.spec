# Oils gaps in the zsh preset (#467): grammar, prefix assignments, read.

--- empty bodies, stray semicolons and redirections before a compound command
while false; do done; for i in 1 2; do done; echo "$i $?"
if ; then ; echo a; fi; ; { ; echo b; }
>out for i in 1 2; do echo $i; done
<out while read x; do echo "[$x]"; done
rm out

--- a word a loop or a case cannot take is a parse error
eval 'for - in a; do echo $a; done'; echo $?
eval 'A=b for i in 1; do echo $i; done'; echo $?
eval 'case a in a) b) echo x;; esac'; echo $?

--- a prefix assignment is in a function's environment and gone after a special builtin
f() { /usr/bin/printenv A; }
A=1; A=2 f; A=3 eval 'echo $A'; A=4 :; echo $A
A=5 B=$A /usr/bin/printenv B; A=6 A=7 true; echo $A
export E=1; g() { unset E; }; E=2 g; /usr/bin/printenv E

--- += before a command
A=1; A+=2 /usr/bin/printenv A; echo $A
typeset -i n=3; n+=4 /usr/bin/printenv n; echo $n

--- read trims the last name as zsh does
p() { print -r -- "[$1][$2]"; }
print -r ' a b\  ' | { read; p "$REPLY"; }
print -r 'a:b:' | { IFS=: read x y; p $x $y; }
print -r 'a:b:' | { IFS=: read -A q; print $#q; }
print -r 'a b c' | { read 'x?prompt ' y; p $x $y; }
print -r 'a\b c' | { IFS='\ ' read x y; p $x $y; }
read -t x <<< 'a b'; p $x

--- unset of an array element leaves an empty one
a=(x y z); unset 'a[2]'; echo $#a "<$a[2]>"

--- $_ is the last word of the command before
f() { echo "in $_"; : z; }
echo a b; echo "[$_]"; f q; echo "[$_]"; x=1; echo "[$_]"; mkdir d; cd $_ && echo ${PWD:t}

--- a function takes a special builtin's name
eval() { echo "mine $1"; }; export() { echo no; }
eval A=1; export A=2; echo "[$A]"

--- getopts keeps OPTIND on its word, and the name and OPTARG at the end
set -- -ab -c arg rest
while getopts abc: o; do echo "$o $OPTIND [$OPTARG]"; done
echo "$? $o $OPTIND [$OPTARG]"; shift $((OPTIND-1)); echo $1

--- $RANDOM, $SECONDS and $OSTYPE answer without being set
a=$(echo $RANDOM); b=$(echo $RANDOM); [[ $a == $b && $a == <-> ]] && echo unseeded
RANDOM=7; a=$(echo $RANDOM); b=$RANDOM; [[ $a == $b && $b != $RANDOM && $b == <-> ]] && echo random
SECONDS=100; (SECONDS=1); f() { local SECONDS=5; echo $SECONDS; }; f; echo $((SECONDS < 160))
typeset -F 2 SECONDS; [[ $SECONDS == 1<->.<-> ]] && echo decimals
[[ -n $OSTYPE && $status == 0 ]] && echo ${(t)RANDOM}; unset SECONDS; echo "[$SECONDS]"

--- test -v and operators standing as operands
typeset -A h=(k v); a=(x y); s=1; K=k
for w in s nosuch 'h[$K]' 'h[z]' 'a[2]' 'a[3]' '1'; do test -v $w; echo -n "$? "; done; echo
[ -z -a -a ]; echo $?; [ a -a ]; echo $?; [ -t word ]; echo $?; [ '' -eq 0 ]; echo $?

--- a hash, a character and a whole array in arithmetic
typeset -A h=(k 4); (( h[k]++, h[0] = 7 )); echo $h[k] $h[0] $(( h[k] + h[no] )); s=42; echo $(( s[1] )); a=(9); echo $(( a + 1 ))

--- braces beside a name, a tilde and a padded range
a=A; echo {$a,b}_{c,d} $a{_x,b} {01..003}; HOME=/h; echo ~{/src,}

--- N>&file, a null command in a pipeline and read into a position
{ echo a; echo b >&2; } 3>&f.$$ | cat; cat f.$$; <f.$$ | tr b c; set -- 1; read 2 <f.$$; echo "$# $2"; rm f.$$

--- $! before any job
echo "[$!]"; wait $! 2>/dev/null; echo $?

--- $_ is empty in a compound command and after it (#471)
: foo; ( echo "[$_]" ); echo "[$_]"; : foo; ( : a ); echo "[$_]"; : foo; { echo "[$_]"; : b; }; echo "[$_]"
: foo; for x in 1 2; do echo "[$_]"; done; : foo; case x in x) echo "[$_]";; esac; : foo; if [[ a = a ]]; then echo "[$_]"; fi
: foo; repeat 1 echo "[$_]"; : foo; { echo "[$_]"; } | cat; : foo; case $_ in foo) echo y;; *) echo n;; esac
: foo; [[ a = a ]]; echo "[$_]"; : foo; (( 1 )); echo "[$_]"; : foo; echo $(echo "[$_]")
: foo; () { echo "[$_]"; } a b; : foo; () { echo "[$_]"; }
