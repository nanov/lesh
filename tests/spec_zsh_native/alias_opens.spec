# An alias whose text opens what the text after it closes (#347, zsh's
# D08cmdsubst and A02alias), as dash and bash read one too.

--- alias opens: a command substitution
alias foo='echo $('; eval 'foo echo hi)'; eval 'foo echo "a b" $(echo x) ) y; echo z'
alias two='echo $( ' bar='echo q'; eval 'two bar)'

--- alias opens: a backquote, both quotes, a parameter and arithmetic
alias a='echo `' b='echo "' c='echo ${' d="echo 'a" e='echo $(('
eval 'a echo hi`'; eval 'b echo hi"'; eval 'c HOME}' | grep -c /; eval "d b c' d"; eval 'e 1+2))'

--- alias opens: over several lines, and the line numbers after it
alias foo='echo $('; eval 'foo echo x) $LINENO
echo $LINENO'
alias bar='echo $(echo a'; eval 'bar; echo b)'

--- alias opens: a brace with ignoreclosebraces
setopt ignoreclosebraces
alias OPEN='{' CLOSE='};'
eval '{ OPEN print hi; CLOSE }'
eval '{ OPEN print hi; CLOSE}'
eval 'var=$({ OPEN print bye; CLOSE }) && print $var'
eval 'var=$({ OPEN print bye; CLOSE}) && print $var'
