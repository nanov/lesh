# The functions lesh brings (src/runtime/functions/) against the files zsh
# ships, where the two answer alike. An exported FPATH naming zsh's directories
# would give lesh zsh's files, so each case empties it there.

--- is-at-least
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz is-at-least; for v in 5.8 5.9 5.10 4.3.17 5.9.0 6; do is-at-least 5.9 $v; print $v $?; done; is-at-least 1.2.3-9 1.2.3-15; print $?; is-at-least 5; print $?

--- is-at-least in a condition, a $( ) and a pipeline
[[ -z $LESH_VERSION ]] || fpath=(); autoload is-at-least; if is-at-least 9.9 5.9; then print new; else print old; fi; x=$(is-at-least 4 5 && print yes); print $x; is-at-least 4 5 | cat; print $pipestatus

--- add-zsh-hook adds once, removes by name and by pattern
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz add-zsh-hook; a() { print a $1; }; ab() { :; }; add-zsh-hook chpwd a; add-zsh-hook chpwd a; add-zsh-hook chpwd ab; print $chpwd_functions; add-zsh-hook -D chpwd 'ab*'; print $chpwd_functions; add-zsh-hook -d chpwd a; print ${+chpwd_functions}

--- add-zsh-hook -L and the functions run
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz add-zsh-hook; a() { print moved; }; add-zsh-hook chpwd a; add-zsh-hook -L; cd /; cd -q /tmp

--- add-zsh-hook refuses another hook
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz add-zsh-hook; add-zsh-hook nosuch f >/dev/null 2>&1; print $?

--- colors
[[ -z $LESH_VERSION ]] || fpath=(); autoload -U colors && colors; print -r -- ${(qqqq)fg[red]} ${(qqqq)fg_bold[blue]} ${(qqqq)reset_color} ${(qqqq)bg[cyan]} ${(qqqq)bold_color} $color[red] $color[31] $colour[bg-red] ${#color} ${#fg}

--- regexp-replace
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz regexp-replace; v='foo bar'; regexp-replace v '([a-z])([a-z]+)' '${(U)match[1]}$match[2]'; print $? $v; regexp-replace v zz y; print $? $v; v=aaa; regexp-replace v '^a' ''; print $v

--- zmv
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz zmv; mkdir d; cd d; : > a.txt; : > 'b c.txt'; zmv -n '(*).txt' '$1.md'; zmv '(*).txt' '$1.md'; print -l *; zmv -C -W '*.md' '*.x'; zmv -Ls '(a).md' '$1.l'; print -l *; zmv '(*).x' same 2>&1 | tail -n 2

--- zargs
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz zargs; zargs -n 2 -- a b c -- echo x; f() { print "<$*>"; return $1; }; zargs -n1 -- 0 3 0 -- f; print $?; zargs -i -- a b -- echo '{}.txt'; zargs -r -- -- echo no; print $?

--- compinit and compdef leave nothing behind but the tables
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz compinit && compinit -C -u -d /nonexistent/dump; print $? ${+functions[compdef]}; compdef _git g=git; print $? $_comps[g]; compdef _files foo bar; compdef -d bar; print $_comps[foo] ${+_comps[bar]}

--- bashcompinit
[[ -z $LESH_VERSION ]] || fpath=(); autoload -U +X compinit && compinit -u -C -d /nonexistent/dump; autoload -U +X bashcompinit && bashcompinit; complete -o nospace -C /usr/bin/tf tf; print $?

--- add-zle-hook-widget takes a widget
[[ -z $LESH_VERSION ]] || fpath=(); zmodload zsh/zle; autoload -Uz add-zle-hook-widget; w() { :; }; zle -N w; add-zle-hook-widget line-init w; print $?; add-zle-hook-widget nosuch w >/dev/null 2>&1; print $?

--- a file in $fpath comes first
autoload -Uz zargs is-at-least; mkdir fns; print 'print mine $*' > fns/is-at-least; fpath=($PWD/fns $fpath); is-at-least 5; whence -v is-at-least | sed 's,from .*/fns,from fns,'

--- an alias and the options in force do not reach an autoloaded function
[[ -z $LESH_VERSION ]] || fpath=(); alias print='echo aliased' local=false; setopt ksharrays shwordsplit; autoload -Uz is-at-least; is-at-least 5 6; echo $?; is-at-least 7 6; echo $?

--- autoload -U keeps the aliases out of a file, a plain autoload does not
mkdir fns; print 'say hello' > fns/one; cp fns/one fns/two; say() { print function $*; }; alias say='print alias'; fpath=($PWD/fns); autoload one; autoload -U two; one; two

--- the stub and its text
[[ -z $LESH_VERSION ]] || fpath=(); autoload -Uz zargs; functions zargs; whence -v zargs; autoload +X zargs; print $?; autoload -Rz is-at-least; print $?

--- zsh's functions folder in $fpath leaves lesh's own functions in place (#486)
fpath=(/usr/share/zsh/$ZSH_VERSION/functions); zmodload zsh/zle; autoload -Uz add-zle-hook-widget; w() { :; }; zle -N w; add-zle-hook-widget line-init w; print $?
