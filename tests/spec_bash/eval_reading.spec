# How `eval` reads its operand, against bash (#398). bash reads it one
# complete command at a time, like dash and unlike zsh: a syntax error on a
# later line comes after the earlier lines ran, and an alias defined on one
# line is in effect on the next. Aliases need expand_aliases in a
# non-interactive bash.

--- eval runs the lines before a syntax error on a later line (#398)
eval 'echo a
echo b
fi' 2>/dev/null
echo after

--- eval with a syntax error on its only line runs nothing (#398)
eval 'echo a; if' 2>/dev/null
echo after

--- a syntax error in eval answers 2 (#398) [xfail: lesh's bash preset answers 1, zsh's status]
eval 'echo a; if' 2>/dev/null
echo "st=$?"

--- an alias eval defines on one line is in effect on the next (#398) [xfail: no shopt in lesh's bash preset, and bash expands aliases only under expand_aliases]
shopt -s expand_aliases
eval 'alias x=echo
x hi'

--- a function eval defines after an alias line expands the alias (#398) [xfail: no shopt in lesh's bash preset, and bash expands aliases only under expand_aliases]
shopt -s expand_aliases
eval 'alias x=echo
f() { x in-f; }
f'

--- LINENO counts the lines of an eval operand (#398)
eval 'echo $LINENO
echo $LINENO'

--- a here-document spanning lines of an eval operand (#398)
eval 'cat <<E
hd
E
echo x'

--- exit inside eval ends the shell before the rest of the operand (#398)
eval 'exit 3; echo no
echo no'
echo "not reached"

--- set -e stops inside a multi-line eval (#398)
set -e
eval 'false
echo no'
echo "not reached"

--- $'\u' and $'\U' decode a code point, built by eval or written (#430)
v=00e9
eval "c=\$'\\u$v'"
printf '%s\n' "$c"
eval "c=\$'\\U0001F$v'"
printf '%s\n' "$c" "$c" | od -An -tx1
f() { eval "c=\$'\\u$1'"; printf '[%s]\n' "$c"; }
f 263a
f 41
printf '[%s]\n' $'\u41' $'\U1F600' $'\U00110000' | od -An -tx1
printf '[%s]\n' $'\u' $'\uZ' $'a\U' $'\u{41}'
