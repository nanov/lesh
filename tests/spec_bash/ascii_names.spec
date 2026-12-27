# A name is ASCII in the bash preset, as in bash (#499).

--- no assignment and no expansion
ä=3; echo "$ä"

--- a letter beyond ASCII ends a name
a=2; echo "$aä ${a}ä $a名"

--- typeset, read, getopts, mapfile
typeset ä=1; echo $?; read ä </dev/null; echo $?; set -- -a; getopts a ä; echo $?; mapfile ä </dev/null; echo $?

--- a nameref
declare -n r=ä; echo $?

--- for
for ä in 1; do echo x; done; echo $?

--- {name}>file is a word
echo {ä}>/dev/null; echo {ä}

--- an element
ä[1]=x; echo $?

--- [[ -v ]]
[[ -v ä ]]; echo $?

--- a function's name is any word
ä() { echo f; }; ä
