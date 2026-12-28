# A last stage that runs nothing in the shell leaves no status (#511): $? is the
# stage's before it, and $pipestatus has no element for it. The stage before it
# writes nothing, since zsh leaves to chance whether it meets a closed pipe.

--- an assignment
false | x=5; echo "$? [$x]" $pipestatus; (exit 3) | x=5; echo $? $pipestatus; true | (exit 5) | x=5; echo $? $pipestatus; (exit 5) | true | x=5; echo $? $pipestatus
false | x=(1 2); echo "$? $x" $pipestatus; (sleep .1; exit 3) | x=5; echo $?; true | x=5; echo $? $pipestatus

--- a command that expands to nothing, and a modifier alone
(exit 3) | $nothing; echo $? $pipestatus; (exit 3) | noglob; echo $? $pipestatus; (exit 3) | -; echo $? $pipestatus

--- a command substitution has one
true | x=$(exit 4); echo $? $pipestatus; (exit 3) | x=$(true); echo $? $pipestatus; (exit 3) | x=$(exit 4); echo $? $pipestatus

--- so has a redirection, a group and a builtin
(exit 3) | x=5 >f; echo $? $pipestatus; (exit 3) | { x=5; }; echo $? $pipestatus; (exit 3) | (x=5); echo $? $pipestatus; (exit 3) | eval x=5; echo $? $pipestatus; f() { x=5; }; (exit 3) | f; echo $? $pipestatus; (exit 3) | (( 1 )); echo $? $pipestatus

--- what follows sees it
false | x=5 && echo no || echo yes; ! false | x=5; echo $? $pipestatus; x=$(false | y=5); echo $?; (false | y=5); echo $?; f() { false | y=5; }; f; echo $?
setopt errexit; false | x=5; echo no

--- pipefail
setopt pipefail; (exit 3) | x=5; echo $? $pipestatus; (exit 3) | x=$(true); echo $? $pipestatus

--- not as the first stage
false; x=5 | cat; echo $? $pipestatus; false; x=5; echo $? $pipestatus

--- an anonymous function is what its body is
false | true; () { x=1 }; echo $pipestatus; false | true; () { : }; echo $pipestatus; false | true; () { x=1 } a; echo $pipestatus

--- a command without a word takes no &
eval 'x=5 & echo no'; echo $?; eval 'print a | x=5 & wait'; echo $?; eval 'x=(a) &'; echo $?; eval '>f &'; echo $?; eval 'true && x=5 &'; echo $?; eval '{ x=5 & }'; echo $?; eval 'x=5 &!'; echo $?
{ x=5 } & wait; echo $?; x=5 true & wait; echo $?; x=5 | cat & wait; echo $?; print a | (( 1 )) & wait; echo $?

--- coproc begins a command and is no stage
eval 'print a | coproc cat'; echo $?; eval '! coproc cat'; echo $?; eval 'coproc coproc cat'; echo $?; eval 'coproc ! cat'; echo $?; true && coproc cat; echo $?

--- exec, builtin and command alone run nothing either
(exit 3) | exec; echo $? $pipestatus; (exit 3) | builtin; echo $? $pipestatus; (exit 3) | command; echo $? $pipestatus

--- a builtin that is not one [divergence: zsh leaves no status, `3 3`; lesh the builtin's]
(exit 3) | builtin nosuch 2>/dev/null; echo $? $pipestatus
=== expect
1 3 1
