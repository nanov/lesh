# Pattern words that expand to themselves, or to one variable's value, in `case`
# and `[[ == ]]`: which of their bytes are data.

--- a quoted star is data, one outside the quotes is not
for x in 'a*' ab '*'; do case $x in "a*") echo "$x 1";; "a"*) echo "$x 2";; '*') echo "$x 3";; esac; done

--- a variable's value is data, quoted or not
g='a*'; for x in 'a*' ab; do [[ $x == $g ]] && echo "$x 1"; [[ $x == "$g" ]] && echo "$x 2"; [[ $x == ${g} ]] && echo "$x 3"; [[ $x == ${~g} ]] && echo "$x 4"; done

--- under globsubst it is a pattern
setopt globsubst; g='a*' h='[ab]'; for x in 'a*' ab b; do [[ $x == $g ]] && echo "$x 1"; [[ $x == "$g" ]] && echo "$x 2"; [[ $x == $h ]] && echo "$x 3"; done

--- brackets, classes and a quote inside a bracket
for x in a - ']' 1 '!'; do for i in 1; do [[ $x == [a-c] ]] && echo "$x 1"; [[ $x == [!a-c] ]] && echo "$x 2"; [[ $x == [a"-"c] ]] && echo "$x 3"; [[ $x == []] ]] && echo "$x 4"; [[ $x == [[:digit:]] ]] && echo "$x 5"; done; done

--- empty patterns and values
e=; for x in '' a; do case $x in "") echo "[$x] 1";; esac; case $x in $e) echo "[$x] 2";; esac; case $x in "$nothing") echo "[$x] 3";; esac; done

--- two quotes in quotes under rcquotes
setopt rcquotes; eval "case \"a'b\" in 'a''b') echo one;; ab) echo two;; esac"; unsetopt rcquotes; eval "case ab in 'a''b') echo three;; esac"

--- an array is its elements, joined
a=(x y); [[ 'x y' == $a ]] && echo joined; [[ 'x y' == "$a" ]] && echo joined

--- an unclosed group is a bad pattern where the word is a glob
mkdir d; touch d/e
for c in 'print d/(e' 'print d/(e|x' 'print d/e)' 'print [(]' 'print d/[(/]x' 'print *(' 'for i in d/(e; do print $i; done' 'a=(d/(e)' 'print a >d/(e' 'print a >>f(' 'cat <d/(e' 'print `print d/(e`' 'print x >d/[(/]x' '[[ e = (e ]]' 'case e in (e) print d/(q;; esac'; do
print -r -- "$c"; eval $c 2>/dev/null; print st $?; done; print -r -- *

--- the word goes on over blanks and lines
"$TESTEE" -c 'print d/(e f
print two' 2>/dev/null; print st $?
"$TESTEE" -c 'print one; print d/(e f; print two' 2>/dev/null; print st $?
print 'print d/(e f' | "$TESTEE" 2>/dev/null; print st $?

--- an unclosed group is text where nothing globs
x=d/(e; print -r -- $x; noglob print -r -- d/(e
unsetopt badpattern; print -r -- d/(e
set -f; print -r -- d/(e x

--- a group in a file's name after > is a glob
mkdir d; touch d/a; print one >d/(a|b); print two >>d/a(.); print three >d/<5-6>x 2>/dev/null

--- a / in a set is one of the set, and cuts nothing
mkdir -p a/d b d f; touch a/a a/b a/c b/a d/x 'd/(x' f/z a/d/a
for p in 'a/[a/b]' '[a/b]' 'a/[/a]' 'a/[!/a]' 'a/[^/]' '[a/]/a' '[ab/]/[a/]' '*/[a/x]' 'a/[[:alpha:]/]' 'a/[]/a]' 'd/[(/]x' 'a[/]a' 'a/[/a](.)' '**/[a/]' 'a/[/d]/a' 'a/([a/]|b)' './[/f]/*' '[/a' 'a/[/a'; do
print -r -- "$p"; eval "print -r -- $p" 2>/dev/null; print st $?; done
setopt extendedglob
for p in '([a/]/)#[a/b]' '([/d]/)##x' '(#i)A/[a/]' '(#a1)a/[x/]' '(#a1)**/[x/]' 'a/^[a/]' 'a/[a/]#' 'a/[a/b]~*/[b/]'; do
print -r -- "$p"; eval "print -r -- $p" 2>/dev/null; print st $?; done
[[ -n a/[/a](#qN) ]] && print found; setopt shglob nobareglobqual noextendedglob; print -r -- a/[/a]
