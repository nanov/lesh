--- echo takes -n, -e and -E
echo -e 'a\tb'; echo -ne 'x\n'; echo -E 'a\nb'; echo -z 'a\n'; echo - -n b

--- a local name with no value is unset
x=1; f() { local x; echo "[${x-unset}]"; x=2; }; f; echo "$x"
