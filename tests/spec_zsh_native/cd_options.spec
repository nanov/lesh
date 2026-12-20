# zsh's directory options, read by `cd`, `pushd` and `popd`, in the lesh
# preset, against `zsh -f`. Each case works under a fresh directory, so a path
# in the output depends only on it. autocd is the interactive shell's and is
# not here: a script never takes a directory for a command.

--- autopushd: cd pushes the directory it leaves
d=$(mktemp -d); cd $d; mkdir a b; setopt autopushd; cd a; cd ../b
dirs | sed "s|$d|D|g"; popd; echo ${PWD#$d}; rm -r $d

--- autopushd off: cd leaves the stack alone
d=$(mktemp -d); cd $d; mkdir a; cd a; dirs -v | wc -l | tr -d ' '; rm -r $d

--- pushdignoredups: pushing a directory drops its older copy
d=$(mktemp -d); cd $d; mkdir a; pushd a; pushd $d/a; dirs | sed "s|$d|D|g"
setopt pushdignoredups; pushd $d/a; dirs | sed "s|$d|D|g"; rm -r $d

--- pushdminus: -N counts from the top
d=$(mktemp -d); cd $d; mkdir a b; pushd a; pushd ../b; pushd -0; dirs | sed "s|$d|D|g"
setopt pushdminus; pushd -1; dirs | sed "s|$d|D|g"; rm -r $d

--- pushdtohome: pushd alone goes home
d=$(mktemp -d); cd $d; mkdir h a; HOME=$d/h; cd a; setopt pushdtohome; pushd
echo ${PWD#$d}; dirs -l | sed "s|$d|D|g"; rm -r $d

--- cdablevars: an absolute variable is a directory
d=$(mktemp -d); cd $d; mkdir a; place=$d/a; setopt cdablevars; cd place; echo ${PWD#$d}
cd $d; rel=a; cd rel 2>/dev/null; echo $?; rm -r $d

--- cdablevars: the rest of the operand follows the variable
d=$(mktemp -d); cd $d; mkdir -p a/b; top=$d/a; setopt cdablevars; cd top/b; echo ${PWD#$d}
rm -r $d

--- cdablevars off: the name is only a name
d=$(mktemp -d); cd $d; mkdir a; place=$d/a; cd place 2>/dev/null; echo $?; rm -r $d

--- chaselinks: cd resolves links
d=$(mktemp -d); cd -P $d; d=$PWD; mkdir a; ln -s a l; setopt chaselinks; cd l; echo ${PWD#$d}
cd -L $d/l; echo ${PWD#$d}; rm -r $d

--- chaselinks: pwd is physical
d=$(mktemp -d); cd -P $d; d=$PWD; mkdir a; ln -s a l; cd l; setopt chaselinks; pwd | sed "s|$d|D|"
rm -r $d

--- chasedots: .. is the physical parent
d=$(mktemp -d); cd -P $d; d=$PWD; mkdir -p a/b; ln -s a/b l; cd l; setopt chasedots; cd ..
echo ${PWD#$d}; rm -r $d

--- a failed cd says so in zsh's words, at 1
d=$(mktemp -d); cd $d; f() { cd nosuch; }; f 2>&1; echo $?; rm -r $d
