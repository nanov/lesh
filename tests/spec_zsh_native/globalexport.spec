# globalexport: typeset -x in a function exports the global (#347).

--- typeset, declare, integer, tied
f() { typeset -x a=1; typeset +g -x b=2; local -x c=3; export d=4; declare -x e=5; integer -x i=6; typeset -xT T1 t1 ; T1=x:y; typeset -rx r=1; }; f; print "$a|$b|$c|$d|$e|$i|$T1|$t1|$r|${(t)a}"

--- a name already local stays local
a=0; f() { local a=1; typeset -x a=2; print $a ${(t)a}; }; f; print $a ${(t)a}; g() { typeset -x a=3; print ${(t)a}; }; g; print $a ${(t)a}

--- off, it is local
unsetopt globalexport; f() { typeset -x a=1; }; f; print x$a; env | grep '^a='

--- without a value
f() { typeset -x a; print ${+a}; }; f; print ${+a}; b=1; g() { typeset -x b; print $b; }; g; print $b; typeset -m 'b' ; h() { typeset -x -m b; }; h

--- export before and after local
x=1; f() { export x; x=2; local x; export x=3; print $x; env | grep '^x='; }; f; print $x; env | grep '^x='

