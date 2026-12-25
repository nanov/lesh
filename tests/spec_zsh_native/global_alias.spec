# zsh's global aliases, `alias -g` (#347), in the lesh preset, against
# `zsh -f`. A02alias's %prep defines `alias -g bar=echo` and `alias '\bar=echo'`.
# Each use is in an `eval`, so the alias is defined before the line using it
# is read in both shells.

--- a global alias is substituted in any position
alias -g G=echo; eval 'G G x G'

--- a regular alias only in command position
alias R=echo; eval 'R R x'

--- a quoted word is never a global alias
alias -g G=sub; eval 'echo \G "G" '"'"'G'"'"' G'

--- part of a word is not the alias
alias -g G=sub; eval 'echo xG Gx G'

--- a redirection target is substituted
alias -g OUT=gout; eval 'echo hi >OUT'; cat gout; rm -f gout

--- the replacement is re-read as words
alias -g L='| tr a-z A-Z'; eval 'echo shout L'

--- a word spelled with quoting finds the alias spelled the same way
alias '\bar=echo'; eval '\bar \bar'

--- alias -g lists the global ones and alias -r the regular ones
alias -g G1=one; alias R1=two; alias -g | tr -d "'"; echo --; alias -r | grep R1 | tr -d "'"

--- redefining without -g makes the alias regular
alias -g G=echo; alias G=echo; eval 'echo G'

--- unalias forgets a global alias
alias -g G=echo; unalias G; eval 'echo G'

# The listing (#415): zsh quotes a value only when it must, and an empty one
# as ''. Each `alias NAME` line is compared on its own; the full listing would
# show zsh's own run-help and which-command.

--- alias quotes a value only when it must
alias xd=ls md='mkdir -p' e='' q="it's" c='a,b' p='a=b' g='x*' sq="'" u='a.b/c-d_e+f@g%h:i'
alias xd md e q c p g sq u

--- command -v writes the same quoting
alias xd=ls md='mkdir -p'; command -v xd; command -v md

--- an alias of a reserved word or an operator 1
(
( alias '!=echo not'
eval '! true' )
echo "= $?"
( alias '{=echo brace'
eval '{ begin; true'
eval '{end' )
echo "= $?"
( alias 'if=echo IF'
eval 'if x; true' )
echo "= $?"
( alias 'then=echo'
eval 'if true; then x; fi' )
echo "= $?"
( setopt posixaliases
alias 'if=echo IF'
eval 'if true; then echo x; fi' )
echo "= $?"
( alias -g '&&=; echo and '
eval 'true && x' )
echo "= $?"
( alias -g '||=&&'
eval 'true || echo x' )
echo "= $?"
( alias -g '|=; echo '
eval 'echo a | b' )
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- an alias of a reserved word or an operator 2
(
( alias '&&=echo x'
eval 'true && true' )
echo "= $?"
( alias -g ';=echo'
eval 'echo a; echo b' )
echo "= $?"
( alias -g '>=x'
eval 'echo a > b' )
echo "= $?"
( alias -g '(=x'
eval '( echo b )' )
echo "= $?"
( alias '((=echo'
eval '((1))' )
echo "= $?"
( alias '[[=echo cond'
eval '[[ a = b ]]' )
echo "= $?"
( alias 'time=echo T'
eval 'time x' )
echo "= $?"
( alias -g '}=x'
eval 'echo a }' )
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- an alias of a reserved word or an operator 3
(
( alias -g '&=x'
eval 'echo a & wait' )
echo "= $?"
( alias 'if=echo IF'
setopt posixaliases
eval 'if true; then echo x; fi'
unsetopt posixaliases
eval 'if x'
unalias if
eval 'if true; then echo y; fi' )
echo "= $?"
( alias -g '&&=||'
setopt noaliases
eval 'true && echo x' )
echo "= $?"
( alias '{=echo o' '}=echo c'
eval '{ a; } b' )
echo "= $?"
( alias -g '&&=||' G='| cat'
eval 'echo a G && echo b' )
echo "= $?"
( alias -g ';;=x'
eval 'case a in a) echo x;; esac' )
echo "= $?"
( alias foo='ls -l'
functions[foo]='echo t'; \foo )
echo "= $?"
( alias -g '|=|&'
eval '{ echo e >&2; } | sed s/e/X/' )
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- an alias of a reserved word or an operator 4
(
( alias -g '<=x'
eval 'echo a < b' )
echo "= $?"
( alias -g '))=x'
eval 'echo $((1+2)); (( 1 ))'; echo $? )
echo "= $?"
( alias while=until
eval 'while true; do echo no; done'; echo $? )
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a function named by an alias 1
(
( alias 'f=g'
eval 'f() { echo hi; }'
echo $? )
echo "= $?"
( alias 'f=g h'
eval 'f() { echo hi; }'
echo $? )
echo "= $?"
( alias 'f=g'
setopt aliasfuncdef
eval 'f() { echo hi; }'
echo $?; typeset +f )
echo "= $?"
( alias -g 'f=g'
eval 'f() { echo hi; }'
echo $?; typeset +f )
echo "= $?"
( alias -g 'f=g'
eval 'x f() { echo hi; }'
echo $?; typeset +f )
echo "= $?"
( alias 'f=g'
eval '\f() { echo hi; }'
echo $?; typeset +f )
echo "= $?"
( alias 'f=g'
eval '"f"() { echo hi; }'
echo $?; typeset +f )
echo "= $?"
( alias 'f=g()'
eval 'f { echo hi; }'
echo $?; typeset +f )
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a function named by an alias 2
(
( alias 'ls=ls -G'
eval 'ls() { echo hi; }; echo x'
echo $?; typeset +f )
echo "= $?"
( alias f=f
eval 'f() { echo hi; }'
echo $?; typeset +f )
echo "= $?"
( f() { emulate -L zsh; if [[ -n x ]]; then echo ok; fi }
alias 'if=echo no'
f
eval 'g() { if x; }'; g )
echo "= $?"
( alias f='g()'
eval 'f { echo hi; }'; g )
echo "= $?"
( alias f='g()  { echo in; }; '
eval 'f g' )
echo "= $?"
( alias p='()'
alias f='f '
eval 'f p { echo hi; }'
\f )
echo "= $?"
( alias a='x() { echo 1; }'
eval a; x )
echo "= $?"
( alias a='b' b='c'
eval 'a() { :; }' )
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a function named by an alias 3
(
( alias run='x'
eval 'run y() { :; }' )
echo "= $?"
( alias run='x'
eval 'y run() { :; }' )
echo "= $?"
( alias run='x'
eval 'echo hi; run() { :; }'; echo "$? next" )
echo "= $?"
( setopt aliasfuncdef
alias run='x'
eval 'run() { echo r; }'; x )
echo "= $?"
( alias foo='ls -l'
unalias foo
eval 'foo() { echo 1; }'; foo )
echo "= $?"
( alias foo='ls -l'
eval 'unalias foo; foo() { echo 1; }'; echo $? )
echo "= $?"
( alias foo='ls -l'
eval '(foo() { echo 1; })'; echo $? )
echo "= $?"
( alias foo='ls -l'
eval '() { echo anon }'; echo $? )
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'
