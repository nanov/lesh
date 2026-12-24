# A word that begins with a pattern's group: `ls (a|b)*` (#347).

--- an argument, a loop's word, an element
touch yes no 'a b'; print (y|z)*; print (y|n)*; print ((y|z)*|no); for i in (y|n)*; do print $i; done; for i ( (y|n)* ) print $i
a=( (y|z)* no ); print $a; b=((y|n)*); print $b; [ -e (y|z)* ] && echo 1; FOO=1 ls (y|z)*; ls >out (y|z)*; cat out
alias l='print (y|z)*'; eval l; print ('a b'|x); print -l (a*b|no)(.)

--- an anonymous function's arguments
touch yes no; () { echo $1 } (y|z)*
(echo here)
() { echo $* } some (y|z)*
() { echo empty };(echo here)

--- subshells, definitions and case lists keep their parentheses
touch yes no; (print sub); if (true) print x; echo () { print x; }; echo; a b () { print $0; }; a; b
case yes in (y|z)*) print m;; esac; case yes in (yes|no)) print n;; esac; true && (print sub2)

--- a group alone is a qualifier list
touch yes; print (yes); print next

--- which may be empty
x=( '' ); print $^x(N); print end
