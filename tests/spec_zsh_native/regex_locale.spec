# `=~` reads characters by the locale the shell's variables name now, not by the
# one it was started in (#347, zsh's D07multibyte).

--- regex locale: LANG set in a shell started under C
cat >s <<'X'
[[ é =~ '^.$' ]]; echo $?
LANG=en_US.UTF-8
[[ é =~ '^.$' ]]; echo $?
[[ éX =~ '^X$' ]]; echo $?
LC_ALL=C
[[ é =~ '^..$' ]]; echo $?
unset LC_ALL; LC_CTYPE=C.UTF-8
[[ é =~ '^.$' ]]; echo $?
X
env -u LC_ALL -u LC_CTYPE LANG=C $TESTEE -f s
