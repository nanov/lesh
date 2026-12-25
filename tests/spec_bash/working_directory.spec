# The directory the shell remembers (#334): bash's OLDPWD is whatever $PWD held.

--- a directory renamed under the shell keeps the name it was entered by
d=$(mktemp -d); cd -P "$d"; d=$PWD; mkdir -p sub/in real; cd sub; mv ../sub ../ren; said() { s=$?; p=$(pwd); echo "$s ${PWD#$d}|${OLDPWD#$d}|${p#$d}|$1"; }; said pwd; (cd ..; said '( )'); p=$(cd ..; pwd); echo "${p#$d}."; (cd . 2>/dev/null; said .); (cd in 2>/dev/null; said in); (cd ../real; said ../real); (cd -P .; said -P); (cd /; said /); (cd / ; cd - >/dev/null 2>&1; said -); rm -r "$d"

--- and so does one whose parent was renamed, or that another took the place of
d=$(mktemp -d); cd -P "$d"; d=$PWD; mkdir -p sub/in; cd sub/in; mv ../../sub ../../ren; said() { s=$?; p=$(pwd); echo "$s ${PWD#$d}|${OLDPWD#$d}|${p#$d}|$1"; }; (cd .. 2>/dev/null; said ..); (cd ../..; said ../..); mkdir -p ../../sub/in/new; (cd new; said new); (cd .; said .); said pwd; rm -r "$d"

--- a link that is gone, and a directory that is
d=$(mktemp -d); cd -P "$d"; d=$PWD; mkdir -p real/in gone; ln -s real lnk; said() { s=$?; p=$(pwd); echo "$s ${PWD#$d}|${OLDPWD#$d}|${p#$d}|$1"; }; (cd lnk; rm ../lnk; said pwd; cd ..; said ..); cd gone; rmdir ../gone; said pwd; (cd ..; said ..); rm -r "$d"

--- $PWD is a copy
cd /usr/bin; PWD=/etc; pwd; (cd ..; echo "$PWD $OLDPWD"); unset PWD; pwd; (cd ..; echo "$PWD $OLDPWD")

--- pwd -P forgets a name that nothing has any more
d=$(mktemp -d); cd -P "$d"; d=$PWD; mkdir sub; cd sub; mv ../sub ../ren; p=$(pwd); echo "${p#$d}"; p=$(pwd -P); echo "${p#$d}"; pwd -P >/dev/null; p=$(pwd); echo "${p#$d}"; dirs -l | sed "s#$d##"; rm -r "$d"
