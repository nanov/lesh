# What a syntax error, a NUL byte and a last `\` do to a script on standard
# input (#347): dash ends there with status 2, and drops the NUL.

--- script on standard input: a line that does not parse
ln -s "$TESTEE" sh; printf 'echo a\necho b; )\necho c $?\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- script on standard input: two of them
ln -s "$TESTEE" sh; printf 'echo a\n)\n)\necho c $?\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- script on standard input: on the last line
ln -s "$TESTEE" sh; printf 'echo a\n)\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- script on standard input: in a function
ln -s "$TESTEE" sh; printf 'f() {\necho q; ;;\necho z\n}\necho c\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- script on standard input: set -e and the EXIT trap
ln -s "$TESTEE" sh; printf 'trap '\''echo T $?'\'' EXIT\nset -e\n)\necho n $?\nfalse\necho z\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- script on standard input: a read before it does not run
ln -s "$TESTEE" sh; printf 'read x; )\necho q\necho $x\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- script on standard input: in an eval
ln -s "$TESTEE" sh; printf 'eval '\'')'\''\necho c $?\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- script on standard input: a backslash at the very end
ln -s "$TESTEE" sh; printf 'echo last\\' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- script on standard input: two of them at the end
ln -s "$TESTEE" sh; printf 'echo '\''a b'\'' last\\\\' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- a NUL byte in a script: in a word
ln -s "$TESTEE" sh; printf 'echo a\0b\necho c\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- a NUL byte in a script: in names, comments and quotes
ln -s "$TESTEE" sh; printf 'x='\''a\0b'\''; echo $x ${#x}\ne\0cho c\n#c\0d\necho "q\0"\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- a NUL byte in a script: alone and at the start of a word
ln -s "$TESTEE" sh; printf 'echo a \0 b\necho \0c | od -c\n' >s
cat s | ./sh 2>/dev/null; echo $?
./sh <s 2>/dev/null; echo $?
./sh s 2>/dev/null; echo $?

--- a / ends the component also in a set
mkdir -p a 'q['; : >a/a; : >'q[/a]x'; for p in 'a/[a/b]' '[a/]/a' 'q[/a]*' 'a/[!/b]'; do eval "echo $p"; done
