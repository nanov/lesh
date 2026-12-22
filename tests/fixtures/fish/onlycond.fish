# A hand-written fixture (#308): every line needs fish, so nothing is usable
# and the reader's provider passes the question on. The condition is a
# function of the file's own that no mapped form names (#407 phase 3 maps
# `__fish_use_subcommand` and its kin onto subcommands).
complete -c onlycond -n '__onlycond_ready' -a 'run' -d 'Run'
complete -c onlycond -f -a '(onlycond --list)'
