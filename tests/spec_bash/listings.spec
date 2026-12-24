# What `set`, `declare`, `readonly`, `alias` and `type` print. Oils covers most
# of the values; here are the filters, the quoting and the locals.

--- listings: the quoting of a listed value
zs='a b'; zq="it's"; ze=; zd='$x'; zu=äö; zt='~x'; zh='#a'; zz=$'one\ntwo'; zc=a,b:c/d.e-f=h+i%j@k; zx='{a}'
declare -n zl=zs; declare -i zi=3
set | grep '^z'
declare | grep -c '^z'

--- listings: readonly, export and declare with a letter alone
readonly zr=1; export ze=2; declare -i zi=3; declare -a za=(1 2); declare -Ax zm=([a]=b)
readonly -p | grep ' z.='; export | grep ' z.='; declare -r | grep ' z.='; declare -x | grep ' z.='
declare -i | grep ' z.='; declare -a | grep ' z.='; declare -A | grep ' z.='

--- listings: local alone lists the call's own
o=1; f() { local b=1 a; local -i c=2; local; local -p b; g; }; g() { local x=y; local -p; declare -p a; }; f

--- listings: a name that is not there
declare -p nosuch; echo $?; declare -F nosuch; echo $?

--- listings: a name the shell has as an alias, with expand_aliases off and on
alias zz='a b'; type -t zz; command -v zz; echo $?; shopt -s expand_aliases; type -t zz; command -v zz; type zz

--- listings: only a declaration utility named literally keeps its operand whole
w='a b'; m=export; $m n=$w; echo "$n"; command export n=$w; echo "$n"; \export n=$w; echo "$n"; export n=$w; echo "$n"
