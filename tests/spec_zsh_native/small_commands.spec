# Positional loop names, `?` in arithmetic, pathdirs, and $_ after an anonymous
# function (#347).

--- a loop's name may be a positional parameter
for 1 in a b; do print $1; done; f() { for 1 2 in $@; do print "$1-$2"; done; print $#; }; f a b c d
for 3 in x; do print $3 $#; done; argv=(a b); for 1; print -rl -- $1 && print

--- ? is the last status in arithmetic
(exit 3); repeat "$?" echo x;  (exit 2); repeat '?' echo y; (exit 4); print $(( ? + 1 )) $(( 1 ? 2 : 3 ))

--- pathdirs looks for dir/cmd below $path
mkdir -p t/s; print 'print sourced' > t/s/lib; print -l '#!/bin/sh' 'echo lower' > t/s/fm; chmod +x t/s/fm
s/fm; setopt pathdirs; path=($PWD/t $path); s/fm; whence s/fm | sed 's:.*/t/:t/:'; . s/lib; source s/lib; ./s/fm; t/s/fm; command s/fm
unsetopt pathdirs; s/fm

--- $_ after an anonymous function is its last argument
: One; function { : Two; echo $_; print -l $argv; } $_ Three; print -l $_ Four; : One; () { : Two; echo $_; }; print -l "$_" Four
