# What zsh's `time` runs and reports (#511). TIMEFMT leaves the figures out: %J is
# the text of a process, and a pipeline has a line for each.

--- a line for every process of a pipeline
print a >f; { TIMEFMT='T %J'; time cat f | cat; print a | time cat | cat; time cat f | cat | cat; time (cat f) | cat } 2>&1

--- a builtin before a pipe is a process, and a last stage in the shell is none
{ TIMEFMT='T %J'; time print a | cat; time cat /dev/null | read x; time cat /dev/null | { cat; }; time cat /dev/null | (cat); time cat /dev/null | cat | while read x; do :; done } 2>&1

--- groups, functions and conditions as stages
{ TIMEFMT='T %J'; f() { cat; }; time f </dev/null | cat; time { cat /dev/null; } | cat; time cat /dev/null | f } 2>&1

--- each process has its own time
{ TIMEFMT='%*E'; time sleep 0.6 | sleep 0.1; time sleep 0.1 | sleep 0.6 } 2>&1 | while read t; do (( t > 0.5 )) && echo long || echo short; done

--- the text is written anew
print a >f; { TIMEFMT='T %J'; time cat <f >/dev/null; time a=1  cat   "f" 'f'  2>&1 >/dev/null; time (cat f;cat f); time (true) >g; time cat f|&cat; time cat <<<hi } 2>&1

--- a redirection alone runs $NULLCMD
print a >f; { TIMEFMT='T %J'; time >g </dev/null; time <f } 2>&1

--- behind a negation
{ TIMEFMT='T %J'; time ! cat /dev/null; echo $?; time ! cat /dev/null | cat; echo $?; ! time cat /dev/null; echo $? } 2>&1

--- what the name turns out to be decides
print a >f; { TIMEFMT='T %J'; c=cat; time $c f; c=read; time $c x <f; c=eval; time $c cat f; f() { cat f }; c=f; time $c } 2>&1

--- behind the precommand modifiers
print a >f; { TIMEFMT='T %J'; time noglob cat f; time - cat f; time builtin - cat f; time command cat f; time command -v cat; time builtin print a; time nocorrect cat f } 2>&1

--- a program that is not there
{ TIMEFMT='T %J'; time nosuch-program 2>/dev/null; echo $?; time cat /dev/null | nosuch-program; echo $? } 2>&1 | grep -v 'not found'

--- what is no job reports nothing
{ time { true; }; time eval true; time repeat 2 true; f() { true; }; time f; time : } 2>&1

--- a last stage whose program only expansion names
print a >f; { TIMEFMT='T %J'; c=cat; time true | $c f; time true | command cat f; time true | $nothing; time true | command nosuch-program 2>/dev/null; time false | >g } 2>&1

--- an anonymous function is no job
{ TIMEFMT='T %J'; time () { /usr/bin/true } a; time true | () { cat /dev/null } } 2>&1

--- a bad pattern in the last stage ends the report too
{ TIMEFMT='T %J'; time /bin/sleep .3 | [[ a == [a ]] } 2>&1 | grep T; echo on

--- also of a stage that was over before it [divergence: zsh prints the line of a stage that had ended when the last one failed, lesh none (#551)]
{ TIMEFMT='T %J'; time true | { /bin/sleep .3; [[ a == [a ]] } } 2>&1 | grep T; echo on
=== expect
on
