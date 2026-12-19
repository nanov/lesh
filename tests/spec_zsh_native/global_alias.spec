# zsh's global aliases, `alias -g` (#347), in the lesh preset, against
# `zsh -f`. A02alias's %prep defines `alias -g bar=echo` and `alias '\bar=echo'`.
# Each use is in an `eval`, so the alias is defined before the line using it
# is read in both shells.

--- a global alias is substituted in any position
alias -g G=echo; eval 'G G x G'

--- a regular alias only in command position
alias R=echo; eval 'R R x'

--- a quoted word is never a global alias
alias -g G=sub; eval 'echo \G "G" '"'"'G'"'"' G'

--- part of a word is not the alias
alias -g G=sub; eval 'echo xG Gx G'

--- a redirection target is substituted
alias -g OUT=gout; eval 'echo hi >OUT'; cat gout; rm -f gout

--- the replacement is re-read as words
alias -g L='| tr a-z A-Z'; eval 'echo shout L'

--- a word spelled with quoting finds the alias spelled the same way
alias '\bar=echo'; eval '\bar \bar'

--- alias -g lists the global ones and alias -r the regular ones
alias -g G1=one; alias R1=two; alias -g | tr -d "'"; echo --; alias -r | grep R1 | tr -d "'"

--- redefining without -g makes the alias regular
alias -g G=echo; alias G=echo; eval 'echo G'

--- unalias forgets a global alias
alias -g G=echo; unalias G; eval 'echo G'
