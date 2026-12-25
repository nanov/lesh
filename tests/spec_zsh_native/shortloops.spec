# zsh's alternate loop forms and shortloops (#344), against `zsh -f`. The
# forms are zsh's grammar in the lesh preset: `for x (a b)`, a brace group
# as the body of a loop or an if, `repeat`, and `foreach ... end`. Under
# shortloops, on in the lesh preset, a body may be one sublist: after a
# `for` list's separator, after a `for x (...)` or `repeat N`, and after an
# if's or a loop's test once a `[[ ]]` or `(( ))` closes it. Off, each short
# form is a parse error, as spec_zsh's cases run them. Every other preset
# takes the forms too, but sh's, which keeps POSIX's grammar until
# shortloops or shortrepeat is set; the short bodies follow the option alone.

--- for with a parenthesised list, a brace body or a do-group
for x (a b) { echo $x }
for x (a
b); do echo $x; done
for x in a b; { echo $x; }
for x in a b
{ echo $x }

--- short for bodies
for x in a b; echo $x; echo after
for x (a b) echo $x && echo and
x=(c d); for i ($x) echo $i | cat
for x (a b) for y (1 2) echo $x$y
for x (); echo none; echo after
set -- p q; for x; echo $x
for (( i=0; i<2; i++ )) echo $i

--- while and until end their test at a [[ ]] or (( ))
i=0; while (( i++ < 2 )) echo $i; echo after
i=0; while (( i++ < 2 )) { echo $i }
x=1; until [[ -z $x ]] { x=; echo u }
x=1; while [[ -n $x ]] do x=; echo w; done

--- if with brace bodies, elif and else, or a short body
if [[ -z x ]] { echo a } elif [[ -n x ]] { echo b } else { echo c }
if [[ -n x ]] { echo a }; echo after
if (( 0 )) { echo a } elif (( 1 )) echo b
if [[ -n x ]] echo yes | cat; echo after
if [[ -n x ]] then echo then; fi

--- repeat counts arithmetically
repeat 2 echo hi; repeat 1+1 { echo braced }
n=2; repeat $n+1 echo x
repeat 2; do echo r; done
repeat 2 repeat 2 echo n
false; repeat 0 echo never; echo "st=$?"
repeat 3 { echo a; break }
f() { repeat 2 { echo a; return 3 } }; f; echo "st=$?"

--- foreach ends at end
foreach x (a b)
echo $x
end
foreach x (a b); echo $x; end

--- the reserved words are words elsewhere
echo repeat foreach end; repeat=3; echo $repeat

--- a short form without shortloops is a parse error
setopt noshortloops
(eval 'for x in a b; echo $x') 2>/dev/null || echo refused
(eval 'repeat 2 echo x') 2>/dev/null || echo refused
(eval 'i=0; while (( i++ < 1 )) echo $i') 2>/dev/null || echo refused
for x (a b) { echo $x }; setopt shortrepeat
repeat 2 echo x

--- the sh emulation takes the short forms once shortloops is set
emulate sh -c 'setopt shortloops; eval "for x in a b; echo \$x"; eval "repeat 2 echo r"'

--- an else followed by a short if shares one fi (#486)
f() { if [[ 1 -le 0 ]]; then echo a; else if true; echo b; fi; }; f
g() { if false; then echo a; else if false; echo b; fi; echo "after $?" }; g
