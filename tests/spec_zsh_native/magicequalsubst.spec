# magicequalsubst: tildes in arguments `anything=value` (#347).

--- the value has an assignment's tildes
HOME=/h; setopt magicequalsubst; print a=~ b=~/x --p=~ c=/a:~ d=~:~/y f="~" ~ =ls h=$HOME:~ ; unsetopt magicequalsubst;  print a=~ --p=~

--- emulate turns it off and a function's options come back
HOME=/h; f() { emulate -L zsh; setopt magicequalsubst; print a=~; }; f; print a=~; setopt magicequalsubst; print a=~; emulate zsh; print a=~
setopt magic_equal_subst; g() { emulate -L zsh; print a=~; }; g; print a=~; for i in a=~; do print $i; done
