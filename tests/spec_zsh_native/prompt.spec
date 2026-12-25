# zsh's prompt expansion (#370) through `print -P` and the `(%)` flag, in the
# lesh preset, against `zsh -f`. The session's PROMPT/RPROMPT use the same
# renderer; tests/unit/ui_prompt_zsh_tests.cpp has the cases whose answer
# depends on the machine or the clock, on facts a test chose.

--- %~ contracts $HOME, %/ and %d do not
d=$(mktemp -d); mkdir -p $d/a/b/c; HOME=$d; cd $d/a/b/c; print -P '%~'; cd $d; print -P '%~'; cd /; print -P '%~|%/|%d'; rm -rf $d

--- %~ with a count keeps trailing components, negative leading ones
d=$(mktemp -d); mkdir -p $d/a/b/c; HOME=$d; cd $d/a/b/c; print -P '%1~|%2~|%3~|%4~|%9~|%0~|%-1~|%-2~'; rm -rf $d

--- %/ and %d with a count
cd /usr/bin; print -P '%1/|%2/|%3/|%-1/|%-1d|%2d'; cd /usr; print -P '%2/|%1/'

--- %c %. and %C are one trailing component, zero counting as one
d=$(mktemp -d); mkdir -p $d/a/b; HOME=$d; cd $d/a/b; print -P '%c|%.|%2c|%2.|%0c'; cd $d; print -P '%c|%.'; cd /usr/bin; print -P '%C|%2C|%0C'; rm -rf $d

--- a $HOME of / or with a trailing slash contracts nothing
HOME=/; cd /usr; print -P '%~'; HOME=/usr/; print -P '%~'; HOME=/us; cd /usr; print -P '%~'

--- %? %# %L %h %! %i %I
print -P '%?'; false; print -P '%?|%#|%h|%!|%i|%I'; SHLVL=7; print -P '%L'

--- %j counts the background jobs still running
print -P '[%j]'; sleep 1 & print -P '[%j]'

--- %n %m %M %l %y
print -P '%n' | grep -c .; print -P '%m|%M' | grep -c '|'; print -P '%l|%y' </dev/null

--- %n is $USERNAME, and the user's login name
[[ $(print -P '%n|%n') == "$(id -un)|$(id -un)" && $USERNAME == $(id -un) ]] && print same

--- %N is the function's name
f() { print -P '%N'; }; f

--- %T %t %@ %* %w %W %D have zsh's shapes
print -P '%T|%t|%@|%*|%w|%W|%D' | sed 's/[0-9]/N/g; s/[A-Z][a-z][a-z] /Day /; s/[AP]M/XM/g'

--- %D{fmt} is strftime with zsh's extras
print -P '%D{%Y}|%D{}|%D{%%}|%D{x%-mx}' | sed 's/[0-9]/N/g'; print -P '%D{%f}|%D{%K}|%D{%L}|%D{%3.}|%D{%N}' | sed 's/[0-9]/N/g'

--- %F{c} and %f, by name, number, and #rrggbb
TERM=xterm-256color; print -P '%F{red}a%f%F{green}b%F{default}c%F{3}d%F{9}e%F{123}f%F{#ff0000}g%F{#f00}h%F{nope}i%f' | od -An -c

--- %K{c} and %k
TERM=xterm-256color; print -P '%K{blue}a%k%K{8}b%K{200}c%K{#0000ff}d%k' | od -An -c

--- %F and %K with a count instead of braces
TERM=xterm-256color; print -P '%3Fa%5Kb%Fc%f%k' | od -An -c

--- %B %U %u %S %s %E
TERM=xterm-256color; print -P '%Ba' | od -An -c; print -P '%Ub%uc%Sd%se%E' | od -An -c

--- %b resets, and sets again the colours that are on
TERM=xterm-256color; print -P '%Ba%bb' | od -An -c | tr -d ' \n'; print -P '%F{red}x%f%Ba%bb' | od -An -c | tr -d ' \n'; echo; print -P '%F{red}%K{4}%Sa%Bb%bc%sd%f%k' | od -An -c | tr -d ' \n'; echo

--- %% %) and unknown escapes
print -P '100%%|%)|[%Q]|[%z]|a%'; print -P '%5'

