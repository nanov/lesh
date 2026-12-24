# bash's shopt (#469), where the Oils cases do not look: what an option does
# once it is on, and that a line is read with the options the lines before it
# left.

--- shopt: the statuses of a query, a bad name and a contradiction
shopt -q globstar; echo $?
shopt -s globstar; shopt -q globstar extglob; echo $?
shopt -s nosuch globstar 2>/dev/null; echo $?
shopt -su globstar 2>/dev/null; echo $?
shopt -o nosuch 2>/dev/null; echo $?
shopt -p nullglob failglob globstar
shopt -s; shopt -o pipefail; shopt -so pipefail; set -o | grep pipefail

--- shopt: extglob patterns parse from the next line on [stdin]
f=ab.txt
shopt -s extglob
case $f in @(ab|cd).txt) echo match;; esac
echo "${f/%.@(txt|md)/}"
eval 'shopt -u extglob
case "a@(b)" in a@\(b\)) echo literal;; esac'

--- shopt: globstar takes a directory only behind a trailing slash, and no link
mkdir -p d/e/f; touch d/x d/e/y d/e/f/z; ln -s d link
shopt -s globstar
echo **
echo **/
echo d/**/z **/e
echo **.none
rm -rf d link

--- shopt: failglob drops the line, and the script goes on
shopt -s failglob
echo no*match 2>/dev/null; echo same line
echo "next $?"
shopt -u failglob; shopt -s nullglob
echo [no*match] end

--- shopt: nocaseglob, dotglob and globskipdots
mkdir w; cd w; touch Ab .hid
shopt -s nocaseglob; echo a*; shopt -u nocaseglob; echo a*
shopt -s dotglob; echo *; shopt -u dotglob
echo .*; shopt -u globskipdots; echo .*
cd ..; rm -r w

--- shopt: an unquoted & in a replacement is the match, unless patsub_replacement is off
x=abcab; r='<&>'
echo "${x/b/[&]}" ${x//a/$r} "${x//a/"$r"}" "${x/c/\&}"
shopt -u patsub_replacement
echo "${x/b/[&]}"

--- shopt: errexit reaches a command substitution only under inherit_errexit
set -e
echo "$(false; echo on)"
shopt -s inherit_errexit
echo "$(false; echo on)" end

--- SHELLOPTS and BASHOPTS follow the options and cannot be written
set -f; shopt -s extglob
case :$SHELLOPTS: in *:noglob:*) echo f;; esac
case :$BASHOPTS: in *:extglob:*) echo e;; esac
BASHOPTS=x 2>/dev/null; echo lost
echo "$?"
