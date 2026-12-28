# zsh's options that change pathname expansion, in the lesh preset, against
# `zsh -f`. Each case globs inside a fresh directory.

--- globdots: * matches a leading dot
d=$(mktemp -d); cd $d; touch .h a b; setopt globdots; echo *; unsetopt globdots; echo *
rm -r $d

--- globdots never gives . or ..
d=$(mktemp -d); cd $d; touch .h; setopt globdots; echo .*; echo *; rm -r $d

--- markdirs: a directory ends in a slash
d=$(mktemp -d); cd $d; mkdir sub; touch f; setopt markdirs; echo *; echo s*/; unsetopt markdirs
echo *; rm -r $d

--- markdirs leaves a link to a directory alone
d=$(mktemp -d); cd $d; mkdir sub; ln -s sub l; setopt markdirs; echo *; rm -r $d

--- numericglobsort: digit runs sort by value
d=$(mktemp -d); cd $d; touch n1 n2 n10 n20 n100 x9y x10y; setopt numericglobsort; echo *
unsetopt numericglobsort; echo *; rm -r $d

--- numericglobsort across directories
d=$(mktemp -d); cd $d; mkdir d2 d10; touch d2/f d10/f; setopt numericglobsort; echo */f
rm -r $d

--- numbers of the same value in names
LC_ALL=C; : > 0 > 00 > 000 > 0-0 > 1 > 01 > 001 > 0x > 00x > a0 > a00a > a01b > a1a; print *(n); print *(On); setopt numericglobsort; print *

--- a / inside a group is a bad pattern (#347)
for p in '(*/|)' '(*/)f' 'd(/|)' '(a|b/)c' '(*/|)f(N)' 'd/(e|f/x)'; do ( eval "echo $p" ); echo $?; done; setopt nonomatch; ( eval 'echo (*/|)f' ); echo $?

--- which nobadpattern leaves as it is
setopt nobadpattern; echo (*/|)f x[a

--- but not one that is quoted, in a condition or excluded
[[ d/e == (*/|)e ]]; echo $?; echo '(d/e)' \(d/e\); setopt extendedglob; ( echo d/e~(*/|)e ); echo $?
