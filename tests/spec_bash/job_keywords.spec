# bash's `|&`, `time` with TIMEFORMAT, and `coproc [NAME]`, in lesh's bash
# preset against bash.

--- |& pipes standard error with standard output
{ echo out; echo err >&2; } |& cat

--- |& comes after the command's own redirections
f() { echo a; echo b >&2; }; f 2>/dev/null |& cat

--- TIMEFORMAT with no precision
{ TIMEFORMAT='[%0R] %% %0lU'; time /bin/sleep 0; } 2>&1

--- an empty TIMEFORMAT reports nothing
{ TIMEFORMAT=; time /bin/sleep 0; } 2>&1; echo done

--- the default format's shape
{ time /bin/sleep 0; } 2>&1 | sed 's/[0-9]/N/g'

--- time -p
{ time -p /bin/sleep 0; } 2>&1 | sed 's/[0-9]/N/g'

--- time keeps the status
{ time false; } 2>/dev/null; echo "st=$?"

--- a bare time
{ time; } 2>&1 | sed 's/[0-9]/N/g'

--- coproc with the default name
coproc cat
echo hi >&"${COPROC[1]}"
read -r -u "${COPROC[0]}" line
echo "$line"
[ -n "$COPROC_PID" ] && echo pid

--- coproc with a name before a compound command
coproc NM { cat; }
echo yo >&"${NM[1]}"
read -r -u "${NM[0]}" l
echo "$l"
