# `[]`, a set of nothing, and `[!]` and `[^]`, any one character (#510). A `]` right
# after the `[` closes it where no later one could, so `[]a]` still holds two.

--- a word that matches no file
touch a b xy; echo []; echo after
touch a b xy; echo a[]; echo after
touch a b xy; echo []a x[]y [[] ./[] []/a; echo after
( echo [] ); echo $?; ( echo a[] ); echo $?; ( echo x[]y ); echo $?

--- [!] and [^] are one character
touch a b xy; echo [!] [^]; echo [!]y [^]*; ( echo [!]a ); echo $?

--- the first bracket stays in a set that closes later
touch a ']' '['; echo []a] [!]a] []]; echo [[] [^]]

--- nomatch, nullglob, badpattern and cshnullglob
touch a; setopt nullglob; echo [] a[] [!] end
touch a; unsetopt nomatch; echo [] a[] [!] end
touch a; unsetopt badpattern; echo [!]; echo a[]; echo after
touch a; unsetopt badpattern nomatch; echo [] a[] [!] end
touch a; setopt cshnullglob; echo [] a; echo []; echo after

--- extendedglob
touch a b; setopt extendedglob; echo ^[]; echo [!]#; ( echo []# ); echo $?

--- an external command fails alone
/bin/echo []; echo "after $?"; /bin/echo [a; echo "after $?"; - /bin/echo []; echo "after $?"; noglob /bin/echo [] a[]

--- conditions and case
for v in a ab '[]' '' ']'; do [[ $v == [] ]]; echo -n "$? "; [[ $v == [!] ]]; echo -n "$? "; [[ $v == a[] ]]; echo -n "$? "; [[ $v == *[^] ]]; echo $?; done
for v in a ab '[]' ''; do case $v in []) echo set;; [!]) echo one;; [^]*) echo more;; *) echo none;; esac; done

--- parameter operators
v=abc; echo "${v#[]}" "${v#[!]}" "${v%[^]}" "${v##[!]*[!]}" "${v//[!]/x}" "${v/[]/x}"; a=(a bc ''); print -rl -- "${a[@]:#[!]}" "${(M)a[@]:#[!]}"

--- a pattern in a value
p='[]' q='[!]'; [[ a == $~p ]]; echo $?; [[ a == $~q ]]; echo $?; [[ '[]' == $p ]]; echo $?; v=abc; echo "${v#$~q}"
touch a b; p='[!]'; echo $~p; p='a[]'; ( echo $~p ); echo $?

--- the option read after the pattern was
f() { [[ a == [!]# ]]; echo $?; }; setopt extendedglob; f; f

--- in a glob qualifier
echo *([]); echo after

--- a style's pattern
zstyle ':a:[]' k v; echo $?; zstyle ':a:[!]' k v; zstyle -s :a:b k r; echo "$r"; zstyle ':a:[b' k v; echo $?
