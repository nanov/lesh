# zsh's `autoload` (#347), in the lesh preset, against `zsh -f`.
# Z01is-at-least's %prep is `autoload -Uz is-at-least`. Each case writes its
# function files into a fresh directory and puts it alone on $fpath.

--- the file is the body, loaded on the first call
d=$(mktemp -d); print 'echo body $# "$1"' >$d/fb; fpath=($d)
autoload -Uz fb; fb a b; fb c; rm -r $d

--- a file that only defines the function is run to define it
d=$(mktemp -d); print 'fdef() { echo def "$@"; }' >$d/fdef; fpath=($d)
autoload fdef; fdef x; fdef y; rm -r $d

--- the first directory holding the name wins
d=$(mktemp -d); mkdir $d/1 $d/2; print 'echo one' >$d/1/f; print 'echo two' >$d/2/f
fpath=($d/1 $d/2); autoload f; f; rm -r $d

--- nothing is read until the call
d=$(mktemp -d); fpath=($d); autoload late; print 'echo late $1' >$d/late; late x; rm -r $d

--- a name that is already a function is left alone
d=$(mktemp -d); print 'echo file' >$d/g; fpath=($d); g() { echo mine; }
autoload g; g; rm -r $d

--- autoload +X loads without running
d=$(mktemp -d); print 'echo ran' >$d/h; fpath=($d); autoload +X h && echo loaded; h; rm -r $d

--- a function the call finds nowhere fails
fpath=(/nonexistent); autoload nope; nope 2>/dev/null; echo $?

--- the loaded body sees the caller's arguments and returns its status
d=$(mktemp -d); print 'echo $#; return 3' >$d/r; fpath=($d); autoload r; r a b c; echo $?
rm -r $d

--- $LINENO in a loaded function counts the file's lines
mkdir d.$$; print -l 'echo a $LINENO' '' 'echo b $LINENO' > d.$$/lf; fpath=($PWD/d.$$); autoload lf; lf; rm -r d.$$

--- a file that does not parse fails its call, and the shell goes on
d=$(mktemp -d); print 'echo a\nif fi' >$d/bad; fpath=($d); autoload bad
{ bad; echo $?
f() { bad || echo or; }; f; autoload +X bad; echo $?; } 2>&1; rm -r $d

--- a missing file is the caller's complaint, at its line
fpath=(/nonexistent); autoload nope
g() { echo a
nope; echo $?
functions -c nope x; echo $?; }; g 2>&1

--- a script's own complaint about a missing file has the function's name
cat > s.sh <<'X'
:
autoload nope
nope; x=$(nope); f() { nope; }
f; unsetopt functionargzero; nope
X
setopt posixargzero; exec 2>&1; a=$0; [[ $a == */* ]] || a=$commands[$a]; FPATH=/nonexistent $a -f ./s.sh
