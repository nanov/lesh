# zsh's hook functions and their Arrays outside a prompt (#368), in the lesh
# preset, against `zsh -f`: `chpwd` and `chpwd_functions` run from `cd` in a
# script, `zshexit` and `zshexit_functions` when the main shell exits. The
# prompt's `precmd` and `preexec` are UiPty's. add-zsh-hook is zsh's own,
# unmodified, found on the reference zsh's $fpath.

--- chpwd runs from cd in a script, its status is not cd's
chpwd() { echo "moved $PWD $?"; return 3; }; cd /; echo "st=$?"

--- cd . runs it, and cd -q does not
chpwd() { echo moved; }; cd .; cd -q /; echo done

--- in a command substitution and a subshell too
chpwd() { echo moved; }; x=$(cd /; echo a); echo $x; (cd /; echo in); echo out

--- pushd and popd run it once each
chpwd() { echo "moved $PWD"; }; cd /; pushd /usr >/dev/null; popd >/dev/null; echo done

--- the function first, then the Array in order, a missing name skipped
chpwd_functions=(a b nosuch a); a() { echo a $#; }; b() { echo b; return 1; }
chpwd() { echo plain; }; cd /; echo $?

--- each hook function sees the status from before the hook
chpwd() { return 3; }; chpwd_functions=(f g); f() { echo f $?; return 5; }
g() { echo g $?; }; false; cd /; echo $?

--- a scalar under the Array's name runs nothing
chpwd_functions=a; a() { echo a; }; cd /; echo done

--- the Array is read once per cd, so a function may rewrite it
chpwd_functions=(a); a() { echo a; chpwd_functions=(); }; cd /; cd /; echo done

--- a local Array is the hook only while it is in scope
f() { local -a chpwd_functions; chpwd_functions=(a); cd /; }; a() { echo a; }
f; cd /; echo end

--- errexit applies inside the hook
chpwd() { false; echo not reached; }; set -e; cd /; echo not reached either

--- zshexit runs after the EXIT trap, with the status the shell leaves with
zshexit() { echo "bye $?"; }; trap 'echo trap' EXIT; false

--- zshexit on an explicit exit keeps its status
zshexit() { echo bye; }; exit 3

--- zshexit_functions runs too, and not when a function returns
zshexit_functions=(a); a() { echo a; }; f() { echo f; }; f

--- add-zsh-hook adds once, in order, and -d removes
fpath=($(command zsh -fc 'print -r -- $fpath')); autoload -Uz add-zsh-hook
foo() { echo foo; }; add-zsh-hook chpwd foo; add-zsh-hook chpwd bar; add-zsh-hook chpwd foo
echo $chpwd_functions; cd /; add-zsh-hook -d chpwd foo; echo $chpwd_functions; cd /; echo end

--- add-zsh-hook -d unsets the Array it empties
fpath=($(command zsh -fc 'print -r -- $fpath')); autoload -Uz add-zsh-hook
foo() { echo foo; }; add-zsh-hook chpwd foo; cd /; add-zsh-hook -d chpwd foo
echo ${+chpwd_functions}; cd /; echo end

--- a second add-zsh-hook with an option in one shell
fpath=($(command zsh -fc 'print -r -- $fpath')); autoload -Uz add-zsh-hook
add-zsh-hook chpwd a; add-zsh-hook chpwd b; add-zsh-hook -d chpwd a; add-zsh-hook -d chpwd b
echo ${+chpwd_functions}

--- add-zsh-hook -D removes by pattern
fpath=($(command zsh -fc 'print -r -- $fpath')); autoload -Uz add-zsh-hook
add-zsh-hook preexec x1; add-zsh-hook preexec x2; add-zsh-hook preexec y1
add-zsh-hook -D preexec 'x*'; echo $preexec_functions

--- add-zsh-hook refuses a hook it does not know, and -h is its usage
fpath=($(command zsh -fc 'print -r -- $fpath')); autoload -Uz add-zsh-hook
add-zsh-hook bogus a 2>/dev/null; echo "st=$?"; add-zsh-hook -h; echo "st=$?"

--- add-zsh-hook zshexit runs at exit
fpath=($(command zsh -fc 'print -r -- $fpath')); autoload -Uz add-zsh-hook
add-zsh-hook zshexit bye; bye() { echo bye; }; echo hi

--- under emulate sh the Arrays are still the hooks, as in zsh
emulate sh; chpwd_functions=(f); f() { echo f; }; cd /

--- add-zsh-hook -L lists one hook's Array
fpath=($(command zsh -fc 'print -r -- $fpath')); autoload -Uz add-zsh-hook
foo() { :; }; bar() { :; }; add-zsh-hook chpwd foo; add-zsh-hook chpwd bar; add-zsh-hook precmd bar
add-zsh-hook -L chpwd; echo "st=$?"; add-zsh-hook -L | sort

--- typeset -m reads zsh's (a|b) groups
ab=1 cd=2 ce=3; typeset -m '(ab|zz)'; typeset -m 'c(d|x)'; typeset -m 'c(e)'
