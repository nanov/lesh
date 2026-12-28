# zsh 5.9 does not run what it calls a simple command behind `time`, and answers 0;
# but on lines 2, 34, 66, ... of a text it does run it. lesh always does (#511).

--- an assignment runs [divergence: whether zsh runs it depends on the number of its line]
time x=1; echo "$? [$x]"; time x=$(exit 4); echo $?
=== expect
0 [1]
4

--- a loop of (( )) runs [divergence: whether zsh runs it depends on the number of its line]
n=0; time for i in 1 2 3; do (( n++ )); done; echo $n; time { (( n++ )) }; echo $n
=== expect
3
4

--- (( )) and [[ ]] answer with their own status [divergence: whether zsh runs them depends on the number of their line]
time (( 0 )); echo $? $pipestatus; time [[ a == b ]]; echo $?; time (( 1 )); echo $?
=== expect
1 1
1
0

--- a word, a redirection, an array, a negation and a pipe are not simple
time x=(a b); echo "$? $x"; time a[2]=(c); echo $a; time { y=1; : }; echo "[$y]"; time { z=1 } >f; echo "[$z]"; time ! w=1; echo "$? [$w]"; time () { v=1 } a; echo "[$v]"
