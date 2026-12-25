# bash's directory stack and its `builtin` (#469).

--- pushd and popd print the stack
cd /; pushd /tmp; pushd /usr; dirs +1; dirs -0; pushd; pushd +1; pushd -0; pushd -n /bin; dirs; pwd
popd -n; popd +1; popd -0; popd; pwd; echo ${#DIRSTACK[@]}

--- dirs: its listings
cd /; pushd /tmp >/dev/null; cd "$HOME"; pushd /usr > /dev/null; dirs -v; dirs -p; dirs -v +1; dirs -c; dirs; dirs -v

--- the directory stack: what is refused, and its status
cd /; for c in 'popd' 'popd +3' 'pushd' 'pushd /nonex' 'pushd a b' 'pushd +7' 'pushd +a' 'pushd -zz' 'popd a' 'dirs -x' 'dirs foo' 'dirs +9'; do
$c 2>/dev/null; echo $?; done; pwd; pushd /tmp >/dev/null; popd +7 2>/dev/null; echo $?; pwd

--- the directory stack with set -eu, functions, subshells and pipelines
set -eu; f() { pushd /tmp >/dev/null; pwd; popd > /dev/null; }; cd /; f; x=$(pushd /usr); echo "$x"; pwd
(pushd /tmp); pushd /usr && popd; echo ${DIRSTACK[@]}; pushd /tmp | cat; pwd; pushd /nonex 2>/dev/null; echo not here

--- builtin: options, and what is no builtin
builtin; echo $?; builtin --; echo $?; builtin -- false; echo $?; builtin nosuch 2>/dev/null; echo $?; builtin -x 2>/dev/null; echo $?

--- command builtin NAME
command builtin export a=1 b="x  y"; echo "$a $b"; f() { command builtin local z=5; echo $z; }; f; echo ${z-un}
echo() { printf 'F\n'; }; command command builtin echo ho; builtin command builtin eval 'builtin echo ev'
g() { command builtin return 3; }; g; printf '%s\n' $?; for i in 1 2; do command builtin break; done; printf '%s\n' $i
command builtin read x <<<"r v"; builtin echo "$x"; command builtin exit 4

--- a redirection to "$@" is as many files as it has fields
set -- a b; echo hi > "$@"; echo $?; ls; set -- one; echo hi > "$@"; echo $?; cat one; a=(p q); echo y > "${a[@]}"; echo $?
echo z > "${a[*]}"; cat 'p q'; m=u@v; echo w > "$m.${m%@*}"; ls; rm -f *
