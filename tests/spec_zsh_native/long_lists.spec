# A loop over a long word list runs its body in memory of its own (#334); these
# leave such a loop in every way there is.

--- the words are still there after the body has used memory
n=0; for i in $(seq 1 3000); do x=$i-$n; n=$((n+i)); y=${x%-*}; done; echo $n $x $y

--- break, continue and a nested loop
for i in $(seq 1 3000); do for j in $(seq 1 2000); do [ $j -gt 1500 ] && break; [ $i = 3 ] && continue 2; done; [ $i = 5 ] && break; done; echo $i $j

--- break 2 from the inner loop
for i in $(seq 1 3000); do for j in $(seq 1 2000); do [ $j = 1800 ] && break 2; done; done; echo $i $j

--- return from a function in the loop, and the loop after it
f() { for k in $(seq 1 3000); do [ $k = 2500 ] && return 7; done; }; for i in $(seq 1 3000); do f; s=$?; [ $i = 3 ] && break; done; echo $i $k $s; for i in a b; do echo $i; done

--- exit in the loop, with a trap
trap 'echo bye $i' EXIT; for i in $(seq 1 3000); do [ $i = 2999 ] && exit 3; done

--- a substitution and a subshell in the loop
r=; for i in $(seq 1 3000); do case $i in 7|2900) r="$r$(for j in $(seq 1 2000); do :; done; echo $i$j)"; (i=x; echo $i);; esac; done; echo $r $i

--- a while loop inside
for i in $(seq 1 2500); do n=0; while [ $n -lt 2 ]; do n=$((n+1)); done; done; echo $i $n

--- the positional parameters, changed in the body
set -- $(seq 1 3000); for i do set -- a b; done; echo $i $#

--- a function called with the words
f() { for i in "$@"; do last=$i; done; echo $# $last $1; }; f $(seq 1 3000)

--- ${a:|b} and ${a:*b} of short and long lists, repeats and empty words kept
a=(x '' y x z y); b=(y '' q); print -rl -- "${(@)a:|b}" -- "${(@)a:*b}"; b=(); print ${#${a:|b}} ${#${(@)a:*b}}; a=({1..300} 7 7 ''); b=({5..290} '' {5..9}); print -r -- ${a:|b}; print ${#${(@)a:*b}} "${(@)${(@)a:*b}[-3,-1]}|"

--- a call with many locals: made again, unset, under a prefix, and hidden by a call inside
i() { local v{30..80}=i v7=i; v8=w; echo $v7 $v40 $v90; }; f() { local v{1..100}=f; local v5 v6=g; unset v9; local v9=n; v10=p eval 'local v10; v10=q'; i; v11=p i; echo $v5 $v6 $v8 $v9 $v10 $v11 $v40 $#; }; v40=g v9=o v101=z; f; (f; echo $v40); x=$(f; local v3=s; echo $v3 $v9); echo $x; f 1; echo $v40 $v9 $v101 ${+v5}
