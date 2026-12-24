# add-zsh-hook [-L | -dD] [-Uzk] hook function: puts the function's name into
# the array the hook's functions are called from, or takes it out.
emulate -L zsh
local -a hooks=(chpwd precmd preexec periodic zshaddhistory zshexit zsh_directory_name) load kept
local letter action list usage="Usage: add-zsh-hook hook function
Valid hooks are:
  $hooks"
while getopts dDhLUzk letter; do
	case $letter in
		([dDL]) action=$letter ;;
		([Uzk]) load+=(-$letter) ;;
		(h) print -r -- $usage; return 0 ;;
		(*) return 1 ;;
	esac
done
shift $(( OPTIND - 1 ))
if [[ $action == L ]]; then
	for list in ${(o)hooks}; do
		[[ $# == 0 || $list == $1 ]] || continue
		list+=_functions
		(( ${(P)+list} )) && typeset -gp $list
	done
	return 0
fi
if (( $# != 2 || ! $hooks[(Ie)$1] )); then
	print -ru2 -- $usage
	return 1
fi
list=${1}_functions
kept=(${(P)list})
case $action in
	(d) kept=(${kept:#$2}) ;;
	(D) kept=(${kept:#$~2}) ;;
	(*)
		typeset -ga $list
		(( $kept[(Ie)$2] )) || set -A $list $kept $2
		autoload $load -- $2
		return ;;
esac
(( ${(P)+list} )) || return 0
if (( $#kept )); then
	set -A $list $kept
else
	unset $list
fi
