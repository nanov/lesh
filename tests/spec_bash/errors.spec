# Which errors end a bash script, and with what status (#469), where the Oils
# cases do not look. Standard error is not compared.

--- errors: too many operands go back to the top, out of every eval and dot script
ln -s "$TESTEE" bash; echo 'echo in; shift 1 2; echo no' >d
cat >s <<'END'
f() { for i in 1 2; do eval 'return 1 2; echo no'; echo no; done; echo no; }
f; echo no
echo $?
. ./d; echo no
echo $?
(exit 5 6; echo no); echo $?
set -e
shift 1 2
echo "still here $?"
END
./bash s
./bash -c 'shift 1 2
echo no'; echo $?

--- errors: under set -e an arithmetic failure takes the line, others the script
ln -s "$TESTEE" bash
echo 'set -e
echo $((1/0)); echo no
echo "a $?"
a=(1 2); a[1/0]=3; echo no
echo "b $?"
(echo $((1/0)); echo no) || echo "c $?"
(echo ${x!}
echo no) || echo "d $?"
readonly r=1
r=2
echo no' >s
./bash s

--- errors: break and continue with a level that is none
for i in 1 2; do for j in 1 2; do echo $i$j; break 0; done; done; echo $?
for i in 1 2; do echo $i; continue -1; done; echo $?
f() { break; echo "f $?"; }; for i in 1 2; do f; done; echo $?
(for i in 1 2; do break x; done; echo no); echo $?

--- errors: a readonly name in a for, and under a local
readonly r=1
for r in 1 2; do echo no; done; echo $?
f() { local r=2 q=3; echo $? $r $q; }; f
g() { local -r v=1; h; echo $v; }; h() { local v=2; echo $? $v; }; g

--- errors: a syntax error in an eval or a dot script fails it alone
printf 'echo x\nif )\necho y\n' >s
eval 'if'; echo $?
. ./s; echo $?
(. ./s; echo in $?); echo $?
(set -e; . ./s; echo no); echo $?

--- errors: statuses of a builtin's own refusals
"" ; echo $?
printf %Z; echo $?; getopts a 1x; echo $?; declare -Z; echo $?; local x=1; echo $?
kill -l nosuch; echo $?; wait %9; echo $?; exec -Z; echo $?; eval -z; echo $?
cd ''; echo $?; shift -1; echo $?; command -v nosuch; echo $?
declare -A m; m[]=1; echo no
echo $?

--- `end` is an ordinary word
shopt -s expand_aliases
end() { echo "x$1"; }
end 1; { end 2; }; ( end 3 ); if true; then end 4; fi
for end in 1 2; do end $end; done
while end 5; do break; done
case end in end) echo c;; esac
end=7; echo $end; echo end; end | cat
unset -f end
alias end='echo aliased'
end 8

--- a script whose interpreter is not there
printf '#!/nosuch/interp\n' >s; printf '#!/nosuch/interp\r\n' >r; chmod +x s r
{ ./s; echo $?; ./r; echo $?; } 2>&1 | sed 's,.*: \./,./,'
