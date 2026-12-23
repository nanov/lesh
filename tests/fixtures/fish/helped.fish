# A hand-written fixture for fish's helpers in `-a` mapped to lesh's named
# sources (#407 phase 5). Not taken from fish's repository.

complete -c helped -l dir -r -a '(__fish_complete_directories)' -d 'A directory'
complete -c helped -l config -r -a "(__fish_complete_suffix .toml)" -d 'A config file'
complete -c helped -l host -x -a '(__fish_print_hostnames)' -d 'A host'
complete -c helped -l branch -x -a '(__fish_git_local_branches) (__fish_git_remotes)' -d 'Where'
complete -c helped -l mixed -x -a 'none (__fish_complete_directories (commandline -ct) Directory)'
# Helpers lesh has no source for, a helper of the file's own, a pipe, a word
# the substitution is only part of: as before.
complete -c helped -l user -x -a '(__fish_complete_users)' -d 'A user'
complete -c helped -l profile -x -a '(__helped_profiles)' -d 'A profile'
complete -c helped -l piped -x -a '(__fish_complete_path | string match x)'
complete -c helped -l glued -x -a 'x(__fish_complete_path)'

complete -c helped -n __fish_use_subcommand -f -a 'run' -d 'Run a command'
complete -c helped -n '__fish_seen_subcommand_from run' -x -a '(__fish_complete_subcommand)'
complete -c helped -n '__fish_seen_subcommand_from run' -s e -l env -d 'With the environment'
