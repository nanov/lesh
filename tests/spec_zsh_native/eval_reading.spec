# How `eval` reads its operand, against zsh (#398). zsh parses the WHOLE
# string before running any of it: a syntax error anywhere means nothing runs,
# and an alias the string defines is not in effect for the rest of the string
# (ztst C04 'No alias expansion after "function" keyword'). dash and bash read
# it one command at a time - tests/spec/eval_reading.spec and
# tests/spec_bash/eval_reading.spec. A dot script is read one command at a
# time in zsh too.

--- a syntax error on a later line of eval runs nothing of it (#398)
eval 'echo a
echo b
fi' 2>/dev/null
echo "st=$?"

--- eval with a syntax error on its only line runs nothing (#398)
eval 'echo a; if' 2>/dev/null
echo "st=$?"

--- an unterminated quote on a later line of eval runs nothing of it (#398)
eval 'echo a
echo "b' 2>/dev/null
echo "st=$?"

--- an alias eval defines is not in effect on its next line (#398)
eval 'alias x=echo
x hi' 2>/dev/null
echo "st=$?"

--- an alias eval defines is not in effect later on the same line (#398)
eval 'alias x=echo; x hi' 2>/dev/null
echo "st=$?"

--- a function eval defines after an alias line does not expand it (#398)
eval 'alias x=echo
f() { x in-f; }
f' 2>/dev/null
echo "st=$?"

--- no alias expansion after the function keyword inside eval (#398, ztst C04)
alias first='firstfn1 firstfn2' second='secondfn1 secondfn2'
eval 'function first second { print This is function $0; }
first
second
firstfn1
secondfn1' 2>/dev/null
echo "st=$?"

--- an eval inside a function reads its whole string too (#398)
f() {
  eval 'alias q=echo
q in-f' 2>/dev/null
  echo "f=$?"
}
f

--- a nested eval reads its own string whole (#398)
eval 'alias rr=echo
eval "rr nested"
rr outer' 2>/dev/null
echo "st=$?"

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

--- errexit stops inside a multi-line eval (#398)
setopt errexit
eval 'false
echo no'
echo "not reached"

--- an empty or comment-only eval reports zero (#398)
false
eval '
# nothing
'
echo "st=$?"

--- a dot script is read one command at a time in zsh (#398)
d=$(mktemp -d)
printf 'alias y=echo\ny hi\n' > "$d/s"
. "$d/s"
rm -r "$d"

--- a dot script runs the lines before its syntax error (#398)
d=$(mktemp -d)
printf 'echo a\nfi\n' > "$d/s"
. "$d/s" 2>/dev/null
echo "st=$?"
rm -r "$d"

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
