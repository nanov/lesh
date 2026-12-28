# zsh's precommand modifiers where the parser cannot see them, more than one at a
# time, and with nothing behind them (#511). See stage_modifiers.spec for pipelines.

--- a noglob from a parameter, quoted, and beside others
touch ab; c=noglob; $c print a* [a; "noglob" print a*; no'glob' print a*; \noglob print a*; $c $c print a*; $c - print a*; - $c print a*; builtin $c print a*; noglob $c print a*

--- the words of an array, and of one that is not split
touch ab; c=(noglob print); $c a*; c='noglob print'; $c a*; echo $?

--- it keeps every word behind it, values among them
touch ab; c=noglob; a=(x 'a*'); $c print $a a*(N) {a,b}*; $c [ a* = 'a*' ]; echo $?; $c export v=a*; echo $v

--- a function of that name is called
touch ab; noglob() { echo F $@ }; c=noglob; $c print a*; 'noglob' a*; noglob a*

--- in a pipeline
touch ab; c=noglob; print x | $c read y; echo $y; print 'a*' | $c cat - | cat; $c print a* | cat

--- command names a program, so what is behind it is no modifier
touch ab; command noglob print a* 2>/dev/null; echo $?; c=noglob; command $c print 2>/dev/null; echo $?

--- a modifier alone
false; noglob; echo $?; false; -; echo $?; noglob noglob; echo $?; noglob -; echo $?; - noglob; echo $?; builtin -; echo $?; builtin noglob; echo $?; c=noglob; $c; echo $?; c=; noglob $c; echo $?

--- with an assignment before it
x=1 noglob; echo "$? [$x]"; false | noglob; echo $? $pipestatus; noglob | cat; echo $? $pipestatus; - | cat; echo $? $pipestatus

--- with a redirection and no command
noglob >f; echo no
: ; - >f; echo no
c=noglob; $c >f; echo no

--- builtin lets go before a -
f() { echo F; }; builtin builtin - f; builtin - f; print a | builtin builtin - cat; c=builtin; $c - f
f() { read x; }; print a | builtin builtin - f; echo $x

--- builtin exec ends the shell
( builtin exec nosuch-program 2>/dev/null; echo no ); echo $?; ( builtin builtin exec nosuch-program 2>/dev/null; echo no ); echo $?
print a | builtin exec nosuch-program 2>/dev/null; echo no

--- command command is the program
command command -v cat; command command exit 4; echo $?

--- a pattern that is the name of the command
print a | - *.none; echo no
: ; - *.none; echo no
: ; - [a; echo no
print a | - ( read x ); echo no
: ; builtin - [a; echo no

--- a pattern behind the name fails an external command alone
print a | - cat *.none; echo on; : ; builtin - cat [a; echo on; - command cat [a; echo on; '' *.none; echo on

--- nocorrect does not come before a reserved word
eval 'nocorrect time true'; echo $?; eval 'nocorrect if true; then :; fi'; echo $?; eval 'nocorrect { echo a }'; echo $?; eval 'nocorrect repeat 2 echo a'; echo $?; eval 'print a | nocorrect time read x'; echo $?
nocorrect echo a; nocorrect x=1; echo $x; nocorrect noglob print a*; nocorrect export y=2; echo $y; nocorrect "echo" b

--- builtin and command alone
false; builtin; echo $?; false; command; echo $?; builtin >f; echo no
command >f; echo no
x=1 noglob >f; echo "$? [$x]"; noglob >f | cat; echo $? $pipestatus; command </dev/null | x=1; echo $? $pipestatus; x=$(noglob >f); echo $?

--- in a substitution
x=$(-); echo $?; x=$(- echo a); echo $x; x=$(- /bin/echo b); echo $x; x=$(noglob); echo $?

--- command - names a program
command -; echo $?; - command -; echo $?

--- more than one noglob, literal and not
touch ab; c=noglob; $c noglob print a*; "noglob" $c noglob print a*; $c - noglob print a*; "noglob" noglob; echo $?

--- a group behind one is a word [divergence: zsh reads `x=(1 2)` as one word where no assignment can stand; lesh's lexer reads an array assignment there]
noglob x=(1 2) 2>/dev/null; echo $?; noglob export v=(a*) 2>/dev/null; echo no
=== expect [status: 1]
127
