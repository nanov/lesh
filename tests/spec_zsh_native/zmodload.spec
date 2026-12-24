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
