# A bare `{` inside an unquoted `${...}` nests, as in zsh (#347), in the lesh
# preset against `zsh -f`. The sh preset closes at the first `}`, as dash does.

--- a replaced brace
x='a{b}c'; print -r -- ${x//{b}/c}

--- a default holding braces
x='a{b}c'; print -r -- ${x//\{b\}/c} ${x:-{q}} "${x//{b}/c}"

--- inside double quotes nothing nests
unset y; x=1; print -r -- "${y:-{}" "${y:-{}}" "${x:+{a}}" "${x:-a}}"

--- a pattern with groups and escaped braces
setopt extendedglob; tmp='$\{ab}'; print -r -- ${tmp//(#b)\\\$\\\{(([^\{\}]|\\\\{|\\\\})#)([^\\])\\\}/X}

--- a prompt colour
print -r -- ${(%):-%F{red}hi%f} "${(%):-%F{red}hi%f}" "${(%):-%{x%}y}"

--- and in an alternative
x=1; print -r -- "${x:+%F{red}}a" ${x:+%F{red}b}c "${x:+{a}}" "${x:-{a}}" "${x:-a}}"

--- a quoted brace does not nest
x=1; print -r -- "${x:+%F{red}${x}%f}" ${x:+"{"} "${x:+\}}" "${x:+a\{b}"

--- a trimmed closing brace
x='a}b'; print -r -- ${x%\}*} "${x%\}*}" ${x%'}'*}

--- a here-document
cat <<E1
${x:-{a}} ${y:+{}}
E1

--- on every element
x=(a b); print ${x[@]/%/{q}} ${x/a/{z}}w

--- in [[ ]], case, an assignment and a length
y=2; [[ a{b} == ${x:-a{b}} ]] && print m; case 'a{b}' in ${x:-a{b}}) print c;; esac; z=${x:-{a}}; print $z ${#${x:-{a}}}

--- functions prints it back
f(){ print ${(%):-%F{red}x%f} ${x:-{a}} }; functions f

--- nested expansions
PS1=${(%):-'%F{red}'}; print -r -- $PS1; print -r -- ${${:-"{"}} "${:-$(print '{')}"

--- the sh emulation
emulate sh; x='{a'; eval 'echo ${x#{} "${x#{}"'

--- the ksh emulation
emulate ksh; x='{a'; eval 'echo ${x:-{q}} ${x#\{}'

--- braces in the word of a default make words
unset u; v=1; print -rl -- ${u:-{a,b}} "${u:-{a,b}}" ${u:-x{a,b}y} p${u-{a,b}}s ${v:+{c,d}} ${u:-{1..3}} ${u:-{a}} ${u:-a,b} ${${u:-{a,b}}} ${u:-'{a,b}'} ${u:-\{a,b\}} ${u:-{$v,"$v 2"}}

--- a default's braces in an assignment, a list and a loop
unset u w; x=${u:-{a,b}}; print -r -- $x; a=(${u:-{a,b}{1,2}}); print $#a $a; for i in ${u:-{1..2}}; do print $i; done; print ${u:-${w:-{a,b}}}; setopt ignorebraces; print ${u:-{a,b}}

--- a default's braces with globs, patterns, flags and empty words
unset u; cd /; print ${u:-/{us,bi}[rn]} ${u:-{"*",/us*}}; print -rl -- p${u:-{,a}}s ${u:-{a,}}x ${u:-{,}} ${u:-{a\,b,c}}; [[ "a b" == ${u:-{a,b}} ]]; echo $?; print ${(U)u:-{a,b}} ${(j:-:)${u:-{a,b}}} ${#${u:-{a,b}}}; a=(1 2); print ${a:+{x,y}}z ${a[5]:-{x,y}} "${a[@]:+{x,y}}"; print ${u:=x{1,2}}; print -r -- "$u"

--- a brace inside a nested expansion in double quotes is a byte
unset u; print "${${u:-{a,b}}}" "${(U)${u:-{a}}y}" "${#${u:-{a,b}}}"; u=1; print "${${u:-{a}}}" "${(@)${u:-"{a,b}"}}"
