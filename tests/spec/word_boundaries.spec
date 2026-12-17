# Where a word's expansions begin and end, against dash (the POSIX floor).
#
# #272's lexer findings. The word scan and the segment scan each delimit `$(`,
# `$((` and `${`, and every case here is one where the two disagreed, or where the
# expander re-read the bytes with a rule of its own. bash's reading of
# `$((echo a); echo b)` - a command substitution around a subshell - is NOT here,
# because dash refuses that input outright (`Missing '))'`); the unit tests hold
# it.

--- an escaped backslash before a newline inside a command substitution is data
echo $(echo a\\
echo b)

--- the same inside double quotes keeps the newline
echo "$(echo a\\
echo b)"

--- an apostrophe inside double quotes does not hide a backslash-newline
echo $(echo "it's" a\\
echo b)

--- a quoted here-document inside a command substitution keeps its backslash-newline
echo $(cat <<'E'
x\
y
E
)

--- an unquoted here-document inside a command substitution joins its lines
echo $(cat <<E
x\
y
E
)

--- a line continuation in a command substitution still joins
echo $(echo a\
b)

--- a line continuation between the dollar and the paren
echo $\
(echo c)

--- an escaped backslash before a newline in a parameter expansion is data
unset u; echo ${u-a\\
b}

--- a paren in a quoted string inside arithmetic closes nothing
echo $(( $(echo 1 ")" >/dev/null; echo 2) + 1 ))

--- arithmetic with inner parens
echo $(( (1+2) * 3 )) $((1+2))

--- a brace inside a parameter expansion does not nest
x="{a"; echo ${x#{}

--- a brace pair inside a default value closes at the first brace
x=; echo ${x:-{a}b}

--- the same inside double quotes
x=; echo "${x:-{a}b}"

--- a nested parameter expansion still nests
x=; y=in; echo ${x:-${y}}

--- a brace inside a parameter expansion inside a command substitution
x="{a"; echo $(echo ${x#{})

--- a keyword-looking word inside a command substitution
echo $(echo xcase in esac eeee iiii cccc)
