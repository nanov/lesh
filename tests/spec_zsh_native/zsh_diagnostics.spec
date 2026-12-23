# Diagnostics worded as zsh words them under zshdiagnostics, the lesh preset's
# default: the ones ztst asserts byte for byte (A02alias, C02cond, C04funcdef,
# B10getopts, A07control). Against `zsh -f`. Each message is sent to stdout
# inside an `eval` or a function, so its prefix is `(eval):N:` or `f:N:` in both
# shells rather than each shell's own name.

# --- a command that could not be run ---------------------------------------------

--- a name the search did not find is command not found, status 127
eval 'no_such_command_ztst' 2>&1; echo $?

--- a path that does not exist names the reason
eval './no/such/file' 2>&1; echo $?

--- a path that cannot be executed is 126
eval '/' 2>&1; echo $?

# --- test and [ ------------------------------------------------------------------

--- operands left over are too many arguments
eval '[ -n foo scrimble ]' 2>&1; echo $?
eval 'test -n foo -a -z "" scramble' 2>&1; echo $?

--- an unknown condition in [[ ]] keeps its status 2
eval '[[ -fail badly ]]' 2>&1; echo $?
