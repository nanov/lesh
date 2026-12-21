# zsh's `set -x` (#395): PS4 is a prompt, `+%N:%i> ` by default, words are
# quoted as zsh's quotedzputs quotes them, and a `[[ ]]` traces what it
# evaluated. Against `zsh -f`.

--- the default PS4 names the function and counts its lines from the definition
f() {
  :
  print -r x
}
{ set -x; f; set +x; } 2>&1 | sed -E "s/^[+](zsh|lesh):/+SH:/"

--- an eval is (eval) and counts from its own first line
{ set -x; eval ':
: two'; set +x; } 2>&1 | sed -E "s/^[+](zsh|lesh):/+SH:/"

--- words are quoted only when they need it
{ PS4='+ '; set -x; : 'a b' c "d'e" '' 'x$y' "'" "a'" 'w#' x! 'y*' $'a\nb' $'\x01' é; set +x; } 2>&1

--- a line of assignments alone ends in a space, values quoted
{ PS4='+ '; set -x; a=1 b=(x 'y z') c='' d='p q'; set +x; } 2>&1

--- [[ ]] traces what it evaluated, patterns as the matcher reads them
{ PS4='+ '; set -x; [[ -n a || -z b ]]; [[ 'f o' == 'f x'* || 'b r' != 'z o' && 'sq a' < 'sq b' ]]; [[ -e /nonexistent || ( -z '' && -n x ) ]]; [[ ! a = (x|y)'*' ]]; x='a b'; [[ $x = $x ]]; [[ 3 -eq 4 ]]; set +x; } 2>&1

--- a dot script with arguments gets them as its positional parameters
d=$(mktemp -d); print 'print -r -- "$# $*"' > $d/s; set -- outer; . $d/s 'a b' c; print -r -- "$*"; rm -rf $d

--- %N and %i in a dot script name the file
d=$(mktemp -d); print 'print -P "%N:%i"' > $d/s; cd $d; . ./s; cd /; rm -rf $d

--- an anonymous function's call is traced as (anon)
{ PS4='+%N:%i> '; set -x; () { : in } a; set +x; } 2>&1 | sed -E "s/^[+](zsh|lesh):/+SH:/"

--- functions -T traces the anonymous functions inside and no named one
gn() { : gn; }
fn() {
  () { : anon }
  gn
}
functions -T fn
fn 2>&1

--- function -T defines a traced function, -- ends the options
function -T f { : traced; }
function -- -T { print literally -T; }
f 2>&1; -T; functions -- -T >/dev/null; print $?

--- a function whose body is not braced reports its caller's line
f() g
g() :
functions -t f
:
f 2>&1

--- eval's trace stays on the stderr eval was given, a function's follows it
d=$(mktemp -d); cd $d
f() { : in f; }
{ set -x; eval ': in eval' 2>log1; f 2>log2; set +x; } 2>&1 | sed -E "s/^[+](zsh|lesh):/+SH:/"; print --; cat log1; print --; cat log2; cd /; rm -rf $d
