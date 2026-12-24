# bash's namerefs (#469), where the Oils cases (nameref) do not look.

--- a write in a $( ) and in a subshell stays there
v=out; declare -n r=v; echo "$(r=in; echo $r $v) $v"; (r=in; echo $v); echo $v

--- the target is looked up at each use, a local one too
v=out; f() { local -n r=v; local v=loc; r=new; echo $v; }; f; echo $v

--- a target the shell itself reads
declare -n p=PATH o=OPTIND; old=$PATH; p=/nowhere; echo $PATH; p=$old; o=3; echo $OPTIND

--- arithmetic, +=, read, printf -v and getopts write the target
n=1; declare -n r=n; ((r++)); echo $n; r+=0; echo $n; read r <<<5; echo $n
printf -v r %d 6; echo $n; getopts ab r -b; echo $n

--- arrays and hashes behind a nameref
a=(1 2); declare -n r=a; r+=(3); r[0]=x; echo "${a[@]}" ${#r[@]} ${!r[@]}
declare -A h; declare -n k=h; k[a]=1; k+=([b]=2); unset 'k[a]'; echo ${!h[@]} ${h[b]}

--- an element whose subscript moves
a=(p q s); i=2; declare -n e='a[$i]'; echo $e; i=0; e=new; echo ${a[0]}

--- unset, unset -n, -R, -p and +n
x=1; declare -n r=x; [[ -R r ]]; echo $?; [[ -R x ]]; echo $?; declare -p r
unset r; echo "${x-gone}"; r=2; echo $x; declare +n r; declare -p r; declare -n r=x; unset -n r; echo "${r-gone} $x"

--- a chain, and the name at its end
v=1; declare -n a=b b=v; a=2; echo $v ${!a}

--- a circle is reported and is no variable
declare -n a=b b=a; echo "[$a]"

--- for gives the nameref a new target
x=1 y=2; declare -n r; for r in x y; do echo $r; r=9; done; echo $x$y
