# Where a builtin wants a name, zsh takes an element or a range too (#486).
# oh-my-zsh reads its first prompt into `_OMZ_ASYNC_OUTPUT[handler]`.

--- read into an element of a hash
typeset -A H; read "H[a]" "H[b c]" <<< "9 8 7"; typeset -p H

--- read from a function into a global hash
typeset -gA H; f() { read "H[a]" <<< 9; echo $H[a]; }; f; typeset -p H

--- read with a key held in a variable, and a prompt behind the name
typeset -A H; k=q; read 'H[$k]' <<< Z; read "H[a]?prompt" <<< y; typeset -p H

--- read into an element, a range and a computed place of an Array
A=(1 2 3); i=2; read "A[2]" <<< 9; typeset -p A; read "A[2,3]" <<< 8; typeset -p A; read "A[i+1]" <<< 7; typeset -p A

--- read into characters of a scalar
x=abc; read "x[2]" <<< ZZ; typeset -p x

--- read of an unclosed or empty subscript, or with text behind it, is refused
typeset -A H; read "H[a" <<< y; echo $?; typeset -p H

--- read into a positional parameter
set -- a b c; read 2 <<< Z; echo $2; read "argv[3]" <<< Y; echo $@

--- printf -v into an element, a range and a positional parameter
typeset -A H; typeset -a A; printf -v "H[a]" %s 5; printf -v "A[2]" %s 5; typeset -p H A; set -- a b; printf -v 2 %s x; echo $2

--- print -v into an element
typeset -A H; print -v "H[a]" 5; typeset -p H

--- getopts names an element
typeset -A H; getopts a: "H[x]" -a 1; echo $? $OPTARG; typeset -p H

--- zstyle -s, -b and zformat -f into an element
typeset -A H; zmodload zsh/zutil; zstyle :a b yes; zstyle -s :a b "H[s]"; zstyle -b :a b "H[b]"; zformat -f "H[f]" %a a:1; for k in s b f; do echo $k=$H[$k]; done

--- sysread into an element
typeset -A H; zmodload zsh/system; print -n 5 | { sysread "H[a]"; typeset -p H; }

--- strftime -s into an element
typeset -A H; zmodload zsh/datetime; TZ=UTC strftime -s "H[a]" %Y 0; typeset -p H
