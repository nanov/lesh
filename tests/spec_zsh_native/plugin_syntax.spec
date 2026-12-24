# Forms of zsh's grammar that function files and plugins are written in (#347).

--- function (): an anonymous function
function () { print hi $1; } a
function () print x
f() { function () { print in $1; return 3 } $1; print $? }; f q; functions f
for i in 1 2; do function () { print $i; }; done; if true; then function () { print y }; fi
function f () { print f; }; f; function f g () { print h }; g

--- case: separators around `in`, and a word in parentheses
x=b; case $x; in b) print yes;; esac; case $x ; in; b) print yes;; esac
case $x
;
in b) print z;; esac
x="a b"; case ($x) in (?*' '*) print p;; esac
f() { case ($1) in; (q) print q;; esac; }; functions f; f '(q)'

--- a numeric range in a case pattern
f() { case $1 in <1-3>) print low;; <->:s|<3->:t) print pair;; <->) print num;; x<->[a-z]) print x;; *) print no;; esac; }; functions f
f 2; f 77; f x; f 4:s; f 2:t; f 3:t; f x9b; f '<->'; print $(f 2; case 5 in <->) print z;; esac)
case 5 in (<->) print y;; esac; case 5 in a|<->|b) print y;; esac; case b7 in b(a|<->)) print y;; esac
p='<->'; case 5 in $~p) print y;; esac; case 5 in $p) print y;; *) print n;; esac; case '<->' in '<->') print q;; esac
setopt extendedglob; case 55 in <1-9>##) print y;; *) print n;; esac; case a5 in (#b)a(<->)) print $match;; esac
setopt shglob; case 5 in $~p) print y;; *) print n;; esac
unsetopt shglob; setopt globsubst; case 5 in $p) print y;; *) print n;; esac; case 5 in "$p") print y;; *) print n;; esac

--- a numeric range in an expansion's pattern
x=a12b; print ${x//<->/N} ${x##a<->} ${x/<10-20>/M} ${x%<->b} ${x:#a<->b}.
a=(1 b 22); print ${(M)a:#<->} ${a:#<->} ${a[(r)<20->]} ${a[(I)<->]} ${(M)#a:#<->}
print ${x//'<->'/N} "${x//<->/N}"; setopt extendedglob; print ${x//(#b)(<->)/<$match[1]>}

--- foreach: with do and done, and with braces
foreach c (1 2); do print $c; done; foreach c (1 2) { print $c }; foreach c (1 2); print $c; end
true && foreach c (a b); do print $c; done

--- the functions zsh ships work when its directory is in fpath
fpath=(/usr/share/zsh/$ZSH_VERSION/functions); [[ -d $fpath[1] ]] || fpath=(/usr/share/zsh/*/functions(N))
autoload -Uz is-at-least add-zsh-hook colors zmv regexp-replace
is-at-least 5.0.2 5.9; print $?; is-at-least 6 5.9; print $?
h() { print hook $PWD:t }; add-zsh-hook chpwd h; cd /usr; add-zsh-hook -L; add-zsh-hook -d chpwd h; cd /; print -r -- "[$chpwd_functions]"
colors; print -r -- ${(q)fg[red]} $color[31] $#fg
v='foo bar foo'; regexp-replace v 'f(o+)' '<$match[1]>'; print $v
