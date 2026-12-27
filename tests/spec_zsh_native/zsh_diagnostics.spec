# Diagnostics worded as zsh words them under zshdiagnostics, the lesh preset's
# default: the ones ztst asserts byte for byte (A02alias, C02cond, C04funcdef,
# B10getopts, A07control). Against `zsh -f`. Each message is sent to stdout
# inside an `eval` or a function, so its prefix is `(eval):N:` or `f:N:` in both
# shells rather than each shell's own name.

# --- a command that could not be run ---------------------------------------------

--- a name the search did not find is command not found, status 127
eval 'no_such_command_ztst' 2>&1; echo $?

--- in a script, with aliases defined but none used, the line is zsh's alone
d=$(mktemp -d); cd "$d"
printf 'alias a=echo\na one\nno_such_command_ztst\n' >n.sh
"$TESTEE" -f n.sh 2>&1; echo $?
cd /; rm -r "$d"

--- a path that does not exist names the reason
eval './no/such/file' 2>&1; echo $?

--- a path that cannot be executed is 126
eval '/' 2>&1; echo $?

# --- test and [ ------------------------------------------------------------------

--- operands left over are too many arguments
eval '[ -n foo scrimble ]' 2>&1; echo $?
eval 'test -n foo -a -z "" scramble' 2>&1; echo $?

--- an unknown condition in [[ ]] keeps its status 2
eval '[[ -fail badly ]]' 2>&1; echo $?

# --- getopts -----------------------------------------------------------------------

--- a missing argument and an unknown option
f() {
  local OPTIND opt
  while getopts abc: opt 2>&1; do echo "opt=$opt"; done
}
f -c; f -x

--- an option may start with a plus
f() {
  local OPTIND OPTARG opt
  while getopts abc: opt 2>&1; do echo "opt=$opt arg=$OPTARG"; done
}
f -a -b +a; f +cx; f +c; f +x

--- quiet mode hands the signed option to OPTARG
f() {
  local OPTIND OPTARG opt
  while getopts :ab: opt; do echo "$opt/$OPTARG"; done
}
f +x -y +b

--- posixbuiltins still takes a plus word
setopt posixbuiltins
f() {
  local OPTIND opt
  while getopts ab opt; do echo "opt=$opt"; done
  echo "OPTIND=$OPTIND"
}
f -a +b

# --- break and continue ----------------------------------------------------------

--- a level that is not positive aborts the eval, status 1
eval 'for i in 1 2; do
  continue 0
  echo not reached
done
echo not reached either' 2>&1; echo $?
eval 'for i in 1 2; do break -1; done' 2>&1; echo $?
eval 'for i in 1 2; do break nonsense; done' 2>&1; echo $?
echo after

# --- kill ---------------------------------------------------------------------------

--- every pid that fails adds one to the status
eval '(kill a b c)' 2>&1; echo $?
eval '(kill -INT a "")' 2>&1; echo $?

--- a signal with no pid is not enough arguments, status 1
eval '(kill)' 2>&1; echo $?
eval '(kill -INT)' 2>&1; echo $?

--- a script whose interpreter is not there says so
(
d=$(mktemp -d); cd $d
printf '#!/nosuch/interp foo\n' >a; printf '#! nosuch\n' >b; printf '#!/etc/passwd\n' >e; printf '#!/nosuch/interp\r\n' >f; printf 'echo plain\n' >g; chmod +x a b e f g
for x in a b e f g nofile; do ./$x; echo $?; done
( PATH=$PATH:$d; a; echo $?; nosuch; echo $? ) 2>&1 | sed "s,[^ ]*/a:,A:,"
cd /; rm -r $d
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- an autoloaded function names its file by the whole path
(
d=$(mktemp -d); cd $d; echo 'echo hi' >oops; fpath=(.); autoload oops; oops
whence -v oops | sed 's, /.*/, D/,'; echo ${functions_source[oops]} | sed 's,^/.*/,D/,'
cd /; rm -r $d
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- a message shows what the terminal would act on
$'no\r'; $'no\e[31m\x01\x7f\x80\n\ty'; cd $'/no\r'; typeset $'a\rb=1'
eval $'if true; then\r\necho a\r\nfi\r'

--- a missing builtin is worded as in zsh
builtin nono; echo $?
