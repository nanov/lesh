# Process substitution (#400) against bash: the shapes of
# tests/spec_zsh_native/process_substitution.spec. bash waits for no child of
# one, and sets `$!` to the last one's pid, which `wait` then reaps - so a
# case that writes to `>(...)` waits for it before it goes on. bash has no
# `=(...)`.

--- two readable pipes
cat <(echo a) <(echo b)

--- written to, and waited for by `wait $!`
echo x > >(sleep 0.2; cat); wait $!; echo after

--- $! is the last one, and its status is wait's
: <(exit 5) <(exit 6); wait $!; echo $?

--- inside a word, and after a digit
echo pre<(true)post | sed 's|/dev/fd/[0-9]*|FD|'; echo 2>(true) | sed 's|/dev/fd/[0-9]*|FD|'

--- a redirection's target
wc -l < <(printf 'a\nb\n') | tr -d ' '; while read l; do echo got $l; done < <(printf '1\n2\n')

--- read by a builtin, a function, a dot script
read x < <(echo r); echo $x; f() { cat $1; }; f <(echo infn); source <(echo echo sourced)

--- a function's commands inherit the descriptor
f() { cat $1 | tr a-z A-Z; ( cat $2 ); }; f <(echo piped) <(echo subshell)

--- nested, with a parenthesis in quotes inside
cat <(cat <(echo deep)); cat <(echo ")"); echo "$(cat <(echo "(x)"))"

--- quoted or escaped, it is text
echo "<(x)" '<(y)' \<\(z\)

--- diff of two
diff <(printf 'a\nb\n') <(printf 'a\nc\n'); echo $?

--- the body's status is not the command's
cat <(echo out; exit 3); echo $?

--- the descriptor is closed once the command is over
a=$(ls /dev/fd | wc -l); : <(true) >(true); cat <(true); b=$(ls /dev/fd | wc -l); [ $a = $b ] && echo same

--- a `for` list's substitutions live as long as the loop
for f in <(echo a) <(echo b); do cat $f; done

--- in a pipeline stage and in a subshell
cat <(echo p) | cat; (cat <(echo sub))

--- a stage's own redirection to one (#466), which bash expands in turn
echo b 2> >(cat) | cat; { echo out; echo err >&2; } >f 2> >(sed s/^/2/); wait $!; cat f

--- in a background job
cat <(echo bg) & wait

--- exec keeps a duplicate open
exec 3< <(echo three); cat <&3

--- an external command's redirection, and a capture's
x=$(< <(echo cap)); echo $x; y=$(/bin/cat < <(echo cap2)); echo $y
