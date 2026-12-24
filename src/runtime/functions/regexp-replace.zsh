# regexp-replace var regexp replacement: every match of the regular expression
# in the variable's text gives way to the replacement, expanded for each match.
# 4 is the text still to search, 5 what is done, 6 the status: a replacement
# may name any variable of the caller's, so none of its own is in the way.
emulate -L zsh
(( $# == 2 || $# == 3 )) || return 1
local MATCH
local -i MBEGIN MEND
local -a match mbegin mend
set -- "$1" "$2" "$3" "${(P)1}" '' 1
while [[ -n $4 && $4 =~ $2 ]]; do
	6=0
	5+=${4[1,MBEGIN-1]}${(e)3}
	if (( MEND < MBEGIN )); then  # an empty match: one character on
		5+=${4[MBEGIN]}
		4=${4[MBEGIN+1,-1]}
	else
		4=${4[MEND+1,-1]}
	fi
done
(( $6 )) || : ${(P)1::=$5$4}
return $6
