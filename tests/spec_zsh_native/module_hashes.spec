# zsh/parameter's hashes and arrays (#347), in the lesh preset against `zsh -f`.

--- a list makes entries
zmodload zsh/parameter; functions=(foo 'print foo' bar 'print bar'); foo; bar; functions+=(baz 'print baz'); baz; print ${(ok)functions}; functions=(); foo; functions=(one :); print $+functions[foo]

--- aliases
zmodload zsh/parameter; aliases=(a 'print A' b 'print B'); alias; aliases=(b C); alias; aliases=(); alias; alias -g G=1; galiases=(H 1); print $+aliases[b] $+galiases[G]; alias -s t=1; saliases=(u 2); alias -s

--- options and nameddirs
zmodload zsh/parameter; options+=(extendedglob on shwordsplit on); [[ -o extendedglob && -o shwordsplit ]] && print y; options=(extendedglob off); print $options[extendedglob] $options[shwordsplit]; nameddirs=(q /usr); print ~q; nameddirs=(r /tmp); print ${+nameddirs[q]}; nameddirs=(); print ~r

--- commands
zmodload zsh/parameter; commands+=(foo /bin/echo); foo hi; print $commands[foo]

--- an odd list
zmodload zsh/parameter; aliases+=(a) 2>/dev/null; print no

--- the table itself as the list
zmodload zsh/parameter; aliases=(a 1 b 2); aliases=("${(@kv)aliases}" c 3); print $aliases[a] $aliases[b] $aliases[c]

--- a local of the name is the function's own
zmodload zsh/parameter; f() { local -a functions=(x y); print $functions[1] }; f; print $functions[f]

--- disabled
alias x=y; alias -g G=g; disable -a x G; print $dis_aliases[x] ${+aliases[x]} $dis_galiases[G]; f(){ :; }; disable -f f; print ${(k)dis_functions} $+functions[f]; disable cd; print ${(k)dis_builtins} $+builtins[cd]

--- what they are
for p in dirstack functions_source dis_aliases dis_builtins dis_functions dis_functions_source dis_galiases dis_saliases dis_reswords history historywords jobdirs jobstates jobtexts reswords; do print $p ${(Pt)p}; done

--- += keeps what was there [divergence: zsh's += on these empties the table and adds nothing]
zmodload zsh/parameter; alias z=9; aliases+=(c 3); alias; galiases+=(X y); alias -g; saliases+=(txt cat); alias -s
=== expect
c=3
z=9
X=y
txt=cat
