# Where a stage of a pipeline runs behind zsh's precommand modifiers and `time`
# (#510): by the command they stand before, so `echo a | noglob read x` sets x as
# `echo a | read x` does. TIMEFMT is set where a report is compared; a report for
# more than one process is in time_reports.spec.
# Where $pipestatus is printed, a stage in front of one that does not read writes
# nothing: whether it meets a closed pipe is chance, in zsh too.

--- noglob, -, nocorrect and builtin before read
print a | noglob read x; echo "[$x] $?" $pipestatus; print b | - read x; echo "[$x] $?" $pipestatus
print c | nocorrect read x; echo "[$x] $?"; print d | builtin read x; echo "[$x] $?"

--- several of them, in any order
print a | noglob - read x; echo "[$x]"; print b | - noglob read x; echo "[$x]"; print c | noglob noglob read x; echo "[$x]"
print d | nocorrect noglob read x; echo "[$x]"; print e | builtin noglob read x; echo "[$x]"; print f | - builtin read x; echo "[$x]"
print g | builtin - read x; echo "[$x]"; print h | - - read x; echo "[$x]"

--- before eval, print -v and a function
print a | noglob eval 'read x'; echo "[$x]"; print a | - eval 'read y'; echo "[$y]"; print a | noglob print -v z hi; echo "[$z]"
f() { read v; echo "f $v" }; print a | noglob f; echo "[$v]"; print b | - f; echo "[$v]"

--- noglob keeps the words of the stage, and - does not
touch a b; print a | noglob print *; print a | - noglob print *; print a | - print *; print a | noglob cat - *; echo $?

--- the first and the middle stage are processes
noglob read x </dev/null | cat; echo "[$x]"; print a | noglob read x | cat; echo "[$x]"; print a | - read y | cat; echo "[$y]" $pipestatus

--- print -v there assigns nothing
print -v x hi | cat; echo "[$x]"; print a | noglob print -v x hi | cat; echo "[$x]"; y=$(print -v x hi); echo "[$x][$y]"

--- an external command is a process
print a | noglob /bin/cat; print a | - /bin/cat; echo $? $pipestatus

--- a function named like the modifier is called
noglob() { echo "N $@" }; print a | noglob read x; echo "[$x]"; print a | - noglob read x; echo "[$x]"
: ;-() { echo "D $@" }; print a | - read x; echo "[$x]"

--- a redirection on the stage
print b >i; print a | noglob read x <i; echo "[$x]"; print a | noglob print hi >o; cat o; : | - read x <nofile; echo "$?" $pipestatus

--- pipefail, a negation, a list and a condition
setopt pipefail; false | noglob read x; echo $? $pipestatus; ! print a | noglob read x; echo "[$x] $?"
print b | - read x && echo "yes $x"; if print c | noglob read x; then echo "then $x"; fi

--- in the background, a subshell and a command substitution
print a | noglob read x & wait; echo "[$x]"; ( print a | noglob read x; echo "in $x" ); echo "[$x]"
y=$(print a | - read x; echo "in $x"); echo "$y [$x]"

--- command runs a program, and its -v is the builtin
print a | command cat; print a | command read x; echo "[$x] $?"; print a | command -v read; print a | noglob command cat

--- exec as the last stage replaces the shell
( print a | exec cat; echo after ); ( print a | noglob exec cat; echo after ); ( print a | - exec cat; echo after ); echo $?

# --- time ---------------------------------------------------------------------------

--- time before a builtin, a function and a group sets what they set, and reports nothing
print a | time read x; echo "[$x] $?" $pipestatus; print b | time noglob read x; echo "[$x]"; print c | time - read x; echo "[$x]"
f() { read v; echo "f $v" }; print d | time f; echo "[$v]"; print e | time noglob f; print f | time - f
print g | time { read x; }; echo "[$x]"; print h | time while read x; do y=$x; done; echo "[$y]"; print i | time ! read x; echo "[$x] $?"

--- time reports a program
{ TIMEFMT='T %J'; print a | time cat; print a | time noglob cat; print a | time command cat; print a | time exec cat } 2>&1

--- time reports a program at the end of what it times
{ TIMEFMT='T %J'; f() { cat; }; print a | time cat; x=$(print b | time cat); echo $x; print a | time f; print a | time { cat; } } 2>&1

--- what follows it in the pipeline is timed with it, and has no status of its own
{ TIMEFMT=; print a | time cat | cat; echo $? $pipestatus; print a | time cat | read x; echo "[$x]" $pipestatus; print a | cat | time cat; echo $pipestatus } 2>/dev/null

--- a second time is the program
print a | time time read x 2>/dev/null; echo "[$x]"; time print a | time read x 2>/dev/null; echo "[$x]"

--- a bare time before a pipe
{ TIMEFMT='T %J'; time | cat; echo $? $pipestatus; : | time | cat; echo $? $pipestatus } 2>&1

--- behind a redirection, and quoted it is the program
{ TIMEFMT='T %J'; print a | >o time cat; cat o; print a | >o time read x; echo "[$x]" } 2>&1; print a | \time -p cat 2>/dev/null

--- the text of a function
h() { print a | time cat | cat; print a | - noglob read x; }; functions h

# --- the other presets --------------------------------------------------------------

--- under emulate zsh -c and csh
emulate zsh -c 'print a | noglob read x; print b | time read y'; echo "[$x][$y]"; emulate csh -c 'print c | - read x'; echo "[$x]"
