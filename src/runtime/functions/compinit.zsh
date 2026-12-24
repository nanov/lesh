# compinit [options]: zsh's completion system is not in lesh, which completes
# by itself. This one lets a .zshrc that starts it run: it takes the options,
# reads no completion function, writes no dump file, and makes `compdef',
# which keeps what it is told and has no effect on completion.
typeset -gHA _comps _services _patcomps _postpatcomps
compdef() {
	emulate -L zsh
	local letter kind name function
	while getopts anepPkKNd letter; do
		case $letter in
			([dkKpPN]) kind=$letter ;;
			(\?) return 1 ;;
		esac
	done
	shift $(( OPTIND - 1 ))
	if (( ! $# )); then
		print -ru2 -- 'compdef: I need arguments'
		return 1
	fi
	if [[ $kind == d ]]; then
		for name; do
			unset "_comps[$name]" "_services[$name]"
		done
		return 0
	fi
	if [[ $1 != *=* ]]; then
		function=$1
		shift
	fi
	[[ $kind == [kK] ]] && return 0
	for name; do
		case $name in
			(-[pPN]) kind=$name[2] ;;
			(*=*)
				_services[${name%%=*}]=${name#*=}
				_comps[${name%%=*}]=${function:-${_comps[${name#*=}]:-_${name#*=}}} ;;
			(*)
				case $kind in
					(p) _patcomps[$name]=$function ;;
					(P) _postpatcomps[$name]=$function ;;
					(*) _comps[$name]=$function ;;
				esac ;;
		esac
	done
	return 0
}
autoload -Uz compaudit
