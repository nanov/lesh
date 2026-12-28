# git_main_branch: which of the usual names is this repository's main branch, one of
# its own before one of origin's or upstream's. `master` with status 1 when it has
# none of them. One git, whatever there is to find.
emulate -L zsh
local -a names=(main trunk mainline default stable master) places=(refs/heads refs/remotes/origin refs/remotes/upstream)
local place name found
found="$(command git for-each-ref --format='%(refname)' ${^places}/${^names} 2>/dev/null)" || return
local -a there=("${(@f)found}")
for place in $places; do
	for name in $names; do
		if (( ${there[(Ie)$place/$name]} )); then
			print -r -- $name
			return 0
		fi
	done
done
print -r -- master
return 1
