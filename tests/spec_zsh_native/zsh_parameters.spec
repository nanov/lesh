# zsh/parameter's tables, listed (#334).

--- $commands lists PATH as it is each time it is read
d=$(mktemp -d); mkdir $d/a $d/b; : > $d/a/one; : > $d/b/one; : > $d/b/two; /bin/chmod +x $d/*/*; (path=($d/a $d/b); zmodload zsh/parameter; rehash; print -r -- ${#commands} ${(ok)commands} ${${(ov)commands}#$d} $+commands ${+commands[two]}; path=($d/b); print -r -- ${#commands} ${${commands[one]}#$d}; for k v in ${(kv)commands}; do print -r -- $k ${v#$d}; done | /usr/bin/sort; print -r -- ${(k)commands[(R)*two]}); rm -r $d

--- the names plugins ask for (#488)
print $ZSH_NAME $ZSH_PATCHLEVEL; ZSH_NAME=x; print $ZSH_NAME

--- $termcap (#488)
TERM=xterm-256color; zmodload zsh/termcap; print -r -- $termcap[Co] $termcap[am] ${(q+)termcap[cl]} ${(q+)termcap[md]} ${+termcap[nosuch]}

--- what the shell shows is read-only
(
for n in funcstack functrace funcfiletrace funcsourcetrace reswords dis_reswords historywords; do ( zmodload zsh/parameter; eval "$n=(a)"; echo no ); echo $?; ( eval "$n+=(a)"; echo no ); echo $?; ( eval "$n[1]=q"; echo no ); echo $?; ( eval "$n=s"; echo no ); echo $?; done
( zmodload zsh/sched; zsh_scheduled_events=(a); echo no ); echo $?
( zsh_eval_context=(a); echo no ); echo $?
for n in ZSH_EVAL_CONTEXT LINENO ARGC TTYIDLE status ZSH_SUBSHELL HISTCMD; do ( eval "$n=3"; echo no ); echo $?; done
( (( LINENO++ )); echo no ); echo $?
( for status in 1 2; do echo $status; done; echo no ); echo $?
( read status <<< 3; echo $? )
( : ${status:=4}; echo $? )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- and what may be written
(
funcs=(a); reswordsx=(b); zsh_eval=3; echo $funcs $reswordsx $zsh_eval; dirstack=(/usr); echo $dirstack; argv=(x y); echo $ARGC $2
f() { local funcstack=(a); echo $funcstack }; f; echo $#funcstack
RANDOM=3; SECONDS=0; echo $SECONDS
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- $TTY and $TTYIDLE without a terminal
(
[[ -n $TTY && $TTY != /dev/* ]]; echo $?
( TTYIDLE=3; echo no ); echo $? ${(t)TTYIDLE} ${+parameters[TTY]}
f() { local TTY=3; echo $TTY; }; f; unset TTY; echo ${TTY-u}
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- PPID is the shell's own
(
( PPID=3; echo no ); echo $?
( typeset PPID=3; echo no ); echo $?
( unset PPID ); echo $?
readonly -p | grep -c PPID; typeset -r | grep -c PPID; echo ${(t)PPID}
(emulate sh -c 'PPID=3; echo no' 2>/dev/null); echo done
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'
