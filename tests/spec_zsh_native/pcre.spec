# zsh/pcre (#347). Against `zsh -f`.

--- the condition
{
zmodload zsh/pcre; echo $?; zmodload -lF zsh/pcre; whence -w pcre_match pcre_compile pcre_study; [[ foobar -pcre-match 'o(o)(b)?(z)?' ]]; echo $? $MATCH $#match $match $MBEGIN $MEND $mbegin $mend $ZPCRE_OP
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- rematchpcre
{
setopt rematchpcre; [[ foobar =~ 'o{2}(?<n>b)' ]]; echo $? $MATCH $match; zmodload | grep pcre; [[ a =~ '(' ]]; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- wrong calls
{
zmodload zsh/pcre; pcre_match x; echo $?; pcre_study; echo $?; pcre_compile; echo $?; pcre_compile '('; echo $?; pcre_compile a; pcre_match; echo $?; pcre_match -z a; echo $?; pcre_match a b; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- offsets and names
{
zmodload zsh/pcre; pcre_compile '\d+'; s='ab 12 c 345'; pcre_match -b -- $s; echo $? $MATCH $ZPCRE_OP; b=($=ZPCRE_OP); pcre_match -b -n $b[2] $s; echo $? $MATCH $ZPCRE_OP; pcre_match -n 11 $s; echo $? "$MATCH"; pcre_match -n 99 $s; echo $?; pcre_match -v V -a A $s; echo $? $V $#A; pcre_match -n -1 $s; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- the flags
{
zmodload zsh/pcre; pcre_compile -m '^b(.)'; pcre_match $'a\nbc'; echo $? $MATCH $match; pcre_compile -s 'a.b'; pcre_match $'a\nb'; echo $?; pcre_compile -x 'a b # c'; pcre_match ab; echo $?; pcre_compile -ai 'B'; pcre_match ab; echo $?; pcre_match ba; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- bashrematch, nocasematch, ksharrays
{
setopt rematchpcre bashrematch; [[ foobar =~ 'o(b)' ]]; echo $? $BASH_REMATCH; unsetopt bashrematch; setopt nocasematch; [[ ABC =~ 'b(c)' ]]; echo $? $match; unsetopt nocasematch; setopt ksharrays; [[ abc =~ 'b(c)' ]]; echo $MBEGIN ${mbegin[0]} ${match[0]}
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- what a failed match leaves
{
zmodload zsh/pcre; [[ a -pcre-match b ]]; echo $? "$MATCH"; MATCH=old; match=(q); [[ a -pcre-match b ]]; echo $MATCH $match; [[ ab -pcre-match 'a(x)?(b)' ]]; echo "${(j:|:)match}" $mbegin $mend; [[ ab -pcre-match 'ab' ]]; echo $#match; x=$(pcre_compile q; pcre_match q; echo $?); echo $x
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- without the module
{
[[ a -pcre-match a ]]; echo $?; pcre_compile a; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'
