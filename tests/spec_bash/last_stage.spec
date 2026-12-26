# The last stage of a pipeline when it is shell code (#347): sh and bash give it a
# subshell, which is a layer and not a process, and zsh runs it in the shell.
# What it changes stays inside, or comes out, either way.

--- echo a | read x; echo "($x) $?"
echo a | read x; echo "[$x] $?"

--- x=1; echo a b | while read x y; do echo "$y$x"; cd /; z=5; trap 'echo 
at=$PWD; x=1; echo a b | while read x y; do echo "$y$x"; cd /; z=5; trap 'echo t' USR1; exec 7</dev/null; done; echo "$x [$z]"; [ "$at" = "$PWD" ] && echo there; trap; (: <&7) 2>/dev/null || echo no7

--- echo a | false | read x; echo "${PIPESTATUS(@)}"; echo a | (exit 3); e
echo a | false | read x; echo "${PIPESTATUS[@]}"; echo a | (exit 3); echo "${PIPESTATUS[@]}"; echo a | { read x; exit 4; }; echo "${PIPESTATUS[@]} $x"

--- set -o pipefail; printf -v v x; false | read x; echo $?; echo a | read
set -o pipefail; printf -v v x; false | read x; echo $?; echo a | read x; echo $?; { exit 6; } | read x; echo $?

