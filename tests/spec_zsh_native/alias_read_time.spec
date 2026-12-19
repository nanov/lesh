# Aliases are substituted when a command is READ (#359): a tree runs the
# alias bodies it was parsed with, whatever the command does to the table while
# it runs. On stdin, so each line is read after the one before it ran, which is
# what a script is to zsh.

--- a loop runs the alias body it was read with, not a redefinition from its own body (#359) [stdin]
alias a='echo one'
for i in 1 2; do a; alias a='echo two'; done
a

--- a loop runs the alias body it was read with after unalias removes it (#359) [stdin]
alias a='echo one'
for i in 1 2; do a; unalias a; done
a
echo "[$?]"

--- a function runs the alias body it was defined with (#359) [stdin]
alias a='echo one'
f() { a; }
alias a='echo a longer second body'
f
unalias a
f
