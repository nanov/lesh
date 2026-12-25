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
