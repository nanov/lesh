# zsh's option letters (#347): `set`, `setopt`, `emulate` and the command line.
# Against `zsh -f`.

--- every letter of set
for l in {0..9} {A..Z} {a..z}; do
case $l in (5|6|9|b|f|o|n|e|i|s|r|p|A|t|m|v|x|z|X|Z) continue;; esac
( typeset -A a b; a=(${(kv)options}); set -$l || exit; b=(${(kv)options}); r=()
for k in ${(ok)a}; do [[ $k == (dotglob|braceexpand|histexpand|mailwarn|physical) || $a[$k] == $b[$k] ]] || r+=($k=$b[$k]); done; print -r -- $l $r )
done 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- + turns the option the other way
set -JF; print $options[autocd] $options[glob]; set +JF; print $options[autocd] $options[glob]

--- letters, a name and operands
set -Jo autopushd a b; print $options[autocd] $options[autopushd] $@; set +J; print $options[autocd] $#
set -oautocd; print $options[autocd]

--- -f leaves patterns alone
set -f; print /et*; set -F; print /et*

--- setopt
setopt -Jk; print $? $options[autocd] $options[interactivecomments]; setopt +J; print $options[autocd]
unsetopt -k; print $options[interactivecomments]; unsetopt +J; print $options[autocd]; setopt -F -o autopushd autocd; print $options[glob] $options[autopushd] $options[autocd]

--- setopt with a wrong letter or name
{ setopt J; print $?; setopt -J autopushd +k; print $? $options[autocd] $options[autopushd]; setopt -@; print $?; setopt -oJ; print $?; } 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- setopt -m
setopt -m 'auto*'; print $? $options[autocd] $options[autopushd]; setopt -m; print $?; unsetopt -m 'AUTO_*' 'extra*'; print $options[autocd] $options[autolist]; setopt -m 'zzz*'; print $?

--- emulate
emulate zsh -J; print $options[autocd]; emulate zsh -Jo autopushd -F -c 'print $options[autocd] $options[autopushd] $options[glob]'

--- $- lists zsh's letters
for o in '' a C e u x h k p y w g F G 0 E; do [[ -n $o ]] && set -$o; a=$-; [[ -n $o ]] && set +$o; print "$o: ${a//[flbZ]/} ${-//[flbZ]/}"; done 2>/dev/null
unsetopt promptcr; setopt noglob nobeep interactivecomments ksharrays; print ${-//[flZ]/}; [[ $- == *F* ]] && echo noglob; f() { setopt localoptions nullglob; print ${-//[flZ]/} }; f; print ${-//[flZ]/}; emulate sh -c 'echo ${-}' | tr -d 'fl'

--- $- and the options of the command line
set -eu; o=${-//[flZ]/}; print $o; [[ $o == *e* && $o == *u* ]]; echo yes; (set +e; print ${-//[flZ]/})

--- $- read again after every way an option can change
a() { print ${-//[flZ]/} }; a; a; set -e; a; set +e; a; setopt nullglob; a; b() { emulate -L zsh; setopt autocd; a }; b; a
b2() { setopt localoptions noglob; a }; b2; a; (setopt nobeep; a); a; x=$(setopt allexport; a); print $x; a; emulate zsh -c 'a'; a
emulate ksh; print ${-//[flZ]/}; emulate zsh; a; [[ $- == *i* ]] || print none
