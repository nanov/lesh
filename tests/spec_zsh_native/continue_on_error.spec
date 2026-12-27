# continueonerror (#347, zsh's A04redirect): a script goes on with the next line
# after an error that would end it. `-c` and what the line was inside of do not.

--- continue on error: a script, on standard input and in a file
cat >s <<'X'
readonly foo=1
foo=bar echo no; echo not either
echo here $?
f() { foo=2; echo not; }
f; echo nor this
eval 'echo a; foo=1; echo b'; echo never
for i in 1 2; do echo $i; foo=3; done
echo last $?
X
$TESTEE -f -o continueonerror <s 2>/dev/null; echo "status $?"
cat s | $TESTEE -f -o continueonerror 2>/dev/null; echo "status $?"
$TESTEE -f -o continueonerror ./s 2>/dev/null; echo "status $?"
$TESTEE -f -o continueonerror -c "$(<s)" 2>/dev/null; echo "status $?"
$TESTEE -f <s 2>/dev/null; echo "status $?"

--- continue on error: ${name?word} ends the script all the same
print 'echo ${x?gone}\necho on' | $TESTEE -f -o continueonerror 2>/dev/null; echo $?

--- the shell's own name stands before an error on standard input
print 'nosuch; echo "a' | $TESTEE -f 2>&1 | sed "s/^${TESTEE:t}:/NAME:/"
print 'readonly x; x=1' | $TESTEE -f 2>&1 | sed "s/^${TESTEE:t}:/NAME:/"
