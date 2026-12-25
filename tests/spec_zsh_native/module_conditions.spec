# Conditions zsh leaves to a module take any number of words (#347), in the lesh
# preset against `zsh -f`.

--- -prefix outside completion
[[ -prefix 1 a ]]; print $?

--- an unknown one
[[ -foo a b c ]]; print $?

--- one with one word
[[ -foo ]] && print y; [[ -foo a ]]; print $?

--- a group in a later word, printed back
f(){ [[ -prefix 1 (f|ht)tp:// && -n $x ]] || print x; }; functions f

--- in a function that never runs it
f() { if [[ -prefix 1 *@ ]]; then print a; fi }; print ok; f; print $?
