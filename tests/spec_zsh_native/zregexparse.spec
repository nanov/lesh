# zsh/zutil's zregexparse (#347). Against `zsh -f`.

--- code sees the match before
{
zregexparse p1 p2 abc /a/ '{print $p1 $p2 $match}' /b/ '{print $p1 $p2 $match}' /c/ '{print $p1 $p2 $match}'; echo $? $match $mbegin $mend
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a text that does not fit
{
zregexparse p1 p2 x '{print P}' /a/ ':print C'; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- where the text ends early
{
zregexparse p1 p2 a '{print P}' /a/ '{print Q}' '{print R}' /b/ ':print C' \| /c/ ':print D'; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- -c
{
zregexparse -c p1 p2 ab /a/ '{print x}' /b/ '{print y}' ':print Z' \| /c/; echo $?; zregexparse -c p1 p2 '' /a/ ':print C'; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- guards in a loop
{
zregexparse p1 p2 abab \( /a/ '-print g $match[1]' '{print A}' /b/ '-[[ $p2 -lt 4 ]]' '{print B}' \) \# ; echo $? $p1 $p2
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- code that returns
{
typeset p1 p2; f() { local p1 p2; zregexparse p1 p2 ab /a/ '{ echo in; return 5 }' /b/; echo $? $p1 ${(t)p1} }; f; match=(old); zregexparse p1 p2 a '{print $match}' /a/; echo $match
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- what is ahead, and a flag
{
whence -w zregexparse; zmodload -lF zsh/zutil; zregexparse p1 p2 aXb '/a?/' '%b%' '-true' ':print t' '/[[:alpha:]]##/+' ; echo $? $p1 $p2
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- extendedglob is on inside
{
setopt noextendedglob; zregexparse p1 p2 aab '/a#/' '{print $options[extendedglob]}' /b/; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- the points under + and -
{
zregexparse p1 p2 ab /a/- ':print A' /b/+ ':print B' /c/ ':print C'; echo $? $p1 $p2;  zregexparse p1 p2 ab /a/+ ':print A' //+ ':print E' /c/ ':print C'; echo $? $p1 $p2
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- wrong expressions
{
zregexparse p1 p2 a /a/ ':print A' '-print g' '%x%'; echo $?; zregexparse p1 p2 a /a/x; echo $?; zregexparse p1 p2 a \( \); echo $?; zregexparse p1 p2 a \| /a/; echo $?;  zregexparse p1 p2 '' \| /a/; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- an empty text
{
zregexparse p1 p2 a '{print x}' '{print y}'; echo $?; zregexparse p1 p2 '' '{print x}' '{print y}' ; echo $?; zregexparse p1 p2 '' \( '{print x}' /a/ \) \#; echo $?; zregexparse p1 p2 '' \( '{print x}' \| '{print y}' \); echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'
