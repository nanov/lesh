# A hand-written fixture for the condition mapping (#407 phase 3): the helper
# forms fish's own and clap's generated files use, a variable, and one
# condition the mapper leaves alone. Not taken from fish's repository.

set -l commands build deploy "remote"

complete -c subtool -f
complete -c subtool -s v -l verbose -d 'Say more'
complete -c subtool -n __fish_use_subcommand -l version -d 'Print the version'

# The subcommands: before any of them.
complete -c subtool -n "not __fish_seen_subcommand_from $commands" -a build -d 'Build it'
complete -c subtool -n "not __fish_seen_subcommand_from $commands" -a 'deploy\t"Ship it"'
complete -c subtool -n __fish_use_subcommand -a remote -d Remotes

# A subcommand's own.
complete -c subtool -n '__fish_seen_subcommand_from build' -s j -l jobs -x -a '1 2 4' -d 'Parallel jobs'
complete -c subtool -n '__fish_seen_subcommand_from build' -a 'all lib'
complete -c subtool -n '__fish_subtool_using_subcommand deploy' -l env -xa 'staging production' -d Where

# Two levels, clap's way.
complete -c subtool -n '__fish_subtool_using_subcommand remote; and not __fish_seen_subcommand_from add rm' -a 'add rm'
complete -c subtool -n '__fish_subtool_using_subcommand remote; and __fish_seen_subcommand_from add' -l name -r -d 'Its name'

# Two subcommands at once.
complete -c subtool -n '__fish_seen_subcommand_from build deploy' -l dry-run -d 'Change nothing'

# A condition only fish can answer.
complete -c subtool -n '__subtool_custom' -l never -d 'Needs fish'
