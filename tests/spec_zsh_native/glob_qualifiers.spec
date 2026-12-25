# zsh's globbing past POSIX's: groups, `**/`, exclusions and the qualifiers
# that end a word under bareglobqual, against `zsh -f`. Each case builds its
# own tree in a temporary directory.

--- a group in a word globs
d=$(mktemp -d); cd $d; touch a.c a.h a.o
echo a.(c|h); rm -r $d

--- `**/` descends, and `***/` too
d=$(mktemp -d); cd $d; mkdir -p x/y/z w; touch f x/f x/y/f x/y/z/f w/g
echo **/f; echo **/; echo ***/f; rm -r $d

--- `**/` skips dot directories unless globdots
d=$(mktemp -d); cd $d; mkdir -p .h/x v; touch .h/f .h/x/f v/f
echo **/f; setopt globdots; echo **/f; rm -r $d

--- type qualifiers
d=$(mktemp -d); cd $d; mkdir dir full; touch file full/x; ln -s file link; chmod +x full/x
echo *(/) *(.) *(@) full/*(*) *(-.); echo *(^/); echo *(F) *(^F); rm -r $d

--- negation and alternatives
d=$(mktemp -d); cd $d; mkdir dir; touch file; ln -s dir dlink
echo *(^@) *(/,@) *(-/); rm -r $d

--- N, D and n
d=$(mktemp -d); cd $d; touch f10 f9 .hid
echo none*(N) end; echo *(D); echo f*(n); rm -r $d

--- sort orders and subscripts
d=$(mktemp -d); cd $d; printf 123 > b; printf 1 > a; printf 12345 > c
echo *(oL) *(OL) *(On) *(oL[1]) *(oL[-1]) *(on[2,3]); rm -r $d

--- size
d=$(mktemp -d); cd $d; printf 123 > s; : > e; head -c 3000 /dev/zero > k
echo *(L0) *(L+2) *(L-4) *(Lk+1) *(Lk-2); rm -r $d

--- modifiers
d=$(mktemp -d); cd $d; mkdir sub; touch sub/a.txt sub/b.c
echo sub/*(:t) sub/*(:r) sub/*(:e) sub/*(:h) sub/*(.:t:r) sub/*(:s/b/B/); rm -r $d

--- a qualifier on a word with no pattern
d=$(mktemp -d); cd $d; mkdir sub; touch sub/a.txt
echo sub/a.txt(:r) sub(/) sub(.N) end; rm -r $d

--- Y takes the first matches
d=$(mktemp -d); cd $d; touch a b c
echo *(Y2On) *(Y5n); rm -r $d

--- an unknown qualifier is an error
d=$(mktemp -d); cd $d; touch a
echo *(Q); echo not reached

--- exclusion over the whole pathname
d=$(mktemp -d); cd $d; mkdir -p s/t; touch a.c a.o s/b.c s/t/c.c
setopt extendedglob; echo *~*.o; echo **/*.c~s/*; echo **/*.c~*/t/*; rm -r $d

--- extendedglob operators in a glob
d=$(mktemp -d); cd $d; touch a ab abb b
setopt extendedglob; echo ab# ^a*; echo a(#i)B*; echo a*(#q.); rm -r $d

--- numeric ranges glob
d=$(mktemp -d); cd $d; touch n1 n5 n12 nx
echo n<->; echo n<2-10>; rm -r $d

--- badpattern
echo a[ ; echo not reached

--- badpattern off leaves the word
unsetopt badpattern; echo a[ x

--- kshglob keeps the group a pattern
d=$(mktemp -d); cd $d; touch ab ac
setopt kshglob; echo a@(b|c) *(N); rm -r $d

--- bareglobqual off makes the group a pattern
d=$(mktemp -d); cd $d; touch ab a.
unsetopt bareglobqual; echo a(b|.) ; rm -r $d

--- shglob turns the group and `**` off
d=$(mktemp -d); cd $d; mkdir s; touch ab s/f
setopt shglob; echo **/f; echo s/*; rm -r $d

--- the kind of a file, a link and a dead link, followed and negated
d=$(mktemp -d); cd $d; mkdir s s/t; touch s/f s/t/f .h; mkfifo s/p; ln -s s ls; ln -s s/f lf; ln -s no ld
echo *(.N) / *(/N) / *(@N) / *(pN) / *(.DN)
echo *(-.) / *(-/) / *(-@) / *(^/) / *(^-/) / *(^@) / *(/,@)
echo **/*(.) / **/*(/) / **/*(@) / **/*(p,/) / ***/f(.) / s/**/*(/); rm -r $d

--- `**/` with the last component in one read
d=$(mktemp -d); cd $d; mkdir -p a/b/c .x/y a/.z q; touch a/1.c a/b/2.c a/b/c/3.c .x/4.c .x/y/5.c a/.z/6.c 7.c .8.c
chmod 000 q; echo **/*.c; echo **/.*; echo **/[a-c]; echo a/**/*.c */**/c/*; echo **/b/**/*.c
setopt globdots; echo **/*.c; chmod 700 q; rm -r $d
