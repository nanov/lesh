# bash's case modification, ${x^} ${x^^} ${x,} ${x,,} ${x~} ${x~~} and their
# patterns (#429), against bash 5.3 in a UTF-8 locale. zsh and dash call every
# one a bad substitution, and so do lesh's other presets.

--- each operator on a scalar, ASCII and beyond
x='hello World ünï'
echo "${x^^}" / "${x,,}" / "${x^}" / "${x,}" / "${x~~}" / "${x~}"
z=Δέλτα; echo "${z^^}" "${z,,}" "${z~~}"
s=ÿß; echo "${s^^}"

--- the pattern is matched against one character at a time
x='hello World'
echo "${x^^[lo]}" / "${x,,[W]}" / "${x^[h]}" / "${x^[e]}" / "${x^^?}" / "${x^^*}"
echo "${x^^ll}" / "${x^^[[:lower:]]}" / "${x~~[a-h]}"
p=l; echo "${x^^$p}"
y=ab; echo "${y^^"a"}"
x=abc; echo ${x^^[!b]} "${x^^\b}"
p='a*'; echo "${x^^$p}" "${x^^"$p"}"
s=héllo; echo "${s^^[é]}" "${s^^[[:alpha:]]}"

--- the positional parameters, each on its own
set -- abc dEf
echo "${@^^}" / "${*^}" / ${*~~}
IFS=x; echo "${*^}"; IFS=' '
set -- 'p q' r; printf '<%s>' ${@^} "${@^}" "${*^}"; echo

--- Arrays and hashes: each element before any join
a=(xy zW); echo "${a[*]^}" / "${a[@]^}" / "${a[1],,}" / "${a[@]:1}"
b=(ab cd); echo "${b[1]^}" "${b[@],,[A-Z]}"
a=(); echo "[${a[@]^^}]"
declare -A h=([k]=vv); echo "${h[@]^^}" "${h[k]^}"

--- unset and empty values, splitting, and where the value goes
echo "[${unset^^}]"; e=; echo "[${e^^}]"
w='a b'; printf '<%s>' ${w^^} "${w^^}"; echo
x=AbC; y=${x^^}; echo "$y"
case ABC in ${x^^}) echo matched;; esac
x='*'; echo ${x^^}
