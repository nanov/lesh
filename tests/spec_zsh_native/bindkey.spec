# zsh's `bindkey` and `zle -N` (#369) with no line editor, in the lesh preset,
# against `zsh -f`. zle is off in a script, and both shells still keep keymaps
# a script can bind and list. Each case starts with `bindkey -e`: zsh picks its
# `main` keymap from $EDITOR and $VISUAL, and lesh's script has neither mode
# set. What a pressed key does is UiPty's.

--- a widget bound by name, then asked about
bindkey -e; bindkey '^R' history-incremental-search-backward; echo $?
bindkey '^R'; bindkey -L '^R'

--- both spellings of a cursor key are one key
bindkey -e; bindkey '\e[A' up-line-or-history; bindkey '^[[A'; bindkey -L '\033[A'

--- the escapes a zshrc writes keys in
bindkey -e; bindkey '\C-x\C-u' undo; bindkey '^X^U'; bindkey '\x18\025'

--- keymaps by zsh's names, and -a for vicmd
bindkey -M viins '^G' accept-line; bindkey -M viins -L '^G'
bindkey -a -L x; bindkey -M vicmd '0'

--- a keymap lesh and zsh both lack
bindkey -M nosuch x undo; echo $?

--- -r removes a binding and leaves it undefined-key
bindkey -e; bindkey '^Xq' undo; bindkey -r '^Xq'; echo $?; bindkey '^Xq'

--- undefined-key unbinds
bindkey -e; bindkey '^Q' undefined-key; bindkey '^Q'

--- -s binds a string, listed as one
bindkey -e; bindkey -s '^Xa' 'hi there\n'; bindkey '^Xa'; bindkey -L '^Xa'

--- a name nothing defines yet binds, as zsh binds any name
bindkey -e; bindkey '^Xz' my-widget; echo $?; bindkey '^Xz'

--- zle -N makes widgets, and zle -l lists them
zle -N foo bar; zle -N baz; zle -l | grep -E '^(foo|baz)'; zle -lL | grep -E ' (foo|baz)'

--- zle runs a widget only inside one
zle accept-line; echo $?

--- -R binds a range of single keys
bindkey -e; bindkey -R 'a-c' my-range; bindkey -L b; bindkey -L -M emacs | grep my-range

--- the listing writes awkward keys zsh's way
bindkey -e; bindkey '\\' w; bindkey '"' w; bindkey '^' w; bindkey 'é' w; bindkey '$' w
bindkey -L | grep ' w$'

--- -e and -v link main, which -lL shows
bindkey -v; bindkey -lL main; bindkey -e; bindkey -lL main; bindkey -l main

--- the errors zsh reports
bindkey '' x; echo $?; bindkey a b c; echo $?; bindkey -s a; echo $?
bindkey -e -M emacs; echo $?; bindkey -R abc x; echo $?; bindkey -r; echo $?

--- the editing widgets #374 gave lesh actions bind, and list by their names
bindkey -e
for w in backward-word kill-word kill-whole-line delete-char delete-char-or-list \
    clear-screen history-search-backward history-search-forward \
    history-beginning-search-backward history-beginning-search-forward \
    transpose-chars transpose-words capitalize-word up-case-word down-case-word \
    push-line reverse-menu-complete; do
  bindkey '^Xw' $w || echo refused $w; bindkey '^Xw'
done

--- the contrib widgets, autoloaded and zle -N'd as a zshrc does
autoload -Uz up-line-or-beginning-search down-line-or-beginning-search edit-command-line
zle -N up-line-or-beginning-search; zle -N down-line-or-beginning-search
zle -N edit-command-line
bindkey -e; bindkey '^[[A' up-line-or-beginning-search; bindkey '^[[B' down-line-or-beginning-search
bindkey '^X^E' edit-command-line; echo $?
bindkey '^[[A'; bindkey '^[[B'; bindkey '^X^E'

--- the aliases bind without a warning
bindkey -e; bindkey '^Xb' emacs-backward-word; echo $?; bindkey '^Xp' push-input; echo $?

--- zle -l with names says whether there are such widgets
zmodload zsh/zle; f() { :; }; zle -N ww f; zle -l ww; print $?; zle -l nope; print $?; zle -l ww nope; print $?; zle -lL ww; zle -la up-line-or-history; print $?; zle -l up-line-or-history; print $?

--- Shift-Tab, and widgets lesh has no equivalent for, say nothing in a file (#486)
f=$(mktemp); echo 'bindkey "^[[Z" reverse-menu-complete; echo $?; for w in kill-region copy-prev-shell-word magic-space; do bindkey "^Xq" $w; echo $?; done; bindkey -M menuselect "^o" accept-and-infer-next-history 2>&1' > $f
zmodload zsh/complist; echo $?; . $f; bindkey '^[[Z'; bindkey | grep '\[Z'; rm -f $f

--- zle -F without a line editor
f() { :; }; zmodload zsh/zle; zle -F 0 f; echo $?; zle -F x f 2>/dev/null; echo $?; zle -F 0 f g 2>/dev/null; echo $?

--- zle alone asks, and -N takes -- (#486)
zmodload zsh/zle; zle; echo $?; f() { :; }; zle -N -- fwid f; echo $?; zle -l fwid; echo $?
bindkey "\e[3D" fwid; echo $?
