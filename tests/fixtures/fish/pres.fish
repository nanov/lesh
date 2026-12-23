# A hand-written fixture for option-presence conditions (#407 phase 5):
# fish's `__fish_contains_opt` and `__fish_seen_argument`, a file's own
# `_contains_opt` (rg's form) and condition functions of the file's own
# (bat's form). Not taken from fish's repository.

function __pres_contains_opt
    contains -- --$argv[1] (commandline -opc)
end

function __pres_cache
    __fish_seen_subcommand_from cache
end

function __pres_no_excl
    not __pres_cache; and not __fish_seen_argument -s h -l help
end

complete -c pres -s h -l help -d 'Print help'
complete -c pres -l binary -d 'Search binary files'
complete -c pres -l no-binary -n '__pres_contains_opt binary' -d 'Do not search binary files'
complete -c pres -s e -l encrypt -n 'not __fish_contains_opt -s d decrypt' -d 'Encrypt'
complete -c pres -s d -l decrypt -n 'not __fish_contains_opt -s e encrypt' -d 'Decrypt'
complete -c pres -l color -n __pres_no_excl -d 'Colour'
complete -c pres -n __fish_use_subcommand -f -a cache -d 'The cache'
complete -c pres -n __pres_cache -l clear -d 'Clear it'
complete -c pres -l ghost -n '__fish_contains_opt nosuch' -d 'Never offered'
# An operand that depends on an option: the model has none.
complete -c pres -n '__fish_contains_opt binary' -a 'operand'
