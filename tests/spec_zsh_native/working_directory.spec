# The directory the shell remembers (#334): zsh's `pwd`, a relative `cd`, OLDPWD.

--- a directory renamed under the shell keeps the name it was entered by
d=$(mktemp -d); cd -P $d; d=$PWD; mkdir -p sub/in real; cd sub; mv ../sub ../ren; said() { print -r -- "$? ${PWD#$d}|${OLDPWD#$d}|${$(pwd)#$d}|$1"; }; said pwd; (cd ..; said '( )'); print -r -- ${$(cd ..; pwd)#$d}.; (cd .; said .); (cd in; said in); (cd ../real; said ../real); (cd -P .; said -P); (pushd / ; dirs | sed "s#$d##"); cd /; said /; cd - 2>/dev/null; said -; rm -r $d

--- and so does one whose parent was renamed, or that another took the place of
d=$(mktemp -d); cd -P $d; d=$PWD; mkdir -p sub/in; cd sub/in; mv ../../sub ../../ren; said() { print -r -- "$? ${PWD#$d}|${OLDPWD#$d}|${$(pwd)#$d}|$1"; }; (cd ..; said ..); (cd ../..; said ../..); mkdir -p ../../sub/in/new; (cd new; said new); (cd .; said .); said pwd; rm -r $d

--- a link that is gone, and a directory that is
d=$(mktemp -d); cd -P $d; d=$PWD; mkdir -p real/in gone; ln -s real lnk; said() { print -r -- "$? ${PWD#$d}|${OLDPWD#$d}|${$(pwd)#$d}|$1"; }; (cd lnk; rm ../lnk; said pwd; (cd in; said in); cd ..; said ..); cd gone; rmdir ../gone; said pwd; (cd .; said .); (cd ..; said ..); pwd -P | sed "s#$d##"; rm -r $d

--- $PWD is a copy
cd /usr/bin; PWD=/etc; pwd; print -r -- ~+ ${(%):-%/}; (cd ..; print -r -- $PWD $OLDPWD); unset PWD; pwd; (cd ..; print -r -- $PWD $OLDPWD); f() { local PWD=/x; pwd; cd /usr; pwd }; f; print -r -- $OLDPWD
