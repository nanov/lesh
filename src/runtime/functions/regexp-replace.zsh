# regexp-replace var regexp replacement: every match of the regular expression
# in the variable's text gives way to the replacement, expanded for each match.
#
# The result is gathered as arguments, from the fifth on, and joined at the end;
# the fourth is what is left to search. The replacement may name any variable
# of the caller's, so this has none of its own beside what `=~` sets.
emulate -L zsh
(( ARGC == 2 || ARGC == 3 )) || return 1
local MATCH match
local -i MBEGIN MEND
argv[4]=${(P)1}
until [[ -z $argv[4] || ! $argv[4] =~ $argv[2] ]]; do
	# What is before the match, what replaces it, and past an empty match the
	# character it stands before, so that the search moves on.
	argv+=("${argv[4][1,MBEGIN-1]}" "${(e)argv[3]}" "${argv[4][MEND+1,MBEGIN]}")
	argv[4]=${argv[4][MEND < MBEGIN ? MBEGIN+1 : MEND+1,-1]}
done
(( ARGC > 4 )) || return 1
: ${(P)1::=${(j::)argv[5,-1]}$argv[4]}
