# A hand-written fixture for lesh's fish completion reader (#308). Not taken
# from fish's repository: it exercises the grammar the reader understands and
# the lines it must skip.

# Options with descriptions, short and long on one line.
complete -c mytool -s h -l help -d 'Print help'
complete -c mytool -s v -l verbose -d "Say more"
# An old-style option.
complete -c mytool -o fast -d 'Go fast'
# An option taking a value from a static list (-x: no files for it).
complete -c mytool -l color -xa 'auto always never' -d 'When to colour'
# An option taking a file (-r, so files are offered).
complete -c mytool -s o -l output -r -d 'Write here'
# The long spelling of every flag, `=` form included.
complete --command=mytool --long-option=level --require-parameter --no-files --arguments='1 2 3' --description='How much'

# Operands, with their own descriptions after a tab.
complete -c mytool -f -a 'start\tStart\ the\ service stop\t"Stop it"'
complete -c mytool -a "status" -d 'Show the state'

# A line continued with a backslash.
complete -c mytool \
    -l dry-run \
    -d 'Change nothing'

# Lines that need fish: a condition, and a command substitution.
complete -c mytool -n '__fish_seen_subcommand_from start' -l now -d 'Right away'
complete -c mytool -l profile -xa '(__mytool_profiles)' -d 'Profile'
complete -c mytool -a '$extra'

# A line for another command, in this file.
complete -c othertool -l nope -d 'Not mytool'

function __mytool_profiles
    echo dev; echo prod
end
