# bash's indirect expansion and `@` operators (#469), where the Oils cases do
# not look.

--- ${!r}: a name that is unset, empty or no name drops the line
echo "${!unset}" 2>/dev/null; echo same line
echo $?
e=; echo "${!e}" 2>/dev/null; echo same line
b='a b'; echo "${!b}" 2>/dev/null; echo same line
set -- x; x=value; echo "${!1}" "[${!2}]"

--- ${!r}: an element, a whole array and an operator behind the name
a=(p 'q r' s); r='a[1]'; w='a[@]'
printf '<%s>' "${!r}" "${!w}" "${!r#q}" "${!w:1}"; echo
none=(); w='none[@]'; set -- "${!w}"; echo $#
i=v; : "${!i:=set}"; echo $v

--- ${!prefix*}: set names only, sorted, a local's included
pre_b=1 pre_a=2; declare pre_c
f() { local pre_z=1; IFS=,; echo "${!pre_*}"; printf '<%s>' "${!pre_@}"; echo; }
f

--- @Q: bytes that do not print, and nothing for an unset name
for t in $'a\tb\e[m' $'\xff\x01' "it's" ''; do echo "${t@Q}"; done
echo "[${unset@Q}]"

--- @A and @a: attributes, a name only declared, and the arguments
declare -ir n=3; declare -x e; a=(1 '2 3'); declare -A h=([k]='$v')
echo "${n@A} ${n@a}|${e@A}|${a@A}|${a[@]@A}|${h[@]@A}|${h[k]@a}"
set -- 'x y' z; echo "${@@A}" "${@@Q}"

--- @K is one word and @k a word for each
a=(1 '2 3'); printf '<%s>' "${a[@]@K}" "${a[@]@k}"; echo
