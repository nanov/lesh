# A script on a pipe is read a line at a time (#347): what follows the command
# being read is still in the pipe, for that command. The shell under test is
# started again as `bash`, with its script on a pipe.

--- piped script: a command takes the lines after its own
ln -s "$TESTEE" bash
cat >s <<'X'
read x
hello
echo got $x
head -1
foo bar
echo end
X
cat s | ./bash

--- piped script: another shell takes the rest
ln -s "$TESTEE" bash
cat >s <<'X'
export VALUE=first
echo Value is $VALUE
VALUE=second sh
echo Value is $VALUE
X
cat s | ./bash

--- piped script: a command over several lines is read whole first
ln -s "$TESTEE" bash
cat >s <<'X'
f() {
  echo 'multi
line' "and
quoted $1"
  cat <<Y
body $1
Y
}
f a; f b
echo $LINENO
if true
then echo t
elif false; then
 echo no
fi | cat
case a in
 b) echo b;;
 a) echo $(echo sub
 echo sub2) ;;
esac
cat; echo never
rest one
rest two
X
cat s | ./bash

--- piped script: here-documents, their end and what comes behind
ln -s "$TESTEE" bash
cat >s <<'X'
cat <<A - <<\B; read z; echo $z
in a \
A
A
in b
B
zed
cat <<''; echo q
body

cat <<Z
no end
X
cat s | ./bash 2>/dev/null

--- piped script: continued lines, quotes, arithmetic
ln -s "$TESTEE" bash
cat >s <<'X'
echo a \
  b \
  c
echo 'x\'; read y
in put
echo $y
echo `echo 1
echo 2` $((1 +
 2)) "${x:-a
b}"
((
 1+1
))
echo $?
( ( echo n
) ; echo m )
true &&
  echo yes
false ||

echo or
X
cat s | ./bash

--- piped script: exec moves standard input, the script is gone with it
ln -s "$TESTEE" bash
cat >s <<'X'
exec 3<&0; read -u 3 a
line
echo $a; exec </dev/null
echo nothing
X
cat s | ./bash

--- piped script: the last line has no newline, and an exit leaves the rest
ln -s "$TESTEE" bash
printf 'echo a; read q; echo "$? $q"' | ./bash
printf 'echo a; exit 3\necho not\n' | ./bash; echo $?

--- piped script: an unfinished command at the end
ln -s "$TESTEE" bash
printf 'echo a\nif true\necho b\n' | ./bash 2>/dev/null; echo $(( $? != 0 ))
printf "echo a 'open\necho b\n" | ./bash 2>/dev/null; echo $(( $? != 0 ))

--- a script on standard input: exec <file goes on with the file (#530)
ln -s "$TESTEE" bash
printf 'echo F1; read x\nword\necho "F2 $x $LINENO"\n' >file
printf 'echo again\nexec <file\necho not\n' >file2
printf 'echo a\nexec <file; echo same\necho b\n' >s1
printf 'echo a\nif true; then\nexec <file2; fi\necho b\n' >s2
printf 'echo a\nexec </dev/null\necho b\n' >s3
printf 'trap "echo bye" EXIT\nexec <file\n' >s4
printf 'echo a\n(exec <file; echo sub)\nexec <nofile\necho b\n' >s6
for s in s1 s2 s3 s4 s6; do echo "-- $s"; ./bash <$s 2>/dev/null; done
