# zsh's ~[name], which zsh_directory_name answers (#347). Answers from zsh 5.9.

--- zsh_directory_name() { (( $1 = n && $2 = barmy )) && { reply=(/usr/bin
zsh_directory_name() { [[ $1 = n && $2 = barmy ]] && { reply=(/usr/bin); return 0; }; return 1; }
print ~[barmy] ~[barmy]/x; x=~[barmy]:~[barmy]/y; print $x; cd ~[barmy]; pwd; print "$?"

--- one() { return 1; }; two() { reply=(/usr/lib 3); }; zsh_directory_name
one() { return 1; }; two() { reply=(/usr/lib 3); }; zsh_directory_name_functions=(one two); print ~[any]/x

--- print ~(scuzzy)/x; print no
print ~[scuzzy]/x; print no

--- setopt nonomatch; print ~(scuzzy)/x; print "yes $?"
setopt nonomatch; print ~[scuzzy]/x; print "yes $?"

--- print "~(a)" '~(b)' \~c
print "~[a]" '~[b]' \~c
