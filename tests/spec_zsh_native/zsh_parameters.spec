# zsh/parameter's tables, listed (#334).

--- $commands lists PATH as it is each time it is read
d=$(mktemp -d); mkdir $d/a $d/b; : > $d/a/one; : > $d/b/one; : > $d/b/two; /bin/chmod +x $d/*/*; (path=($d/a $d/b); zmodload zsh/parameter; rehash; print -r -- ${#commands} ${(ok)commands} ${${(ov)commands}#$d} $+commands ${+commands[two]}; path=($d/b); print -r -- ${#commands} ${${commands[one]}#$d}; for k v in ${(kv)commands}; do print -r -- $k ${v#$d}; done | /usr/bin/sort; print -r -- ${(k)commands[(R)*two]}); rm -r $d

--- the names plugins ask for (#488)
print $ZSH_NAME $ZSH_PATCHLEVEL; ZSH_NAME=x; print $ZSH_NAME

--- $termcap (#488)
TERM=xterm-256color; zmodload zsh/termcap; print -r -- $termcap[Co] $termcap[am] ${(q+)termcap[cl]} ${(q+)termcap[md]} ${+termcap[nosuch]}
