# bashcompinit: bash's `complete', which keeps a command's completion beside
# compdef's and has no effect on lesh's own.
typeset -gHA _comps
complete() {
	emulate -L zsh
	local letter how remove
	local -a names
	while (( $# )); do
		case $1 in
			(-[ACFGPSWXo]) how+="${how:+ }$1 $2"; shift ;;
			(-r) remove=1 ;;
			(-*) ;;
			(*) names+=($1) ;;
		esac
		(( $# )) && shift
	done
	if (( ! $#names )); then
		for letter in ${(ok)_comps}; do
			[[ $_comps[$letter] == -* ]] && print -r -- "complete $_comps[$letter] $letter"
		done
		return 0
	fi
	for letter in $names; do
		if [[ -n $remove ]]; then
			unset "_comps[$letter]"
		else
			_comps[$letter]=$how
		fi
	done
	return 0
}
