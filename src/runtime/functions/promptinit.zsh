# promptinit: finds the prompt themes in $fpath, the files prompt_NAME_setup,
# and makes `prompt', which switches between them.
typeset -ga prompt_themes prompt_theme prompt_opts _prompt_undo
typeset -gA _prompt_before
autoload -Uz add-zsh-hook
typeset -g prompt_newline=$'\n%{\r%}'
_prompt_find() {
	emulate -L zsh
	local file
	prompt_themes=()
	for file in ${^fpath}/prompt_*_setup(N); do
		autoload -Uz $file:t
		prompt_themes+=(${${file:t}#prompt_})
	done
	prompt_themes=(${(u)prompt_themes%_setup} default off restore)
}
_prompt_find

# For a theme: a command that undoes something it did.
prompt_cleanup() {
	_prompt_undo+=("$1")
}

_prompt_leave() {
	local hook command
	for command in $_prompt_undo; do
		eval $command
	done
	_prompt_undo=()
	if [[ -n $prompt_theme[1] ]]; then
		for hook in chpwd precmd preexec periodic zshaddhistory zshexit; do
			add-zsh-hook -D $hook "prompt_${prompt_theme[1]}_*"
		done
	fi
}

_prompt_enter() {
	emulate -L zsh
	local name
	if (( ! $#_prompt_before )); then
		for name in PS1 PS2 PS3 PS4 RPS1 RPS2; do
			_prompt_before[$name]=${(P)name}
		done
	fi
	[[ $1 == random && $#prompt_themes -gt 3 ]] && set -- $prompt_themes[RANDOM%($#prompt_themes-3)+1]
	_prompt_leave
	prompt_opts=(cr percent sp)
	case $1 in
		(off) PS1='%# ' PS2='> ' PS3='?# ' PS4='+> ' RPS1= RPS2= ;;
		(default) PS1='%m%# ' PS2='%_> ' PS3='?# ' PS4='+%N:%i> ' RPS1= RPS2= ;;
		(restore)
			for name in ${(k)_prompt_before}; do
				: ${(P)name::=$_prompt_before[$name]}
			done ;;
		(*) prompt_${1}_setup "${@[2,-1]}" ;;
	esac
	prompt_theme=("$@")
}

_prompt_say() {
	emulate -L zsh
	local letter what name
	while getopts clp-h-s letter; do
		case $letter in
			(\?) what=h; break ;;
			(*) what=$letter ;;
		esac
	done
	shift $(( OPTIND - 1 ))
	case $what in
		(c)
			if (( $#prompt_theme )); then
				print -r -- "Current prompt theme${prompt_theme[2]:+ with parameters} is:"
				print -r -- "  $prompt_theme"
			else
				print 'Current prompt is not a theme.'
			fi ;;
		(l)
			print 'Currently available prompt themes:'
			print -r -- $prompt_themes ;;
		(p)
			(( $# )) || set -- ${prompt_themes:#$prompt_theme[1]}
			for name; do
				if (( ! $prompt_themes[(Ie)$name] )); then
					print -r -- "Unknown theme: $name"
					continue
				fi
				(
					_prompt_enter $name > /dev/null
					if (( $+functions[prompt_${name}_preview] )); then
						prompt_${name}_preview
					else
						print -r -- "$name theme:"
						print -P -- "${PS1}command arg1 arg2 ... argn"
					fi
				)
			done ;;
		(h)
			if [[ -n $1 ]] && (( $prompt_themes[(Ie)$1] )); then
				(
					_prompt_enter $1 > /dev/null
					if (( $+functions[prompt_${1}_help] )); then
						print -r -- "Help for $1 theme:"
						print
						prompt_${1}_help
					else
						print -r -- "No help available for $1 theme."
					fi
				)
				return 0
			fi
			print -r -- 'Usage: prompt <options>
  -c              the current theme and its parameters
  -l              the themes there are
  -p [theme ...]  show what the themes look like
  -h [theme]      help, for the theme if one is named
  -s theme        switch, and say how to keep it
  theme [arg ...] switch to a theme' ;;
	esac
	return 0
}

prompt() {
	local -i keep=0
	if [[ ${1-} == -s && -n ${2-} ]]; then
		keep=1
		shift
	fi
	if [[ -z ${1-} || $1 == -* ]] || (( ! ${prompt_themes[(Ie)$1]} && ! ${+functions[prompt_${1}_setup]} )) && [[ $1 != random ]]; then
		[[ ${1-} == -* ]] || set -- -h
		_prompt_say "$@"
		return
	fi
	if (( keep )); then
		print -r -- "To keep it, put these lines into your .zshrc:

  autoload -Uz promptinit
  promptinit
  prompt $*"
	fi
	_prompt_enter "$@"
	local name
	for name in bang cr percent sp subst; do
		if [[ " ${prompt_opts[*]} " == *" $name "* ]]; then
			setopt prompt$name
		else
			unsetopt prompt$name
		fi
	done
}
