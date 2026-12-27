# What tools/array_fuzz.py found (#297), made small. Against `zsh -f`; a case
# about ksharrays sets it.

--- a range that starts outside the elements is one empty element
p() { print -r -- $#; print -rl -- "$@"; }
a=(a b c); p ${a[-5,-1]}; p "${a[-5,-1]}"; p "${(@)a[-5,2]}"; p ${(q)a[-5,-1]}; p "${(@)a[7,9]}"
print ${#a[-5,-1]} ${#a[-5,-5]} ${#a[7,9]} ${#a[3,2]} ${#a[-3,-1]} ${+a[-5,-1]}
p ${a[-5,-1][1]}; p ${${a}[-5,-1]}; p ${a[-5,-1]-u}; p x${a[-5,2]}y; p ${a[-5,(r)b]}
e=(); print ${#e[1,2]} ${#e[2,1]}; s=abc; p ${s[-5,-1]} ${#s[-5,2]}

--- so is one of the positional parameters, and under ksharrays
p() { print -r -- $#; print -rl -- "$@"; }
set -- a b c; p $@[-5,-1]; p "$@[-5,-1]"; p $argv[-5,-1]; print ${#argv[-5,-1]} ${#@[-3,-1]}
setopt ksharrays; a=(a b c); p "${a[-5,2]}"; p ${a[-3,-1]}; print ${#a[-4,-1]}

--- a list written into a scalar's characters ends the script
s=abc; eval 's[2]=(b)'; print $? $s; eval 's[7]=()'; print $? $s; integer i=12; eval 'i[1]=(3)'; print $? $i
f() { local t; t[1]=(q); print in; }; f; print not reached

--- into an unset name it makes an Array
s[2]=(b c); typeset -p s
