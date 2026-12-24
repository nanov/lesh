# zsh's id parameters and `unset -m` (#347), in the lesh preset, against
# `zsh -f`. C02cond's %prep runs `chgrp $EGID`; D07multibyte's runs
# `unset -m LC_\*`.
#
# Not here: an assignment to one of the ids. zsh tries a setuid; lesh only
# replaces the value.

# --- UID, EUID, GID, EGID -------------------------------------------------------

--- the four ids are the process's
[[ $UID == $(id -u) ]] && echo uid; [[ $EUID == $(id -u) ]] && echo euid
[[ $GID == $(id -g) ]] && echo gid; [[ $EGID == $(id -g) ]] && echo egid

--- the ids are set and not exported
echo ${UID+set} ${EGID+set}; env | grep -c '^E*[UG]ID='

--- an id is usable as a chgrp operand
: >owned; chgrp $EGID owned && echo changed; rm -f owned

# --- unset -m -------------------------------------------------------------------

--- every variable a pattern names is unset
LC_A=1 LC_B=2 LCX=3; unset -m 'LC_*'; echo ${LC_A-u} ${LC_B-u} ${LCX-u}

--- an escaped star is the pattern's star once quoting is removed
LC_A=1; export LC_B=2; unset -m LC_\*; echo ${LC_A-u} ${LC_B-u}; env | grep -c '^LC_B='

--- several patterns, and one that matches nothing
aa=1 ab=2 ba=3 bb=4; unset -m 'a?' 'b[a]' 'zz*'; echo ${aa-u}${ab-u}${ba-u}${bb-u}

--- an Array is unset whole
arr=(1 2 3); unset -m 'ar*'; echo ${#arr} ${arr-unset}

--- unset -fm removes functions by name
f1() { :; }; f2() { :; }; g() { :; }; unset -fm 'f*'
for f in f1 f2 g; do type $f >/dev/null 2>&1; echo $f $?; done

--- a special parameter stays exported when it is unset and made again
unset SHLVL; SHLVL=7; /usr/bin/env | /usr/bin/grep '^SHLVL='
f() { unset HOME; /usr/bin/env | /usr/bin/grep '^HOME='; HOME=/q; /usr/bin/env | /usr/bin/grep '^HOME='; }; f
unset PATH; PATH=/bin; /usr/bin/env | /usr/bin/grep '^PATH='; v=1; export v; unset v; v=2; /usr/bin/env | /usr/bin/grep '^v='
