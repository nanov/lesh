# What bash scripts that trace and debug themselves ask for (#469):
# BASH_XTRACEFD, `shopt -s extdebug`, and beside them the two shopt options
# about scopes and descriptors, localvar_inherit and varredir_close.

--- xtracefd: a trace goes to the descriptor, and is back on stderr after unset
exec 5>tr; BASH_XTRACEFD=5; set -x; echo a; f() { echo b; }; f; (echo c); x=$(echo $(echo d))
eval 'eval "echo e"' 2>/dev/null; { echo k; } 2>&1; unset BASH_XTRACEFD
{ set +x; } 2>/dev/null; cat tr; rm tr; echo h >&5; echo $?

--- xtracefd: the stages of a pipeline, which trace in any order
exec 5>tr; BASH_XTRACEFD=5; set -x; echo z | tr a-z A-Z; { echo k; } 2>&1 | cat; unset BASH_XTRACEFD
{ set +x; } 2>/dev/null; sort tr

--- xtracefd: what is no descriptor changes nothing, and an empty value closes
BASH_XTRACEFD=abc; echo $? "[$BASH_XTRACEFD]"
exec 5>o5 6>o6; BASH_XTRACEFD=5; BASH_XTRACEFD=6; echo a >&5; echo $?
BASH_XTRACEFD=77; set -x; echo b; set +x; cat o6; BASH_XTRACEFD=; echo c >&6; echo $?; rm o5 o6

--- xtracefd: a local one, one in a `$( )` and one in the environment
exec {BASH_XTRACEFD}>tr 9>child; set -x; f() { local BASH_XTRACEFD=9; echo in; }; f; echo out
x=$(unset BASH_XTRACEFD; echo sub) 2>/dev/null; echo still
export BASH_XTRACEFD=9; $SH -xc 'echo inner'; set +x; cat child | tail -2; grep -c still tr; rm tr child

--- extdebug: declare -F says where a function is
f() { :; }
g()
{ :; }
place() { declare -F "$@" | cut -d' ' -f1,2; }
declare -F f g; shopt -s extdebug; echo $?; place f g; declare -F
echo 'h() { :; }' > lib; . ./lib; declare -F h nope; echo $?
eval '
k() { :; }'; place k; rm lib; shopt -u extdebug; declare -F f

--- extdebug: it brings errtrace and functrace, and takes them along
shopt -s extdebug; set -o | grep trace; echo $-; f() { false; }; trap 'echo err' ERR; f; trap - ERR
shopt -u extdebug; set -o | grep trace; echo $-

--- extdebug: a DEBUG trap that fails skips the command
shopt -s extdebug; trap '[[ $BASH_COMMAND != "echo skip"* ]]' DEBUG
echo a; false; echo skip; echo $?; echo skip || echo no; x=$(echo skip; echo q); echo "[$x]"
if echo skip; then echo then; fi; for i in 1 2; do echo skip $i; echo $i; done
f() { echo skip; echo in f; }; f; f | cat; (echo skip; echo sub); trap - DEBUG; echo skip end

--- extdebug: and skips one round of a loop, a case, a test
shopt -s extdebug; n=0 m=0
trap 'case $BASH_COMMAND in for*) [ $((++n)) != 2 ];; case*|"[["*) false;; "((i"*) [ $((++m)) != 4 ];; esac' DEBUG
for i in 1 2 3; do echo $i; done; case x in x) echo c;; esac; echo $?
for ((i=0;i<3;i++)); do echo a$i; done; [[ a == b ]]; echo $?

--- extdebug: status 2 returns from the function or the dot script
shopt -s extdebug; trap '[ "$BASH_COMMAND" != "echo ret" ] || (exit 2)' DEBUG
f() { for i in 1 2; do echo $i; echo ret; echo no; done; echo no; }; f; echo $?
g() { f; echo g $?; }; g; x=$(f); echo "[$x] $?"; if f; then :; else echo else $?; fi
echo ret; echo top $?; printf 'echo s\necho ret\necho no\n' > lib; . ./lib; echo $?; rm lib

--- extdebug: BASH_ARGC and BASH_ARGV hold the calls' arguments
show() { echo "${BASH_ARGC[*]} - ${BASH_ARGV[*]}"; }
shopt -s extdebug; show 1 2; f() { show; shift; g "$1 z"; show x; }; g() { show "$@"; return 3; }
f a b c; show; echo 'show' > lib; . ./lib; . ./lib p q; rm lib; x=$(f 7); echo "$x"; f 8 | cat; (f 9)
r() { [ $1 = 0 ] && { show; return; }; r $(($1-1)); }; r 3; set -eu; f 1 2; echo "${#BASH_ARGV[@]}"
unset BASH_ARGV 2>/dev/null || echo $?; BASH_ARGC=3; declare -p BASH_ARGC BASH_ARGV

--- extdebug: the script's own arguments are below them
printf 'f() { echo "${BASH_ARGC[*]} - ${BASH_ARGV[*]}"; }; f; set -- n; f z; shopt -s extdebug; f z' > s
$SH ./s a b; rm s

--- localvar_inherit: a local begins as its caller's
x=1; declare -i n=5; declare -a a=(1 2); declare -A h=([k]=v); declare -x ex=q; declare -u up=abc
f() { local x n a h up ex new; declare -p x n a h up ex new; x=2; n=1+1; }
f; shopt -s localvar_inherit; f; echo $x $n
g() { local x=7; k; }; k() { local x; echo $x; local x=8; echo $x; }; g; echo $x
m() { local -a x; declare -p x; local a=5; declare -p a; local up; x=2; echo $(local n; n+=1; echo $n); }; m
declare -p x a

--- localvar_inherit: local -I asks for one, whatever the option says
x=1; n=(1 2 3); f() { local x; echo "[${x-unset}]"; local -I y=2 n+=(4); declare -p y n; }; f; declare -p n
g() { local -r a=1; local -i i=4; h; echo $a $i; }; h() { local -I a i; a=2; i+=1; echo $a $i; }; g 2>/dev/null
y=3; set -u; k() { local -I y nope; echo $y ${nope-unset}; y=4; }; k; echo $y
(readonly q=3; j() { local -I q; echo $?; }; j) 2>/dev/null

--- local: a local of an exported name is exported
export x=1; f() { local x=2; env | grep ^x=; g; }; g() { local x; x=5; env | grep ^x=; }; f; env | grep ^x=

--- varredir_close: a named descriptor closes with its command
{ echo x; } {a}>o1; echo later >&$a; echo $?; cat o1; shopt -s varredir_close
{ echo x >&$b; } {b}>o2; cat o2; (echo later >&$b) 2>/dev/null; echo $?
exec {c}>o3; echo kept >&$c; cat o3; f() { echo in >&$d; }; f {d}>o4; cat o4; (echo l >&$d) 2>/dev/null; echo $?
while read -r -u $e l; do echo "r $l"; done {e}<o4; : {h}<<<here; (cat <&$h) 2>/dev/null; echo $?
/bin/echo {i}>o1 ext; cat o1; x=$( { echo s >&$j; } {j}>o1; cat o1); echo $x; rm o1 o2 o3 o4

--- set -x: for, case and (( )) trace as bash writes them
{ set -x; case a in b|c) :;; a) :;; esac; for i in a b; do :; done; (( 1 )); for ((i=0;i<1;i++)); do :; done; while (( i++ < 2 )); do :; done; set +x; } 2>&1
