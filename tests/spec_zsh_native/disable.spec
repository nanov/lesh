# zsh's disable and enable (#347).

--- a builtin
disable print; print x; echo $?; enable print; print y; disable echo print; disable; enable -m '*'; disable
disable r; echo $?; disable nosuch; echo $?; disable test; whence -w test; test 1 = 1; echo $?

--- a function
f() { print fn }; disable -f f; f; whence -w f; disable -f; enable -f f; f

--- an alias, a global one and a suffix one
alias a='echo hi'; disable -a a; eval a; disable -a; enable -a a; eval a
alias -g G=x; disable -a G; eval 'print G'; enable -a G; eval 'print G'
alias -s txt=echo; disable -s txt; eval 'n.txt'; disable -s; enable -s txt; eval 'n.txt'

--- a reserved word
disable -r time; eval 'time() { print mytime; }; time'; disable -r; enable -r time; whence -w time
disable -r repeat; eval 'repeat 2 echo x'; enable -r repeat; eval 'repeat 2 echo x'

--- defined again while disabled
f() { print old }; disable -f f; f() { print new }; f; enable -f f; f

--- disable -r: a word of a construct that is off is an ordinary one
disable -r time '[['; eval 'time() { print t $1 }; time x; true && time y; print time [['; enable -r time '[['; eval '[[ a == a ]] && print ok'
