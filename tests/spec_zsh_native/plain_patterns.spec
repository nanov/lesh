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
