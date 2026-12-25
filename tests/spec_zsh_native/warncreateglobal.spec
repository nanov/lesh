# warncreateglobal: a function's assignment that makes a global (#347).

--- assignments, loops, read, arithmetic and expansions warn
f() { emulate -L zsh; setopt warncreateglobal
a=1; unset a; a=2; arr=(1 2); for q in 1; do :; done; read z <<< x; : ${dd:=4}; (( n=8 )); printf -v pv x; eval 'ev=1'; }
f 2>&1

--- declarations, locals, known names and a command's prefix do not
f() { emulate -L zsh; setopt warncreateglobal; local l=1; unset l; l=2; typeset -g g1; g1=1; typeset -g g2=2; export ee=1; integer i=9; (( i=1 )); foo=1 :; foo=1 true; top=2; }
top=1; f 2>&1; print $top $g2 $ee

--- off outside a function and by default
f() { a=1; }; f; setopt warncreateglobal; b=2; print $a $b; () { c=1; } 2>&1; g() { h() { d=1; }; h; }; g 2>&1

--- an always list's own parameters are not new (#488)
setopt warncreateglobal; f() { { false; } always { (( TRY_BLOCK_ERROR = 0 )); TRY_BLOCK_INTERRUPT=0; }; x=1; }; f 2>&1
