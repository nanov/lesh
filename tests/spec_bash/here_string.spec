# Here-strings (#352) against bash: the shapes of
# tests/spec_zsh_native/here_string.spec. Without multios a second input
# replaces the first, so `cat <a <<< x` reads x alone, and an array names its
# first element.

--- a word, a quoted word and an escaped blank
cat <<< hi; cat <<< "a  b"; cat <<< a\ b

--- no space after the operator
cat<<<nospace

--- an unquoted expansion is not split
x='a  b'; cat <<< $x

--- an unquoted pattern is not globbed and a brace group is not expanded
d=$(mktemp -d); cd $d; : >f1; : >f2; cat <<< *; v=*; cat <<< $v; cat <<< {a,b}; rm -r $d

--- an array names its first element
arr=(p q r); cat <<< $arr; cat <<< "${arr[1]}"; cat <<< "${arr[*]}"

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

--- the last input wins
d=$(mktemp -d); cd $d; echo A >a; cat <a <<< x; cat <<< x <a; cat <<< x <<< y; rm -r $d

--- a here-document and a here-string, the last one wins
cat <<EOF <<< hs
hd
EOF

--- a here-string replaces the pipe
echo pipe | cat <<< hs
