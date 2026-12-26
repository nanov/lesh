# `read` from a regular file takes blocks and puts the offset back after the line
# (#334): what reads on must not see the difference.

--- the next reader goes on after the line
printf 'one\ntwo\nthree\nfour\n' > f; { read a; read b; cat; } < f; echo "$a $b"

--- a subshell and the shell share the offset
printf 'one\ntwo\nthree\nfour\n' > f; { read a; (read b; echo "in $b"); read c; echo "$a $c"; } < f

--- so do two descriptors on one open file
printf 'one\ntwo\nthree\nfour\n' > f; exec 3< f; read a <&3; read b <&3; exec 4<&3; read c <&4; read d <&3; echo "$a $b $c $d"

--- continuations, escapes and a last line with no newline
printf 'a\\\nb c\\ d\nlast no newline' > g; { read x y; echo "[$x][$y]"; read x y; echo "$? [$x][$y]"; read x; echo "$? [$x]"; } < g

--- the same raw
printf 'a\\\nb c\\ d\nlast no newline' > g; { read -r x y; echo "[$x][$y]"; read -r x; echo "[$x]"; cat; } < g

--- lines around the size of a block
awk 'BEGIN { for (i = 0; i < 3; i++) { s = ""; for (j = 0; j < 4090 + i * 5; j++) s = s "x"; print s i } print "end" }' > l; { read a; read b; read c; echo "${#a} ${#b} ${#c}"; cat; } < l

--- a line of several blocks, joined to the next
awk 'BEGIN { s = ""; for (j = 0; j < 9000; j++) s = s "y"; print s "\\"; print s; print "tail" }' > m; { read a; echo "${#a}"; cat; } < m

--- an empty file
: > e; read x < e; echo "$? [$x]"

--- a write after a read lands after the line
printf 'one\ntwo\nthree\n' > f; exec 5<> f; read a <&5; printf 'TWO' >&5; cat f

--- a command in the loop takes its own line
printf 'one\ntwo\nthree\nfour\n' > f; i=0; while read l; do head -1 >/dev/null; i=$((i+1)); done < f; echo $i

--- a pipe
printf 'p q\nr s\n' | { read a b; read c; echo "$a|$b|$c"; }

--- another delimiter
printf 'one;two;three\nx' > d; { read -d ';' a; read -d ';' b; read c; echo "$a $b $c"; } < d

--- NUL delimited, the last without one
printf 'a\0b\0c' > z; while IFS= read -r -d '' v; do echo "<$v>"; done < z; echo "<$v>"

--- a NUL inside a line
printf 'a\0b\nc\n' > n; { read -r v; echo "${#v}"; read -r v; echo "$v"; } < n
