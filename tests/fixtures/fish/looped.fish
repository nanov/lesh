# A hand-written fixture for top-level `for` loops over literal words (#407
# phase 5). Not taken from fish's repository.

set -l verbs get put
complete -c looped -f

for v in $verbs drop
    complete -c looped -n __fish_use_subcommand -a $v -d "Verb $v"
    complete -c looped -n "__fish_seen_subcommand_from $v" -l $v-all -d "All of $v"
end

for kind in alpha beta
    set -l level "$kind-low $kind-high"
    complete -c looped -n '__fish_seen_subcommand_from get' -l $kind -xa "$level"
end

# Not literal: read as before, and the condition needs fish.
for x in (looped --list)
    complete -c looped -n "__fish_seen_subcommand_from $x" -l never
end
