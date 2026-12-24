# The forms of autoloading besides `autoload -Uz` (#347).

--- autoload -X in an eval, and typeset -fu
mkdir -p fp; print 'print loaded $1' > fp/lf; print 'print other $1' > fp/lg; fpath=($PWD/fp)
lf() { eval autoload -X; }; lf 1; lf 2; functions lf; typeset -fu lg; lg 3; lg 4

--- the ksh way runs the file and then the function
mkdir -p fp; print 'k1() { print k1 $1 }; print file' > fp/k1; fpath=($PWD/fp)
autoload -k k1; k1 a; k1 b; unfunction k1; autoload k1; k1 a; k1 b
setopt kshautoload; unfunction k1; autoload k1; k1 a; unfunction k1; autoload -z k1; k1 a; k1 b

--- where a function that is not found says so
fpath=($PWD); { hand() { autoload -X; }; hand; print $?; } 2>&1
