# Which words declare (#347, zsh's B02typeset and E01options). zsh reads
# `typeset`, `local`, `export` and the others as reserved words: written out,
# unquoted and first, their assignments take the value whole. Reached any other
# way they are builtins, whose arguments split.

--- declaration words: as a reserved word, and disabled
f() { typeset foo=`echo one word=two`; print "$foo|$word"; }; f
disable -r typeset
eval 'f() { typeset foo=`echo one word=two`; print "$foo|$word"; }; f'
eval 'typeset foo=`echo one word=two`; print "$foo|$word"'

--- declaration words: behind builtin
f() { builtin typeset foo=`echo one word=two`; print "$foo|$word"; }; f
builtin typeset foo=~ bar='a b' baz=$bar; print "$foo|$bar|$baz"
a=(1 2); builtin typeset v=$a; print $v

--- declaration words: a lone builtin local splits outside a function too
builtin local foo=$(echo one word=two); print "$foo|$word"
builtin export foo=*; print "$foo"

--- declaration words: quoted and out of a parameter
\typeset foo=$(echo one word=two); print "$foo|$word"
'typeset' foo=$(echo one word=four); print "$foo|$word"
x=typeset; $x foo=$(echo one word=six); print "$foo|$word"

--- declaration words: kshtypeset keeps the value whole for the builtin
setopt kshtypeset; builtin typeset v=$(echo a b); print $v

--- declaration words: magicequalsubst with kshtypeset does not split a value
setopt kshtypeset magicequalsubst; print -l x=$(echo a b)
f() { local HOME=/any/old/name; print -l var=~ 'anything goes/here'=~ split=`echo maybe not`; }; f
