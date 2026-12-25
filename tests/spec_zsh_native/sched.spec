--- the list, the names of the times and $zsh_scheduled_events
export TZ=UTC0; sched; echo $?; sched 1798222694000 far; sched +100 echo hi; echo $?; sched +50 -foo b; sched -o +70 echo a b; sched +1:00 x 'y z'; sched +1:00:05 x5
sched | sed -E 's/... ... .. ..:..:../DATE/'; echo ${#zsh_scheduled_events}; print -rl -- ${zsh_scheduled_events#*:}; zmodload zsh/datetime; print $(( ${zsh_scheduled_events[1]%%:*} - EPOCHSECONDS > 40 )); print ${(t)zsh_scheduled_events}
sched -2; echo $?; sched -1x; echo $?; sched | sed -E 's/... ... .. ..:..:../DATE/'; print $(sched | wc -l)

--- times of the day
export TZ=UTC0; for t in 10 10:30pm 10:30PM 12:30pm 12:30am 25:00 10:77 13:00pm 1:pm 10:30:99 48:00 23:5axx 00:00 23:59:59; do sched $t c; print -r "$t $? $(sched)"; sched -1; done

--- what it refuses
export TZ=UTC0; { sched + z; echo $?; sched | wc -l | tr -d " "; sched -1; sched "" z; echo $?; sched +5; echo $?; sched zz y; echo $?; sched -q; echo $?; sched -o; echo $?; sched +; echo $?; sched +x y; echo $?; sched 10pm a; echo $?; sched 1x a; echo $?; sched -1; echo $?; sched -0; echo $?; sched -- +5 z; echo $?; sched -3; echo $?; } 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- its module, and nothing runs in a script
zmodload zsh/sched; echo $?; zmodload | grep sched; sched +0 echo no; sleep 1; echo end; whence -w sched; echo $#zsh_scheduled_events; f() { local TZ=UTC0; sched 10 b }; f; sched -1 && echo two; echo $#zsh_scheduled_events
