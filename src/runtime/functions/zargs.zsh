# zargs [options --] [input ...] [-- command [arg ...]]: xargs with its input
# on the command line, so that the command may be a function or a builtin.
emulate -L zsh
setopt extendedglob
local help="Usage: zargs [options --] [input ...] [-- command [arg ...]]
The command is \`print -r --' when none is given. The options are xargs's:
  -e[str], -E str, --eof[=str]       the word that ends the input, not --;
                                     without one all words are input
  -i[str], -I str, --replace[=str]   put each input in place of str, {} if
                                     none is given, and run one at a time
  -l[n], -L n, --max-lines[=n]       at most n inputs to a command
  -n n, --max-args=n                 at most n arguments to a command
  -s n, --max-chars=n                at most n characters to a command
  -P n, --max-procs=n                n commands at once, 0 for all
  -p, --interactive                  ask before each command
  -r, --no-run-if-empty              no input, no command
  -t, --verbose                      show each command
  -x, --exit                         taken; an input too long for -s always stops
  -0, --null                         split each input at null bytes"
local -A long=(
	eof e replace i max-lines l max-args n max-chars s max-procs P interactive p
	no-run-if-empty r verbose t exit x null 0 help h version V
)
local -A value
local letter name text stop=-- ends=1 mark
while [[ $1 == -?* ]]; do
	if [[ $1 == -- ]]; then
		shift
		break
	elif [[ $1 == --* ]]; then
		name=${${1%%\=*}#--}
		letter=$long[$name]
		if [[ -z $letter ]]; then
			print -ru2 -- "zargs: unrecognized option: --$name"
			return 1
		fi
		text=
		[[ $1 == *=* ]] && text=${1#*=}
		if [[ $letter == e && $1 == *= ]]; then
			ends=1 stop=
			shift
			continue
		fi
	else
		letter=${1[2]} text=${1[3,-1]}
		if [[ $letter == [prtx0h] && -n $text ]]; then  # -rt is -r -t
			value[$letter]=1
			1=-$text
			continue
		fi
	fi
	shift
	case $letter in
		([nsPLIE])
			if [[ -z $text ]]; then
				if (( ! $# )); then
					print -ru2 -- "zargs: option -$letter needs an argument"
					return 1
				fi
				text=$1
				shift
			fi ;|
		(e|E) stop=$text ends=$+text[1] ;;
		(i|I) mark=${text:-\{\}} value[l]=1 ;;
		(l|L) value[l]=${text:-1} ;;
		([nsP]) value[$letter]=$text ;;
		([prtx0]) value[$letter]=1 ;;
		(h) print -r -- $help; return 0 ;;
		(V) print -r -- "zargs of lesh"; return 0 ;;
		(*) print -ru2 -- "zargs: unrecognized option: -$letter"; return 1 ;;
	esac
done
for letter name in n max-args s max-chars l max-lines; do
	if (( $+value[$letter] )) && [[ $value[$letter] != 0#[1-9][0-9]# ]]; then
		print -ru2 -- "zargs: value for $name must be >= 1"
		return 1
	fi
done
if (( $+value[P] )) && [[ $value[P] != <-> ]]; then
	print -ru2 -- "zargs: value for max-procs must be >= 0"
	return 1
fi

local -a inputs command words
local -i at=$(( $# + 1 ))
(( ends )) && at=${@[(ie)$stop]}
inputs=("${@[1,at-1]}")
command=("${@[at+1,-1]}")
local -i given=$(( $#command - 1 ))
(( given < 0 )) && given=0 command=(print -r --)
(( $+value[0] )) && inputs=("${(@0)inputs}")
if (( ! $#inputs )); then
	[[ -n $value[r]$mark ]] && return 0
	inputs=()
fi

local -i most=$#inputs chars=${value[s]:-20480} fixed i size next=1 result=0 procs=${value[P]:-1} st
[[ -n $value[l] ]] && (( value[l] < most )) && most=$value[l]
if [[ -n $value[n] ]]; then
	i=$(( value[n] - given ))
	if (( i < 1 )); then
		print -ru2 -- "zargs: argument list too long"
		return 1
	fi
	(( i < most )) && most=$i
fi
for text in "$command[@]"; do
	(( fixed += $#text + 1 ))
done
local -a running
(( procs == 1 )) || setopt nomonitor nonotify 2>/dev/null

while true; do
	words=("$command[@]")
	if [[ -n $mark ]]; then
		words=("${(@)command//$mark/$inputs[next]}")
		(( ++next ))
		size=0
		for text in "$words[@]"; do
			(( size += $#text + 1 ))
		done
	else
		size=$fixed
		for (( i = 0; i < most && next <= $#inputs; ++i, ++next )); do
			(( size + $#inputs[next] > chars && i )) && break
			(( size += $#inputs[next] + 1 ))
			words+=("$inputs[next]")
		done
	fi
	if (( size > chars + 1 )); then
		print -ru2 -- "zargs: argument list too long"
		result=1
		break
	fi
	if [[ -n $value[p] ]]; then
		read -q "letter?$words? " || letter=n
		print -u2
	elif [[ -n $value[t] ]]; then
		print -ru2 -- "$words"
	fi
	st=0
	if [[ -n $value[p] && $letter != y ]]; then
		:
	elif (( procs == 1 )); then
		"$words[@]"
		st=$?
	else
		"$words[@]" &
		running+=($!)
		if (( procs && $#running == procs )); then
			wait $running[1]
			st=$?
			shift running
		fi
	fi
	case $st in
		(0) ;;
		(126|127) result=$st; break ;;
		(255) result=124; break ;;
		(<128->) result=125; break ;;
		(*) result=123 ;;
	esac
	(( next <= $#inputs )) || break
done
for i in $running; do
	wait $i
	st=$?
	(( st && ! result )) && result=$(( st == 126 || st == 127 ? st : st == 255 ? 124 : st > 127 ? 125 : 123 ))
done
return result
