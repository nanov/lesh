# add-zsh-hook [-L | -dD] [-Uzk] hook function: puts the function's name into
# the array the hook's functions are called from, or takes it out.
emulate -L zsh
local known=' chpwd precmd preexec periodic zshaddhistory zshexit zsh_directory_name '
local given= list
while [[ $1 == -?* ]]; do
	list=${1#-}
	shift
	[[ $list == - ]] && break
	if [[ $list == *[^dDhLUzk]* ]]; then
		print -ru2 -- "add-zsh-hook: bad option: -${${list//[dDhLUzk]/}[1]}"
		return 1
	fi
	given+=$list
done

if [[ $given == *L* && $given != *h* ]]; then
	for list in ${(o)=known}; do
		list+=_functions
		[[ ${1:-${list%_functions}} == ${list%_functions} && -n ${(Pt)list} ]] && typeset -gp $list
	done
	return 0
fi
if [[ $given == *h* || $# != 2 || $known != *" $1 "* ]]; then
	list="Usage: add-zsh-hook hook function
Valid hooks are:
 ${known% }"
	[[ $given == *h* ]] && print -r -- $list && return
	print -ru2 -- $list
	return 1
fi

list=${1}_functions
if [[ $given != *[dD]* ]]; then
	typeset -ga $list
	[[ -n ${(PM)list:#$2} ]] || set -A $list ${(P)list} $2
	# The letters left say how it is to be loaded.
	autoload ${${given//[^Uzk]/}:+-${given//[^Uzk]/}} -- $2
elif [[ -n ${(Pt)list} ]]; then
	[[ $given == *D* ]] || 2=${(b)2}
	set -A $list ${(P)list:#$~2}
	[[ -n ${(P)list} ]] || unset $list
fi
