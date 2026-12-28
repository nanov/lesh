# What a syntax error, a NUL byte and a last `\` do to a script on standard
# input (#347): zsh reports the line and reads the next, and keeps the NUL.

--- script on standard input: a line that does not parse
printf 'echo a\necho b; )\necho c $?\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- script on standard input: two of them
printf 'echo a\n)\n)\necho c $?\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- script on standard input: on the last line
printf 'echo a\n)\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- script on standard input: in a function
printf 'f() {\necho q; ;;\necho z\n}\necho c\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- script on standard input: set -e and the EXIT trap
printf 'trap '\''echo T $?'\'' EXIT\nset -e\n)\necho n $?\nfalse\necho z\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- script on standard input: a read before it does not run
printf 'read x; )\necho q\necho $x\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- script on standard input: in an eval
printf 'eval '\'')'\''\necho c $?\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- script on standard input: a backslash at the very end
printf 'echo last\\' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- script on standard input: two of them at the end
printf 'echo '\''a b'\'' last\\\\' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- a NUL byte in a script: in a word
printf 'echo a\0b\necho c\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- a NUL byte in a script: in names, comments and quotes
printf 'x='\''a\0b'\''; echo $x ${#x}\ne\0cho c\n#c\0d\necho "q\0"\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- a NUL byte in a script: alone and at the start of a word
printf 'echo a \0 b\necho \0c | od -c\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- a NUL byte in a script: before a line another command reads
printf 'ec\0ho a\0; read x\nli\0ne\necho "[$x]"\n' >s
cat s | $TESTEE -f 2>/dev/null; echo $?
$TESTEE -f <s 2>/dev/null; echo $?
$TESTEE -f s 2>/dev/null; echo $?

--- a parse error in the string of -c, and none of it runs
for s in $'print one\nprint two; fi\nprint three' $'print one\nif true; then print x' $'trap "print bye" EXIT\nprint one\nprint \'open' $'print one\nexit 3\nfi'; do
"$TESTEE" -c "$s" 2>/dev/null; print st $?; done

--- the lines before it run in a file and on standard input
print -r -- $'print one\nprint two; fi\nprint three' >s; "$TESTEE" ./s 2>/dev/null; print st $?; "$TESTEE" <s 2>/dev/null; print st $?

--- an alias in the string of -c is for a later eval
"$TESTEE" -c $'alias q="print aliased"\nq one\neval "q two"' 2>/dev/null; print st $?

--- the last of the string's lines is still the shell's last command
"$TESTEE" -c $'trap "print bye" EXIT\nprint one\n/bin/echo two'; print st $?
"$TESTEE" -c $'false\n# only a comment\n'; print st $?; "$TESTEE" -c $'\n\n'; print st $?
"$TESTEE" -c $'print *.none\nprint two' 2>/dev/null; print st $?; "$TESTEE" -c $'return 4\nprint two'; print st $?

--- an interrupt at the prompt of -i -c ends the whole string
"$TESTEE" -i +m -c $'kill -INT $$\nprint spared' 2>/dev/null; print st $?
"$TESTEE" -i +m -c $'while true; do kill -INT $$; done\nprint spared' 2>/dev/null; print st $?
"$TESTEE" -i +m -c $'trap "print T" INT\nkill -INT $$\nprint spared' 2>/dev/null; print st $?
