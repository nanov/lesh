# take dir ...: makes the directories, and those above them, and goes into the
# last one. With one URL: a git repository is cloned, an archive is fetched and
# unpacked here, and the directory that came of it is entered. Written to mean
# the same under any option, since the cd is to follow the user's.
if [ "$#" -eq 0 ] || [ "$1" = -h ] || [ "$1" = --help ]; then
	printf '%s\n' 'usage: take [-h] directory ...' \
		'       take url-of-an-archive | url-of-a-git-repository' >&2
	[ "$#" -ne 0 ]
	return
fi
local take_dir="${@: -1}"
case "$#:$1" in
	(1:*://*.git|1:*://*.git/|1:*@*:*.git|1:*@*:*.git/)
		take_dir="${1%/}"
		take_dir="${take_dir%.git}"
		take_dir="${take_dir##*[/:]}"
		command git clone -- "$1" || return
		;;
	(1:http://*|1:https://*|1:ftp://*)
		local take_name="${1%%[?#]*}" take_tmp= _lesh_extracted= take_status=0
		take_name="${take_name##*/}"
		case "$take_name" in
			(*.tar|*.tar.*|*.tgz|*.tbz|*.tbz2|*.txz|*.tzst|*.zip|*.7z) ;;
			(*)
				printf '%s\n' "take: neither an archive nor a git repository: $1" >&2
				return 1
				;;
		esac
		take_tmp="$(command mktemp -d "${TMPDIR:-/tmp}/lesh-take.XXXXXX")" || return
		if (( ${+commands[curl]} )); then
			command curl -fL --progress-bar -o "$take_tmp/$take_name" "$1"
		else
			command wget -O "$take_tmp/$take_name" "$1"
		fi && extract "$take_tmp/$take_name"
		take_status="$?"
		command rm -f -- "$take_tmp/$take_name"
		command rmdir -- "$take_tmp"
		[ "$take_status" -eq 0 ] && [ -d "$_lesh_extracted" ] || return "$take_status"
		take_dir="$_lesh_extracted"
		;;
	(*)
		command mkdir -p -- "$@" || return
		;;
esac
# `-1` and `+1` are places on the stack to cd, not names.
case "$take_dir" in
	(/*) ;;
	(*) take_dir="./$take_dir" ;;
esac
cd -- "$take_dir"
