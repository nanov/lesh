# zsh's `zmodload` (#347), where lesh and zsh have the same module. What lesh
# lacks is worded its own way: see ZshModules.* in the unit tests.

--- the modules there from the start
zmodload zsh/main; print $?; zmodload zsh/parameter; print $?
zmodload -e zsh/main zsh/parameter; print $?; zmodload -i zsh/main; print $?
zmodload -e zsh/nope; print $?; zmodload -e zsh/main zsh/nope; print $?

--- a module that is not there fails quietly under -s
zmodload -s zsh/nope; print $?; zmodload zsh/nope 2>/dev/null || print no
zmodload -s zsh/nope zsh/main; print $?; zmodload -Fs zsh/nope b:x; print $?
zmodload -Fe zsh/nope b:x; print $?

--- unloading what is not loaded
zmodload -u zsh/nope; print $?; zmodload -iu zsh/nope; print $?; zmodload -u; print $?
zmodload -u zsh/main; print $?; zmodload -e zsh/main; print $?

--- autoloads are kept until they are taken back
zmodload -ab zsh/nope nope; print $?; zmodload -ub nope; print $?; zmodload -ub nope; print $?
zmodload -ac nope; zmodload -uc nope; zmodload -uc nope; print $?
zmodload -ap nope; zmodload -up nope; zmodload -up nope; print $?
zmodload -af nope; zmodload -uf nope; zmodload -uf nope; print $?; zmodload -iuf nope; print $?
zmodload -ab a/b; print $?; zmodload -ab zsh/nope a/b; print $?

--- options that do not go together
zmodload -q; print $?; zmodload -b; print $?; zmodload -bp x; print $?; zmodload -l; print $?
zmodload -Fu zsh/main; print $?; zmodload -Fb zsh/main; print $?; zmodload -P; print $?
zmodload -P x zsh/main; print $?; zmodload -F; print $?; zmodload -F -m; print $?; zmodload -ub; print $?

--- features a module has not
zmodload -F zsh/parameter b:nope; print $?; zmodload -Fm zsh/parameter 'x*'; print $?
zmodload -lF zsh/nope; print $?
zmodload -lF zsh/main; print $?; zmodload -Fe zsh/parameter p:nope; print $?

--- $modules
print $modules[zsh/main] $modules[zsh/parameter] ${+modules[zsh/nope]} ${(t)modules}
print ${${(k)modules}[(r)zsh/parameter]}
modules[zsh/main]=x

--- unloading zsh/zutil forgets the styles, and an autoloaded module says nothing
zmodload -u zsh/zutil; print $?; zstyle a b c; zmodload -u zsh/zutil; print $?; zstyle -L; zmodload -u zsh/terminfo zsh/rlimits; print $?; zmodload -u zsh/stat; print $?

--- zselect
zmodload zsh/zselect; zselect -t 1; print $? ${+reply}; zselect -t 5 -r 0 -w 1; print $? $reply; zselect -A h -w 1; print $? ${(kv)h}; zselect -a q -rw 0 -t 0; print $? $q; zselect -t; print $?; zselect -t x 0; print $?; zselect -x; print $?; zselect -t 0 5x; print $?; zselect -a 1x -t 1; print $?; print hi | { zselect -r 0; print $? $reply; }

--- $langinfo
zmodload zsh/langinfo; print ${#langinfo} ${(t)langinfo} $langinfo[MON_1] $langinfo[DAY_7] $langinfo[RADIXCHAR] $langinfo[CODESET] ${+langinfo[nope]}; zmodload -u zsh/langinfo; print ${+langinfo}

--- $langinfo follows the shell's own variables
zmodload zsh/langinfo; p() { print -r -- "$1 $langinfo[DAY_1] $langinfo[CODESET] $langinfo[RADIXCHAR] ${(V)langinfo[CRNCYSTR]} $langinfo[THOUSEP]" }
LANG=en_US.UTF-8; p en; LC_ALL=de_DE.UTF-8; p de; unset LC_ALL; p unset; LC_TIME=fr_FR.UTF-8; p time; LANG=it_IT.UTF-8; p lang; LC_TIME=; p empty
LC_ALL=C; p C; LC_ALL=; f() { local LC_ALL=de_DE.UTF-8; p local }; f; p after; LC_ALL=fr_FR.UTF-8 p prefix; p after
LANG=de_DE.ISO8859-1; LC_NUMERIC=en_US.UTF-8; p mix; ( LC_ALL=es_ES.UTF-8; p sub ); x=$(LC_ALL=es_ES.UTF-8; p sub); print -r -- $x; p end; for k in DAY_2 CODESET DAY_3; print $langinfo[$k]

--- a locale the system does not have changes nothing in $langinfo (#498)
unset LC_CTYPE; zmodload zsh/langinfo; p() { print -r -- "$1 $langinfo[CODESET] $langinfo[DAY_1]" }; p start; LC_ALL=zz_ZZ.x; p missing; LC_ALL=de_DE.UTF-8; p de; LC_ALL=zz; p kept
f() { local LC_ALL=qq; p local }; f; LC_ALL=C; p C; LC_ALL=zz; p kept; unset LC_ALL; p unset; LANG=de_DE.UTF-8; p lang; LC_TIME=zz; p time; LC_CTYPE=en_US.ISO8859-1; p ctype; unset LC_CTYPE; p unset

--- $terminfo
TERM=xterm; print ${#terminfo} ${(t)terminfo} ${+terminfo[nope]} $terminfo[am] $terminfo[hs] $terminfo[colors] ${(qqqq)terminfo[khome]} ${(qqqq)terminfo[kcuu1]} ${(qqqq)terminfo[kUP5]} ${(qqqq)terminfo[flash]}; (terminfo[x]=1; print no)

--- echotc (#486)
TERM=xterm-256color; echotc cm 3 4 | od -c; echotc UP 2 | od -c; echotc cl | od -c; echotc me | od -c; echotc Co; echotc am; echotc hs; echotc zz; print $?; echotc; print $?; echotc cm 1; print $?; echotc cl 1; print $?; whence -v echotc

--- echoti
TERM=xterm-256color; echoti cup 3 4 | od -c; echoti setaf 1 | od -c; echoti setaf 200 | od -c; echoti sgr 0 1 0 0 0 1 | od -c; echoti colors; echoti am; echoti hs; echoti nope; print $?; echoti; print $?; echoti flash | od -c; echoti cup | od -c; echoti cup a b | od -c; echoti ech 5 | od -c; echoti rep x 4 | od -c

--- a bindkey block reads the keys from $terminfo
TERM=xterm; typeset -A key; key[Home]=${terminfo[khome]}; key[Up]=${terminfo[kcuu1]}; (( ${+terminfo[smkx]} && ${+terminfo[rmkx]} )) && print app; [[ -n ${key[Home]} ]] && bindkey -- "${key[Home]}" beginning-of-line; print $?; print -r -- ${(V)key[Home]} ${(V)key[Up]}
