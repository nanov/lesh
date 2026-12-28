# git_current_branch: the branch that is checked out, or the short name of the
# commit when none is. Nothing outside a repository, with git's status.
emulate -L zsh
local ref
ref="$(command git symbolic-ref --quiet --short HEAD 2>/dev/null)"
local -i failed=$?
if (( failed )); then
	(( failed == 128 )) && return 128  # no repository
	ref="$(command git rev-parse --short HEAD 2>/dev/null)" || return
fi
print -r -- "$ref"
