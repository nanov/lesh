# Job control in a script (#275), in the sh preset, against dash. dash gives a
# job no text without a terminal, so the cases ask for the rest.

--- kill and wait name a job that is not there
kill %5; echo $?; wait %5; echo $?; jobs %5; echo $?

--- wait %1 gives the job's status
(exit 3) & wait %1; echo $?

--- a second wait answers again
(exit 3) & p=$!; wait $p; echo $?; wait $p; echo $?

--- a plain wait keeps the statuses
(exit 3) & p=$!; wait; echo $?; wait $p; echo $?

--- a subshell has no jobs to list
sleep 9 & (jobs); echo "[$(jobs)]"; jobs | cat; kill $!

--- jobs -p is the pid
sleep 9 & [ "$(jobs -p)" = "" ] && echo none; jobs -p | cat; kill $!

--- fg needs job control
sleep 9 & fg %1; echo $?; bg %1; echo $?; kill $!

--- a command named %1 is looked up
%1; echo $?
