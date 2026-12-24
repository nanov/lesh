# bash's command line (#469), where the Oils cases do not look. Each case
# starts the shell again as `bash`, with HOME a directory of its own, so that
# no case reads a startup file of the user's.

--- invocation: letters cluster, and each o and O takes the next word
ln -s "$TESTEE" bash; export HOME=$PWD
./bash -euo pipefail -c 'set -o | grep -c "on$"; echo $-; false; echo no'; echo $?
./bash -Oo nullglob noglob -c 'echo $-; shopt nullglob'
./bash -c +O sourcepath -- 'shopt sourcepath; echo "$0" $#' zero one

--- invocation: what bash refuses
ln -s "$TESTEE" bash; export HOME=$PWD
for a in --nosuch -Z --rcfile '-O nosuch' '-o nosuch' -c; do
	./bash $a -c 'echo ran' >/dev/null 2>&1; echo "$a $?"
done 2>&1 | head -5

--- invocation: startup files of a login shell, and none with --noprofile
ln -s "$TESTEE" bash; export HOME=$PWD
echo 'echo profile; x=1' >.profile
echo 'echo login $0 $#; return; echo no' >.bash_login
./bash -l -c 'echo "[$x]"; shopt login_shell' zero one | grep -v '^/'
rm .bash_login
./bash --login -c 'echo "[$x]"' | tail -1
./bash --noprofile -l -c 'echo "[$x]"; shopt -q login_shell; echo $?'

--- invocation: BASH_ENV names a script's file, --rcfile only a prompt's
ln -s "$TESTEE" bash; export HOME=$PWD
echo 'echo file; y=2' >f
echo 'echo script "[$y]" "$0" $#' >s
BASH_ENV='$HOME/f' ./bash s one
BASH_ENV=f ./bash -c 'echo "$BASH_ENV"'
BASH_ENV=nosuch ./bash -c 'echo ran'
./bash --rcfile f -c 'echo "[$y]"'
./bash --rcfile f -i -c 'echo "[$y]"' 2>/dev/null
./bash --norc --rcfile f -i -c 'echo "[$y]"' 2>/dev/null
echo 'echo "[$y]"; exit 3' | ./bash --rcfile f -i 2>/dev/null; echo $?

--- invocation: an exported option list follows the options, and a child takes it
ln -s "$TESTEE" bash; export HOME=$PWD
./bash -c 'export SHELLOPTS BASHOPTS; set -u; shopt -s nullglob
env | grep SHELLOPTS
./bash -c '\''echo "$-"; shopt nullglob; typeset -p SHELLOPTS'\''
set +u; env | grep SHELLOPTS'
env SHELLOPTS=nosuch:noglob ./bash -c 'echo $-' 2>/dev/null

--- invocation: PROMPT_COMMAND as an Array, and the status it does not change
ln -s "$TESTEE" bash; export HOME=$PWD
printf '%s\n' 'PROMPT_COMMAND=("echo a \$?" false)' '(exit 3)' 'echo b $?' 'exit 4' |
	PS1= ./bash --norc -i 2>/dev/null
echo $?
