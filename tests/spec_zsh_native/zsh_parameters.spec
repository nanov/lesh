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

--- $signals (#534)
print -r -- "$signals"; print ${#signals} ${(t)signals} $signals[21] ${signals[(i)CHLD]} ${signals[(ie)HUP]} $+signals ${parameters[signals]}; typeset -p signals; typeset | grep '^signals='; (( ${signals[(Ie)USR1]} )) && echo has

--- $signals is an ordinary variable once written (#534)
f() { local signals; print "<$signals> ${(t)signals}"; signals=(a b); print $signals; unset signals; }; f; print $signals[2]
g() { signals[1]=ZERO; }; g; print $signals[1,2] ${#signals}; signals+=(more); print ${#signals} $signals[-1]; signals[3]=(); print ${#signals}
(signals=5; print $signals ${(t)signals}); print ${#$(unset signals; print $signals)} ${#signals}; unset signals; print "[$signals] $+signals"; signals=x; print $signals ${(t)signals}

--- $signals under typeset's flags, and unset untouched (#534)
(typeset -r signals; signals=(1)) 2>&1 | sed 's/.*: read/read/'; (typeset -a signals; print ${#signals}); (typeset -U signals; print ${#signals}); (typeset -x signals; env | grep -c '^signals'; print ${#signals}); (print ${#$(unset signals)} ${#signals}); unset signals; print "[$signals] $+signals"; f() { local signals=3; }; f; print $+signals

--- a local signals that is unset leaves nothing to see, and the array is back after the call (#534)
f() { local signals=x; unset signals; echo ${+signals} "$signals" ${(t)signals}; g; set | grep -c '^signals='; signals=y; echo $signals ${(t)signals}; }; g() { echo ${+signals}; }; f; echo $signals[1] ${(t)signals}
f() { typeset -h +g -m 'sig*'; unset -m 'sig*'; typeset + | grep signals; echo ${+signals}; }; f; echo ${#signals}; unset signals; f() { local signals; echo ${+signals}; }; f; echo ${+signals}

--- a local dirstack, funcstack and the like that is unset is gone until the return (#550)
f() { local dirstack; unset dirstack; echo ${+dirstack}; g; dirstack=(/a /b); echo $dirstack; }; g() { echo ${+dirstack} ${+funcstack}; }; f; g
f() { local -a funcstack functrace historywords; unset funcstack functrace historywords; echo ${+funcstack} "[$funcstack]" ${+functrace} ${+historywords}; }; f; echo ${+historywords}
f() { local -h reswords; echo ${+reswords} "[$reswords]"; unset reswords; echo ${+reswords}; }; f; echo ${+reswords}

--- a local array signals, unset, read from a call within, and written with -g (#534)
f() { local -a signals=(a); unset signals; echo ${+signals} ${#signals}; g; }; g() { echo ${+signals} ${#signals} "[$signals[1]]"; }; f; g; echo ${#signals}
f() { local signals=1; typeset -g signals=(x); echo $signals ${(t)signals}; unset signals; echo ${+signals}; typeset -g signals=(y z); echo $signals ${(t)signals}; }; f; echo ${#signals} $signals[1] ${(t)signals}
f() { local signals=1; h; echo $signals ${(t)signals}; }; h() { typeset -g signals=(x y z); }; f; echo ${#signals} $signals[1]