--- %{ %} and %G add nothing but their contents
print -P '[%{ab%}][%G][%3G][%{%}]'

--- %(?..) on the last status, with or without a count
print -P '%(?.ok.bad)'; false; print -P '%(?.ok.bad)|%(1?.one.no)|%1(?.one.no)|%(2?.two.no)'

--- %(j..) %(L..) %(#..) %(!..) %(_..)
SHLVL=3; print -P '%(j.a.b)%(1j.a.b)%(L.a.b)%(3L.a.b)%(4L.a.b)%(#.a.b)%(!.a.b)%(_.a.b)%(1_.a.b)'

--- %(c..) %(/..) %(~..) count path elements
d=$(mktemp -d); mkdir -p $d/a/b; HOME=$d; cd $d/a/b; print -P '%(2~.a.b)%(3~.a.b)%(2c.a.b)%(3c.a.b)%(2..a.b)'; cd /; print -P '%(c.a.b)%(1c.a.b)%(/.a.b)%(1/.a.b)'; cd /usr/bin; print -P '%(2/.a.b)%(3/.a.b)%(2C.a.b)'; rm -rf $d

--- %(S..) %(v..) %(V..) and %v
print -P '%(S.a.b)%(99999S.a.b)%(v.a.b)%(1v.a.b)[%v]'; psvar=(x '' z); print -P '%v|%2v|%3v|%4v|%(3v.a.b)%(4v.a.b)%(1V.a.b)%(2V.a.b)'

--- %(t..) %(T..) %(d..) %(D..) %(w..) compare against the clock
print -P '%(99t.a.b)%(99T.a.b)%(99d.a.b)%(99D.a.b)%(99w.a.b)'

--- an unknown condition prints neither branch
print -P '<%(x.a.b)>'

--- any separator, ) as text in a branch, and nesting
print -P '%(?,a,b)|%(?/x)y/z)|%(?.%(1j.j.nj).z)|<%(?.a)>'

--- %N<..< keeps the end, %N>..> the start
print -P '%5<..<abcdefgh|%5>..>abcdefgh|%10<..<short|%5<<abcdefgh|%5>>abcdefgh'

--- a truncation runs to the next one, and %<< ends it
print -P 'x%5<..<abcdefgh%<<ijklmn'

--- a truncation reaches through a ternary at its level
print -P '%4>.>abc%(?.defgh.no)ijk'; print -P '%4>.>a%(?.%2>!>bcdef.no)ijk'

--- the %[N<..] form
print -P '%[5<..]abcdefgh|%5[<..]abcdefgh|%[5>..]abcdefgh'

--- a truncated path
d=$(mktemp -d); mkdir -p $d/aaaa/bbbb/cccc; HOME=$d; cd $d/aaaa/bbbb/cccc; print -P '%10<...<%~'; rm -rf $d

--- print -P decodes escapes first, -r keeps them
print -P '\x25%%'; print -rP '\x41%%'; print -lP a%% b%%; print -nP 'n%%'; echo

--- (%) expands the escapes and (%%) does a prompt's whole expansion
x='%%[%?]'; print ${(%)x} "${(%)x}" ${(%%)x}

--- PROMPT_SUBST: $var and $( ) before the escapes, $? kept for %?
setopt promptsubst; v=hi; w='%%'; print -P '$v $w "q" $((1+2))'; false; print -P '$(true)%?'

--- (%) ignores PROMPT_SUBST and (%%) honours it
setopt promptsubst; v=hi; y='$v %%'; print ${(%)y}; print ${(%%)y}

--- PROMPT_PERCENT off leaves % alone except in (%)
setopt nopromptpercent; print -P 'a%%b%~'; y='%%'; print ${(%)y} ${(%%)y}

--- PROMPT_BANG: ! is the history number and !! a !
setopt promptbang; print -P '!|!!|%%'; print ${(%%):-'x!!'}

--- print -P goes on with the colours of the one before (#488)
print -P '%F{red}a' | cat -v; print -Pn '%F{red}a'; print -P '%Bb%bc'; x=$(print -P '%F{green}x%Bb%bc'); print -r $x; (print -P '%F{blue}y%Bb%bc'); print -P '%Bb%bc'; y=%Bz%b; print ${(%)y}; print -P '%f'; print -P '%Bb%bc'
