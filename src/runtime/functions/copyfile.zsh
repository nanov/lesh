# copyfile file: what the file holds, to the clipboard.
emulate -L zsh
[[ ${1-} == -- ]] && shift
if (( $# != 1 )) || [[ $1 == (-h|--help) ]]; then
	print -r -- 'usage: copyfile file' >&2
	[[ ${1-} == (-h|--help) ]]
	return
fi
# No `--`: the clipcopy may be one of the user's own.
clipcopy "${1/#-/./-}" || return
print -r -- "copied: what is in $1"
