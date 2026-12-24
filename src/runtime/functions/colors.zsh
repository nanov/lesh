# colors: the arrays color and colour, with SGR codes by name and names by
# code, and fg, bg, fg_bold and their like, with the sequences themselves.
emulate -L zsh
local name code esc=$'\e['
typeset -gHA color colour fg bg fg_bold bg_bold fg_no_bold bg_no_bold
typeset -gH reset_color=${esc}00m bold_color=${esc}01m
color=(
	00 none 01 bold 02 faint 03 italic 04 underline 05 blink 07 reverse 08 conceal
	22 normal 23 no-italic 24 no-underline 25 no-blink 27 no-reverse 28 no-conceal
	30 black 31 red 32 green 33 yellow 34 blue 35 magenta 36 cyan 37 white 39 default
)
for code name in ${(kv)color}; do
	color[$name]=$code
	[[ $code == 3* ]] || continue
	color[fg-$name]=$code
	color[bg-$name]=4$code[2]
	color[4$code[2]]=bg-$name
done
color+=(gray 30 grey 30 fg-gray 30 fg-grey 30 bg-gray 40 bg-grey 40)
colour=(${(kv)color})
for name in black red green yellow blue magenta cyan white default gray grey; do
	code=$color[$name]
	fg[$name]=$esc${code}m
	fg_bold[$name]="${esc}01;${code}m"
	fg_no_bold[$name]="${esc}22;${code}m"
	code=$color[bg-$name]
	bg[$name]=$esc${code}m
	bg_bold[$name]="${esc}01;${code}m"
	bg_no_bold[$name]="${esc}22;${code}m"
done
