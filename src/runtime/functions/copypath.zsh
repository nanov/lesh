# copypath [path]: the whole path of a file, or of this directory, to the
# clipboard. `.` and `..` go; a link stays the link.
emulate -L zsh
if [[ ${1-} == (-h|--help) || $# -gt 1 && $1 != -- || $# -gt 2 ]]; then
	print -r -- 'usage: copypath [path]' >&2
	[[ $1 == (-h|--help) ]]
	return
fi
[[ ${1-} == -- ]] && shift
local clip_path="${1:-.}"
[[ $clip_path == /* ]] || clip_path="$PWD/$clip_path"
clip_path="${clip_path:a}"
print -rn -- "$clip_path" | clipcopy || return
print -r -- "copied: $clip_path"
