# zsh's job keywords and operators, in the lesh preset, against `zsh -f`:
# `|&`, `&|` and `&!`, `time` with TIMEFMT, `nocorrect`, `coproc` with `>&p`,
# `<&p`, `print -p` and `read -p`, and the `{` and `}` zsh reads inside words.

# --- |& -------------------------------------------------------------------------

--- |& pipes standard error with standard output
{ echo out; echo err >&2 } |& cat

--- |& comes after the command's own redirections
f() { echo a; echo b >&2 }; f 2>/dev/null |& cat

--- |& in the middle of a longer pipeline
{ echo x >&2 } |& tr x y | tr y z

--- |& after a here-document
cat <<-HERE |& cat
	FOO
	HERE

# --- &| and &! ------------------------------------------------------------------

--- &! runs the list in the background
/bin/sleep 0 &! echo after; echo "st=$?"

--- &| sets $!
/bin/sleep 0 &|; [[ -n $! ]] && echo pid

--- a separator may follow &| and &
true &| ; true & ; echo both

--- a disowned job is not waited for
/bin/sleep 0 &!; wait; echo waited

# --- time -----------------------------------------------------------------------

--- TIMEFMT names the job and keeps what it does not know
{ TIMEFMT='[%J] %% %Z %m%mm %u%uu %*'; time /bin/sleep 0 } 2>&1

--- time keeps the status of what it timed
{ time /usr/bin/false } 2>/dev/null; echo "st=$?"

--- time before a negation
{ time ! /usr/bin/false } 2>/dev/null; echo "st=$?"

--- a bare time reports the shell and its children
{ TIMEFMT='%J'; time } 2>&1

--- the milliseconds and microseconds forms carry their units
{ TIMEFMT='%mE %uE %*E'; time /bin/sleep 0 } 2>&1 | sed 's/[0-9]//g'

--- time is an argument after a command word
echo time

# --- nocorrect ------------------------------------------------------------------

--- nocorrect is dropped before the command
nocorrect echo hi

--- nocorrect after an assignment
x=1 nocorrect echo a

--- nocorrect twice
nocorrect nocorrect echo twice

--- nocorrect as an argument
echo nocorrect

# --- coproc ---------------------------------------------------------------------

--- print -p and read -p talk to the coprocess
fn() { local foo; read foo; print $foo; }
coproc fn
print -p coproc test output
read -p bar
print $bar

--- >&p and <&p are the coprocess
fn() { local foo; read foo; print $foo; }
coproc fn
print test output >&p
read bar <&p
print $bar

--- a coprocess may be a pipeline
coproc cat | cat
print -p aaa
read -p r
echo $r

--- a brace group as the coprocess
coproc { read l; echo "got $l" }
print -p it
read -p r
echo $r

# --- braces inside words ----------------------------------------------------------

--- a bare ! in braces
{!}; echo "st=$?"

--- a group opened by a brace glued to its word
{echo hi}

--- a closing brace glued to the last word
{ echo a}

--- only the last unmatched brace closes
{ echo a}}

--- a parameter's brace is not the group's
x=1; { echo ${x}}

--- a brace inside a word stays
{ echo a}b }

--- functions prints |&, &| and time as zsh does
f() { a |& b; c &!; time d; nocorrect e }; functions f

# --- read -u, -t, -e, -E ----------------------------------------------------------

--- read -u reads another descriptor
read -u 3 x 3<<<"from three"; echo $x

--- read -t fails when nothing comes in time
/bin/sleep 1 | { read -t 0.1 x; echo "st=$? x=$x" }

--- read -e echoes and assigns nothing
x=old; echo hi | { read -e x; echo "x=$x" }

--- read -E echoes and assigns
echo hi | { read -E x; echo "x=$x" }

--- a coprocess read with a timeout, echoed
coproc { read -et 5 || echo KILLED }
print -p done
read -et 6 -p
