# The arithmetic command `(( ))` and the arithmetic `for (( ; ; ))` (#347), in
# the lesh preset, against `zsh -f`. W02jobs' and W03jobparameters' %prep loop
# with `for (( i = 0; i < ${1:-1}; ++i ))`.
#
# Not here: an expression the evaluator refuses. Both shells carry on at
# status 2, and their diagnostics differ.

# --- (( )) ----------------------------------------------------------------------

--- the status is the value's truth
(( 2 )); echo $?; (( 0 )); echo $?; (( 1 - 1 )); echo $?; ((  )); echo $?

--- the expression assigns
i=7; (( i++ )); echo $i; (( j = i * 2 )); echo $j; ((i==8)) && echo eq

--- the expression expands first
n=3; (( $n + ${m:-2} == 5 )) && echo five; (( $(echo 4) > 3 )) && echo sub

--- it is a command anywhere a command is
if (( 1 )); then echo then; fi; while (( k < 2 )); do (( k++ )); done; echo $k
(( 1 )) && (( 0 )) || echo or; ! (( 0 )) && echo negated

--- parens that do not close as one are a subshell in a subshell
((echo a); echo b); ((exit 2); exit 0); echo $?

--- nested parens inside the arithmetic
(( (1 + 2) * (3 + 4) == 21 )) && echo nested

# --- for (( ; ; )) --------------------------------------------------------------

--- the three clauses
for (( i = 0; i < 3; ++i )); do echo $i; done

--- with no blanks and a newline before do
for ((i=0;i<2;i++))
do echo $i; done

--- the test may use an expansion
set -- 2; for (( i = 0; i < ${1:-1}; ++i )); do echo i$i; done

--- a brace group is a body
for ((i=0; i<2; i++)) { echo $i }

--- the short form
for ((i=0; i<2; i++)) echo short$i

--- empty clauses loop until a break
for ((;;)); do (( n++ >= 2 )) && break; done; echo $n

--- break and continue
for ((i=0; i<5; i++)); do (( i == 1 )) && continue; (( i == 3 )) && break; echo $i; done

--- a loop that never runs is status 0
false; for ((i=5; i<3; i++)); do :; done; echo $?

--- the loop variable is the shell's
for ((i=0; i<3; i++)); do :; done; echo $i
