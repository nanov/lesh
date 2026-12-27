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

--- a word switched off is an ordinary one inside every substitution
disable -r time; eval 'time() { print T $1 }'
print $(time a) $(print $(time b)) `time c` "$(time d)" "`time e`" ${z:-$(time f)}
cat <(time g) =(time h)
x=$(time i) y=($(time j)); print $x $y; case $(time k) in T*) print case;; esac
[[ $(time l) == 'T l' ]] && print yes
eval '(time m); { time n }; true && time o; f() { time p; print $(time q) }; f; typeset -f f'

--- the same in an eval, a script, an autoloaded function, a trap and a here-document
disable -r time; eval 'time() { print T $1 }'
eval 'time a; print $(time b)'
print 'time c; print $(time d)' > s; . ./s
print 'time e; print $(time f) `time g`' > auto; fpath=($PWD); autoload auto; auto
trap 'time h; print $(time i)' USR1; kill -USR1 $$
cat <<X
$(time j) `time k`
X

--- a suffix alias inside every substitution
alias -s txt=print
print $(note.txt) $(print $(note.txt a)) `note.txt b` "$(note.txt c)" "`note.txt d`" ${z:-$(note.txt e)}
cat <(note.txt f) =(note.txt g)
x=$(note.txt h) y=($(note.txt i)); print $x $y; [[ $(note.txt) == note.txt ]] && print yes
eval 'f() { note.txt j; print $(note.txt k) }; f; typeset -f f'
print $(foo.txt | cat) $(! note.txt) $(true && note.txt) $(X=1 note.txt) $(print note.txt)
eval 'note.txt l; print $(note.txt m)'
print 'note.txt n; print $(note.txt o)' > s; . ./s
print 'note.txt p; print $(note.txt q)' > auto; fpath=($PWD); autoload auto; auto
trap 'note.txt r; print $(note.txt s)' USR1; kill -USR1 $$
cat <<X
$(note.txt t) `note.txt u`
X
unalias -s txt; print $(note.txt 2>/dev/null) end

--- other words switched off, and all three kinds at once
disable -r if '{' do; alias -s txt=print; alias -g G='| cat'
eval 'if() { print IF $1 }'
print $(if a) $(if b; print c) `if d`
print $(print do) $(print { G) $(note.txt G)
enable -r if; print $(if true; then print on; fi)

--- disable leaves the reserved word of a declaration builtin
disable typeset export; typeset a=`echo b c=d`; echo $a; f() { typeset x=1; print $x; }; f; export y=2; env | grep '^y='; disable -r typeset; eval 'typeset z=1'; echo $?
