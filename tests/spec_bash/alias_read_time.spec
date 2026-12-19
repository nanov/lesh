# Aliases are substituted when a command is READ (#359): a tree runs the
# alias bodies it was parsed with, whatever the command does to the table while
# it runs. Against bash, which expands aliases in a script only under
# expand_aliases; lesh has no `shopt`, and its error is silenced so stderr
# compares.

--- a loop runs the alias body it was read with, not a redefinition from its own body (#359) [stdin]
shopt -s expand_aliases 2>/dev/null
alias a='echo one'
for i in 1 2; do a; alias a='echo two'; done
a

--- a loop runs the alias body it was read with after unalias removes it (#359) [stdin]
shopt -s expand_aliases 2>/dev/null
alias a='echo one'
for i in 1 2; do a; unalias a; done
a
echo "[$?]"

--- a function runs the alias body it was defined with (#359) [stdin]
shopt -s expand_aliases 2>/dev/null
alias a='echo one'
f() { a; }
alias a='echo a longer second body'
f
unalias a
f
