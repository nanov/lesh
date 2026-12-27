# The lines of functions in traces and prompts (#347).

--- function lines: a function called from a DEBUG trap
trap 'print "[${functrace##*:}] [${funcfiletrace##*:}] $LINENO"' DEBUG
print a

print b
g() { print ${functrace##*:}; print $funcstack; }; g
h() { print "t ${functrace##*:}"; }; trap h DEBUG
print c

--- function lines: a file with an empty first line
fpath=(.); print >li '\nprint -P "%1x:%I %N %i"'; autoload -Uz li; li; li; functions -c li pf; pf

--- function lines: a function defined by the file
print >q '\n
print -P "%1x:%I %x %1N %N %i"; f() { print -P "%I %i"
print -P "%I %i"; }; f'; . ./q; f

--- function lines: $LINENO and errors in a loaded function
fpath=(.); print >k 'print $LINENO
print ${functions_source[k]:t} $LINENO
nosuch
eval "nosuch2"'; autoload -Uz k; k; k
