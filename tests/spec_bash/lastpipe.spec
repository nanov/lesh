# The last stage of a pipeline under the bash preset (#399), against bash:
# a subshell, as in bash without `shopt -s lastpipe`. lesh has no shopt; its
# own option `lastpipe` is off here and on in the zsh and lesh presets, which
# spec_zsh_native runs.

--- read in the last stage sets nothing in the shell
v=old; echo x | read v; echo "[$v]"

--- a loop at the end counts in its own process
n=0; printf 'a\nb\nc\n' | while read l; do n=$((n+1)); done; echo $n

--- a function and a brace group there change nothing
f() { g=1; }; echo a | f; echo "${g-unset}"; echo a | { h=2; }; echo "${h-unset}"

--- exit there leaves only the stage
echo a | exit 3; echo after $?

--- the status and pipefail
true | false; echo $?; set -o pipefail; false | true; echo $?; echo a | (exit 3) | read v; echo $?
