# `$(<file)` (#296): the substitution is the file's contents, read by the
# shell with no fork. dash reads nothing - its body is a redirection with no
# command - and tests/spec/curated_layer.spec carries that divergence. The same
# cases run against bash in tests/spec_bash/capture_file.spec.

--- the file's contents, trailing newlines stripped
printf 'a\nb\n\n\n' > f; x=$(<f); echo "[$x] $?"

--- a blank before the operand
printf 'a\n' > f; x=$(< f); echo "[$x]"

--- a quoted operand
printf 'a b\n' > 'my f'; f='my f'; x=$(<"$f"); echo "[$x]"

--- an explicit fd 0
printf 'a\n' > f; x=$(0<f); echo "[$x]"

--- a file without a trailing newline
printf 'no newline' > f; x=$(<f); echo "[$x]"

--- a file larger than a pipe buffer
i=0; while [ $i -lt 20000 ]; do echo "line $i"; i=$((i+1)); done > big
x=$(<big); echo "${#x}"

--- a missing file reports and answers 1
x=$(<nosuch); echo "[$x] $?"

--- an empty file
: > e; x=$(<e); echo "[$x] $?"

--- an operand with a command substitution is still read
printf 'a\n' > f; x=$(<$(echo f)); echo "[$x] $?"

--- the substitution's status replaces the previous one
printf 'a\n' > f; false; x=$(<f); echo $?

--- inside a word, twice
printf 'a\n' > f; printf 'b' > g; echo "<$(<f)|$(<g)>"

--- an open descriptor of the script is left where it was
printf 'one\ntwo\n' > f; printf 'x\n' > g; exec 3<f; read -r a <&3; x=$(<g); read -r b <&3; echo "$a $x $b"

--- a closed stdin stays closed
printf 'a\n' > f; exec 0<&-; x=$(<f); echo "[$x]"; read -r l 2>/dev/null; echo "read $?"

--- another fd reads nothing
printf 'a\n' > f; x=$(3<f); echo "[$x] $?"

--- a directory reports and answers 1
mkdir d; x=$(<d); echo "[$x] $?"

--- an operand that assigns [divergence: zsh expands it in the shell and assigns y; lesh expands only an operand without effects in the shell (#303's rule), and any other in the forked child, where the assignment stays - bash 5 assigns too]
printf 'a\n' > f; x=$(<${y=f}); echo "[$x] [$y]"
=== expect
[a] []
