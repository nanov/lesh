# Command execution, pipelines and exit status, against dash.

--- simple command
echo hello

--- multiple arguments
echo one two three

--- exit status of a successful command
true

--- exit status of a failing command
false

--- command not found is 127
definitely_not_a_real_command_xyz

--- pipeline passes data
echo hello | cat

--- pipeline status is the last command's
true | false

--- pipeline status is the last command's, inverted
false | true

--- the last stage of a pipeline is a subshell under sh (#399)
v=old; echo x | read v; echo "[$v]"; n=0; printf 'a\nb\n' | while read l; do n=$((n+1)); done; echo $n
f() { g=1; }; echo a | f; echo "${g-unset}"; echo a | cd /; pwd | grep -c '^/$' || :

--- single quotes suppress expansion
echo 'literal $HOME'

--- double quotes allow expansion
echo "quoted $HOME"

--- command substitution
echo $(echo inner)

--- command substitution with a prefix
echo pre$(echo inner)

--- expansion of an argument inside a pipeline
echo $HOME | cat

--- expansion with a prefix inside a pipeline
echo pre$HOME | cat

--- pipeline in the new front end
echo a | cat

--- command substitution in the new front end
echo $(echo inner)

--- `end` is an ordinary word
end() { echo "x$1"; }
end 1; { end 2; }; ( end 3 ); if true; then end 4; fi
for end in 1 2; do end $end; done
while end 5; do break; done
case end in end) echo c;; esac
end=7; echo $end; echo end; end | cat
unset -f end
alias end='echo aliased'
end 8
