# zsh's `functions`, `typeset -f`, `whence` and `which`, and the text a
# function prints back as (syntax/deparse.h), against `zsh -f`. The layout is
# zsh's: the cases below print byte for byte what zsh prints.

# --- the text ------------------------------------------------------------------

--- words keep their quoting; redirections follow the words
f() { echo hi; echo 'a b' "c $d" \$e; x=1 y=(a b) cmd >out 2>&1 <in; }; functions f

--- if, elif, else, while and until
f() { if a; then b; elif c; then d; else e; fi; while a; do b; done; until a; do b; done }; functions f

--- for, for with no list, arithmetic for, select and repeat
f() { for i in a b c; do echo $i; done; for i; do :; done; for ((i=0;i<3;i++)); do :; done; select x in a b; do :; done; repeat 3 echo x; }; functions f

--- case items and their terminators
f() { case $x in a|b) echo ab;; c) ;& d) echo d;| *) echo star;; esac }; functions f

--- pipelines, lists, a subshell and an always block
f() { a | b | c; a && b || ! c; a & (a; b) ; { a } always { b }; }; functions f

--- here-documents and a here-string
f() { cat <<EOF2
hello $x
EOF2
cat <<-'Q'
	lit
	Q
cat <<<"here string"; }; functions f

--- arithmetic, a conditional, and assignments
f() { (( x = 1 + 2 )); [[ -f a && ( b == c || ! -n d ) ]]; x+=3; a[2]=5; typeset -a arr=(1 2); local y=3 z; }; functions f

--- a function defined inside a function
f() { function inner { echo in; }; inner2() echo x; exec 3>&-; }; functions f

--- the conditional's grouping is its own
f() { [[ ! ( a = b ) ]]; [[ (a = b) && c = d || e = f ]]; [[ a || b && c ]]; [[ ! ! a ]]; [[ a < b ]]; }; functions f

--- a body's redirections follow its closing brace
f() { a; } >out 2>err; functions f

--- a subshell body
f() ( echo sub ); functions f

--- line continuations come out; comments are not kept
f() { echo a\
b; echo "multi
line"
  # comment
  c   d    e ; }; functions f

--- compound commands with redirections, in a pipeline
f() { if a; then b; fi >f; while a; do b; done 2>&1 | c; a || { b; c; }; }; functions f

--- zsh's short and brace forms print as the long ones
f() { if (true) { print t1 } elif (true) { print t2 } else { print f }; for x (a) print $x; repeat 2 { print r }; while (( i < 3 )) { (( i++ )) }; }; functions f

--- an empty body
f() { }; functions f

--- a redirection with no command word
f() { >out cmd arg; <in; 2>&- x; cmd 1>f; }; functions f

--- several names
f() { function m1 m2 { echo; }; p1 p2 () { echo; } }; functions f

# --- round trip -----------------------------------------------------------------

--- printed text defines the same function again
f() { for i in 1 2; do case $i in 1) echo "one $i";; *) echo 'other';; esac; done; cat <<E
body $1
E
[[ -n $1 && $1 != x ]] && echo yes; }
t1=$(functions f); unfunction f; eval "$t1"; t2=$(functions f)
[[ $t1 == $t2 ]] && echo same; f arg

--- typeset -f output can be evaluated
g() { echo "g: $*"; }; eval "$(typeset -f g | sed 's/^g /h /')"; h a b

# --- the builtins ---------------------------------------------------------------

--- functions lists every function in name order
b() { echo b; }; a() { echo a; }; functions

--- functions + lists the names
b() { echo b; }; a() { echo a; }; functions +; functions + a

--- a name that is not a function fails quietly
functions nosuch; echo $?

--- -x sets the indentation
f() { if a; then b; fi; }; functions -x3 f; functions -x 2 f

--- -t marks a function traced, +t lists the traced ones
a() { :; }; b() { :; }; functions -t a; functions a; functions +t; functions +t a; functions +t

--- -c copies a function
a() { echo "I am $0"; }; functions -c a c; unfunction a; c; functions c

--- -m matches names
apple() { :; }; banana() { :; }; avocado() { :; }; functions +m 'a*'

--- -M with nothing lists nothing
functions -M; echo $?

--- typeset -f and +f
a() { echo a; }; typeset -f a; typeset +f; typeset -f nosuch; echo $?

--- whence's forms
alias ll='ls -l'; f() { :; }
whence ll echo if f; whence -v ll echo if nosuch; whence -w ll echo if f nosuch; whence -c f nosuch; echo $?

