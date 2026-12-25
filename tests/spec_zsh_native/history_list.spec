# `fc`, `history`, `r`, `print -s` and zsh/parameter's $history in a script
# (#347), in the lesh preset against `zsh -f`. A script's history is what
# `print -s` put there. The prompt's is in UiPtyExecution.

--- nothing there
fc -l 2>/dev/null; print $?; history 2>/dev/null; print $?; r 2>/dev/null; print $?; fc -W; fc -R; print $? $HISTCMD $#history ${+history}

--- print -s and fc -l
print -s 'a 1'; print -s b 2; print -s 'a 1'; print -s ' sp'; print -s $'t\tab\x01'; print -rs 'c\nd'; print -s 'c\nd'; fc -l 1; print $HISTCMD

--- ranges
for i in a b c d; do print -s $i; done; fc -l 2 3; fc -l 3 2; fc -rl 2 3; fc -ln 2; fc -l c; fc -l b c; fc -l 9 2>/dev/null; print $?; fc -l zz 2>/dev/null; print $?

--- -m
print -s ls foo; print -s echo b; print -s ls bar; fc -lm 'ls*' 1; fc -lm '(echo|nosuch)*' 1; history -m '*o*' 1

--- -t and the errors
print -s x; fc -lt '%Y' 1 | command grep -c '20[0-9][0-9]  x'; { fc -l 1 2 3; history -x; history -l } 2>&1 | sed 's/^[^:]*://'

--- the last sixteen
for i in {1..20}; do print -s c$i; done; history

--- a subshell keeps its own
print -s a; ( print -s b ); fc -l 1

--- $reswords
print $#reswords ${${reswords[(r)if]}} ${reswords[(I)nosuch]}; print $#dis_reswords; disable -r time; print $dis_reswords
