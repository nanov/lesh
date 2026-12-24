--- echo takes -n, -e and -E
echo -e 'a\tb'; echo -ne 'x\n'; echo -E 'a\nb'; echo -z 'a\n'; echo - -n b

--- a local name with no value is unset
x=1; f() { local x; echo "[${x-unset}]"; x=2; }; f; echo "$x"

--- builtins: enable -n takes a builtin away, and enable gives it back
enable -n test :; enable -n; type -t test; x=$(enable test; type -t test); echo "$x $(type -t test)"; : 2>/dev/null; echo $?
f() { command -v test; builtin test a 2>/dev/null; echo $?; }; f; enable test :; type -t test :; enable nosuch 2>/dev/null; echo $?
