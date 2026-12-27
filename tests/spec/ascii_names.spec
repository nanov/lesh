# A name is ASCII in the sh preset, as in dash (#499).

--- no assignment and no expansion
ä=3; echo "$ä"

--- a letter beyond ASCII ends a name
a=2; echo "$aä ${a}ä $a名"

--- nor inside one
aä=1; echo $?

--- braced
echo "${ä}"

--- counted
echo "${#ä}"

--- export
export ä=3

--- readonly
readonly ä=3

--- read
read ä </dev/null

--- unset
unset ä

--- getopts
set -- -a; getopts a ä

--- for
for ä in 1; do echo x; done

--- a function
ä() { echo f; }

--- an assignment before a command
ä=1 echo hi
