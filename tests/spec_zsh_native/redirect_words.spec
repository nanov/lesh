# What a redirection's word may be (#347), in the lesh preset against `zsh -f`:
# an unquoted `$( )` splits into as many files as it names.

--- reading
echo A >a1; echo B >"b c"; cat <$(print a1 a1); cat <"$(print "b c")"; { cat <$(print "b c") } 2>/dev/null; print $?; cat <`print a1 a1`; wc -l <$(print a1 a1) | tr -d " "

--- writing
echo hi >>$(print x y); cat x y; echo z >$(print n{1,2}); print n*; cat <a1 <$(print x y) 2>/dev/null; print $?

--- arithmetic, a variable and nothing
echo A >1; cat 0<$((1)); v="1 1"; cat <$v 2>/dev/null; print $?; cat <$(:) 2>/dev/null; print $?; cat <<<$(print a b)
