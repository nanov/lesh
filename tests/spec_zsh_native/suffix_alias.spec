# `alias -s`, `$saliases`, and zsh's letters of alias and unalias (#347).

--- a command word ending in the suffix runs the alias with it
alias -s txt=cat foo='echo hi'; print hello > a.txt; eval 'a.txt'; eval 'x.foo bar'; eval 'print a.txt'
eval '.txt'; eval '"a.txt"'; eval 'FOO=1 ./a.txt'; alias sudo='print '; eval 'sudo a.txt'; (alias -s q=print; eval b.q); eval b.q

--- whence and the listings know it
alias -s txt=cat foo='echo hi'
type a.txt; whence a.txt; which a.txt; whence -v a.txt; whence -w a.txt; command -v a.txt; alias -s; alias -Ls
alias txt; unalias txt; echo $?; unalias -s txt; alias -s; unalias -as; alias -s; print $saliases
saliases[x]=y; print $saliases[x] ${(k)saliases}; alias -s x

--- -L, -m, -g, -r and the plus letters
unalias -a; alias ll='ls -l'; alias g=git -x=y; alias -g G='| grep'; alias -L; alias -L ll; alias -m 'l*'; alias +g; alias -r
alias nosuch; echo $?; unalias -m 'l*'; alias; unalias nosuch; echo $?; unalias -a; alias
alias +x; alias -z; alias -g -s x=y; aliases[x=y]=z; alias -L
