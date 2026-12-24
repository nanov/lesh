# bash's own `read` options and `mapfile` (#469), where the Oils cases
# (builtin-read, builtin-bash) do not ask.

--- a count is of characters, and an escaped pair is one
read -n 2 x <<<'éèà'; echo "<$x>"
read -n 3 x <<<'a\bcd'; echo "<$x>"
read -rn 3 x <<<'a\bcd'; echo "<$x>"

--- -N reads through newlines and does not split
printf 'a b\nc d' | { read -N 5 x y; echo "$? <$x><$y>"; read -N 5 x; echo "$? <$x>"; }

--- a time limit keeps what arrived
read -t 0.2 x < <(printf part; sleep 1); echo "$(($? > 128)) <$x>"

--- a name may be an element
declare -A h; read 'h[k]' 'a[2+1]' <<<'v w'; echo "$? ${h[k]} ${a[3]}"
printf -v 'a[1]' %03d 7; echo "${a[1]}"

--- refusals and their statuses
read -n -1 x <<<a; echo $?
read -t x x <<<a; echo $?
read -u 9 x; echo $?
read 1a <<<a; echo $?
declare -A h; read -a h <<<a; echo $?
readonly r; read r <<<a; echo $?
read x </; echo $?

--- the callback sees the index and the line before it is assigned
f() { echo "$1 $2 ${#a[@]}"; }
printf '%s\n' a "b'c" d | { mapfile -t -c 2 -C f a; echo "${#a[@]}"; }

--- -O keeps the other elements
a=(1 2 3 4 5); mapfile -t -O 1 a <<<$'x\ny'; echo "${a[@]}"
mapfile -t a </dev/null; echo ${#a[@]}

--- -n leaves what follows to the next reader
printf '%s\n' a b c | { mapfile -n 1 a; cat; }

--- the refusals of mapfile
mapfile -n x a </dev/null; echo $?
mapfile -O -1 a </dev/null; echo $?
mapfile -c 0 -C : a </dev/null; echo $?
mapfile 1a </dev/null; echo $?
mapfile '' </dev/null; echo $?

--- quoted, the elements of a name that is unset are no field
c() { echo $#; }; c "${u[@]}" "${u[@]:1}"; c "x${u[@]}"; c "${u[*]}"
