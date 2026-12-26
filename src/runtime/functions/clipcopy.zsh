# clipcopy [file ...]: the files, or what comes in, to the system clipboard,
# byte for byte. Over ssh the clipboard is the one beside the user, so the
# terminal is asked for it (OSC 52) and not a program of the far machine's.
emulate -L zsh
local clip_file
case "${1-}" in
	(-h|--help)
		print -r -- 'usage: clipcopy [file ...]'
		return
		;;
	(--) shift ;;
esac
# All of them are looked at first: half a clipboard is worse than the old one.
for clip_file in "$@"; do
	if [[ -d $clip_file ]]; then
		print -r -- "clipcopy: $clip_file: is a directory" >&2
		return 1
	elif [[ ! -r $clip_file ]]; then
		print -r -- "clipcopy: $clip_file: cannot be read" >&2
		return 1
	fi
done
(( $# == 0 )) || set -- "${@/#-/./-}"

local -a clip_program
# Before the X programs: XQuartz sets $DISPLAY on a Mac.
if [[ -z ${SSH_CONNECTION-}${SSH_TTY-} && $OSTYPE == darwin* ]] && (( ${+commands[pbcopy]} )); then
	clip_program=(pbcopy)
elif [[ -n ${WAYLAND_DISPLAY-} ]] && (( ${+commands[wl-copy]} )); then
	clip_program=(wl-copy)
elif [[ -n ${DISPLAY-} ]] && (( ${+commands[xclip]} )); then
	clip_program=(xclip -selection clipboard -in)
elif [[ -n ${DISPLAY-} ]] && (( ${+commands[xsel]} )); then
	clip_program=(xsel --clipboard --input)
elif [[ -n ${TMUX-} ]] && (( ${+commands[tmux]} )); then
	# -w: tmux hands it on to the terminal's clipboard too.
	clip_program=(tmux load-buffer -w -)
fi
if (( $#clip_program )); then
	# wl-copy and xclip stay behind to serve the text: with the caller's output
	# still open in them, a `$( )` around this would never end.
	command cat "$@" | command "${clip_program[@]}" >/dev/null 2>&1
	local -a clip_ends=("${pipestatus[@]}")
	(( clip_ends[1] == 0 )) || return "$clip_ends[1]"
	(( clip_ends[2] == 0 )) || print -r -- "clipcopy: $clip_program[1] failed" >&2
	return "$clip_ends[2]"
fi

if ! { : >/dev/tty } 2>/dev/null || (( ! ${+commands[base64]} )); then
	print -r -- 'clipcopy: no clipboard: found no program for one, and no terminal to ask' >&2
	return 1
fi
# One byte over the limit is enough to know, however much there is.
local clip_text
clip_text="$(command cat "$@" | command head -c 75001 | command base64)" || return
clip_text="${clip_text//[[:space:]]/}"
if (( $#clip_text > 100000 )); then
	print -r -- 'clipcopy: more than the 75000 bytes a terminal takes; nothing is copied' >&2
	return 1
fi
print -rn -- $'\e]52;c;'"$clip_text"$'\e\\' >/dev/tty