--- type is whence -v, where is whence -ca, and command -v takes every name
f() { :; }; alias ll='ls -l'; alias -g G='| grep'; x=$(type f); echo ${x% *}; type ll G while cd ls; type -w cd; where cd; command -v cd nosuch ll; echo $?; command -V nosuch; echo $?

--- which is whence -c
f() { echo f; }; alias ll='ls -l'; which f ll echo if

--- whence -f prints a function's text
f() { echo f; }; whence -f f

# --- autoload -------------------------------------------------------------------

--- an autoload stub prints as zsh's
autoload -Uz lazy; autoload lazy2; functions lazy lazy2; functions -u; whence -v lazy

--- -X inside a function loads it and runs it
d=$(mktemp -d); print 'echo loaded "$@"' >$d/ld; fpath=($d); ld() { autoload -X; }; ld a b; ld c; rm -r $d

--- functions -c loads an autoload first
d=$(mktemp -d); print 'echo I am $0' >$d/tbc; fpath=($d); autoload -Uz tbc; functions -c tbc copy; copy; tbc; rm -r $d

# --- $functions -----------------------------------------------------------------

--- $functions[name] is the body, a tab before each line
f() { echo a; if x; then y; fi }; print -r -- "[${functions[f]}]"; print -r -- "[$functions[nosuch]]"

--- assigning a key defines the function, += adds to it
functions[n]="echo hi; echo there"; functions n; n; functions[n]+=" ; echo more"; n

--- unsetting a key removes the function (zsh needs zsh/parameter loaded first)
: ${#functions}; n() { :; }; unset "functions[n]"; whence n; echo st=$?

--- keys, values and counts
b() { echo b; }; a() { echo a; }; print -l ${(ok)functions}; echo ${+functions[a]} ${+functions[zz]} ${#functions}

--- a function saved under another name and wrapped
f() { echo orig; }; functions[f_orig]=$functions[f]; f() { echo wrapped; f_orig; }; f; functions f_orig

--- an autoload's text
autoload lazy; print -r -- "[$functions[lazy]]"

--- functions: an assignment before a declaration is taken back whole
v=0; v=1 readonly v; v=2; echo $v; x=0; x=5 export x; typeset -p x; u=1 readonly u; echo ${u-none}
z=0; z=1 typeset -i z; typeset -p z; f() { local l=0; l=1 readonly l; l=4; echo $l; }; f

--- a function of zsh's own that lesh does not bring loads from the installed zsh (#486)
[[ -n $LESH_VERSION ]] && fpath=(); cd /; autoload -Uz vcs_info; vcs_info; print "[$vcs_info_msg_0_]" $+functions[VCS_INFO_get_cmd]; print ${(M)fpath:#/usr/share/zsh/5.9/functions}

--- a definition's name is expanded like a command's word (#486)
function {pp,is}_x() { echo $0; }; pp_x; is_x; W="a1 b1"; function ${=W} { echo "n $0"; }; a1; b1
"q w"() { echo qw; }; 'q w'; e\ f() { echo ef; }; "e f"; n=(a b); function x$^n { echo $0; }; xa; xb
function "x"y { echo $0; }; xy; (function a* { :; }; echo not here) 2>/dev/null; echo $?

--- unfunction -m, -- and its errors (#486)
f1() { :; }; f2() { :; }; g() { :; }; unfunction -m 'f*'; echo $? ${(ok)functions}; unfunction -m "zz*"; echo $?
unfunction -- g; echo $? ${#functions}; unfunction; echo $?; unfunction -m; echo $?; unfunction -x f1; echo $?; unfunction no; echo $?

--- mkdir d; print 'f() { print ${(%):-%x %I}; }' > d/src; . d/src; f; fun
mkdir d; print 'f() { print ${(%):-%x %I}; }' > d/src; . d/src; f; functions -c f g; g; k() { f; print ${(%):-%N}; }; k; print ${functions_source[f]} ${functions_source[g]}

--- mkdir d; print 'print hi' > d/h; autoload -Uz $PWD/d/h; print ${${func
mkdir d; print 'print hi' > d/h; autoload -Uz $PWD/d/h; print ${${functions_source[h]}#$PWD/}; h; print ${${functions_source[h]}#$PWD/}; autoload -Uz nope; print "[${functions_source[nope]}]"

--- functions(z)='print "(${(%):-%x})"'; z; print "(${functions_source(z)}
functions[z]='print "[${(%):-%x}]"'; z; print "[${functions_source[z]}]"
