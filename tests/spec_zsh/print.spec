# print (#294): zsh's, against zsh. The scope is -r, -l, -n, -N, `--`, and the
# escapes zsh decodes without -r. zsh's other options are refused with status 2;
# the divergences at the end record that.

--- words are joined by a space
print a b 'c  d'

--- no arguments is a newline
print | od -An -c

--- an empty argument still takes its separator
print a '' b | od -An -c

--- -l puts one argument per line
print -l a b c

--- -l with no arguments is a newline
print -l | od -An -c

--- -l keeps an empty argument as an empty line
print -l a '' b | od -An -c

--- -n leaves the newline off
print -n a b; echo '|'

--- -N separates and ends with NUL
print -N a b | od -An -c

--- -N with no arguments is one NUL
print -N | od -An -c

--- -l with -N separates by newline and ends with NUL
print -lN a b | od -An -c

--- -n with -N leaves the final NUL off
print -nN a b | od -An -c

--- -n with -l
print -nl a b; echo '|'

--- -r leaves escapes alone
print -r 'a\tb\n\c' 'x\\y'

--- -r with -n clustered
print -rn 'a\t'; echo '|'

--- options as separate words
print -r -l -n 'a\t' b; echo '|'

--- a repeated option
print -rr 'a\t'

--- -- ends the options
print -- -n x

--- a lone - ends the options and is not printed
print - -n x

--- a lone - after an option
print -l - -r b

--- -- after a lone -
print - -- x

--- a lone - is consumed only once
print - - a

--- -- after -- is an argument
print -- -- x

--- a word after the first argument is not an option
print a -n -l

--- a leading digit makes the word an argument
print -1n a

--- a digit after an option is an argument too
print -l -1 a

--- a plus word is an argument
print +n +l a

--- a dash inside a cluster is skipped
print -n- a; echo '|'

--- -l-- is -l
print -l-- a b

--- \t \n \\
print 'a\tb\nc\\d'

--- \a \b \f \r \v
print '\a\b\f\r\v' | od -An -c

--- \e and \E are ESC
print '\e[1m|\E' | od -An -c

--- \NNN is octal, one to three digits
print '\101\1012\61\7' | od -An -c

--- \0NNN counts the zero as one of three digits
print '\0101|\08|\01234' | od -An -c

--- a NUL from \0
print 'a\0b' | od -An -c

--- \777 keeps the low eight bits
print '\777|\0777' | od -An -c

--- \xHH
print '\x41\x4a\x4g|\x414' | od -An -c

--- \x with no digit is NUL
print '\x|\xZ' | od -An -c

--- \x takes at most two digits
print '\x6162'

--- \u is UTF-8
print 'é|☺|\u41' | od -An -tx1

--- \U is UTF-8
print '\U0001F600|\U41' | od -An -tx1

--- \u with no digit is NUL
print '\u|\uZ' | od -An -c

--- \u past four digits stops
print 'A0' | od -An -c

--- \U past U+10FFFF and a surrogate, as zsh encodes them
print '\U110000|\ud800|\UFFFFFFFF|\U80000000' | od -An -tx1

--- an unknown escape drops the backslash
print '\q\d\-\8\9'

--- a trailing backslash is a backslash
print 'a\'

--- a doubled backslash before c is not \c
print 'a\\c' b

--- \c stops everything
print 'a\cb' c; echo '|'

--- \c keeps the separator before it
print a '\c' b | od -An -c

--- \c with -l
print -l a 'b\cc' d | od -An -c

--- \c with -N
print -N a 'b\cc' d | od -An -c

--- \c alone
print '\c'; echo '|'

--- \c after a hex escape
print '\x41\c'; echo '|'

--- \M sets the high bit
print '\M-a|\Ma|\M-\\' | od -An -tx1

--- \C masks to control
print '\C-a|\Ca|\C-?|\C-@|\C-^|\C-\e' | od -An -tx1

--- \M and \C in either order
print '\M-\C-a|\M-\C-?|\C-\M-?' | od -An -tx1

--- \M on an escape
print '\M\x41|\M\0101' | od -An -tx1

--- a modifier at the end of an argument is dropped
print '\M' 'x\C' | od -An -c

--- \u clears a pending modifier
print '\Méa' | od -An -tx1

