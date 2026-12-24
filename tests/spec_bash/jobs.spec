# Job control in a script (#275), in the bash preset, against bash. The
# interactive half is UiPtyJobs'.

--- jobs lists what runs, with the current one and the one before
sleep 9 & sleep 8 & sleep 7 & jobs; kill %1 %2 %3

--- a pipeline is one line
sleep 9 | cat | cat & jobs; kill %1

--- a job that ended is told of once
false & sleep 0.3; jobs; echo -; jobs

--- jobs -r and -s
sleep 9 & jobs -r; echo -; jobs -s; kill %1

--- %n, %+, %-, %str and %?str
sleep 9 & yes > /dev/null & jobs %1; jobs %+; jobs %-; jobs %sl; jobs %?sle; kill %1 %2

--- an ambiguous one
sleep 9 & sleep 8 & jobs %sl; echo $?; kill %sl; echo $?; kill %1 %2

--- kill %n and the status wait gives
sleep 9 & kill %1; wait %1; echo $?

--- a missing job
kill %5; echo $?; jobs %5; echo $?; wait %5; echo $?; jobs %nope; echo $?

--- a second wait answers again
(exit 3) & p=$!; wait %1; echo $?; wait $p; echo $?; wait $p; echo $?

--- fg and bg need job control
sleep 9 & fg; echo $?; bg %1; echo $?; kill %1

--- $(jobs) sees the shell's, ( jobs ) none
sleep 9 & echo "[$(jobs)]"; (jobs); jobs | cat; kill %1

--- set -m gives a script job control
set -m; sh -c 'exit 5' & fg %1 >/dev/null; echo $?; case $- in *m*) echo on;; esac

--- under set -m a stop returns to the script
set -m; sh -c 'kill -STOP $$; echo woke; exit 3'; echo $?; jobs; fg; echo $?; jobs

--- bg lets a stopped job go on
set -m; sh -c 'kill -STOP $$; exit 3'; bg; wait %1; echo $?

--- wait does not wait for a stopped job
set -m; sh -c 'kill -STOP $$; exit 3'; p=$!; wait %1 2>/dev/null; echo $?; kill -9 %1

--- a subshell has no job control
set -m; (sleep 9 & fg; echo $?; kill $!)

--- set +m takes it away
set -m; set +m; sleep 9 & fg; echo $?; kill %1

--- wait -n with a job
(exit 4) & wait -n %1; echo $?

--- disown takes the job off the table
sleep 9 & p=$!; disown %1; jobs; echo $?; kill $p; disown; echo $?; disown %3; echo $?

--- jobs -x puts a job's process group in the place of %n
set -m; sleep 9 & p=$!; jobs -x test %1 = $p && echo same; kill %1; jobs -x echo a

--- a bad option
jobs -Z; echo $?

--- \j in ${x@P} counts them, in a pipeline too
sleep 9 & p='j\j'; echo "${p@P}"; echo "${p@P}" | cat; echo "$(echo "${p@P}")"; (echo "${p@P}"); kill %1; wait; echo "${p@P}"