--- f() { echo a | return 3; echo "st $?"; echo a | { read q; return 5; };
f() { echo a | return 3; echo "st $?"; echo a | { read q; return 5; }; echo "st $?"; }; f; echo after

--- for i in 1 2; do echo a | break; echo in $i; echo a | { read x; contin
exec 2>/dev/null; for i in 1 2; do echo a | break; echo in $i; echo a | { read x; continue; }; echo b $i; done

--- echo a | exit 7; echo "$?"; echo b
echo a | exit 7; echo "$?"; echo b

--- set -e; echo a | { read x; false; echo no; }; echo not reached
set -e; echo a | { read x; false; echo no; }; echo not reached

--- set -e; if echo a | { read x; false; echo yes; }; then echo then; fi; 
set -e; if echo a | { read x; false; echo yes; }; then echo then; fi; echo a | grep -q b || echo or; echo end

--- seq 1 5 | while read n; do /bin/echo "n $n"; done; echo done
seq 1 5 | while read n; do /bin/echo "n $n"; done; echo done

--- seq 1 5 | while read n; do cat; done
seq 1 5 | while read n; do cat; done

--- printf '%s\n' 1 2 3 | { read a; cat; read b; echo "$a ($b)"; }
printf '%s\n' 1 2 3 | { read a; cat; read b; echo "$a [$b]"; }

--- x=$(echo a b | while read p q; do echo "$q $p"; /bin/echo ext; done; e
x=$(echo a b | while read p q; do echo "$q $p"; /bin/echo ext; done; echo tail); echo "$x"

--- x=$(echo a | read v; echo "$? ($v)"); echo "$x"; y=$(echo q | { read v
x=$(echo a | read v; echo "$? [$v]"); echo "$x"; y=$(echo q | { read v; echo "<$v>"; }); echo "$y"

--- c=cat; x=$(:; echo hi | $c); echo "($x)"; echo hi | $c; x=$(:; echo hi
c=cat; x=$(:; echo hi | $c); echo "[$x]"; echo hi | $c; x=$(:; echo hi | $c | $c); echo "[$x]"

--- yes | { read a; echo $a; }; yes | read a; echo $?
yes | { read a; echo $a; }; yes | read a; echo $?

--- awk 'BEGIN{for(i=0;i<20000;i++)print "line " i}' | { n=0; while read a
awk 'BEGIN{for(i=0;i<20000;i++)print "line " i}' | { n=0; while read a b; do n=$((n+1)); done; echo $n $b; }

--- s=$(awk 'BEGIN{for(i=0;i<20000;i++)print "line " i}'); echo "$s" | { n
s=$(awk 'BEGIN{for(i=0;i<20000;i++)print "line " i}'); echo "$s" | { n=0; while read a b; do n=$((n+1)); done; echo $n $b; }; echo "$s" | read q; echo $?; echo "$s" | (read q; echo $q)

--- echo a | ( read x; echo $x; exit 2 ); echo $?
echo a | ( read x; echo $x; exit 2 ); echo $?

--- trap 'echo bye' EXIT; echo a | { read x; trap 'echo inner' EXIT; }; ec
trap 'echo bye' EXIT; echo a | { read x; trap 'echo inner' EXIT; }; echo a | read x; echo a | { exit 3; }; echo $?

--- echo a | { read x; echo $BASH_SUBSHELL; }; echo a | (read x; echo $BAS
echo a | { read x; echo $BASH_SUBSHELL; }; echo a | (read x; echo $BASH_SUBSHELL); echo $BASH_SUBSHELL | cat; echo $BASH_SUBSHELL | { read v; echo $v; }; [ "$BASHPID" = "$$" ] && echo same; echo a | { [ "$BASHPID" = "$$" ] || echo differs; }

--- sleep 0.1 & p=$!; echo a | read x; ( "$p" = "$!" ) && echo same; wait 
sleep 0.1 & p=$!; echo a | read x; [ "$p" = "$!" ] && echo same; wait $p; echo $?

--- echo a | { sleep 0.05 & wait; echo $?; }; echo a | { sleep 0.05 & wait
echo a | { sleep 0.05 & wait; echo $?; }; echo a | { sleep 0.05 & wait $!; echo $?; }

--- f() { read x; echo "f $x"; x=in; }; x=out; echo a | f; echo $x; echo a
f() { read x; echo "f $x"; x=in; }; x=out; echo a | f; echo $x; echo a | f | cat; echo a | cat | f

--- echo a | { echo err >&2; read x; echo $x; } 2>&1 | tr a-z A-Z
echo a | { echo err >&2; read x; echo $x; } 2>&1 | tr a-z A-Z

--- echo 'x y' | { read a b; echo "$b" > out; }; cat out; echo data | cat 
echo 'x y' | { read a b; echo "$b" > out; }; cat out; echo data | cat > o2; cat o2; echo zz | read v < o2; echo "$v"

--- echo a | exec cat; echo after; echo b | { exec cat; echo no; }; echo a
echo a | exec cat; echo after; echo b | { exec cat; echo no; }; echo after2

--- echo a | { read x; kill -TERM $$; sleep 1; }; echo $?
echo a | { read x; kill -TERM $$; sleep 1; }; echo $?

--- echo a | { read x; kill -TERM $BASHPID; echo no; }; echo $?
exec 2>/dev/null; echo a | { read x; kill -TERM $BASHPID; echo no; }; echo $?

--- sh -c 'exit 3' | { read x || echo "eof $?"; }; echo $?
sh -c 'exit 3' | { read x || echo "eof $?"; }; echo $?

--- unset v; echo a | : ${v=1}; echo "($v)"; echo a | v=2; echo "($v)"
unset v; echo a | : ${v=1}; echo "[$v]"; echo a | v=2; echo "[$v]"

--- readonly r=1; echo a | { r=2; echo no; } 2>/dev/null; echo "alive"
readonly r=1; echo a | { r=2; echo no; } 2>/dev/null; echo "alive"

--- umask 022; echo a | umask 077; umask; echo a | set -f; echo /et(c); ec
umask 022; echo a | umask 077; umask; echo a | set -f; echo /et[c]; echo a | set -- 1 2; echo $#; alias zz=1; echo a | unalias zz; alias zz

--- echo a | { f() { echo def; }; f; }; f 2>/dev/null; echo $?
echo a | { f() { echo def; }; f; }; f 2>/dev/null; echo $?

--- ! echo a | read x; echo $?; echo a | read x && echo ok; : | read x || 
! echo a | read x; echo $?; echo a | read x && echo ok; : | read x || echo eof

--- shopt -s lastpipe; echo a | read x; echo "$x"; shopt -u lastpipe; echo
shopt -s lastpipe; echo a | read x; echo "$x"; shopt -u lastpipe; echo b | read x; echo "$x"

--- echo a b | read -a arr; echo "${#arr(@)}"; printf '1\n2\n' | mapfile m
echo a b | read -a arr; echo "${#arr[@]}"; printf '1\n2\n' | mapfile m; echo "${#m[@]}"; printf '1\n2\n' | { mapfile m; echo "${#m[@]}"; }

--- declare -A h; h(a)=1; echo x | { h(a)=2; h(b)=3; }; echo "${h(a)} ${#h
declare -A h; h[a]=1; echo x | { h[a]=2; h[b]=3; }; echo "${h[a]} ${#h[@]}"; n=1; echo x | ((n++)); echo $n; echo a | [[ -n $n ]]; echo $?

--- echo outer | { read a; echo inner | { read b; echo "$a $b"; }; echo "(
echo outer | { read a; echo inner | { read b; echo "$a $b"; }; echo "[$b]"; }; echo "[$a]"

--- i=0; while ( $i -lt 300 ); do echo $i | read x; echo $i | while read y
i=0; while [ $i -lt 300 ]; do echo $i | read x; echo $i | while read y; do z=$y; done; i=$((i+1)); done; echo "$i [$x$y$z]"

--- OPTIND=1; set -- -a -b; getopts ab o; echo x | getopts ab o; echo $o $
OPTIND=1; set -- -a -b; getopts ab o; echo x | getopts ab o; echo $o $OPTIND; getopts ab o; echo $o

--- cd /tmp; echo a | cd /; pwd; echo b | { cd /usr; pwd; }; pwd
cd /tmp; echo a | cd /; pwd; echo b | { cd /usr; pwd; }; pwd
