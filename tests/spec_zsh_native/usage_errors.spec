# What a wrong call of a builtin does in zsh (#467): status 1 and the script
# goes on, except where zsh's error abort ends it.

--- a bad option or a wrong number of operands is status 1
unset -Q; echo $?; umask 1 2; echo $?; unalias; echo $?; source; echo $?
f() { return 1 2; echo in $?; }; f; exit 7 8; echo $?

--- an operand that is no name aborts, as far as the eval
eval 'typeset 1x; echo no'; echo $?; eval 'unset %; echo no'; echo $?
export 'a b=3'; echo no

--- break with no loop around it aborts, in a dot script too
echo 'break; echo no' > usage_dot
for i in 1 2; do . ./usage_dot; echo "$i $?"; done; rm usage_dot; break; echo no

--- cd with two operands replaces, and cd says nothing in a script
mkdir -p ue/one/x ue/two/x; cd ue/one/x; cd one two; echo ${PWD:t2}; cd -; echo ${PWD:t2}
cd nope two; echo $?; cd ../../..; rm -r ue

--- kill reads a signal in any case, -n, and -l over every operand
kill -l 9 TERM 137; kill -n 0 $$; echo $?; kill -sigchld $$; echo $?; kill -NOSUCH $$; echo $?
