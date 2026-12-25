# Here-strings (#352), in the lesh preset, against `zsh -f`: `cmd <<< word`
# expands the word with no field splitting, no globbing and no brace
# expansion, appends a newline, and feeds the result on stdin - or on the fd
# written before the operator. Under multios a here-string is one more input,
# read in its place. spec_bash runs the same shapes against bash.

--- a word, a quoted word and an escaped blank
cat <<< hi; cat <<< "a  b"; cat <<< a\ b

--- no space after the operator
cat<<<nospace

--- an unquoted expansion is not split
x='a  b'; cat <<< $x

--- an unquoted pattern is not globbed and a brace group is not expanded
d=$(mktemp -d); cd $d; : >f1 >f2; cat <<< *; v=*; cat <<< $v; cat <<< {a,b}; rm -r $d

--- an array is its elements joined by blanks
arr=(p q r); cat <<< $arr; cat <<< "$arr[2]"

--- an empty word and an unset one are a newline alone
cat <<< '' | od -c | head -1; cat <<< $unset_352 | wc -c

--- a multi-line value keeps its lines
cat <<< "l1
l2"

--- a command substitution inside, its trailing newlines stripped
cat <<< $(printf 'x\n\n\n'); cat <<<"$(seq 1 3)"

--- the substitution's status is not the command's
cat <<< $(exit 3); echo $?

--- a tilde at the start expands
[ "$(cat <<<~)" = "$HOME" ] && echo home

--- a numbered fd
cat 3<<< three <&3; cat 7<<< seven <&7

--- read takes its line from a here-string
read v <<< "hello world"; echo "[$v]"; read a b <<< "x y"; echo "$b$a"
read -r q <<< 'a\b'; printf '%s\n' "$q"

--- a function, a group, a subshell and a loop
f() { cat; }; f <<< fn; { cat; } <<< grp; (cat) <<< sub
for i in 1 2; do cat; done <<< loop
while read l; do echo "<$l>"; done <<< "m1
m2"

--- pipeline stages
cat <<< p1 | cat; cat <<< one | cat <<< two | tr a-z A-Z

--- a background job
cat <<< bg & wait

--- with other redirections
d=$(mktemp -d); cd $d; cat <<< out >f 2>/dev/null; cat f; rm -r $d

--- exec feeds the shell's own stdin
exec 3<&0; exec <<< "from exec"; read l; echo "[$l]"; exec <&3 3<&-

--- inside a command substitution
x=$(cat <<< inner); echo "[$x]"

--- larger than a pipe buffer
big=$(head -c 200000 /dev/zero | tr '\0' a); cat <<< "$big" | wc -c

--- either side of 64 KiB
m=$(head -c 65535 /dev/zero | tr '\0' b); cat <<< "$m" | wc -c
m=$(head -c 65536 /dev/zero | tr '\0' b); cat <<< "$m" | wc -c

--- a large here-document still arrives whole
big=$(head -c 200000 /dev/zero | tr '\0' a)
cat <<EOF | wc -c
$big
EOF

# --- multios ------------------------------------------------------------------------

--- a file and then a here-string, and the other way round
d=$(mktemp -d); cd $d; echo A >a; cat <a <<< x; cat <<< x <a; rm -r $d

--- two here-strings
cat <<< x <<< y

--- a here-document and a here-string
cat <<EOF <<< hs
hd
EOF

--- a pipe and a here-string
echo pipe | cat <<< hs

--- a large file and a large here-string
d=$(mktemp -d); cd $d; head -c 100000 /dev/zero >a
big=$(head -c 200000 /dev/zero | tr '\0' a); cat <a <<< "$big" | wc -c; rm -r $d

--- a here-string before a newline in $( ) opens no here-document (#486)
b=$(cat <<< "hi"
); echo "[$b]"
c="$(
  cat <<< "${1:-$(echo a/trunk)}" | sed 's#.*/##'
)"; echo "[$c]"
d=$(cat <<< one
echo two
); echo "$d"

--- (#i) in $( ) is a pattern's flag, not a comment (#486)
cd /; setopt extendedglob; x=(${(f)"$(
  for d in USR Bin; do
    false && print no || print -r -- (#i)$d
  done
)"}); echo $#x $x; echo $(echo a # ) comment
)
