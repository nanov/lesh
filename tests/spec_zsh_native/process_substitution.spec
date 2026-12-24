# Process substitution (#400), in the lesh preset, against `zsh -f`:
# `<(cmd)` and `>(cmd)` expand to `/dev/fd/N`, a pipe to a child; `=(cmd)` to
# a temporary file holding cmd's output, removed once the command is over.
# zsh waits for a `>(...)` child after the command and never for a `<(...)`
# one. The descriptor's number is the shell's own business - zsh's start at
# 11, lesh's at 10 - so no case prints one. spec_bash runs the same shapes,
# `=(...)` aside, against bash.

--- two readable pipes
cat <(echo a) <(echo b)

--- written to, and its reader waited for after the command
echo x > >(sleep 0.2; cat); echo after

--- a builtin's output and a function's
echo b > >(cat); f() { echo f; }; f > >(sleep 0.1; cat); echo after

--- two readers for tee, each waited for
echo hi | tee >(tr a-z A-Z) >/dev/null; echo after

--- inside a word, and after a digit
echo pre<(true)post | sed 's|/dev/fd/[0-9]*|FD|'; echo 2>(true) | sed 's|/dev/fd/[0-9]*|FD|'

--- a redirection's target
wc -l < <(printf 'a\nb\n') | tr -d ' '; while read l; do echo got $l; done < <(printf '1\n2\n')

--- read by a builtin, a function, a dot script
read x < <(echo r); echo $x; f() { cat $1; }; f <(echo infn); source <(echo echo sourced)

--- a function's commands inherit the descriptor
f() { cat $1 | tr a-z A-Z; ( cat $2 ) }; f <(echo piped) <(echo subshell)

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

--- a file holding the output, gone after the command
cat =(echo tmp); f=$(echo =(true)); [[ -e $f ]] && echo exists || echo gone; ls -l =(printf abc) | cut -c1-10

--- a file's writer's status is not $?
echo =(exit 3) >/dev/null; echo $?

--- a `for` list's substitutions live as long as the loop
for f in <(echo a) =(echo b); do cat $f; done

--- in a pipeline stage and in a subshell
cat <(echo p) | cat; (cat <(echo sub)); (cat =(echo subfile)); echo x | cat =(echo last) -

--- a stage's own redirection to one, waited for by the stage (#466)
echo b 2> >(cat) | cat; f() { echo f; echo err >&2; }; f 2> >(sed s/^/2/) | sort; echo m >&2 2> >(cat) | cat

--- one beside several targets, whose writer ends first
echo x >a >b 2> >(cat); echo x >a >b > >(cat); cat a b

--- its output goes where the shell's does, not into the command's file
{ echo out; echo err >&2 } >f 2> >(sed s/^/2/); echo -; cat f

--- `exec` to one is not waited for
x=$(exec 2> >(cat); echo e1 >&2; echo o1); echo $x | tr ' ' '\n' | sort; exec 3> >(cat; : >written); echo o2 >&3; exec 3>&-; until [[ -e written ]]; do sleep 0.01; done; echo end

--- in a background job
cat <(echo bg) & wait

--- exec keeps a duplicate open
exec 3< <(echo three); cat <&3

--- an anonymous function's arguments
() (cat $1 $2) <(print process expanded) =(print expanded to file)

--- `<<(cmd)` is a redirection from one
cat <<(echo hd)

--- the definition prints as written
f() { cat <(echo a) =(echo b) >(cat) 2>(x) < <(echo "(") }; functions f

--- a loop body's redirection from one
g() { while read l; do echo $l; done < <(printf 'p\nq\n') }; g; functions g

--- an external command's redirection, and a capture's
/bin/cat < =(echo f); x=$(< <(echo cap)); echo $x; y=$(/bin/cat < <(echo cap2)); echo $y
