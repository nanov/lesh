# A hand-written fixture (#308): every line needs fish, so nothing is usable
# and the reader's provider passes the question on.
complete -c onlycond -n '__fish_use_subcommand' -a 'run' -d 'Run'
complete -c onlycond -f -a '(onlycond --list)'
