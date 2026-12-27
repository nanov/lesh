# zsh options read by the builtins, the executor and brace expansion, in the
# lesh preset, against `zsh -f`.

--- kshoptionprint lists every option with its state
setopt kshoptionprint; setopt | grep -E '^(no)?(ksharrays|aliases|globdots|kshoptionprint) '
unsetopt | grep -E '^(no)?(ksharrays|aliases) '

--- kshoptionprint marks a default-on option turned off
setopt kshoptionprint; unsetopt aliases; setopt | grep -E '^noaliases '; setopt aliases

--- $options reads every option
print $options[aliases] $options[globdots]; setopt globdots; print $options[globdots]

--- $options names no option that does not exist
print -r -- "[${options[nosuchoption]}]" ${+options[nosuchoption]} ${+options[aliases]}

--- writing $options sets the option
options[globdots]=on; [[ -o globdots ]] && echo on; options[globdots]=off; [[ -o globdots ]] || echo off

--- errreturn returns from the function at the failing command
setopt errreturn; f() { false; echo not reached; }; f; echo $?

--- errreturn is not suppressed by the caller's ||
setopt errreturn; f() { false; echo not reached; }; f || echo handled

--- errreturn: a condition inside the function still tests
setopt errreturn; f() { if false; then :; fi; false || true; echo reached; }; f

--- errreturn: a returned failure returns the caller too
setopt errreturn; g() { false; }; f() { g; echo not reached; }; f; echo $?

--- noclobber: >> creates no file, unless appendcreate
d=$(mktemp -d); cd $d; setopt noclobber; (echo a >>new) 2>/dev/null; [[ -e new ]] || echo none
setopt appendcreate; echo b >>new; cat new; rm -r $d

--- noclobber: >> still appends to a file that exists
d=$(mktemp -d); cd $d; echo a >f; setopt noclobber; echo b >>f; cat f; rm -r $d

--- a refused redirection in zsh's words
d=$(mktemp -d); cd $d; echo a >f; setopt noclobber; f() { echo b >f; }; f 2>&1; rm -r $d

--- bsdecho: escapes only after -e
setopt bsdecho; echo 'a\tb'; echo -e 'a\tb' | od -c | head -1; unsetopt bsdecho; echo 'c\td' | od -c | head -1

--- braceccl: a group without a comma is its characters
setopt braceccl; echo {abcd} x{dcba}y {a-c} {ba-c}; unsetopt braceccl; echo {abcd}

--- braceccl keeps a pattern character literal
setopt braceccl; echo {a*}

--- noaliases: no alias is expanded
alias hello='echo aliased'; unsetopt aliases; eval hello 2>/dev/null || echo not; setopt aliases; eval hello

--- noaliases: alias and type still see the table
alias hello='echo aliased'; unsetopt aliases; alias hello; whence -w hello

--- printexitvalue: a failing command read from standard input
"$TESTEE" -f <<<$'setopt printexitvalue\nfalse\nf() { false; }\nf\ntrue' 2>&1; echo $?

--- rcquotes: two quotes inside single quotes are one
setopt rcquotes
eval "print -r -- 'one''quoted''expression' '''' x'a''b'y"
eval "x='it''s'; print -r -- \$x; case \"a'b\" in 'a''b') echo matched;; esac"
unsetopt rcquotes
eval "print -r -- 'another''quoted''expression' ''''"

--- set -o and set +o name every option, as setopt does under kshoptionprint
set -o | head -3; set +o | head -3; set -o | grep 'posixtraps\|restricted'

--- set +o is taken back by eval
setopt extendedglob nounset; s=$(set +o); unsetopt extendedglob nounset; eval "$s"; echo $? $options[extendedglob] $options[nounset]
