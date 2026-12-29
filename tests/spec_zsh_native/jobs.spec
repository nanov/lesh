# Job control in a script (#275), in the lesh preset, against `zsh -f`. The
# interactive half - Ctrl-Z, fg, bg, the notices - is UiPtyJobs'.

--- jobs lists what runs, with the current one and the one before
sleep 9 & sleep 8 & sleep 7 & jobs; kill %1 %2 %3

--- a job's text is one line whatever was typed
for i in 1 2; do sleep 9; done & { sleep 8
echo x; } & if true; then sleep 7; fi & jobs; kill %1 %2 %3

--- a pipeline's processes have a line each without a terminal
sleep 9 | cat | cat & jobs; kill %1

--- jobs -r and -s
sleep 9 & jobs -r; echo -; jobs -s; kill %1

--- %n, %+, %-, %str and %?str
sleep 9 & sleep 8 & jobs %1; jobs %+; jobs %-; jobs %sl; jobs %?9; kill %1 %2

--- kill %n and the status wait gives
sleep 9 & kill %1; wait %1; echo $?

--- kill -0 and kill -s
sleep 9 & kill -0 %1 && echo there; kill -s KILL %1; wait $!; echo $?

--- a missing job
kill %5; echo $?; jobs %5; echo $?; wait %5; echo $?; jobs %nope; echo $?

--- wait %1 and then the pid
(exit 3) & p=$!; wait %1; echo $?; wait $p; echo $?; wait $p; echo $?

--- a plain wait keeps the statuses
(exit 3) & p=$!; (exit 4) & q=$!; wait; echo $?; wait $q; echo $?; wait $p; echo $?

--- fg and bg need job control
sleep 9 & fg; echo $?; bg %1; echo $?; kill %1

--- %1 as a command is fg
sleep 9 & %1; echo $?; kill %1

--- a job that ended leaves the table, and its number is free
true & wait; sleep 9 & jobs; kill %1

--- a subshell has its own jobs
sleep 9 & (jobs; echo -; sleep 8 & jobs %sleep | grep -c 8; kill $!); kill %1

--- and a command substitution too
sleep 9 & echo "[$(jobs)]"; jobs | cat; kill %1

--- disown takes the job off the table
sleep 9 & p=$!; disown %1; jobs; echo $?; kill $p

--- disown without a job
disown; echo $?; disown %3; echo $?

--- &| starts no job
sleep 9 &| jobs; kill $!

--- $jobtexts, $jobdirs and $jobstates
cd /; sleep 9 & print -r -- $jobtexts[1] $jobdirs[1] ${jobstates[1]%%:<->*} ${#jobstates}; kill %1

--- the keys are the jobs' numbers
sleep 9 & sleep 8 & print -rl -- ${(ok)jobtexts}; kill %1; wait %1; print -rl -- ${(ok)jobtexts}; kill %2

--- a bad option
jobs -Z; echo $?; fg -x; echo $?

--- a job started in a function belongs to the shell
f() { sleep 9 & }; f; jobs %sleep | grep -c 9; kill $!

--- and no current one
(sleep 9 & kill %%; echo $?; kill %+; echo $?; kill $!); sleep 8 & x=$(sleep 9 & jobs %sleep | grep -c +; kill $!); echo $x; kill %1

--- a pid not in the table
wait 1; echo $?; wait abc; echo $?; wait %foo; echo $?

--- a number no job can have
sleep 9 & kill %1000000001; echo $?; jobs %1; kill %1

--- a job that ended is not there for kill, jobs and disown
: & repeat 900 { [[ $(ps -o state= -p $!) = (Z*|) ]] && break; }; kill %1; echo $?; jobs %1; echo $?; disown %1; echo $?

--- the name in a complaint keeps its question mark
f() { kill %?bar; wait %?bar; kill %foo; jobs %?bar; echo $?; }; f 2>&1

--- a job in a function, a group or a loop has the first free number [divergence: zsh counts the command around it, so that the job is 2 there and %1 names nothing (#537)]
f() { sleep 9 & jobs; kill %1; wait $!; echo $?; }; f; { sleep 8 & jobs; }; kill %1
=== expect
[1]  + running    sleep 9
143
[1]  + running    sleep 8

--- wait sends a stopped job on, by its number and by its pid (#535)
/bin/sh -c 'sleep .3; exit 3' & p=$!; kill -STOP $p; sleep .1; wait %1; echo $?; sleep .2 & p=$!; kill -STOP $p; sleep .1; wait $p; kill -0 $p 2>/dev/null; echo $?
