# add-zle-hook-widget [-L | -dD] [-Uzk] hook widget: keeps the widgets of a
# hook in the style `widgets' of zle-<hook>. lesh's editor does not call the
# special widgets, so these run in zsh and are only recorded here.
emulate -L zsh
local -a hooks=(isearch-exit isearch-update line-pre-redraw line-init line-finish history-line-set keymap-select) load kept
local letter action hook usage="Usage: add-zle-hook-widget hook widgetname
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
	for hook in ${(o)hooks}; do
		[[ $# == 0 || ${1#zle-} == $hook ]] && zstyle -L zle-$hook widgets
	done
	return 0
fi
if (( $# != 2 || ! $hooks[(Ie)${1#zle-}] )); then
	print -ru2 -- $usage
	return 1
fi
hook=zle-${1#zle-}
zstyle -g kept $hook widgets
case $action in
	(d) kept=(${kept:#$2}) ;;
	(D) kept=(${kept:#$~2}) ;;
	(*)
		if (( ! $+functions[$2] )) && ! zle -l $2; then
			autoload $load -- $2
			zle -N $2
		fi
		(( $kept[(Ie)$2] )) || kept+=($2) ;;
esac
zstyle -d $hook widgets
(( ! $#kept )) || zstyle $hook widgets $kept
