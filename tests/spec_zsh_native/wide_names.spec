# Parameter names with letters beyond ASCII (#499, D07multibyte 172 and 284):
# letters and digits of any script, first too; no marks, numbers or symbols.

--- a name with umlauts, unbraced, braced, counted and in arithmetic
größe=3; print $größe ${größe} "$größe" ${#größe} $#größe $(( größe + 1 )) $((größe++)) $größe

--- letters of other scripts
ß=1 名=2 あ=3 한글=4 ª=5 µ=6 ʰ=7 𝐀=8; print $ß $名 $あ $한글 $ª $µ $ʰ $𝐀

--- a digit of another script is a letter here, first too
٣=3; a٣=4; print $٣ $a٣ ${٣} $((٣+1)); set -- x; print $1ä

--- marks, numbers and symbols end a name
a=1; print "$a€ $a² $aⅧ $a½ $a① $a😀 $a‿"; e=2; print $'"$e\u0301"' "$é"

--- and make no assignment
€=3; ²=3; Ⅷ=3; a€=3; print st $?

--- bytes that are no UTF-8 end a name
eval $'a=1; print -r -- "$a\xc3" "$a\xe4b" "$a\xc1\x81"' | od -An -tx1
eval $'\xe4=1'; print st $?

--- a character that is cut short ends it, a whole one goes on
eval $'aä=1; a=2; print -r -- "$a\xc3\xa4" "$a\xc3"' | od -An -tx1

--- declarations
typeset ä=1; typeset -i ö=2; typeset -a ü=(a b); typeset -A ß=(k v); readonly é=3; typeset -p ä ö ü ß é
integer ñ=4; float -F 2 ø=5; print $ñ $ø; typeset -Z3 å=5; print $å
f() { local ä=in; g }; g() { print $ä }; f; print $ä

--- export, and an assignment before a command
export ä=x; /usr/bin/env | /usr/bin/grep "=x"; ö=y /usr/bin/env | /usr/bin/grep "=y"; print "[$ö]"

--- arrays: a list, an element, a slice, a search, an append
ä=(1 2 3); print $ä[2] ${ä[2]} $ä[(r)3] ${#ä} "$ä[1]" $#ä; ä[2]=x; ä+=(4); print $ä; ä[1,2]=(); print $ä $ä[1]é

--- a hash
typeset -A ä; ä[k]=v; ä+=(ö w); print ${ä[k]} $ä[ö] ${(ok)ä} ${ä[(r)w]}

--- operators, flags and switches
ä=/x/y.z; print ${ä:t} $ä:h ${ä#/} ${ä/x/w} ${ä:1:2} ${(U)ä} ${ä:-n} ${ä:+y} ${ö:-n} $=ä $~ä $^ä $+ä $+ö ${+ä} ${(t)ä}
: ${ö:=7}; print $ö; : ${ö::=8}; print $ö; b=ä; print ${(P)b} ${(P)${b}}

--- the unset
print "[$ä]"; print ${ä?gone}

--- under nounset
setopt nounset; print $ä

--- read, getopts, printf -v, print -v, set -A, unset
read ä <<< q; print $ä; read -A ä <<< 'a b'; print $ä[2]; set -- -a; getopts ab ö; print $ö
printf -v ä %s 3; print $ä; print -v ö hi; print $ö; set -A ä 1 2; print $ä; unset ä; print "[$ä]"

--- names the builtins refuse
typeset ä€=1
read ä€ < /dev/null
unset ä€

--- for, select's name and foreach
for ä in 1 2; do print $ä; done; for ä b in 1 2 3 4; do print $ä$b; done; for ä (x y) print $ä
foreach ä (1 2) print $ä; end; for ٣ in d; do print $٣; done

--- a for name that is none
for ä€ in 1; do print x; done

--- {name}>file
exec {ä}>/dev/null; (( ä > 9 )) && print ok; exec {ä}>&-; print st $?

--- arithmetic: assignment, steps, a subscript, a name in a value, #name
x=5; print $((ä=x+1)) $ä $((++ä)) $((ä--)) $ä $(( #ä )); ö=(3 4); print $((ö[2]*2)); y=ä; print $((y+1)); let ä=9 'ü=ä*2'; print $ä $ü; [[ ä -eq 9 ]] && print yes

--- arithmetic: no operator between two operands
print $((1ä))

--- tests
ä=; [[ -v ä ]]; print $?; [[ -v ö ]]; print $?; [[ -v ä€ ]]; print $?; [[ -z $ä ]]; print $?

--- a function, its autoload flags and a math function
ä() { print f $1 }; ä 1; functions ä; f() { (( 7 )) }; functions -M ü 0 0 f; print $((ü()))

--- a tie
typeset -T Ä ä; Ä=a:b; print $ä; ä+=(c); print $Ä

--- the prompt, (e) and a here-document
setopt promptsubst; ä=5; print -P '$ä ${ä}'; print ${(e):-'$ä'}; cat <<E
$ä ${ä}x $äx
E

--- a tilde in the value, and a named directory
HOME=/h; ä=~/x; print $ä; ä=a:~; print $ä; ö=/tmp; print ~ö; hash -d ü=/usr; print ~ü

--- a line continued inside the name
größe=3; print $grö\
ße ${größe}
grö\
ße=4; print $größe

--- a brace group beside it
ä=1; print $ä{x,y} {$ä,b}ö ${ä}{1,2}

--- $_ is not $_ä
_ä=1; true x; print $_ä

--- alternatives in one word, and names side by side
ä=1; b=2; print $ä$b$ä-$b "$ä.$b"

--- a glob qualifier's function
d=$(mktemp -d); cd $d; : > a; : > b; ä() { [[ $REPLY = a ]] }; print *(+ä); cd /; rm -rf $d

--- posixidentifiers keeps names ASCII
eval 'ä=3; print $ä'; setopt posixidentifiers; eval 'ä=4'; eval 'print "$ä"'; eval 'aä=1'; a=2; eval 'print $aä'

--- posixidentifiers: declarations and arithmetic
setopt posixidentifiers
(typeset ä=2)
(read ä < /dev/null)
(eval 'for ä in 1; do print x; done')

--- emulate sh in a function, and back
f() { emulate -L sh; eval 'print "$ä"' }; ä=1; f; print $ä

--- posixidentifiers refuses a name read before it was on (#347)
( setopt posixidentifiers; größe=3; echo in ); echo $?; ( setopt posixidentifiers; größe=(1 2); echo in ); echo $?; ( setopt posixidentifiers; for größe in 1 2; do :; done; echo in ); echo $?; f() { setopt localoptions posixidentifiers; größe=3 }; ( f; echo in ); echo $?; größe=4; echo $größe
