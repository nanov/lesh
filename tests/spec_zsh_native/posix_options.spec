# posixidentifiers and posixbuiltins in zsh (#347).

--- posix options: flags with posixidentifiers
setopt posixidentifiers
(( number = 3 )); print ${(t)number} ${number}; x=abc; print ${#x} ${(U)x}

--- posix options: wait for no job
setopt posixbuiltins; wait %%; echo $?; sleep 0.01 & wait; wait %%; echo $?

--- posixidentifiers is about names and $#x alone: modifiers and flags stay (#499)
setopt posixidentifiers; x=/a/b.c; print ${x:t} $x:t "$x:h" ${x:t:r} ${x:s/a/c/} $x:s/a/c/ ${x:1:1} ${(U)x} ${${x}:e}
set -- /a/b /c/d; print $1:t ${@:t} "$@:t"; typeset -A h; h[a]=/x/y; print $h[a]:t ${h[a]:t}; x=(a/b c/d); print ${x[*]:t}

--- posixidentifiers: the unbraced switches
setopt posixidentifiers; x='a b'; print -l $=x "$=x"; x='/et*'; print $~x "$~x"; x=(a b); print z$^x $^^x $+x $+y "$+x" $+x[1]
tmp='g/\(\)Ą/*'; [[ g/'()Ą'/f == $~tmp ]] && print match

--- posixidentifiers: $#x is $# and an x
setopt posixidentifiers; x=abc; set -- 1 2; print $#x "$#x" $(( $#x3 )) ${#x} $#* $#1 $#$x; a=1; print $#a{h,c} {$a,b}_x

--- posixidentifiers: splitting, $[...], a NUL and ${@-x}
setopt posixidentifiers; IFS=:; y=:a::b:; print -l ${=y}; IFS=é; x=aébéc; print -l ${=x}; print $[1+1]
IFS=' '; x=$(printf 'a\0b'); print ${#x}; set --; print "<${@-x}>"
setopt globsubst; HOME=/h; x='~/a'; print $x
