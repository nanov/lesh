# `local path=`, the character classes of the shell's own parameters and
# magicequalsubst past a quoted part (#347), in the lesh preset against `zsh -f`.

--- an empty local of a tied array
path=(/a /b); f(){ local path=; print $#path "[$PATH]"; path=/q; print $PATH; local cdpath=/x fpath=""; print $#cdpath $#fpath }; f; print $path; path=; print $#path

--- the classes IFS, IFSSPACE and WORD
IFS=$' \n'; for c in ' ' $'\n' x $'\t'; do [[ $c == [[:IFS:]] ]] && print -r -- ${(q)c}; [[ $c == [[:IFSSPACE:]] ]] && print -n s; done
WORDCHARS=x/; for c in / . x _; do [[ $c = [[:WORD:]] ]] && print w$c; done; IFS=:; x=a:b; print ${x//[[:IFS:]]/-} ${x%%[[:IFS:]]*}

--- magicequalsubst
HOME=/h; setopt magicequalsubst; print -r - 'a b'=~ x=~/y "q r"=~:~ --foo=~/x "a=~" a='~' a"="~ 'a='~ a\==~ a\ b=~/c 

--- an autoload in $functions
autoload -Uz x; autoload -k k; autoload -Uzt w; print -l $functions[x] $functions[k] $functions[w]; functions x
