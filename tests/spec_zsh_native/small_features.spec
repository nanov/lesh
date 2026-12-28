# Small features of zsh that came last (#347). Against `zsh -f`; a message is
# compared without the name of the shell.

--- a function named builtin is what runs
{
builtin() { echo "fn $*" }; builtin echo hi; builtin; \builtin echo a; 'builtin' x y
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- and builtin is back when the function is gone
{
builtin() { echo "fn $*" }; f() { builtin print q }; f; unfunction builtin; f
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a subshell lists only its own handlers
{
trap 'echo x' USR1; (trap 'echo y' USR2; trap)
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- but a TRAPxxx function
{
TRAPUSR1() { echo f }; (trap)
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- nor the EXIT trap of its caller
{
trap 'echo x' EXIT; (trap); echo -; x=$(trap); echo "[$x]"
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a subshell of a subshell
{
trap 'echo x' USR1; ( (trap 'echo q' USR2; trap); trap)
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- ZERR is kept
{
trap 'echo z' ZERR; (trap)
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- evallineno off gives the line of the eval
{
f() {
eval 'echo $LINENO
echo $LINENO'
}
unsetopt evallineno
f
eval 'print $LINENO
print $LINENO'
setopt evallineno
f
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- and its diagnostics say that line
{
unsetopt evallineno
eval 'nosuch'
eval 'echo ${x?no}'
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- cshnullcmd refuses a command of redirections
{
setopt cshnullcmd; echo a; > /nonexistent/x; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- in a pipeline
{
setopt cshnullcmd
echo hi | < /dev/null
echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- in a subshell, and $(<file) is not one
{
setopt cshnullcmd; (< /dev/null); echo $?; x=$(< /dev/null); echo $?; { < /dev/null } always { echo al }; echo no
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- before shnullcmd
{
setopt cshnullcmd shnullcmd; < /dev/null; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- getln reads what print -z and pushln set aside
{
print -z "  a  b "; getln x; print "[$x]"
print -z "  a  b  c "; getln x y; print "[$x][$y]"
print -z "a b"; getln -A q; print $#q $q[2]
getln; print $? "[$REPLY]"
print -rz "a\\ b"; getln x; print -r $x
print -rz "a\\ b"; getln x y; print -r "$x|$y"
pushln a 'b c' d; getln x; print "$x"
pushln "a\nb"; getln x; print "[$x]"
pushln one; pushln two; getln x; getln y; print $x $y
pushln q; getln -e; pushln q r; getln -E x y; print $x-$y
pushln; getln x; echo $? "[$x]"
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- pushln takes no option
{
pushln -n a; getln x; print -r -- "$x"
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- pushln and --
{
pushln -- a; getln x; print -r -- "$x"; pushln - b; getln x; print -r -- "$x"
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- the stack in a command substitution
{
pushln x; x=$(getln q; echo $q); echo $x; getln z; echo $? $z; y=$(pushln w); getln v; echo $? $v
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- getln and a readonly name
{
pushln "a b"; readonly k=1; getln k; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- getln splits by IFS
{
setopt shwordsplit; IFS=:; pushln "a:b c"; getln x y; print "$x|$y"
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- getln disabled
{
disable getln; pushln a; getln x; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- zsh/regex loads
{
zmodload zsh/regex; echo $?; zmodload -lF zsh/regex; [[ abc -regex-match b ]]; echo $? $MATCH; zmodload | grep regex; zmodload -u zsh/regex; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- without its feature
{
zmodload -F zsh/regex; [[ a -regex-match a ]]; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- and lists it
{
zmodload -LF zsh/regex; zmodload zsh/regex; zmodload -LF zsh/regex; echo $modules[zsh/regex]; zmodload -e zsh/regex; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a stage of a pipeline lists the traps
{
trap 'echo x' USR1; { trap } | cat; f() { trap }; f | cat; echo a | { trap; cat }; echo b | trap | cat
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- and a stage inside a subshell, the subshell's
{
trap 'echo x' USR1; (trap 'echo y' USR2; trap | cat)
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p lists, enable -p the others
{
disable -p; echo x; enable -p
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p and a name that is none
{
disable -p zz; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p stops at the first
{
disable -p '*' zz '?'; echo hi
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- emulate puts all back
{
disable -p '*'; emulate zsh; disable -p
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- localpatterns
{
f() { setopt localpatterns; disable -p '*'; disable -p }; f; disable -p; g() { disable -p '#' }; g; disable -p
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p in a glob
{
mkdir -p d; cd d; touch a1 b2 'c*'; disable -p '*'; echo *; echo c*; echo ?1; enable -p '*'; echo *
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p of the extended ones
{
setopt extendedglob; disable -p '#' '^' '~'; [[ ab = a#b ]]; echo $?; [[ 'a#b' = a#b ]]; echo $?; [[ 'x^y' = x^y ]]; echo $?; echo HEAD^ a~b
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p in ${x#} and case
{
x=aXb; disable -p '?' ; echo ${x#?} ${x/X/_} ${x##*X}; case $x in a?b) echo q;; a*) echo star;; esac
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p of brackets and bars
{
disable -p '['; [[ '[ab]' = [ab] ]]; echo $?; disable -p '|'; [[ a = (a|b) ]]; echo $?; [[ 'a|b' = (a|b) ]]; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p of a group
{
disable -p '('; [[ a = (a|b) ]]; echo $?; echo a(b)
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p of a range
{
disable -p '<'; [[ 5 = <1-9> ]]; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- emulate -L in a function
{
f() { emulate -L zsh; disable -p }; disable -p '*'; f; disable -p
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p and globsubst
{
disable -p '*'; a=(x* y); echo $a; b='q*'; [[ qq = ${~b} ]]; echo $?; echo ${(M)a:#x*}
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p in subshells
{
disable -p '*'; x=$(disable -p; enable -p '*'); echo $x; disable -p; (enable -p '*'; disable -p; echo in); disable -p
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p and magicequalsubst
{
disable -p '*'; setopt magicequalsubst; echo a=~root; unsetopt magicequalsubst; echo a=~root; [[ ab = a* ]]; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -pm
{
disable -pm '*'; echo $?; disable -a -p; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- disable -p in an eval
{
disable -p '*' '?'; enable -p '*'; disable -p; eval 'disable -p "#"'; disable -p
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- histsubstpattern: anchors
{
setopt histsubstpattern; a=abcabc; echo ${a:s/b/X/} ${a:gs/b/X/} ${a:s/#a/Y/} ${a:s/#b/Y/} ${a:s/%c/Z/} ${a:s/#%a*/W/} ${a:s/b*/&&/} ${a:s/?/[&]/} ${a:s/#/pre/} ${a:s/%/post/}
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- histsubstpattern: captures
{
setopt histsubstpattern extendedglob; a=(one.c two.c three.c); print ${a:s/#%(#b)t(*).c/T${match[1]}.X/}; print ${a:gs/(#b)([aeiou])/<$match[1]>/}
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- histsubstpattern: & and no pattern
{
setopt histsubstpattern; a=xyx; echo ${a:s/x/1/} ${a:&} ${a:g&} ${a:s//2/}
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- histsubstpattern: with the prefixes of a modifier
{
setopt histsubstpattern; a="a b ab"; echo ${a:ws/a*/X/} ${a:gs/a/x/:s/b/y/} ${a:fs/a/c/}
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- histsubstpattern: where a chain is read
{
setopt histsubstpattern; a=/usr/local/bin; echo ${a:s,/*/,<>,} ${a:s/\/usr/U/} $a:s/usr/x/ "${a:s/l*l/Q/}" "$a:s/b?n/M/"
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a trap that calls a function
{
g() { nosuchg }
trap 'g' DEBUG
:
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- an order by name is of the names the modifiers made
mkdir a b c; touch a/z b/y c/x; print */*(:t); print */*(on:t); print */*(On:t); print */*(oN:t) | wc -w

--- a function keeps a module's condition
zmodload zsh/regex; f() { [[ a -regex-match b || abc -regex-match '^a(.)c' ]] && echo $match }; functions f; f

--- $#1 is the length of the first parameter
set -- ab c; print $#1$#2 ${#1} "$#@"; setopt posixidentifiers; print $#1

--- $#1 in a math function that takes its text
strmathfunc() { if [[ $0 = stralpha ]]; then set -- ${1//[^[:alpha:]]}; fi; (( $#1 )); }; functions -Ms strlen 1 1 strmathfunc; functions -Ms stralpha 1 1 strmathfunc; print $(( strlen(this, could, be, any, string) )); print $(( stralpha(this, could, be, any, string) ))

--- a group whose text starts with a parenthesis
typeset -A r; r=(star '*' of '*this*' and '!that!' or '(the|other)'); print ${(kv)r[(re)*]}; print ${(kv)r[(re)*this*]}; print ${(kv)r[(re)!that!]}; print ${(kv)r[(re)(the|other)]}; print ${(kv)r[(r)*at*]}; print ${(kv)r[(r)*(ywis|bliss|kiss|miss|this)*]}; print ${(kv)r[(r)(this|that|\(the\|other\))]}
a=('(the|other)' '(b'); print -r -- ${a[(r)(\(the\|other\)|q)]} ${${a[1]}:#(\(the\|other\)|q)}.; [[ $a[1] == (\(the\|other\)|q) ]]; echo $?; [[ $a[2] == (\(b|c) ]]; echo $? ${a:#(\(b|c)}; [[ '(é|x)' == (\(é\|x\)|q) ]]; echo $?

--- (q+) and (q-), and rcquotes
for v in "'" "''" "a b" "a b'c" "ab'c" "'a" "a'" "" "a;b'c'd" "é'x" $'a\'\nb'; do print -r -- ${(q+)v} ${(q-)v}; (setopt rcquotes; print -r -- ${(q+)v} ${(q-)v}); done

--- posixidentifiers and [[:IDENT:]]
[[ é = [[:IDENT:]] ]]; echo $?; setopt posixidentifiers; [[ é = [[:IDENT:]] ]]; echo $?

--- posixbuiltins makes wait and -o quiet
{ setopt posixbuiltins; wait 999999; echo $?; [[ -o nosuch ]]; echo $?; unsetopt posixbuiltins; wait 999999; echo $?; [[ -o nosuch ]]; echo $?; } 2>&1 | sed -E 's/^(zsh|lesh):.*(no such option.*)$/X:\2/; s/^(zsh|lesh):/X:/'

--- an unknown option in || and &&
{ [[ -o nosuch || -n x ]]; echo $?; [[ -o nosuch || -z x ]]; echo $?; [[ -z x || -o nosuch ]]; echo $?; [[ ! -o nosuch ]]; echo $?; [[ -o nosuch && -n x ]]; echo $?; } 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- histsubstpattern in a glob's qualifiers, with what it matched
setopt histsubstpattern extendedglob; touch tmpfile1 tmpfile2 tmpcd; print *(#q:s/#(#b)tmp(*e)/'scrunchy${match[1]}'/); print *(#q:s/f*e/"a[b]"/)

--- disable -p '(' leaves kshglob's groups
setopt kshglob; disable -p '('; for p in '@(a|b)' '(a|b)' '+(a|b)' '@(c)'; do for s in b '(a|b)' ab; do [[ $s == $~p ]]; print -n "$? "; done; print $p; done; disable -p '@('; [[ b == @(a|b) ]]; print $?; [[ '@(a|b)' == @(a|b) ]]; print $?

--- ARGV0=foo sh -c 'echo $0'; ARGV0=foo /bin/sh -c 'echo ${ARGV0-unset}';
ARGV0=foo sh -c 'echo $0'; ARGV0=foo /bin/sh -c 'echo ${ARGV0-unset}'; echo ${ARGV0-gone}

--- ARGV0= sh -c 'echo "($0)"'; f() { ARGV0=q sh -c 'echo $0'; }; f; ARGV0
ARGV0= sh -c 'echo "[$0]"'; f() { ARGV0=q sh -c 'echo $0'; }; f; ARGV0=y nosuch-cmd; echo $?

--- ARGV0=p sh -c 'echo $0' | cat; ARGV0=p sh -c 'echo $0' & wait; x=$(ARG
ARGV0=p sh -c 'echo $0' | cat; ARGV0=p sh -c 'echo $0' & wait; x=$(ARGV0=s sh -c 'echo $0'); echo $x; ARGV0=z eval "sh -c 'echo \$0'"; A=1 ARGV0=t B=2 sh -c 'echo $0 $A $B'

--- A=1 ARGV0=t B=2 /bin/sh -c 'echo $0 $A $B ${ARGV0-unset}'; ARGV0= sh -
A=1 ARGV0=t B=2 /bin/sh -c 'echo $0 $A $B ${ARGV0-unset}'; ARGV0= sh -c 'echo "[$0]"'; ARGV0=y nosuch-cmd; echo $?

--- $- under extendedglob (#319)
setopt extendedglob; echo ${-/f}

--- getopts starts the word again after OPTIND=1 [divergence: zsh keeps its place among the letters of the word and gives b, where its manual and POSIX have OPTIND name the word to begin at]
set -- -ab; getopts ab o; OPTIND=1; getopts ab o; echo $o $OPTIND
=== expect
a 1

--- :f goes on until nothing changes, however many rounds that is (#505)
x=${(l:20000::a:)}; print ${#${x:fs/aa/a/}} ${#${x:F(5000)s/aa/a/}} ${${x:fs/aa/a/}:fs/a/b/}; a=(aaaa ab '' b); print -r -- "${(@)a:fs/aa/a/}" "${(@)a:F(2)s/a/&c/}" ${a:fh}; x=/a/b/c; print ${x:fh} ${x:F(2)h} ${x:fs/x/y/} ${x:F(0)h}
