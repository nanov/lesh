# $ZSH_VERSION is 5.9, the zsh whose behaviour lesh follows (#486): oh-my-zsh
# and most plugins refuse to start without it.

--- it is a plain, unexported scalar
echo $ZSH_VERSION ${(t)ZSH_VERSION} ${+ZSH_VERSION}; typeset -p ZSH_VERSION; env | grep -c '^ZSH_VERSION'

--- it can be set, unset and made local
f() { local ZSH_VERSION=3; echo $ZSH_VERSION; }; f; echo $ZSH_VERSION; ZSH_VERSION=4; echo $ZSH_VERSION; unset ZSH_VERSION; echo ${+ZSH_VERSION}

--- export and readonly keep the value
export ZSH_VERSION; env | grep '^ZSH_VERSION'

--- readonly keeps the value
readonly ZSH_VERSION; echo $ZSH_VERSION; typeset -p ZSH_VERSION

--- the tests plugins make
[[ $ZSH_VERSION == 5.<8->* ]] && echo a; [ -n "$ZSH_VERSION" ] && echo b; [[ -v ZSH_VERSION ]] && echo c; (( ${+parameters[ZSH_VERSION]} )) && echo d; echo ${ZSH_VERSION%%.*} ${(s:.:)ZSH_VERSION}

--- is-at-least reads it
is() { autoload -Uz is-at-least; is-at-least $1 && echo yes || echo no; }; is 5.8; is 6

--- an assignment before a command reaches only the command
ZSH_VERSION=4 env | grep '^ZSH_V'; echo $ZSH_VERSION

--- a script has no prompt (#486)
echo "[$PS1][$PS2][$PROMPT]" ${+PS1} ${+PROMPT}; PS1=x; echo $PROMPT
