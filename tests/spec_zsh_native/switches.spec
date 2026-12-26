# zsh's per-expansion switches (#351) - the lesh preset, against `zsh -f`.
# With shwordsplit and globsubst off, `${=x}` and `$=x` are how a script asks
# one expansion to split on IFS, and `${~x}` and `$~x` how it asks for the
# value to be a pattern. Doubled, `${==x}` and `${~~x}` turn the option off
# for the one expansion. Everything inside the expansion sees the switch: a
# default word, a subscript, an operator's result. Unbraced, the forms are
# text under posixidentifiers - the sh, ksh and bash presets - as in dash and
# bash; zsh reads them in every emulation.

--- `=` splits one expansion on IFS
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
v='a b  c'; n ${=v}; n $=v; n $v; n x${=v}y; n $=v$v

--- `=` with a non-blank IFS keeps the empty field between two separators
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
IFS=:; v='a::b'; n ${=v}; v=':a'; n ${=v}; IFS=' :'; v=' a : b :: c '; n ${=v}

--- an empty or unset value split is no field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
e=; n ${=e}; n ${=unset}; n x${=e}y; IFS=; v='a b'; n ${=v}

--- `=` splits inside double quotes, a separator at either end an empty field
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
v='a b'; w=' a b '; n "${=v}"; n "x${=v}y"; n "$=v"; n "${=w}"; n "${=unset}"
IFS=:; v='a::b'; n "${=v}"

--- the default and alternate words split under `=`
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
w='c d'; v='1 2'; n ${=u:-a b}; n ${=u:-"a b"}; n ${=v:+x y}; n ${=v:-x y}; n ${=u:-$w}

--- an assigned default is split, the variable keeps it whole
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
n ${=v=a b}; echo "[$v]"

--- the results of the operators split under `=`
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
v='a b c'; n ${=v#a}; n ${=v/b/x y}; n ${=v:2}; n ${=#v}

--- an assignment, `[[` and `case` take one value whatever `=` says
v='a b'; x=${=v}; echo "[$x]"; x="${=v}"; echo "[$x]"; x=$=v; echo "[$x]"
[[ ${=v} == 'a b' ]] && echo same; case $=v in 'a b') echo whole;; esac

--- `=` splits each element of an array, empty ones dropped
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
a=('a b' '' 'c d'); n ${=a}; n $=a; n ${=a[@]}; n "${=a}"; n "${=a[@]}"; n ${=a[3]}; n $=a[1]

--- `=` on the positional parameters
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
set -- 'a b' '' c; n ${=1}; n $=1; n ${=@}; n ${=*}; n "${=@}"; n "${=*}"

--- `==` turns splitting off under shwordsplit
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
setopt shwordsplit; v='a b'; n ${==v}; n $==v; n $v; a=('a b' c); n ${==a}

--- `~` makes a value a pattern for the glob
touch a1 a2 b1; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
p='a*'; n ${~p}; n $~p; n $p; n "${~p}"; q='[ab]1'; n $~q; a=('a*' 'b*'); n ${~a}

--- `~~` makes a value data under globsubst
touch a1 a2; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
setopt globsubst; p='a*'; n $p ${~~p} $~~p

--- `~` in a `[[` pattern and a `case` pattern
p='x*'; [[ xy == ${~p} ]] && echo 1; [[ xy == $~p ]] && echo 2; [[ xy == $p ]] || echo 3
[[ xy == "${~p}" ]] || echo 4; case xy in $~p) echo 5;; esac; case xy in $p) ;; *) echo 6;; esac
setopt globsubst; [[ xy == ${~~p} ]] || echo 7

--- `~` in a trim and a replacement pattern
p='a*'; q='b*'; v=abc; echo ${v##${~p}}. ${v#$~p} ${v#$p} ${v/$~q/X} ${v/$q/X}

--- both switches, in either order
touch a1 a2 b1; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
v='a* b*'; n ${=~v}; n ${~=v}; n $=~v; n $~=v; n ${=v}

--- an unbraced switch takes a subscript or the name `#` counts
n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
v='a b'; a=('x y' z); n $=v[1,3]; n $=a[1]; n "$=a[1]"; n $=#a; n ${=#a}


--- set -- a b c; set + > /dev/null; print $#; set -- a b; set + c d; prin
set -- a b c; set + > /dev/null; print $#; set -- a b; set + c d; print $# $1; set -- a b; set -e +; print $#

--- set -- a b c; set -; print $#; set -- a b; set -u -; print $#; set -- 
set -- a b c; set -; print $#; set -- a b; set -u -; print $#; set -- a b; set - x; print $# $1; set -- a b; set -e; print $#
