# How `eval` reads its operand, against dash (#398). dash reads it as shell
# input: one complete command at a time, each run before the next is parsed.
# So a syntax error on a later line comes after the earlier lines ran, and an
# alias defined on one line is in effect on the next. zsh parses the whole
# string first; that is the lesh preset's reading, in
# tests/spec_zsh_native/eval_reading.spec.

--- eval runs the lines before a syntax error on a later line (#398)
eval 'echo a
echo b
fi' 2>/dev/null
echo "not reached"

--- eval with a syntax error on its only line runs nothing (#398)
eval 'echo a; if' 2>/dev/null
echo "not reached"

--- an alias eval defines on one line is in effect on the next (#398)
eval 'alias x=echo
x hi'

--- an alias eval defines is not in effect later on the same line (#398)
eval 'alias x=echo; x hi' 2>/dev/null
echo "st=$?"

--- a function eval defines after an alias line expands the alias (#398)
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

--- a dot script also reads one command at a time (#398)
d=$(mktemp -d)
printf 'alias y=echo\ny hi\n' > "$d/s"
. "$d/s"
rm -r "$d"
