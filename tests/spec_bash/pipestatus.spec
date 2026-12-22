# $PIPESTATUS (#421) under the bash preset, against bash: every stage's
# status of the last pipeline. bash records after every simple command
# (assignments alone too), every `(( ))` and `[[ ]]` (after a `!`), every
# `( )` and every pipeline, and no compound command of its own. lesh's
# lastpipe is off here, as bash's is without shopt.

# --- stages ------------------------------------------------------------------------

--- every stage, in order
true | false | (exit 3); echo ${PIPESTATUS[@]}
/usr/bin/true | /usr/bin/false | sh -c 'exit 4'; echo ${PIPESTATUS[@]}

--- a command alone is a pipeline of one
true | false; (exit 5); echo ${PIPESTATUS[@]}; /usr/bin/false; echo ${PIPESTATUS[@]}

--- a signalled stage is 128 plus the signal
sh -c 'kill -9 $$' | true; echo ${PIPESTATUS[@]}

--- an early reader leaves the writer killed by SIGPIPE
yes | head -1 >/dev/null; echo ${PIPESTATUS[@]}

--- the bang records the stages before it inverts
! true | false; echo $? ${PIPESTATUS[@]}; ! false; echo $? ${PIPESTATUS[@]}

--- (( )) and [[ ]] are recorded after the bang
! ((0)); echo ${PIPESTATUS[@]}; ! [[ a == b ]]; echo ${PIPESTATUS[@]}; ! (exit 3); echo ${PIPESTATUS[@]}

--- pipefail changes the status, not the array
set -o pipefail; true | false | true; echo $? ${PIPESTATUS[@]}

--- more stages than eight
true | true | true | true | true | true | true | true | true | (exit 9); echo ${PIPESTATUS[@]}

--- the last stage is a subshell, as without lastpipe
echo a | read x; echo ${PIPESTATUS[@]}; true | x=1; echo ${PIPESTATUS[@]}

# --- every simple command -------------------------------------------------------------

--- assignments alone are recorded
false | false; x=1; echo ${PIPESTATUS[@]}
false | false; x=$(true | (exit 4)); echo ${PIPESTATUS[@]}
false | false; x=1 y=$(exit 3); echo ${PIPESTATUS[@]}

--- so are (( )) and [[ ]]
false | false; ((0)); echo ${PIPESTATUS[@]}; false | false; ((1)); echo ${PIPESTATUS[@]}
false | false; [[ a == b ]]; echo ${PIPESTATUS[@]}
false | false; ((0)) && x=1; echo ${PIPESTATUS[@]}

--- a function call is its status, a definition nothing
false | false; f() { true | (exit 6); }; echo ${PIPESTATUS[@]}; f; echo ${PIPESTATUS[@]}

# --- compound commands --------------------------------------------------------------

--- a compound command records nothing of its own
false | false; { true | (exit 2); }; echo ${PIPESTATUS[@]}
false | false; for i in; do :; done; echo ${PIPESTATUS[@]}
false | false; case x in y) ;; esac; echo ${PIPESTATUS[@]}
false | false; for i in 1; do (exit 2) | true; done; echo ${PIPESTATUS[@]}

--- what ran inside it does
false | false; while false; do :; done; echo ${PIPESTATUS[@]}
false | false; if false; then :; fi; echo ${PIPESTATUS[@]}
false | false; case x in x) (exit 9);; esac; echo ${PIPESTATUS[@]}

--- a subshell is one status
false | false; ( true | (exit 7) ); echo ${PIPESTATUS[@]}
false | false; ( x=1 ); echo ${PIPESTATUS[@]}

--- time records the timed pipeline
{ time true | (exit 3) | true; } 2>/dev/null; echo ${PIPESTATUS[@]}
{ time ((0)); } 2>/dev/null; echo ${PIPESTATUS[@]}

# --- substitutions, subshells, jobs, traps -------------------------------------------

--- a command substitution is seen through its command's status
false | (exit 3); echo $(true | (exit 4)) >/dev/null; echo ${PIPESTATUS[@]}
x=$(true | (exit 3); echo ${PIPESTATUS[@]}); echo $x

--- and a subshell sees the caller's
true | (exit 3); echo $(echo ${PIPESTATUS[@]}); (echo ${PIPESTATUS[@]})

--- a background job records nothing
true | (exit 3); (exit 2) | true & a=(${PIPESTATUS[@]}); echo ${a[@]}; wait

--- a trap puts it back
trap 'true | (exit 4)' USR1; true | (exit 3); kill -USR1 $$; echo ${PIPESTATUS[@]}

--- the EXIT trap sees the last pipeline
trap 'echo T ${PIPESTATUS[@]}' EXIT; true | (exit 3)

# --- the parameter ------------------------------------------------------------------

--- unset until the first command
echo "[${PIPESTATUS[@]-unset}]"

--- indexes, lengths and arithmetic
true | (exit 3) | (exit 4); echo ${PIPESTATUS[0]} ${PIPESTATUS[-1]} ${#PIPESTATUS[@]} ${PIPESTATUS[@]:1}
true | (exit 3) | (exit 4); echo $(( PIPESTATUS[1] + PIPESTATUS[2] )) $PIPESTATUS

--- declare -p lists it
true | (exit 3); declare -p PIPESTATUS

--- unset lasts until the next command
true | false; unset PIPESTATUS; echo ${PIPESTATUS[@]}

--- not exported
true | (exit 3); env | grep -c '^PIPESTATUS='

--- redirections after (( )), [[ ]] and ( ) keep them commands
false | false; [[ a = b ]] >/dev/null; echo ${PIPESTATUS[@]}
false | false; ((0)) 2>/dev/null; echo ${PIPESTATUS[@]}
false | false; ( exit 4 ) >/dev/null; echo ${PIPESTATUS[@]}
false | false; { true | (exit 2); } >/dev/null; echo ${PIPESTATUS[@]}

--- a function body, with and without redirections, and a group ending in an assignment
f(){ true|(exit 3); }; f; echo ${PIPESTATUS[@]}; true|false; { false; x=1; }; echo ${PIPESTATUS[@]}
g(){ true|(exit 4); } >/dev/null; g; echo ${PIPESTATUS[@]}
