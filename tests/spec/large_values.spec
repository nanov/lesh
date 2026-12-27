# Values of megabytes, and the end of those that have none (#493). The limit is a
# share of the machine's memory; LESH_MEMORY_LIMIT makes it 8 MB for the cases that
# meet it. Their producers write 20 MB and stop.

--- in every way to collect one
a=$(head -c 3000000 /dev/zero | tr '\0' a); echo ${#a}
b=`echo x; printf %3000000d 1; echo`; echo ${#b}
c=$a$b; echo ${#c}
printf '%s\n' "$a" > f; read d < f; echo ${#d}
e=$(cat <<E
$a$d
E
); echo ${#e}
set -- $(printf %1000000d 1 | tr ' ' '\n') x $(printf %300000d 1 | sed 's/ /a /g'); echo $#

--- a substitution past the limit is the shell's end [divergence: a shell has a limit on what it holds (#493), and dash none]
LESH_MEMORY_LIMIT=8388608 "$TESTEE" --emulate sh -c 'x=$(head -c 20000000 /dev/zero | tr "\0" a); echo no' 2>e
echo $?; sed 's/.*command/command/' e
=== expect
2
command substitution: too large: the shell may hold 8 MiB of memory

--- in a subshell only of that [divergence: a shell has a limit on what it holds (#493), and dash none]
LESH_MEMORY_LIMIT=8388608 "$TESTEE" --emulate sh -c '(x=$(head -c 20000000 /dev/zero | tr "\0" a); echo no); echo $?' 2>e
head -c 20000000 /dev/zero | tr '\0' a | LESH_MEMORY_LIMIT=8388608 "$TESTEE" --emulate sh -c 'read x; echo no' 2>>e
echo $?; sed 's/.*[0-9]: \([a-z]\)/\1/' e
=== expect
2
2
command substitution: too large: the shell may hold 8 MiB of memory
input: too large: the shell may hold 8 MiB of memory
