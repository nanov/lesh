# Which binding `unset`, `local` and an assignment before a command reach
# (#469), where the Oils cases do not look.

--- scopes: an assignment before a function is its local, exported, until `local` takes it over
u() { unset -v "$1"; }
f() { declare -p v; unset v; echo "${v-none}"; }; v=g; v=t f; echo "$v"
f() { local v; local -p; u v; echo "${v-none}"; }; v=t f; echo "$v"
f() { u v; v=new; }; v=t f; echo "$v"; f() { v=x; }; v=t f; echo "$v"
f() { g() { local v; echo "[${v-none}]"; }; g; local v=u; g; }; v=t f
f() { return 3; }; v=t f; echo $? $v

--- scopes: `eval`, `.` and `unset` bind what is assigned before them
v=g; v=t eval 'v=new; w=1'; echo $v $w; v=t eval 'unset v; echo $v; v=5'; echo $v
v=1 v=2 eval 'unset v; echo $v; unset v; echo ${v-none}'; echo ${v-none}
v=g; v=t . /dev/stdin <<<'echo $v; unset v; echo $v'; echo $v; v=t unset v; echo $v
for i in 1 2; do v=t eval break; done; echo $i $v; f() { v=u eval 'return 4'; }; v=t f; echo $? $v

--- scopes: the binding has none of the attributes of the one it hides
declare -a a=(1 2 3); a=t eval 'declare -p a'; declare -p a
declare -i n=1; n=1+1 eval 'declare -p n'; declare -p n; v=g; v+=x eval 'echo $v'; echo $v

--- scopes: the same in a command substitution, which leaves the caller's alone
u() { unset -v "$1"; }; v=g
f() { echo "$(u v; echo $v) $v $(local v; unset v; echo ${v-none})"; unset v; echo $v; }; v=t f

--- scopes: IFS and PATH come back with the binding
u() { unset -v "$1"; }; x=a:b:c
f() { local IFS=:; g; set -- $x; echo $#; }; g() { unset IFS; set -- $x; echo $#; }; f
IFS=: f; f() { local PATH=/nope; u PATH; ls / >/dev/null && echo ok; }; f

--- scopes: an assignment before `local` and `declare`
f() { v=1 local v; echo "$v"; v=2 local v=3; echo "$v"; v=4 declare v; echo "$v"; v=5 unset v; echo "$v"; }
v=g; f; echo "$v"; v=1 declare v; echo "$v"

--- scopes: what export, readonly and declare -x keep of an assignment before them
v=1 export v; declare -p v; w=0; w=1 export w=2; declare -p w; v=2 export v; echo $v
x=1 readonly x; declare -p x; y=1 declare -x y; declare -p y; declare -i d=5; d=6 export d; declare -p d
f() { local e=0; e=1 export e; declare -p e; }; f; echo ${e-none}
g() { export q; }; q=1 g; echo ${q-none}; r=1 eval 'readonly r'; echo ${r-none}

--- scopes: names bash does not let go of
(unset PPID) 2>/dev/null; echo $?; (UID=5; echo no) 2>/dev/null; echo $?
f() { local FUNCNAME; echo $? $FUNCNAME; }; f 2>/dev/null; f() { local FUNCNAME=x; echo $? $FUNCNAME; }; f 2>/dev/null

--- scopes: $BASHPID is the process that reads it, functions included
[ $BASHPID = $$ ] && echo same; f() { echo $BASHPID; }
for p in "$(echo $BASHPID)" "$(f)" "$(eval 'echo $BASHPID')"; do [ "$p" != $$ ] && echo other; done
(f; echo $BASHPID) | uniq | grep -c .; ([ $BASHPID != $$ ] && echo other); echo $BASHPID | { read p; [ "$p" != $$ ] && echo other; }; BASHPID=3; [ $BASHPID = $$ ]; echo $?

--- scopes: $BASHPID under another name
r() { [[ $1 == $$ ]] && echo "$2 same" || echo "$2 other"; }; v=BASHPID
x=$(echo ${!v}); r $x indirect; x=$(echo $(echo ${!v})); r $x nested; x=$(echo $((v))); r $x arithmetic
x=$(echo one; echo ${!v}$(echo effect >>log)); r ${x#*$'\n'} effects; cat log; x=$(echo "${!v:-q}" ${!v%x} "${!v:0:9}"); set -- $x; r $1 operators; [[ $1 == $2 && $2 == $3 ]] && echo equal
(r ${!v} subshell); r ${!v} top; r $((v)) top; declare -n ref=BASHPID; x=$(echo $ref); r $x reference; f() { echo $ref; }; x=$(f); r $x function

--- scopes: $BASHPID in an alias
r() { [[ $1 == $$ ]] && echo "$2 same" || echo "$2 other"; }; shopt -s expand_aliases
alias p='echo $BASHPID'
x=$(p); r $x alias; x=$(echo a
p); r ${x#a?} line; g() { p; }
x=$(g); r $x function; r $(eval p) eval

--- scopes: local - gives the set options back, and shopt's not
f() { local -; set -fu; shopt -s nullglob; echo $-; g; echo $-; }; g() { local - x=1; set +f; echo "$- $x"; }
echo $-; f; echo $-; shopt nullglob; h() { set -f; local -; set +f; }; h; echo $-

--- scopes: $BASH_SUBSHELL, $BASH_ARGV0, $SRANDOM, $GROUPS and $DIRSTACK
f() { echo $BASH_SUBSHELL; }; f; x=$(f); echo $x; (f; (f)); (f) | cat; f | cat; : | { f; }; (f) & wait; echo $(echo $BASH_SUBSHELL $(f)); cat <(f); BASH_SUBSHELL=7; (f); f
BASH_SUBSHELL=0; echo $BASH_SUBSHELL | cat; eval 'echo $BASH_SUBSHELL' | cat; echo $(echo $BASH_SUBSHELL) | cat; echo $BASH_SUBSHELL | cat & wait; (f) 2>&1 | cat; (echo $BASH_SUBSHELL | cat)
BASH_ARGV0=me; echo "$0 $BASH_ARGV0"; [[ $SRANDOM == $SRANDOM ]]; echo $?; [[ $GROUPS == $(id -g) ]]; echo $?; GROUPS=3; echo $?
cd /; pushd /tmp >/dev/null; echo ${#DIRSTACK[@]} "${DIRSTACK[@]}"

--- conditional: ;;& goes on testing
f() { case $1 in a*) echo a ;;& *b) echo b ;;& z) echo z;; *c*) echo c ;& q) echo q ;;& *) echo d; esac; }
f ab; f acb; f z; f x; case x in x) false ;;& y) ;; esac; echo $?; eval "$(declare -f f)"; f acb

--- scopes: a subshell has $RANDOM numbers of its own, and its seed stays there (#471)
RANDOM=5; a=$RANDOM; b=$RANDOM; RANDOM=5
x=$(echo $RANDOM$RANDOM$RANDOM); y=$(echo $RANDOM$RANDOM$RANDOM); [[ $x == $y ]]; echo $?
x=$( (echo $RANDOM$RANDOM$RANDOM) ); y=$({ echo $RANDOM$RANDOM$RANDOM; } | cat); [[ $x == $y ]]; echo $?
x=$(RANDOM=5; echo $RANDOM $RANDOM); [[ $x == "$a $b" ]]; echo $?
(RANDOM=9; : $RANDOM); [[ "$RANDOM $RANDOM" == "$a $b" ]]; echo $?
