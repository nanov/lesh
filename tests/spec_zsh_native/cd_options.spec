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

# `cd +N` and `cd -N` (#415): an entry of the stack, as pushd counts them,
# taken out of it. Without autopushd the old directory is not kept, and `+0`,
# whose entry is the working directory itself, drops the entry below it.

--- cd +N and -N take an entry out of the stack
d=$(mktemp -d); cd $d; mkdir a b c x; cd x
for n in +0 +1 +2 +3 -0 -1 -3; do
  cd $d/x; dirs $d/a $d/b $d/c; cd $n; echo "$n ${PWD#$d} $(dirs | sed "s|$d|D|g")"
done; rm -r $d

--- cd +N and -N under autopushd keep the old directory
d=$(mktemp -d); cd $d; mkdir a b c x; setopt autopushd
for n in +0 +1 +2 +3 -0 -1 -3; do
  cd -q $d/x; dirs $d/a $d/b $d/c; cd $n; echo "$n ${PWD#$d} $(dirs | sed "s|$d|D|g")"
done; rm -r $d

--- cd +N and -N under pushdminus trade meanings
d=$(mktemp -d); cd $d; mkdir a b c x; setopt pushdminus
for n in +0 +1 -0 -1 -3; do
  cd $d/x; dirs $d/a $d/b $d/c; cd $n; echo "$n ${PWD#$d} $(dirs | sed "s|$d|D|g")"
done; rm -r $d

--- cd +N past the stack fails at 1, the stack as it was
d=$(mktemp -d); cd $d; mkdir a; dirs $d/a; cd +2; echo $?; cd -2; echo $?
echo ${PWD#$d}.; dirs | sed "s|$d|D|g"; rm -r $d

--- cd +N after options and after --
d=$(mktemp -d); cd -P $d; d=$PWD; mkdir a b; dirs $d/a $d/b; cd -q -1; echo ${PWD#$d}
dirs $d/a $d/b; cd -- +1; echo ${PWD#$d}; dirs $d/a; cd -P -q -- -0; echo ${PWD#$d}
rm -r $d

--- cd +word that is not a number is a pathname
d=$(mktemp -d); cd $d; mkdir +x; cd +x; echo ${PWD#$d}; rm -r $d

--- posixcd: cd +1 is a pathname
d=$(mktemp -d); cd $d; mkdir a +1; dirs $d/a; setopt posixcd; cd +1; echo ${PWD#$d}
rm -r $d

--- an alias per stack entry, the .zshrc idiom
d=$(mktemp -d); cd $d; mkdir a b; setopt autopushd pushdminus; cd a; cd ../b
alias 1='cd -1'; eval 1; echo ${PWD#$d}; rm -r $d

# pushdignoredups (#415): once a move has settled the stack, the first entry
# naming the new working directory leaves it - after cd, pushd and popd alike.

--- pushdignoredups with autopushd: cd back does not pile up
d=$(mktemp -d); cd $d; mkdir a b; setopt autopushd pushdignoredups
cd a; cd ../b; cd ../a; cd ../b; cd ../a; dirs | sed "s|$d|D|g"; rm -r $d

--- pushdignoredups: cd to a stacked directory takes it off the stack
d=$(mktemp -d); cd $d; mkdir a b; setopt pushdignoredups; dirs $d/a $d/b; cd a
dirs | sed "s|$d|D|g"; rm -r $d

--- pushdignoredups: only the first copy leaves
d=$(mktemp -d); cd $d; mkdir a b; setopt pushdignoredups; dirs $d/a $d/b $d/a $d/a
pushd $d/a; dirs | sed "s|$d|D|g"; rm -r $d

--- pushdignoredups: pushd +N, pushd +0 and popd settle the same way
d=$(mktemp -d); cd $d; mkdir a b c; setopt pushdignoredups
cd c; dirs $d/a $d/b $d/a; pushd +1; dirs | sed "s|$d|D|g"
cd $d/c; dirs $d/c $d/b $d/c; pushd +0; dirs | sed "s|$d|D|g"
cd $d/c; dirs $d/b $d/c $d/b; popd; dirs | sed "s|$d|D|g"
cd $d/c; dirs $d/a $d/c $d/b; popd +1; dirs | sed "s|$d|D|g"; rm -r $d

--- pushdignoredups: cd +N under autopushd
d=$(mktemp -d); cd $d; mkdir a b c; setopt pushdignoredups autopushd
for n in +1 +2 -1; do
  cd -q $d/c; dirs $d/a $d/c $d/b $d/a; cd $n; echo "$n ${PWD#$d} $(dirs | sed "s|$d|D|g")"
done; rm -r $d
