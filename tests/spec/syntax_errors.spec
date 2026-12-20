# Input the shell must REFUSE, against dash (the POSIX floor).
#
# This file exists because of #47: every construct below was accepted in silence
# and the input truncated, at status zero. `lesh -c "echo it's"` printed `it`.
# The parser had recorded the defect on the word all along; the check that refuses
# to execute a tree with errors tested only the node's KIND, so a word CARRYING an
# error was not an error.
#
# TWO CHANNELS, ORTHOGONAL. `tree::incomplete()` says more input would complete
# the construct; `tree::has_errors()` says the tree as it stands is defective. An
# unterminated quote is both, and a shell that already holds its whole input has
# nothing to continue - so it diagnoses. A TRAILING BACKSLASH and an UNTERMINATED
# HERE-DOCUMENT are incomplete WITHOUT being defective, and dash runs both at
# status zero: the two cases at the end of this file are what stop the fix from
# being "incomplete implies error", and the here-document one is what #21 relies
# on.
#
# Only the emptiness of stderr is compared, never its text - the wording is
# lesh's own (`lesh: syntax error: unterminated quoted string`), and dash's names
# the same constructs differently.


--- an unterminated single quote is a syntax error
echo it's

--- an unterminated double quote is a syntax error
echo "unterminated

--- an unterminated command substitution is a syntax error
echo $(

--- an unterminated backquote is a syntax error
echo `

--- an unterminated parameter expansion is a syntax error
echo ${x

--- an unterminated arithmetic expansion is a syntax error
echo $((1

--- an unterminated assignment prefix is a syntax error
x="abc
echo not reached

--- an unterminated redirection target is a syntax error rather than a bad filename
cat > "x

--- an unterminated word in a for list is a syntax error
for i in "a; do echo $i; done

--- an unterminated case pattern is a syntax error
case a in "a) echo matched;; esac

--- an unterminated here-document delimiter is a syntax error
cat <<"EOF
body
EOF

--- an unterminated quote inside eval kills the shell
eval 'echo "x'
echo not reached

--- a syntax error stops the input rather than truncating one command
echo one
echo "two
echo three

--- a syntax error stops the input read from standard input [stdin]
echo one
echo $(
echo three

--- a syntax error stops a script read from a file
d=$(mktemp -d); printf 'echo one\necho "two\necho three\n' > $d/s; ln -s "$TESTEE" $d/sh; $d/sh $d/s; echo "status=$?"

# MALFORMED NESTING THE WORD SCAN CANNOT SEE (#48). Everything above is refused by
# the parser, because the defect is on a word and `has_errors()` finds it. These
# are not: `${x-$((1}` is well formed AT THE COMMAND LEVEL - the word scan counts
# braces, so the `}` closes the parameter expansion and the unterminated `$((`
# inside the default is never lexed until the default is EXPANDED. Every case here
# aborted the shell before this fix, on a stack overflow: the expander stripped
# `$((` and `))` from a segment too short to hold them and re-expanded the same
# bytes until the stack ran out.
#
# So these are refused by the EXPANDER, with the parser's own wording, from the
# same table of phrases. dash refuses them at parse time; the last two cases of
# this section are where that difference is visible, and they are marked as the
# divergences they are rather than left to be discovered.
#
# Unterminated QUOTES inside a default are deliberately NOT refused - the
# second-to-last case says why. That is #42's, not this one's.

--- an unterminated arithmetic expansion inside a parameter default is refused
echo ${x-$((1}

--- an unterminated arithmetic expansion inside a nested default is refused
echo ${x-${y-$((1}}

--- an unterminated arithmetic expansion in an alternate value is refused
x=1; echo ${x+$((1}

--- an unterminated arithmetic expansion in a trim pattern is refused
x=abc; echo ${x#$((1}

--- an unterminated command substitution inside a parameter default is refused
echo ${x-$(}

--- an unterminated backquote inside a parameter default is refused
echo ${x-`}

--- an unterminated parameter expansion inside arithmetic is refused
echo $((${x-))

--- a malformed expansion in an assignment value is refused
v=${x-$((1}
echo not reached

--- a malformed expansion in a redirection target is refused
cat > ${x-$((1}

--- a TERMINATED arithmetic expansion inside a parameter default still expands
echo ${x-$((1+2))}

--- a TERMINATED command substitution inside a parameter default still expands
echo ${x-`echo hi`}

--- an unterminated quote inside a parameter default is refused
echo ${x-'a}

--- a single quote inside a double-quoted parameter default is a byte, not a quote
echo "${x-'}"

--- a malformed expansion in a for list stops the shell
for i in ${x-$((1}; do echo $i; done

--- and a FATAL expansion error in a for list stops it too
for i in ${x?}; do echo $i; done; echo after

--- a default the operator never reaches is refused too
x=1; echo ${x-$((1}

# AN UNTERMINATED COMPOUND COMMAND (#49). The same user-visible defect as
# everything above, through the PARSER's channel rather than the lexer's: there a
# token was flagged and nothing consumed the flag, here the parse reaches end of
# input with a construct open and returns what it has. `accept(reserved::kw_fi)`
# returning false is what makes recovery possible - the line editor depends on it -
# and five of the six compound commands discarded that false.
#
# The defect now travels on the COMPOUND NODE's own error field, which is the
# shape #47 chose for a word: an `if` whose `fi` was never typed is still an if,
# and `has_errors()` already consults the field.
#
# BOTH CHANNELS AGAIN, and the split is not the same one. Ran out of input, so
# incomplete AND defective: `if true`. Closed by the wrong word, so defective and
# NOT incomplete: `if true; fi` - no continuation helps. The two cases at the very
# end of this file are the third combination, and they are what stops any of this
# from becoming "a missing terminator is incomplete, so incomplete is an error".


--- an unterminated subshell is a syntax error
( echo x

--- an unterminated brace group is a syntax error
{ echo x

--- an `if` with no `then` is a syntax error
if true

--- an `if` with no `fi` is a syntax error
if true; then echo hi

--- a `while` with no `do` is a syntax error
while true

--- a `while` with no `done` is a syntax error
while true; do echo hi

--- an `until` with no `do` is a syntax error
until true

--- a `for` with no `do` is a syntax error
for i in 1

--- a `for` with no `done` is a syntax error
for i in 1; do echo hi

--- a `case` with no `esac` is a syntax error
case a in

--- a case item with no closing paren is a syntax error
case a in b echo hi;; esac

--- an unterminated function body is a syntax error
f() { echo x

--- a compound command closed by the wrong word is a syntax error
if true; fi

--- an unterminated compound command stops the input rather than truncating one command
echo one
{ echo x
echo three

--- an unterminated compound command read from standard input stops the input [stdin]
echo one
if true
echo three

# A linebreak is allowed between a `for` name or a `case` subject and the `in` that
# follows it - POSIX spells it `linebreak` in both productions - and dash runs both
# of these. The missing `in` was being DISCARDED like every other terminator, so
# the first was already wrong (`in` was read as the first word of the body) and the
# second passed by accident. Requiring the keyword would have made both syntax
# errors, so the linebreak is skipped where the grammar puts one.

--- a linebreak before a for loop's `in` still runs the loop
for i
in 1 2
do echo $i; done

--- a linebreak before a case clause's `in` still runs the clause
case a
in
b) echo hi;;
esac

# A compound command with no OPERAND, which is #49's defect one production earlier:
# there the closing keyword was missing, here the thing between the keywords is.
# POSIX reduces `compound_list` to `term` and `term` to at least one `and_or`, so an
# empty list is a syntax error wherever the grammar spells one - every condition and
# every body. dash reports 2 for all eleven shapes below; lesh ran them all at
# status 0, and TWO OF THEM HUNG.
#
# The hang is why this could not wait for a conformance score to notice it: an empty
# list runs to status 0, and 0 is exactly what keeps a `while` going. #19's
# 10-million-iteration ceiling does stop it - after 40 seconds with a no-op body,
# and then at status 0 - so it guards the machine rather than the answer.
#
# The two looping cases use `:` as a body rather than `echo x` deliberately: before
# the fix they spin until this runner's --timeout kills the process group, which it
# reports as a FAILURE rather than wedging the run, and a body that writes would
# spend those seconds filling a pipe with megabytes nothing reads.
#
# `until` is the same defect without the hang: an empty condition is status 0 and an
# `until` stops when its condition succeeds, so it ran the body zero times instead.

--- an `if` with an empty condition is a syntax error
if; then echo x; fi

--- a `while` with an empty condition is a syntax error
while; do :; done

--- an `until` with an empty condition is a syntax error
until; do echo x; done

--- a `for` with no variable name is a syntax error
for ; do echo x; done

--- a `while` with an empty body is a syntax error
while true; do done

--- an `if` with an empty body is a syntax error
if true; then fi

--- an `else` part with an empty body is a syntax error
if false; then echo a; else fi

--- a `for` with an empty body is a syntax error
for i in a; do done

--- an empty brace group is a syntax error
{ }

--- an empty subshell is a syntax error
( )

--- an empty function body is a syntax error
f() { }

# The over-eager half. A `case` item's `compound_list` is the one POSIX makes
# optional, and a group holding only a redirection is a simple command with no
# words rather than an empty list - so neither may be refused.

--- a case item with an empty body still runs
case a in a) ;; b) echo no;; esac
echo done

--- a brace group holding only a redirection still runs
{ >/dev/null; }
echo done

--- a for loop over an empty word list still runs
for i in; do echo x; done
echo done

# The word list of a `for` is a list of WORDS (#65). `do` and `in` are reserved
# words only by POSITION - #19's rule, the same one that makes `echo done` print
# `done` - and the word-list position is not a reserved-word position at all.
# `for in in a b; do` already worked (#58): the variable NAME `in` was handled.
# What was missing is the word-list ITEMS, where the parser re-triggered on a
# reserved spelling and either refused the construct (`in`) or misread where the
# body began (`do`).
#
# `do` right after the list is genuinely ambiguous without a look at what comes
# next: POSIX requires a `sequential_sep` (`;` or a newline) between the word
# list and the `do_group`, so an unseparated `do` is swallowed as one more WORD
# and nothing then closes the list - dash refuses it, and the case at the end of
# this block checks lesh matches rather than assuming so.

--- a for loop word list item spelled `in` still runs
for i in in; do echo $i; done

--- a for loop word list item spelled `do`, separated from the real `do` by a semicolon, still runs
for i in do; do echo $i; done

--- a for loop word list item spelled `do`, separated from the real `do` by a newline, still runs
for i in do
do
echo $i
done

--- a for loop word list holding `do` and `done` back to back still runs
for word in do done
do
echo $word
done

--- a for loop word list holding `done`, `esac` and `fi` still runs
for i in done esac fi; do echo $i; done

--- a for loop with no separator before `do` is a syntax error
for i in a b do echo $i; done

--- a pipeline missing its last command is a syntax error
echo a |

--- an and-list missing its right-hand side is a syntax error
echo a &&

--- an empty command between a pipe and a semicolon is a syntax error
echo a | ; echo b

--- a pipe with nothing before it is a syntax error
| echo hi

--- a leading semicolon is a syntax error
; echo b

--- a leading ampersand is a syntax error
& echo b

--- two semicolons with nothing between them are a syntax error
echo a; ; echo b

--- a semicolon after an ampersand is a syntax error
echo a & ; echo b

--- a semicolon straight after an and-or operator is a syntax error
echo a && ; echo b

--- a leading semicolon in a brace group is a syntax error
{ ; echo b; }

--- a lone semicolon in a case item is a syntax error
case a in
a) ;
;; esac

--- a case with no subject is a syntax error
case; echo x

--- a case item with no pattern is a syntax error
case a in ) echo y;; esac

--- a function definition with no body is a syntax error
f()

--- an ampersand between a function name and its body is a syntax error
f() & { echo; }

--- an ampersand before do is a syntax error
for i in a & do echo $i; done

--- a bang after a pipe is a syntax error
true | ! true

--- a function body may start on the next line
f()
{ echo ff; }
f

--- an ampersand-terminated loop is still a background job
for i in a; do echo $i; done & wait

--- blank lines and a leading newline are not empty commands
echo a


echo b

--- a here-document line continuation joins before the delimiter is compared
cat <<E
a\
E
E

--- a here-document continued line is compared whole
cat <<E
E\
E
echo after
E

--- a quoted here-document delimiter joins nothing
cat <<'E'
a\
E

--- a here-document continuation inside a command substitution
x=$(cat <<E
a\
E
)
E
); echo "$x"

--- a trailing backslash is incomplete without being an error
echo one\

--- an unterminated here-document is incomplete without being an error
cat <<EOF
body

# ZSH'S GRAMMAR STAYS OUT OF THE SH PRESET (A01grammar). `&>` is a background
# job and then a redirection, `;|` is no case terminator, `exec` takes no
# options and `noglob`, `builtin` and `-` are command names.

--- &> is & then >
echo a &>/dev/null; wait; echo b

--- ;| ends no case item
eval 'case x in x) echo x ;| esac' 2>/dev/null; echo "st=$?"

--- exec has no options
(exec -a x /bin/echo hi) 2>/dev/null; echo "st=$?"

--- noglob is a command name
noglob echo x 2>/dev/null; echo "st=$?"

--- &! is & then !
true &! echo b; echo "st=$?"

--- &| is & then a stray |
eval 'echo a &| cat' 2>/dev/null; echo "st=$?"

--- |& is | then a stray &
eval 'echo a |& cat' 2>/dev/null; echo "st=$?"

--- time and coproc are command names
eval 'coproc true' 2>/dev/null; echo "st=$?"
