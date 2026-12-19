# shwordsplit off (#336) - the lesh preset, what a plain lesh starts in -
# against `zsh -f`: an unquoted scalar expansion is one field, never split on
# IFS, and an empty one is no field at all. A command substitution still
# splits, as it does in zsh. With the option on (`setopt shwordsplit`, or the
# sh, bash and ksh presets) splitting is POSIX's, which tests/spec and
# tests/spec_zsh assert. Arrays are tests/spec_zsh_native/arrays.spec.

--- an unquoted scalar is one field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
x='a  b'; n $x; n ${x}; n "$x"; n pre${x}post

--- an empty value is no field, beside text it is nothing
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
e=; n $e; n a$e; n $e""; n $e$e; n $unset; n ${e}b

--- a value of IFS bytes alone is still one field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
s=' '; n $s; IFS=:; y=a:b; n $y; IFS=; z='a b'; n $z

--- a command substitution is split on IFS
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
n $(echo 'a b'); n `echo 'a  b'`; n pre$(echo 'a b')post; n $(true)
n $(printf 'a\nb  c'); IFS=:; n $(echo 'a::b')

--- a command substitution's separators beside a scalar
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
x='a b'; e=; n $(echo ' a ')$x; n $(echo 'a ')$e

--- arithmetic is one field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
IFS=0; n $((101)); IFS=-; n $((0-5))

--- the word of a default or an alternate is one field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
x='a b'; n ${u:-a b}; n ${u:-"a b" c}; n ${u:- a }; n ${x:+a  b}; n ${u:-a  b}c

--- an expansion inside the word follows its own rule
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
x='a b'; n ${u:-$x}; n ${u:-$(echo 'c d')}

--- an empty word is no field, a quoted one an empty field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
x=y; n ${u:-}; n ${x:+}; n ${u:-""}

--- an assigned default is one field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
n ${u=a b}; echo "[$u]"; n ${v=}

--- the results of trim, replacement and substring are one field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
x='a b'; n ${x#a}; n ${x/a/c d}; n ${x:0:3}; n ${x%b}

--- an operator that leaves nothing leaves no field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
y=a; n ${y/a/}; n ${y#a}; n ${y:5}

--- the positional parameters are a field each, empty ones dropped
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
set -- 'a b' '' c; n $@; n $*; n ${@}; n "$@"; n $1; n $2; n ${@:1:2}

--- operators on the positional parameters
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
set -- 'a b' '' c; n ${@#a}; n ${@/a/z d}; n ${*%c}

--- text around the positional parameters joins the first and last
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
set -- 'a b' '' c; n pre$@post
set -- '' b; n pre$@post; n $@
set -- a ''; n pre$@post
set -- ''; n $@; n pre$@post

--- for, case and [[ see the value whole
x='a b'; for i in $x; do echo "<$i>"; done
case 'a b' in $x) echo case;; esac; [[ $x == 'a b' ]] && echo cond

--- assignments keep the value whole
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
x='a b'; y=$x; n "$y"; f(){ local l=$x; n $l; }; f; a=($x); echo ${#a}

--- a redirection target is the value
x='a b'; echo hi > $x; cat 'a b'

--- eval expands its words the same way
x='a b'; eval 'n(){ echo "argc=$#"; }; n $x'

--- setopt shwordsplit splits, unsetopt goes back
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
x='a b'; setopt shwordsplit; n $x; n ${u:-c d}; n ${x#a}; set -- 'e f'; n $@
unsetopt shwordsplit; n $x; n ${u:-c d}

--- emulate sh splits
x='a b'; emulate sh; set -- $x; echo "argc=$#"
