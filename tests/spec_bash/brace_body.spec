# A for loop's body as a brace group (#344) against bash, which accepts it as
# zsh does: `for x in a b; { ...; }`. lesh takes it in every preset but sh's.

--- a brace group after the word list
for x in a b; { echo $x; }

--- after a newline, and over the positional parameters
for x in a b
{ echo "[$x]"; }
set -- p q; for x; { echo $x; }

--- break and continue reach the loop
for x in a b c; { [ $x = b ] && continue; echo $x; [ $x = c ] && break; }

--- the loop's output is redirected as a whole
for x in a b; { echo $x; } | cat

--- brace expansion: ranges as written, their steps, and empty words (#469)
n=3; echo {1..$n} {'1'..3} {1..5..0} {5..1..2} {10..1..-3} {e..a..2} {X..Z..-1}; for i in {,a,}; do echo "[$i]"; done; a=({,b} ""{,}); echo ${#a[@]}
