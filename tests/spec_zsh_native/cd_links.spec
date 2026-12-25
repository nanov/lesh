# `cd -s`, and `pushd`'s and `popd`'s options (#347), in the lesh preset against
# `zsh -f`.

--- through a link
mkdir -p d/e; ln -s d l; cd -s l/e 2>/dev/null; print $?; cd -s l/../d; print $? ${PWD:t}; cd ..; cd -s none 2>/dev/null; print $?; cd l; cd -s e; print $? ${PWD:t}

--- pushd and popd
mkdir -p d/e; ln -s d l; pushd -s l 2>/dev/null; print $? $#dirstack; pushd -s d; print $? $#dirstack; pushd -P ../l; print ${PWD:t} $#dirstack; popd -q; print $? $#dirstack

--- -q skips the hook
chpwd() { print hook }; pushd /usr; pushd -q /; popd -q; popd; print $PWD:t:q >/dev/null; print $#dirstack

--- the messages
ln -s /usr l; { cd -s l; pushd -s l; chdir -s l; } 2>&1 | sed "s/^[^:]*://"
