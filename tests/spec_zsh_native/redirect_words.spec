# What a redirection's word may be (#347), in the lesh preset against `zsh -f`:
# an unquoted `$( )` splits into as many files as it names.

--- reading
echo A >a1; echo B >"b c"; cat <$(print a1 a1); cat <"$(print "b c")"; { cat <$(print "b c") } 2>/dev/null; print $?; cat <`print a1 a1`; wc -l <$(print a1 a1) | tr -d " "

--- writing
echo hi >>$(print x y); cat x y; echo z >$(print n{1,2}); print n*; cat <a1 <$(print x y) 2>/dev/null; print $?

--- arithmetic, a variable and nothing
echo A >1; cat 0<$((1)); v="1 1"; cat <$v 2>/dev/null; print $?; cat <$(:) 2>/dev/null; print $?; cat <<<$(print a b)

--- a declaration redirects before it expands its first assignment and what follows (#471)
for c in readonly typeset export integer float declare local; do eval "f() { $c x$c=\$(echo E >&2; echo 1) 2>/dev/null; echo $c \$? \$x$c; }"; f; done
typeset x=$(cat) <<<abc; echo $x; typeset x=$(echo E >&2; echo v) 2>$(echo /dev/null); echo $x; typeset a=(p $(echo E >&2; echo q)) 2>/dev/null; echo $a
{ typeset y=$(echo in1 >&2) $(echo in2 >&2) 2>/dev/null; typeset $(echo out1 >&2) y=$(echo in3 >&2) 2>/dev/null; } 2>&1
{ y=$(echo plain >&2) 2>/dev/null; } 2>&1; { builtin typeset y=$(echo builtin >&2) 2>/dev/null; } 2>&1
{ typeset z=$(echo no >&2) 2>/nonexist/x; echo $? ${z-unset}; } 2>/dev/null; echo still >&1
x=$(typeset y=$(echo E >&2; echo w) 2>&1; echo $y); echo $x
r() { (( $1 )) || return 0; local v=$(echo E$1 >&2; r $(( $1 - 1 )); echo $1) 2>/dev/null; echo $v; }; r 3
cd /; noglob typeset x=$(echo hidden >&2) y=* 2>/dev/null; echo "$y"; { noglob typeset z=* 2>/dev/null; echo "$z"; } 2>&1
