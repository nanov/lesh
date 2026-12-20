# nomatch (#338) - on in the lesh preset, what a plain lesh starts in -
# against `zsh -f`: a pattern that matches nothing is an error, `no matches
# found: PAT`, and the command does not run. It is zsh's error abort: a
# script stops with status 1, and an `eval`, a subshell or a `$( )` contains
# it. An EXTERNAL command's words and redirections are expanded in zsh's
# child, so there only that command fails, status 1. Each case runs its
# failure inside `eval` or a subshell, so the diagnostic is zsh's `(eval):1:`
# and not the shell's own name. With the option off - the sh and bash
# presets, and spec_zsh's `+o nomatch` - the word stays itself.

--- an argument that matches nothing stops the command
eval 'echo a *.none b; echo not reached'; echo "st=$?"
touch f1; eval 'echo f* *.none'; echo "st=$?"; eval 'echo ?; echo d/*'; echo "st=$?"

--- quoted metacharacters are not a pattern
echo '*.none' \*.none "*.none"; x='*.none'; echo $x "$x"

--- ${~x}, globsubst and brace expansion report the word that failed
x='*.none'; eval 'echo ${~x}'; echo "st=$?"
eval 'setopt globsubst; echo $x'; echo "st=$?"; unsetopt globsubst
eval 'echo {a,b}*.none'; echo "st=$?"

--- a function, a for list and an array assignment abort
f(){ echo *.zz; echo in-f; }; eval f; echo "st=$?"
eval 'for i in a *.none; do echo $i; done; echo not reached'; echo "st=$?"
eval 'v=(*.none); echo not reached'; echo "st=$?"

--- a subshell and a command substitution contain it
(echo *.none; echo not reached) 2>/dev/null; echo "sub=$?"
{ y=$(echo *.none); } 2>/dev/null; echo "cs=$? [$y]"

--- an external command fails alone
/bin/echo *.none 2>/dev/null; echo "st=$?"; command echo *.none 2>/dev/null; echo "st=$?"
echo a | grep *.none 2>/dev/null; echo "st=$?"

--- a redirection target is globbed, and one matching nothing fails
touch f1; echo hi > f*; cat f1; eval 'echo x > *.none'; echo "st=$?"
cat < *.none 2>/dev/null; echo "st=$?"; ls
eval '{ echo x; } > *.none'; echo "st=$?"

--- a script stops with status 1
"$TESTEE" -c 'echo *.none; echo not reached' 2>/dev/null; echo "st=$?"

--- [[, case and a scalar assignment do not glob
[[ -n *.none ]] && echo cond; case *.none in x) ;; esac; x=*.none; echo "$x"

--- nullglob removes the word instead
setopt nullglob; echo a *.none b; for i in *.none; do echo $i; done; v=(*.none); echo ${#v}

--- cshnullglob removes it, and fails when no pattern matched
touch f1; setopt cshnullglob; echo a *.none f* b; eval 'echo a *.none b'; echo "st=$?"
eval 'for i in *.none; do echo $i; done'; echo "st=$?"

--- unsetopt nomatch leaves the word itself
unsetopt nomatch; echo *.none; x='*.n?'; echo ${~x}; for i in *.none; do echo $i; done
