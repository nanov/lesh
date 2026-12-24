# is-at-least needed [present]: whether version `present` is `needed` or later.
# Without one it is $ZSH_VERSION, and 5.9, the zsh lesh follows, when that is
# not set. Parts missing at the end are zero.
emulate -L zsh
local -a need have
local -i i n h
: ${2:=${ZSH_VERSION:-5.9}}
need=(${(s:.:)${1#${1%%[0-9]*}}//-/.})
have=(${(s:.:)${2#${2%%[0-9]*}}//-/.})
for (( i = 1; i <= $#need || i <= $#have; ++i )); do
	n=${need[i]%%[^0-9]*} h=${have[i]%%[^0-9]*}
	(( n == h )) || return $(( n > h ))
done
return 0
