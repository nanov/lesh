# zsh/parameter's hashes over the shell's own tables: `$commands`, `$aliases`,
# `$galiases`, `$builtins`, `$parameters`, `$nameddirs` (#347). A config's
# `(( $+commands[git] ))`. Against `zsh -f`, which has two aliases of its own.

--- $commands finds a command on $PATH
print $+commands[ls] ${+commands[no-such-command]} $commands[ls] ${commands[ls]:h} ${commands[nosuch]:-none}
(( $+commands[ls] )) && print yes; [[ -n $commands[ls] ]] && print ok; [[ -v commands[ls] ]] && print v
print ${(k)commands[(R)/bin/ls]} ${#commands[(I)zca*]} $(( $#commands > 100 )); [[ -x $commands[ls] ]] && echo x
PATH=/usr/bin; print ${+commands[ls]}; PATH=/nosuch; print $#commands

--- a write is a write to the hash table
hash foo=/x/y; print $commands[foo]; commands[bar]=/b/c; hash bar; print $commands[bar]
unset 'commands[bar]'; print ${+commands[bar]}

--- $aliases and $galiases
unalias run-help which-command 2>/dev/null
alias x='ls -l'; print $aliases[x] ${+aliases[x]} ${+aliases[y]} ${(k)aliases}
aliases[y]=zz; aliases[y]+=q; alias y; unset 'aliases[x]'; alias
alias -g G='| grep'; print $galiases[G] ${+aliases[G]}; print ${(kv)aliases}; galiases[H]=hh; alias -g

--- $builtins, $parameters and the types
print $builtins[cd] ${+builtins[zz]} ${(t)commands} ${(t)aliases} ${(t)builtins}
foo=1; integer i; typeset -a ar=(); typeset -A as=()
print $parameters[foo] $parameters[i] $parameters[ar] $parameters[as] ${+parameters[nope]}
_foo_a=1; _foo_b=2; print ${(ok)parameters[(I)_foo_*]}
f() { local x; print $parameters[x] ${+parameters[y]}; }; f

--- $nameddirs
hash -d foo=/tmp; print $nameddirs[foo] ${+nameddirs[x]}; nameddirs[y]=/usr; print ~y; unset 'nameddirs[y]'; print ${+nameddirs[y]}

--- a local of the same name is an ordinary variable
f() { local commands; commands=(a b); print $commands[2] $#commands; }; f; print ${#commands[ls]}
f() { local -A aliases; aliases[x]=1; print $aliases[x]; }; f; print ${+aliases[x]}
