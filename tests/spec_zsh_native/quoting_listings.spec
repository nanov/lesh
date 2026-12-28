# zsh's `$'...'` escapes, the escapes of a flag's argument, and how typeset, set,
# export, alias, trap and hash write a value that needs quoting (#347), in the
# lesh preset against `zsh -f`.

--- control, meta and unknown escapes in $'...'
x=$'\C-x\M-a\M-\C-a\C-\M-a\q\x'; print -rn -- $x | od -An -tx1

--- the quoting flags on control bytes
x=$'\1''2'$'\0''7'$'\e'; print -r -- ${(q)x} ${(qqqq)x} ${(q-)x} ${(q+)x}; typeset -p x; print -r -- ${(q)${:-$'\x80'}} ${(q)${:-$'\C-a'}}

--- a flag's argument reads escapes only with (p)
a=(1 2); print -r -- ${(j:\n:)a} ${(j:\0:)a} ${(j:\x41:)a} ${(j:\q:)a} ${(pj:\q:)a} ${(j:\e:)a} ${(l:4::\0:)a[1]} ${(l:4::\t:)a[1]} ${(pl:4::\0:)a[1]} | od -c

--- a separator too
x='1\02n3'; print -rl -- ${(s:\0:)x} ${(s:\n:)x} ${(s:n:)x}; y=$'1\n2'; print -rl ${(s:\n:)y} ${(ps:\n:)y}

--- typeset -p, alias, trap, export -p and hash -d
x=$'a\nb' y=$'\ta' z=$'\C-a' w=$'\e[31m' v=$'\x80' u='é' t="it's" s="a'" r=$'a\'b\n'; typeset -p x y z w v u t s r; typeset -A h; h[$'\n']=$'\t'; typeset -p h; a=($'\n' "'"); typeset -p a; set | grep '^[a-z]='; alias q=$'a\nb'; alias q; alias -L q; trap $'echo a\necho b' INT; trap; export z; export -p | grep z=; hash -d zz=$'/a\tb'; hash -dL

--- the other control bytes
x=$'\r\b\v'; typeset -p x; print -r -- ${(q)x} ${(qqqq)x};

--- set lists as typeset does
x=1; a=(1 'b c'); typeset -A h=(k 'v w'); typeset -i n=3; set | egrep '^(x|a|h|n|IFS)='; typeset -g y; set | grep '^y'; f() { local z=1; set | grep '^z='; }; f

--- export and export -p
export A=b C='d e'; export | egrep '^(A|C)='; export -p | egrep ' (A|C)='; typeset -x | grep '^A'; readonly R=1; readonly | grep '^R'; readonly -p | grep ' R'; typeset -T AB ab; export AB; ab=(x y); export -p | grep AB; export | grep AB

--- a function's local export
f() { local -x L=1; export -p | grep ' L='; export | grep '^L=' }; f

--- (#x) in arithmetic
x=hello; print $(( #x[2] )) $(( #x[2] + 1 )) $(( #x[1] )); i=2; print $(( #i )) $((#i==50))

--- readonly -p under posixbuiltins
setopt posixbuiltins; readonly p; readonly q=1 r='a b'; readonly -p | command grep ' [pqr]'; typeset -p q; readonly -a A; readonly -p | command grep 'A$'

--- rcquotes writes a quote inside single quotes as two
(
setopt rcquotes; for x in "a'b c" "a'b" "'" "''" "a b" "'a b'" "a''b c" "" "x" $'a\nb' "it's a 'b'" "a'b*" "=a'b" "~'" 'a"b' "a'\\b"; do print -r -- 0 ${(q)x} 1 ${(qq)x} 2 ${(qqq)x} 3 ${(qqqq)x} 4 ${(q-)x} 5 ${(q+)x}; done
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- and without it
(
for x in "a'b c" "a'b" "'" "''" "a b" "'a b'" "a''b c" "" "x" $'a\nb' "it's a 'b'" "a'b*" "=a'b" "~'" 'a"b' "a'\\b"; do print -r -- 0 ${(q)x} 1 ${(qq)x} 2 ${(qqq)x} 3 ${(qqqq)x} 4 ${(q-)x} 5 ${(q+)x}; done
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- in listings
(
setopt rcquotes; x="a'b c"; y=(a "a'b c"); typeset -p x y; typeset -A h=(k "a'b c"); typeset -p h; alias q="a'b c"; alias q; alias -L q
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- and read back
(
setopt rcquotes; x="a'b c"; eval "print -r -- ${(qq)x} ${(q-)x} ${(q+)x}"; print -r -- "${(@qq)x}" ${(Q)${(qq)x}} ${(Q)${(q)x}}; printf '%q\n' $x; hash -d m="/a'b c"; hash -d
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- in bindings, styles and functions
(
setopt rcquotes; bindkey -s '^Xa' "a'b c"; bindkey '^Xa'; zmodload zsh/zutil; zstyle :a b "a'b c"; zstyle -L; f() { echo "a'b"; }; functions f; whence -c f
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- an equals sign or a tilde needs a backslash at the start
(
( x='q=one'; print -r ${(q)x} )
( x=$'q=one\r'; print -r ${(q)x} )
( x=$'q=one\r\nb=c =d a:=b a:~b x~y ~z'; print -r ${(q)x} )
( x=$'\r=c ~z'; print -r ${(q)x} )
( x=$'a \t=c\t~z'; print -r ${(q)x} )
( x='a=b ~c =d'; print -r ${(q)x} )
( setopt extendedglob; x='a~b =c a#b ^c #d'; print -r ${(q)x} )
( setopt magicequalsubst; x='a~b a=c a:~b'; print -r ${(q)x} )
( x=$'a=\r'; typeset -p x; print -r ${(q+)x} ${(q-)x} )
( x=$'é=\r=é'; print -r ${(q)x} ${(qqqq)x} )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- in minimal quotes
(
( for x in a=b '=b' '~b' 'a~b' 'b:~a' 'a=' 'a =b' 'x#' '#x' 'a^b' '^a' 'é' $'a\t' $'a\n' 'a~ b' '{' '}' 'a{b' '!' 'a!b' '' '-' 'a,b' '%1' ']' '[' ; do print -r - ${(q-)x} ${(q+)x} ${(q)x}; done )
( setopt extendedglob; for x in a=b '=b' '~b' 'a~b' 'b:~a' 'a=' 'a =b' 'x#' '#x' 'a^b' '^a'; do print -r - ${(q-)x} ${(q+)x} ${(q)x}; done )
( setopt magicequalsubst; for x in a=b '=b' '~b' 'a~b' 'b:~a' 'b:=a' 'b=~a' 'b==c' 'a=' 'a =b'; do print -r - ${(q-)x} ${(q+)x} ${(q)x}; done )
( x='a=b =c'; print -r -- ${(b)x} ${(qq)x}; setopt xtrace; : a=b =ls 'x=y' '=b' 'a~b' '~b' 2>&1 )
( x='a!b'; typeset x; alias k='!x'; alias k; set -x; : 'a!b' '!' )
( x=$'a=\r'; print -r ${(q-)x} | od -c )
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- quotes at the ends of a listed value and between its runs (#503)
for t in "'" "'a" "a'" "'a'" "a'b'c d" $'\'\u00e9 x\'' '$a`b`"c"\d' 'a!b'; do x=$t; typeset -p x; a=("$t" "$t"); typeset -p a; typeset -p1 a; alias q=$t; alias q; done; setopt rcquotes; x="'a''b'"; typeset -p x

--- a listing longer than one write (#503)
a=({1..3000}"it's"); b=1; typeset -p a b | cksum; x=$(typeset -p a); print ${#x}
