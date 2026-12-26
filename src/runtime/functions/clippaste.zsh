# clippaste: writes what the system clipboard has, byte for byte. A terminal's
# clipboard (OSC 52) can be written and not read, so over ssh there is an answer
# only from tmux, or from a display that ssh forwards.
emulate -L zsh
if (( $# )); then
	print -r -- 'usage: clippaste' >&2
	[[ $# -eq 1 && ( $1 == -h || $1 == --help ) ]]
	return
fi
if [[ -z ${SSH_CONNECTION-}${SSH_TTY-} && $OSTYPE == darwin* ]] && (( ${+commands[pbpaste]} )); then
	command pbpaste
elif [[ -n ${WAYLAND_DISPLAY-} ]] && (( ${+commands[wl-paste]} )); then
	command wl-paste --no-newline
elif [[ -n ${DISPLAY-} ]] && (( ${+commands[xclip]} )); then
	command xclip -selection clipboard -out
elif [[ -n ${DISPLAY-} ]] && (( ${+commands[xsel]} )); then
	command xsel --clipboard --output
elif [[ -n ${TMUX-} ]] && (( ${+commands[tmux]} )); then
	command tmux save-buffer -
elif [[ -n ${SSH_CONNECTION-}${SSH_TTY-} ]]; then
	print -r -- 'clippaste: over ssh the clipboard can be written, not read' >&2
	return 1
else
	print -r -- 'clippaste: no clipboard: found no program for one' >&2
	return 1
fi
