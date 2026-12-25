# add-zle-hook-widget [-L | -dD] [-Uzk] hook widget: keeps the widgets of a
# hook in the style `widgets' of zle-<hook>, each with its number before it, and
# makes the hook a widget that runs them in turn until one fails. A widget the
# hook had before is the first of them.
emulate -L zsh
local known=' isearch-exit isearch-update line-pre-redraw line-init line-finish history-line-set keymap-select '
local given= word
while [[ $1 == -?* ]]; do
	word=${1#-}
	shift
	[[ $word == - ]] && break
	if [[ $word == *[^dDhLUzk]* ]]; then
		print -ru2 -- "add-zle-hook-widget: bad option: -${${word//[dDhLUzk]/}[1]}"
		return 1
	fi
	given+=$word
done
local hook=${1#zle-} widget=$2

if [[ $given == *L* && $given != *h* ]]; then
	for word in ${(o)=known}; do
		[[ ${hook:-$word} == $word ]] && zstyle -L zle-$word widgets
	done
	return 0
fi
if [[ $given == *h* || $# != 2 || $known != *" $hook "* ]]; then
	word="Usage: add-zle-hook-widget hook widgetname
Valid hooks are:
 ${known% }"
	[[ $given == *h* ]] && print -r -- $word && return
	print -ru2 -- $word
	return 1
fi

local special=zle-$hook runner=azhw:zle-$hook
local -a given_widgets
zstyle -a $special widgets given_widgets
if [[ $given == *[dD]* ]]; then
	[[ $given == *D* ]] || widget=${(b)widget}
	given_widgets=(${given_widgets:#<->:$~widget})
	if [[ -z $given_widgets ]]; then
		zstyle -d $special widgets
		return 0
	fi
else
	local -i last=0
	if [[ ${widgets[$special]-} != user:$runner ]]; then
		if zle -l $special; then
			zle -A $special ${widgets[$special]}
			given_widgets=(0:${widgets[$special]} $given_widgets)
		fi
		functions[$runner]='local -a azhw_widgets
			local azhw_widget
			zstyle -a "$WIDGET" widgets azhw_widgets
			for azhw_widget in "${azhw_widgets[@]#*:}"; do
				if [[ $azhw_widget == user:* ]]; then
					zle "$azhw_widget" -f nolast -N -- "$@" || return
				else
					zle "$azhw_widget" -f nolast -Nw -- "$@" || return
				fi
			done
			return 0'
		zle -N $special $runner
	fi
	for word in $given_widgets; do
		(( last < ${word%%:*} )) && last=${word%%:*}
	done
	[[ -n ${(M)given_widgets:#<->:${(b)widget}} ]] || given_widgets+=($((last + 1)):$widget)
	if ! zle -l $widget; then
		[[ -n ${functions[$widget]-} ]] ||
			autoload ${${given//[^Uzk]/}:+-${given//[^Uzk]/}} -- $widget
		zle -N $widget
	fi
fi
zstyle $special widgets $given_widgets
