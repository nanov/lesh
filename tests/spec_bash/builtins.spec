--- echo takes -n, -e and -E
echo -e 'a\tb'; echo -ne 'x\n'; echo -E 'a\nb'; echo -z 'a\n'; echo - -n b

--- a local name with no value is unset
x=1; f() { local x; echo "[${x-unset}]"; x=2; }; f; echo "$x"

--- builtins: enable -n takes a builtin away, and enable gives it back
enable -n test :; enable -n; type -t test; x=$(enable test; type -t test); echo "$x $(type -t test)"; : 2>/dev/null; echo $?
f() { command -v test; builtin test a 2>/dev/null; echo $?; }; f; enable test :; type -t test :; enable nosuch 2>/dev/null; echo $?

--- builtins: printf's %q, %Q and %(format)T
printf '[%q]' '' 'a b' "it's" $'a\nb' '~x' 'a=~b' '#a' 'a,b' '%@+=' $'\x7f'; printf '[%8q|%.3q|%#q]\n' 'a b' 'a b c' 'a b'; printf '[%.3Q|%10.3Q]\n' 'a b c' 'a b c'
export TZ=UTC0; printf '%(%F %T)T|%()T|%8(%Y)T|%(a(b)%%)T\n' 86399 0 0 0; TZ=Asia/Tokyo; printf '%(%H %Z)T\n' 0
[[ $(printf '%(%s)T') -ge $(printf '%(%s)T' -2) ]]; echo $?; printf 'ab%n' n; echo "$n"; printf '\x41\u00e9 %ld %d\n' 5 "'é"

--- builtins: wait -n takes the first job to end, and -p names it
(sleep .4; exit 3) & a=$!; (sleep .1; exit 4) & b=$!; wait -n -p v; echo $? $((v == b)); wait -n $a; echo $?; wait $a; echo $?
wait -n; echo $?; wait -n -p v 99999 2>/dev/null; echo "$? ${v-unset}"; false | (sleep .1; exit 9) & wait -fn; echo $?
trap 'echo usr' USR1; (sleep .1; kill -USR1 $$; sleep .2; exit 3) & wait -n; echo $?; wait -n; echo $?

--- the usual tests of $BASH_VERSION and $BASH_VERSINFO (#469)
[[ $BASH_VERSION == 5* ]] && echo a; (( BASH_VERSINFO[0] >= 4 )) && echo b; [ "$(printf '%s\n' 4.4 "$BASH_VERSION" | sort -V | head -n1)" = 4.4 ] && echo c
[[ $BASH_VERSION =~ ^([0-9]+)\.([0-9]+)\.([0-9]+)\(([0-9]+)\)-(.*)$ ]]; for i in 1 2 3 4 5; do [[ ${BASH_REMATCH[i]} == "${BASH_VERSINFO[i - 1]}" ]] || echo "field $i"; done; [[ $MACHTYPE == "${BASH_VERSINFO[5]}" ]]; echo $? ${#BASH_VERSINFO[@]}
declare -p BASH_VERSINFO | cut -d= -f1; (unset BASH_VERSINFO) 2>/dev/null; echo $?; env | grep -c BASH_VERS; BASH_VERSION=x; echo $BASH_VERSION; (BASH_VERSINFO[0]=3; echo no) 2>/dev/null; echo $?

--- $"..." and $[...] in every place (#469)
x=X; case $"a b" in $"a"\ b) echo y;; esac; v=$"q  $x"; echo "$v" "a$" "$"x$; [[ 'a.' =~ $"." ]] && echo re; a=($"m n" o); echo ${#a[@]} `echo $"bq"`; cat <<E1
$"in here" $[1 + 2]
E1
b=(3 4); i=1; echo $[b[$i] * 2] "$[ (1+2)*3 ]" x$[i==1?5:6]y; (set -x; echo a=b '~' x=~ '#' a# $'a\003' "q'r") 2>&1

--- a tilde in an argument that looks like an assignment (#469)
echo x=~nobody_x --p=~/x 1x=~ "x"=~ y:~ | cat; [[ $(echo if=~/a:~) == "if=$(echo ~)/a:$(echo ~)" ]]; echo $?; a=(x=~ q=a:~); echo "${a[@]}"; set -o posix; echo x=~/a

--- a target of no word or several, a closed descriptor above 9, and {fd}>&- (#469)
d=$(mktemp -d); cd "$d"; f=; echo a > $f; echo $?; f='1 2'; echo a >> $f; echo $?; echo a &> $f; echo $?; echo a > "$f"; echo b > {a,b}; echo $?; f=x; echo c > $f$f; ls; (echo x >&10); echo $?; exec {n}> z; : {n}>&-; echo ok >&$n; exec {n}>&-; echo $?; (echo bad >&$n) 2>/dev/null; echo $?; cat z; cd /; rm -r "$d"

--- an array in front of a command is text for it, and a subscripted name nothing (#469)
x="1 2"; B=($x "a b"   'c') printenv B; echo "[${B[*]}]"; f() { echo "$B|${#B[@]}"; }; a=0 B=(1 2) b[0]=2 f; echo $? "${b[*]}"

--- subscripts given to unset, declare and read are expanded once more (#469)
declare -A A; key='a b'; A[$key]=1 A['$key']=2; unset 'A[$key]'; echo "${!A[@]}"; unset "A[\\\$key]"; declare 'A["y y"]=1'; read 'A[$key]' <<< r; echo "${A['y y']}${A[$key]}${#A[@]}"; a=(1 2 3); i=1; unset 'a[$i]' 'a["2"]'; echo ${a[@]}

--- a lone - is an operand, not the end of the options as in zsh (#347)
echo l | { read - a; echo $?; } 2>/dev/null; umask - 022 2>/dev/null; echo $?; alias - x=1 2>/dev/null; echo $?
