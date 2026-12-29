# A script on a pipe is read a line at a time (#347, zsh's A01grammar): what
# follows the command being read is still in the pipe, for that command.
# `$TESTEE` is the shell under test, started again with its script on a pipe.

--- piped script: a command takes the lines after its own
cat >s <<'X'
read x
hello
echo got $x
head -1
foo bar
echo end
X
cat s | $TESTEE -f

--- piped script: another shell takes the rest
cat >s <<'X'
export VALUE=first
echo Value is $VALUE
VALUE=second sh
echo Value is $VALUE
X
cat s | $TESTEE -f

--- piped script: a command over several lines is read whole first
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
cat s | $TESTEE -f

--- piped script: here-documents, their end and what comes behind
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
cat s | $TESTEE -f 2>/dev/null

--- piped script: continued lines, quotes, arithmetic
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
cat s | $TESTEE -f

--- piped script: exec moves standard input, the script is gone with it
cat >s <<'X'
exec 3<&0; read -u 3 a
line
echo $a; exec </dev/null
echo nothing
X
cat s | $TESTEE -f

--- piped script: the last line has no newline, and an exit leaves the rest
printf 'echo a; read q; echo "$? $q"' | $TESTEE -f
printf 'echo a; exit 3\necho not\n' | $TESTEE -f; echo $?

--- piped script: an unfinished command at the end
printf 'echo a\nif true\necho b\n' | $TESTEE -f 2>/dev/null; echo $(( $? != 0 ))
printf "echo a 'open\necho b\n" | $TESTEE -f 2>/dev/null; echo $(( $? != 0 ))

--- piped script: the EXIT trap is past the last line
printf 'trap '\''echo L$LINENO'\'' EXIT\necho a\n\n\n# last\n' | $TESTEE -f

--- piped script: an alias opens what the next lines close
cat >s <<'X'
alias foo='echo $('
foo echo y
echo z)
X
cat s | $TESTEE -f

--- a script on standard input: exec <file goes on with the file (#530)
printf 'echo F1; read x\nword\necho "F2 $x $LINENO"\n' >file
printf 'echo again\nexec <file\necho not\n' >file2
printf 'echo a\nexec <file; echo same\necho b\n' >s1
printf 'echo a\nif true; then\nexec <file2; fi\necho b\n' >s2
printf 'echo a\nexec </dev/null\necho b\n' >s3
printf 'trap "echo bye" EXIT\nexec <file\n' >s4
printf 'exec 3<&0 <file3\necho back\n' >s5; printf 'echo F3\nexec <&3\necho not\n' >file3
printf 'echo a\n(exec <file; echo sub)\nexec <nofile\necho b\n' >s6
for s in s1 s2 s3 s4 s5 s6; do echo "-- $s"; $TESTEE -f <$s 2>/dev/null; done
