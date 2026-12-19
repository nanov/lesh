# zsh's directory stack, `pushd`, `popd` and `dirs` (#347), in the lesh
# preset, against `zsh -f`. B13whence's %prep is `pushd whence.tmp/cwd` and,
# later, `popd`. Silent in a script, as zsh is.
#
# Not here: a pushd to a directory that does not exist. Both fail at 1, with
# different words. Each case makes its directories under a fresh one, so a
# path in the output depends only on it.

--- pushd moves and remembers, popd goes back
d=$(mktemp -d); cd $d; mkdir a b; pushd a; echo ${PWD#$d}; pushd ../b; echo ${PWD#$d}
popd; echo ${PWD#$d}; popd; echo ${PWD#$d}; rm -r $d

--- dirs lists the stack, the working directory first
d=$(mktemp -d); cd $d; mkdir a b; pushd a; pushd ../b
dirs | sed "s|$d|D|g"; dirs -v | sed "s|$d|D|g"; dirs -p | sed "s|$d|D|g"; rm -r $d

--- popd on an empty stack fails
popd 2>/dev/null; echo $?

--- pushd with no operand swaps the top two
d=$(mktemp -d); cd $d; mkdir a; pushd a; pushd; echo ${PWD#$d}; pushd; echo ${PWD#$d}; rm -r $d

--- popd +N removes an entry without moving
d=$(mktemp -d); cd $d; mkdir a b; pushd a; pushd ../b; popd +1; echo ${PWD#$d}
dirs | sed "s|$d|D|g"; rm -r $d

--- pushd +N rotates the stack
d=$(mktemp -d); cd $d; mkdir a b; pushd a; pushd ../b; pushd +2; echo ${PWD#$d}
dirs | sed "s|$d|D|g"; rm -r $d

--- dirs -c clears the stack
d=$(mktemp -d); cd $d; mkdir a; pushd a; dirs -c; dirs | sed "s|$d|D|g"; popd 2>/dev/null; echo $?
rm -r $d

--- a failed pushd leaves the stack as it was
d=$(mktemp -d); cd $d; mkdir a; pushd a; pushd nosuch 2>/dev/null; echo $?
dirs | sed "s|$d|D|g"; rm -r $d

--- pushd goes through cd, so OLDPWD follows
d=$(mktemp -d); cd $d; mkdir a; pushd a; echo ${OLDPWD#$d}.; rm -r $d
