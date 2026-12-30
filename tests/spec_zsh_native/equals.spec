# equals (#342) - on in the lesh preset, what a plain lesh starts in -
# against `zsh -f`: a word whose first byte is an unquoted `=` is the
# pathname of the command the rest names, searched on $PATH as `whence -p`
# does, so an alias, a function or a builtin does not count. The rest is
# expanded first and the result is one field. An assignment's value takes it
# first and after each unquoted `:`. A name that is no command is zsh's
# error abort, `NAME not found`, status 1, and each failing case runs inside
# `eval` or a subshell so the diagnostic is zsh's `(eval):1:`. With the
# option off - the sh and bash presets - the word stays itself.

--- =cmd is the command's path
echo =ls; =ls -d /; echo =/bin/ls

--- the rest is expanded first, and the result is one field
x=ls; echo =$x ="ls" ={ls}x 2>/dev/null; echo "st=$?"
echo {=ls,b}

--- a builtin's path still resolves; a function or an alias does not
echo =echo
eval 'f(){ :; }; echo =f; echo not reached'; echo "st=$?"
eval 'alias ll=ls; echo =ll'; echo "st=$?"

--- quoted, alone, or not first, it is text
echo '=ls' "=ls" \=ls = x=ls a==ls; eval 'echo ==ls'; echo "st=$?"

--- an assignment's value takes it first and after a colon
x==ls; echo $x; y=a:=ls:b; echo $y; typeset z==cat; echo $z
export E==ls; echo $E; v=(=ls =cat); echo $v

--- a for list, a case subject, a condition and a redirection
for i in =ls; do echo $i; done
case =ls in /bin/ls) echo case;; *) echo nocase;; esac
[[ =ls == /bin/ls ]] && echo cond
head -c 2 < =ls | od -An -c

--- a name that is no command aborts, even for an external command
eval 'echo =nosuchcmd; echo not reached'; echo "st=$?"
(/bin/echo =nosuchcmd; echo not reached) 2>/dev/null; echo "sub=$?"
{ y=$(echo =nosuchcmd); } 2>/dev/null; echo "cs=$? [$y]"
eval 'echo x > =nosuchcmd'; echo "st=$?"

--- with the option off, the word stays itself
setopt noequals; echo =ls; x==ls; echo $x; unsetopt noequals
emulate sh -c 'echo =ls'

--- the words an expansion behind the = gives: the first is the command (#471)
v=(ls cat); echo =$v; echo =$^v; echo ="$v[@]"; echo =${v}z =$v; set -- ls "x y"; print -l =$@; echo =$(echo ls -l) =`echo ls`
setopt shwordsplit; IFS=x; set -- "" "" ""; print -l - =$*= =$@=; v=xx; print -l - =$v=; v=; echo =$v ""=ls $v=ls ""{=ls,b}
