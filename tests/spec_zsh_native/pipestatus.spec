# $pipestatus (#421), in the lesh preset, against `zsh -f`: every stage's
# status of the last pipeline. zsh records each command of a list and each
# side of `&&` and `||` after it ran, as a pipeline of one, unless its parser
# marked the command simple - assignments alone, `(( ))`, `[[ ]]`, a function
# definition, and the compound commands that hold only those. A `!` command
# records the status under the `!`. spec_bash/pipestatus.spec is bash's
# PIPESTATUS; `--emulate sh` has neither, as dash has none.

# --- stages ------------------------------------------------------------------------

--- every stage, in order
true | false | (exit 3); echo $pipestatus
/usr/bin/true | /usr/bin/false | sh -c 'exit 4'; echo ${pipestatus[@]}

--- a command alone is a pipeline of one
true | false; (exit 5); echo $pipestatus; /usr/bin/false; echo $pipestatus

--- a signalled stage is 128 plus the signal
sh -c 'kill -9 $$' | true; echo $pipestatus
sh -c 'kill -2 $$' | true; echo $pipestatus

--- an early reader leaves the writer killed by SIGPIPE
yes | head -1 >/dev/null; echo $pipestatus

--- the bang records the stages before it inverts
! true | false; echo $? $pipestatus; ! false; echo $? $pipestatus

--- pipefail changes the status, not the array
set -o pipefail; true | false | true; echo $? $pipestatus

--- more stages than eight
true | true | true | true | true | true | true | true | true | (exit 9); echo $pipestatus
true | (exit 2); echo $pipestatus

--- the last stage in the shell
echo a | read x; echo $pipestatus
f() { true | (exit 7); return 2; }; true | f; echo $pipestatus
true | { true | (exit 7); }; echo $pipestatus
true | ((0)); echo $pipestatus

--- an assignment as the last stage gives no status of its own
true | x=1; echo $pipestatus

# --- what zsh's parser calls simple ------------------------------------------------

--- assignments alone, (( )) and [[ ]] leave it
false | false; x=1; echo $pipestatus
false | false; x=$(true | (exit 4)); echo $pipestatus
false | false; ((0)); echo $pipestatus
false | false; [[ a == b ]]; echo $pipestatus
false | false; ((0)) || x=1; echo $pipestatus

--- and so do compound commands of nothing else
false | false; if ((1)); then x=1; fi; echo $pipestatus
false | false; case x in y) ;; esac; echo $pipestatus
false | false; case x in x) x=1;; esac; echo $pipestatus
false | false; { x=1; }; echo $pipestatus
false | false; for i in a; do x=1; done; echo $pipestatus
false | false; while ((0)); do x=1; done; echo $pipestatus

--- a function definition records nothing
false | false; f() { :; }; echo $pipestatus

--- a word, a redirection or an array makes it complex
false | false; :; echo $pipestatus
false | false; x=1 true; echo $pipestatus
false | false; x=(1 2); echo $pipestatus
false | false; x=1 >/dev/null; echo $pipestatus
false | false; [[ a = b ]] >/dev/null; echo $pipestatus

--- a bang makes it complex, and records what is under it
false | false; ! ((0)); echo $pipestatus
false | false; ! (exit 3); echo $pipestatus

# --- compound commands --------------------------------------------------------------

--- a compound command is one status
false | false; { true | (exit 2); }; echo $pipestatus
false | false; if false; then :; fi; echo $pipestatus
false | false; for i in; do :; done; echo $pipestatus
false | false; for i in 1; do (exit 2) | true; done; echo $pipestatus
false | false; case x in x) (exit 9);; esac; echo $pipestatus

--- a subshell and a function call
false | false; ( true | (exit 7) ); echo $pipestatus
false | false; ( x=1 ); echo $pipestatus
false | false; f() { true | (exit 6); }; f; echo $pipestatus

--- time records the timed pipeline's status
{ time true | (exit 3) | false; } 2>/dev/null; echo $pipestatus
{ time (exit 4); } 2>/dev/null; echo $pipestatus

--- && and || record each side that ran
false | false; [[ a = a ]] && true | (exit 4); echo $pipestatus
false | (exit 2) && true; echo $pipestatus
true | (exit 2) || true; echo $pipestatus

# --- substitutions, subshells, jobs ------------------------------------------------

--- a command substitution leaves the caller's array
false | (exit 3); x=$(true | (exit 4)); echo $pipestatus
false | (exit 3); x=$(echo hi); echo $pipestatus
false | (exit 3); x=$(/usr/bin/false); echo $pipestatus
false | (exit 3); echo $(false) >/dev/null; echo $pipestatus

--- and sees it, as a subshell does
true | (exit 3); echo $(echo $pipestatus); (echo $pipestatus)
x=$(true | (exit 3); echo $pipestatus); echo $x

--- a background job records nothing
true | (exit 3); (exit 2) | true & a=($pipestatus); echo $a; wait
true | (exit 3); (exit 2) & wait $!; echo $pipestatus

--- the EXIT trap sees the last pipeline
trap 'echo T $pipestatus' EXIT; true | (exit 3)

# --- the parameter ------------------------------------------------------------------

--- an array from the start
typeset -p pipestatus; echo ${+pipestatus} ${#pipestatus}

--- indexes, lengths, flags and arithmetic
true | (exit 3) | (exit 4); echo ${pipestatus[1]} ${pipestatus[-1]} ${#pipestatus} ${pipestatus[2,3]}
true | (exit 3) | (exit 4); echo ${(j:-:)pipestatus} $(( pipestatus[2] + pipestatus[3] ))
true | (exit 3) | (exit 4); IFS=,; echo "${pipestatus[*]}"

--- typeset -p and set list it
true | (exit 3); typeset -p pipestatus

--- a write stands until the next pipeline
true | true; pipestatus[2]=7; echo $pipestatus
pipestatus=5; typeset -p pipestatus
true | false; echo $pipestatus

--- unset is for good
true | false; unset pipestatus; echo ${+pipestatus}; true | (exit 2); echo ${+pipestatus}

--- not exported
true | (exit 3); env | grep -ci '^pipestatus='

--- a function body, with and without redirections, and a group ending in an assignment
f(){ true|(exit 3); }; f; echo $pipestatus; true|false; { false; x=1; }; echo $pipestatus
g(){ true|(exit 4); } >/dev/null; g; echo $pipestatus; true|false; h(){ x=1; }; h; echo $pipestatus
