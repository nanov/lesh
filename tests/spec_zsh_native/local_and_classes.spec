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

--- a scalar for an Array to be made is refused
f() { local -a q=; echo no; }; f; echo no

--- a scalar for a hash
f() { typeset -A h=(a b); typeset h=x; echo no; }; f; echo no

--- the same with readonly, export and path
for c in 'readonly -a r=x' 'export -a q=' 'typeset -a path=/bin' 'typeset -A h=' 'typeset -aU q=x'; do (eval "$c; echo no"); echo $?; done

--- what is still taken
q=(1 2); f() { typeset q=; typeset -p q; }; f; typeset -a a=(1); typeset -aU a=(1 1); typeset -a a; print $a; typeset 'a[2]=x'; print $a

--- a scalar for a name that holds an Array
q=(1 2); (typeset q=; echo no); (typeset q=x; echo no); (export q=x; echo no); (typeset path=/bin; echo no); print $q

--- export and readonly of a name that holds an Array
q=(1 2); for c in 'export q=1' 'readonly q=1' 'export path=/bin' 'typeset -x path=/bin'; do (eval "$c; echo no"); echo $?; done; export q; print $q
