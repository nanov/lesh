# add-zle-hook-widget [-L | -dD] [-Uzk] hook widget: keeps the widgets of a
# hook in the style `widgets' of zle-<hook>. lesh's editor does not call the
# special widgets, so these run in zsh and are only recorded here.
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

local -a widgets
zstyle -a zle-$hook widgets widgets
if [[ $given == *[dD]* ]]; then
	[[ $given == *D* ]] || widget=${(b)widget}
	widgets=(${widgets:#$~widget})
	if [[ -z $widgets ]]; then
		zstyle -d zle-$hook widgets
		return 0
	fi
else
	[[ -n ${(M)widgets:#$widget} ]] || widgets+=($widget)
	if [[ -z ${functions[$widget]-} ]] && ! zle -l $widget; then
		autoload ${${given//[^Uzk]/}:+-${given//[^Uzk]/}} -- $widget
		zle -N $widget
	fi
fi
zstyle zle-$hook widgets $widgets