--- \c after \M stops
print 'a\M\cb' x; echo '|'

--- escapes in every argument
print -l '\t' '\x41' '\101'

--- the status is 0
print x >/dev/null; echo $?

--- print in a pipeline
print -l b a c | sort

--- print into a command substitution
x=$(print -n 'a\tb'); printf '[%s]\n' "$x"

--- print redirected
print -l a b >/dev/null; { print x >&2; } 2>&1 | od -An -c

--- an unknown option [divergence: lesh refuses every option with status 2; zsh says `bad option` with status 1]
print -Q a; echo "st=$?"
=== expect [stderr]
st=2

--- an unknown option after a known one [divergence: lesh refuses every option with status 2; zsh says `bad option` with status 1]
print -lZ a; echo "st=$?"
=== expect [stderr]
st=2

--- a digit inside a cluster [divergence: lesh refuses every option with status 2; zsh says `bad option: -1` with status 1]
print -n1 a; echo "st=$?"
=== expect [stderr]
st=2

--- -P is refused [divergence: not implemented (#294's scope); zsh expands prompt sequences]
print -P '%%'; echo "st=$?"
=== expect [stderr]
st=2

--- -R is refused [divergence: not implemented (#294's scope); zsh prints as BSD echo does]
print -R 'a\tb'; echo "st=$?"
=== expect [stderr]
st=2

--- -s and -S are refused [divergence: not implemented (#294's scope); zsh adds to the history]
print -s a; echo "st=$?"; print -S a; echo "st=$?"
=== expect [stderr]
st=2
st=2

--- -z is refused [divergence: not implemented (#294's scope); zsh pushes onto the editing buffer stack]
print -z a; echo "st=$?"
=== expect [stderr]
st=2

--- -u is refused [divergence: not implemented (#294's scope); zsh writes to the descriptor it names]
print -u1 a; echo "st=$?"
=== expect [stderr]
st=2

--- -f is refused [divergence: not implemented (#294's scope); zsh formats as printf does]
print -f '%s\n' a; echo "st=$?"
=== expect [stderr]
st=2

--- -c and -C are refused [divergence: not implemented (#294's scope); zsh prints in columns]
print -c a b; echo "st=$?"; print -C2 a b; echo "st=$?"
=== expect [stderr]
st=2
st=2

--- -a is refused [divergence: not implemented (#294's scope); zsh changes how -c and -C fill columns]
print -a a; echo "st=$?"
=== expect [stderr]
st=2

--- -o -O and -i are refused [divergence: not implemented (#294's scope); zsh sorts the arguments]
print -o b a; echo "st=$?"; print -O a b; echo "st=$?"; print -i b a; echo "st=$?"
=== expect [stderr]
st=2
st=2
st=2

--- -m is refused [divergence: not implemented (#294's scope); zsh keeps the arguments matching a pattern]
print -m 'a*' ab b; echo "st=$?"
=== expect [stderr]
st=2

--- -b is refused [divergence: not implemented (#294's scope); zsh reads bindkey escapes]
print -b '\C-a'; echo "st=$?"
=== expect [stderr]
st=2

--- -D is refused [divergence: not implemented (#294's scope); zsh abbreviates directories with named directories]
print -D /tmp; echo "st=$?"
=== expect [stderr]
st=2

--- -v is refused [divergence: not implemented (#294's scope); zsh assigns the output to a variable]
print -v x a; echo "st=$?"
=== expect [stderr]
st=2

--- -x and -X are refused [divergence: not implemented (#294's scope); zsh expands tabs]
print -x 2 a; echo "st=$?"; print -X2 a; echo "st=$?"
=== expect [stderr]
st=2
st=2

--- -p is refused [divergence: not implemented (#294's scope); zsh writes to the coprocess, and fails with 1 when there is none]
print -p a; echo "st=$?"
=== expect [stderr]
st=2

--- a refused option prints nothing at all [divergence: not implemented (#294's scope); zsh honours -P]
print -lP a b; echo "st=$?"
=== expect [stderr]
st=2

--- a double-dash word with letters [divergence: lesh refuses -f in it, status 2; zsh skips the dashes and runs -f and -o]
print --foo; echo "st=$?"
=== expect [stderr]
st=2
