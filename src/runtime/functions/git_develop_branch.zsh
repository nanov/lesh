# git_develop_branch: which of the usual names is this repository's development
# branch. `develop` with status 1 when it has none of them.
emulate -L zsh
local -a names=(dev devel develop development)
local name found
found="$(command git for-each-ref --format='%(refname)' refs/heads/${^names} 2>/dev/null)" || return
local -a there=("${(@f)found}")
for name in $names; do
	if (( ${there[(Ie)refs/heads/$name]} )); then
		print -r -- $name
		return 0
	fi
done
print -r -- develop
return 1
