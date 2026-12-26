# `local`, `typeset`, `declare`, `integer`, `setopt` and `unsetopt` (#285), with
# the lesh preset (#329), against `zsh -f`. The scope is dynamic, as zsh's is: a
# function's `local` hides the caller's binding until it returns, and every
# function it calls sees the hiding one.

# --- scope --------------------------------------------------------------------

--- a local hides the global until the call returns
x=global; f() { local x=inner; echo $x; }; f; echo $x

--- a callee sees and writes the caller's local
x=global; f() { local x=f; g; echo "f: $x"; }; g() { echo "g: $x"; x=g; }; f; echo "top: $x"

--- typeset in a function is local, typeset -g is not
x=0 y=0; f() { typeset x=1; typeset -g y=1; }; f; echo $x $y

--- typeset -g writes the binding the caller can see
c() { local x=inner; d; echo "c: $x"; }; d() { typeset -g x=fromd; }; x=top; c; echo "top: $x"

--- a local is set and empty
f() { local x; echo "[${x-unset}]"; }; f

--- a local of a name nobody had is gone after the call
f() { local brandnew=1; }; f; echo "[${brandnew-unset}]"

--- a local of an exported name is not exported
export lx=outer; f() { local lx=inner; sh -c 'echo "[${lx-unset}]"'; }; f

--- local -x exports the local and the global comes back
xo=outer; f() { local -x xo=inner; sh -c 'echo $xo'; }; f; echo $xo

--- an unset local stays local
q=0; k() { local q=1; unset q; q=3; echo "in $q"; }; k; echo "out $q"

--- a local can hide a readonly global
readonly ro=1; g() { local ro=5; echo "ro=$ro"; }; g; echo "ro=$ro"

--- a second local in the same call keeps the value
s() { local s=1; local s=2; echo $s; local s; }; s

--- return restores the caller's binding
x=0; f() { local x=1; return 3; }; f; echo $? $x

--- recursion gives each call its own binding
f() { local n=$1; if [ $n -gt 0 ]; then f $((n - 1)); fi; echo $n; }; f 3

--- local at the top level is a global
local top=1; f() { echo $top; }; f

--- a local array, and the global array comes back
a=(x y z); f() { local a=(1 2); echo ${#a} $a; }; f; echo ${#a} $a

--- local -a makes an empty array
f() { local -a e; echo ${#e}; e+=(p q); echo $e; }; f

--- a list operand spans lines
f() { local a=(
  one
  two
); echo $a; }; f

--- element operands write the local made before them
a=(no really nothing here)
f() { typeset a=() a[2]=two a[4]=four; typeset -p a; typeset a=() a[3]=three a[1]=one; typeset -p a; }
f; echo $a

--- a slice operand replaces elements
f() { typeset a=(one two three four five); typeset a[2,4]=(umm er); echo ${#a} $a; typeset a[2,3]=(); echo ${#a} $a; }; f

--- an operand's value is not split
v='a  b'; f() { local x=$v; echo "$x"; }; f

# --- listings -----------------------------------------------------------------

--- typeset -p of a global from a function
s=v; a=(x 'y z'); f() { typeset -p s a; }; f

--- typeset -p of locals
f() { local l=1; local -a la=(a b); local -x lx=x; local -r lr=r; local e; local -a ea; typeset -p l la lx lr e ea; }; f

--- typeset -p of a caller's local
f() { local a=1; local -x ax=2; g; }; g() { typeset -p a ax; typeset +m a ax; }; f

--- typeset -p at the top level
s=v; export e=1; typeset -x x=2; readonly r=3; typeset -p s e x r

--- typeset -m prints name=value
s='a b'; arr=('' "it's" '$x'); typeset -m s arr

--- typeset +m prints the attribute words
s=1; arr=(1); export ex=1; f() { local l; local -a la; local -x lx; typeset +m s arr ex l la lx; }; f

--- typeset -pm takes a pattern
f() { local -a a1 a2; local -r r1=yes r2=no; a1=(one two) a2=(three four); readonly a1; typeset -pm 'a[12]'; typeset -pm 'r[12]'; }; f

--- typeset -p1 writes an array one element per line
f() { local -a my; typeset -p1 my; my=('&' sand '""' '' plugh); typeset -p1 my; }; f

--- declaring an existing name lists it, but not with -g
f() { local x=2; local x; typeset -g x; }; f

# --- attributes ---------------------------------------------------------------

--- integer evaluates every assignment
integer i=3+4; echo $i; i=i*2; echo $i; i=abc; echo $i

--- += on an integer adds
typeset -i n=5; n+=3; echo $n

--- +i takes the attribute away
typeset -i ri=5; typeset +i ri; ri=1+1; echo $ri

--- -u and -l convert what is read and list what was assigned
typeset -u u=abc; typeset -l l=ABC; echo $u $l; typeset -p u l; typeset +l l; echo $l

--- -L justifies left and cuts
typeset -L 5 l; for l in "   ab" abcdefg; do print "'$l'"; done

--- -L with -Z drops leading zeros
typeset -L 10 -Z z; for z in 001.3 -04.91231; do print "'$z'"; done

--- -R justifies right and keeps the end
typeset -R 6 r; for r in ab longer-than-six; do print "'$r'"; done; typeset -p r

--- -Z fills with zeros only before a digit
typeset -Z 10 z; for z in 42 -42 " 43" " -43"; do print "'$z'"; done

--- an integer -Z pads after the sign
integer -Z 10 z; for z in 42 -42 " 43"; do print "'$z'"; done

--- -U keeps the first of equal elements
typeset -U u=(a b a c b); u+=(a d); echo $u; typeset -p u

--- -U past the size where a table finds the repeats
typeset -aU u=({1..40} {30..50} 7); u+=(3 x x 51); u=(12 z $u); echo $u; u[5]=40; u[60]=y; u[2,4]=(50 q 1); echo $u
a=({1..30} {20..35}); echo ${(u)a}
typeset -T FOO foo; typeset -U FOO; FOO=${(j.:.)a}:1:q; echo $FOO; foo=(9 $foo 9); echo $FOO

--- the attributes are hidden with the binding
typeset -u u=abc; f() { local u=def; echo $u; }; f; echo $u

# --- setopt and unsetopt ------------------------------------------------------

--- zsh's spellings of an option
touch zz1; setopt NO_GLOB; echo zz*; unsetopt no_glob; echo zz*; unsetopt GLOB; echo zz*; setopt Glob; echo zz*

--- an unknown option fails
setopt nosuchoption 2>/dev/null; echo $?

# zsh's options lesh does not implement are recorded and inert (#285
# follow-up): accepted, remembered and listed by `setopt`, read by nothing.
--- setopt records a zsh option lesh does not implement
setopt cbases typesetsilent POSIX_BUILTINS nonomatch; setopt | grep -e cbases -e typesetsilent -e posixbuiltins -e nomatch; unsetopt cbases; setopt | grep -c cbases

--- a recorded option turns off like any other
unsetopt kshoptionprint; echo $?; setopt no_kshoptionprint; echo $?; setopt | grep -c kshoptionprint

# The options that state a fact about the shell (#285, owner 2026-12-19).

--- a state option cannot be turned on in a script
for o in interactive monitor zle shinstdin singlecommand stdin onecmd; do eval "setopt $o" 2>&1; echo $?; done

--- setting a state option to what it is is fine
for o in nointeractive nomonitor nozle noshinstdin nosinglecommand nostdin NO_ONECMD; do setopt $o; echo $?; done; unsetopt interactive zle; echo $?

--- the state options are not recorded
setopt interactive monitor 2>/dev/null; setopt | grep -c -e interactive -e monitor -e zle -e shinstdin

--- a refused option does not stop the ones after it
eval 'setopt interactive cbases' 2>&1; echo $?; setopt | grep cbases

# zsh's alternative names, from zshoptions(1)'s OPTION ALIASES.

--- an alias reaches the option it names
setopt dotglob hashall histappend histexpand mailwarn physical promptvars; setopt | grep -e globdots -e chaselinks -e mailwarning -e promptsubst

--- a negated alias turns its option the other way
setopt nobraceexpand; setopt | grep -c ignorebraces; setopt braceexpand; setopt | grep -c ignorebraces

--- log is nohistnofunctions
setopt nolog; setopt | grep histnofunctions; setopt log; setopt | grep -c histnofunctions

--- an alias in zsh's other spellings
setopt DOT_GLOB No_Brace_Expand; setopt | grep -e globdots -e ignorebraces; unsetopt dot_glob; setopt | grep -c globdots

# --- readonly (#285 follow-ups) -----------------------------------------------
#
# The words and the place, inside an `eval`: at the top of `-c` zsh names
# itself `zsh` and lesh names itself, so a top-level case below sends its
# diagnostics to /dev/null and asserts the status and what was not printed.

--- a readonly assignment is zsh's diagnostic and status 1
readonly r=1; eval 'r=2' 2>&1; echo $? $r

--- every way of assigning a readonly is refused alike
readonly r=1; for c in 'r=2' 'r=2 true' 'export r=2' 'readonly r=2' 'typeset r=2' 'typeset -g r=2' 'unset r' 'r+=x' 'r=(a b)' 'for r in a; do :; done'; do eval "$c" 2>&1; echo $?; done; echo $r

--- the line is counted in the eval
readonly r=1; eval 'echo a
r=2' 2>&1

--- a function's lines are counted from its definition
readonly r=1; f() {
  :
  r=2
}; eval f 2>&1; echo $?

--- a dot script names itself
printf 'echo in\nr=2\n' > ro.dot; readonly r=1; eval '. ./ro.dot' 2>&1; echo done

# A refused readonly write is zsh's error abort (owner, 2026-12-19): the script
# is abandoned with status 1, and only an `eval` (1), a dot script (126) or a
# subshell (1) contains it.

--- a readonly assignment abandons the script
readonly r=1; exec 2>/dev/null; echo before; r=2; echo not reached

--- the abort leaves a function, a loop and a group
readonly r=1; exec 2>/dev/null; f() { r=2; echo in f; }; while :; do { f; echo in group; }; echo in loop; break; done; echo not reached

--- every way of writing a readonly aborts, each in its own subshell
readonly r=1; exec 2>/dev/null; f() { :; }
(r=2; echo no); echo plain $?
(r=2 true; echo no); echo builtin prefix $?
(r=2 f; echo no); echo function prefix $?
(r=2 eval :; echo no); echo eval prefix $?
(typeset r=2; echo no); echo typeset $?
(export r=2; echo no); echo export $?
(readonly r=2; echo no); echo readonly $?
(unset r; echo no); echo unset $?
(r+=x; echo no); echo append $?
(for r in a; do echo body; done; echo no); echo for $?
(f() { r=2; echo no; }; f; echo no); echo in a function $?
echo $r

--- a prefix to an external command fails that command and nothing else
readonly r=1; exec 2>/dev/null; r=2 /bin/echo no; echo after $?; r=2 command true; echo command $?

--- an eval contains the abort and returns 1
readonly r=1; exec 2>/dev/null; eval 'r=2; echo no'; echo eval $?; f() { eval 'r=2; echo no'; echo in f $?; }; f; echo after $?

--- an eval inside an eval contains it first
readonly r=1; exec 2>/dev/null; eval 'eval "r=2; echo no"; echo mid $?'; echo after $?

--- a function called from an eval is contained by the eval
readonly r=1; exec 2>/dev/null; f() { r=2; echo no; }; eval f; echo after $?

--- a dot script contains the abort and returns 126
printf 'r=2\necho no\n' > ro2.dot; readonly r=1; exec 2>/dev/null; . ./ro2.dot; echo after $?

--- a prefix to a dot script aborts the caller
printf 'echo no\n' > ro3.dot; readonly r=1; exec 2>/dev/null; r=2 . ./ro3.dot; echo not reached

--- a subshell and a command substitution contain it
readonly r=1; exec 2>/dev/null; (r=2; echo no); echo subshell $?; x=$(r=2; echo no); echo substitution $? "[$x]"; x=$(r=2 echo no); echo builtin $? "[$x]"

--- a pipeline stage aborts its own process
readonly r=1; exec 2>/dev/null; r=2 | cat; echo after $?

# On fd 0, as a script runs: `zsh -c` skips the EXIT trap after an abort, and
# a script zsh reads does not.
--- the EXIT trap runs after the abort [stdin]
readonly r=1; exec 2>/dev/null; trap 'eval "echo in trap"; echo trap $?' EXIT; r=2; echo not reached

--- set -e exits on the status an eval returns
readonly r=1; exec 2>/dev/null; set -e; eval r=2; echo not reached

--- a local can still hide a readonly global
readonly r=1; f() { local r=2; echo $r; typeset r=3; echo $r; }; f; echo $r

# zsh 5.9 without POSIX_BUILTINS: `typeset +r` takes readonly away, silently.

--- typeset +r makes a readonly writable again
readonly r=1; typeset +r r; echo $?; typeset -p r; r=3; echo $r

--- typeset +r with a value
readonly r=1; typeset +r r=7; echo $? $r

--- typeset +r keeps the other attributes
typeset -rx e=1; typeset +r e; typeset -p e; readonly i=1; typeset +r -i i; typeset -p i

--- typeset +r in a function makes a local, -g reaches the global
readonly r=1 g=1; f() { typeset +r r; r=5; echo $r; typeset -g +r g; }; f; echo $r; g=2; echo $g

--- readonly in a function is local
g=1; f() { readonly g=2 l=3; echo $g $l; }; f; echo $g ${l-unset}; g=4; echo $g

--- readonly -p prints typeset -r
readonly foo=bar novalue; a=(x y); readonly a; readonly -p; f() { readonly l=1; readonly -p; }; f

--- readonly lists the readonly names only
x=1; readonly foo=bar; readonly | grep -e '^x=' -e '^foo='

--- typeset reports in zsh's place
f() { typeset -p nosuch; }; eval f 2>&1; echo $?

--- an Array's [i]=v in a declaration, mixed with plain words
f() { local a=([1]=one [3]=three); print -l "${a[@]}"; local b=(first [2]=second third [6]=sixth seventh [5]=fifth new); print -l "${b[@]}"; }; f

--- a hash refuses a mixed list
f() { eval 'local -A h=(1 one [2]=two 3 three)' 2>/dev/null; echo $?; }; f

--- typeset -p lists a hash's keys sorted, and -p1 a pair per line
typeset -A h=(z 1 a 2 m 3); typeset -p h; typeset -A e; typeset -p1 e h

--- an integer's output base
integer -i 16 x=-255; echo $x; typeset -p x; typeset +m x; integer -Z 8 -i 2 b=5; echo $b

--- cbases and -Z with a base
setopt cbases; integer -Z 10 -i 16 c=42; echo $c; c=-42; echo $c; integer -Z 3 -i 16 d=255; echo $d

--- ${(P)name} names what was assigned, not the case-converted value
f() { local c=upper; typeset -u c; upper=yes; echo $c ${(P)c}; }; f

--- typesetsilent: an existing name declared again lists nothing
f() { local x=1; setopt typesetsilent; typeset x; unsetopt typesetsilent; typeset x; }; f

--- a {name} operand is not valid in a declaration
(typeset {X}) 2>&1 | sed 's/^[^:]*:typeset:[0-9]*: //'

--- a float keeps every digit across a change of form, and lists unpadded
float -E3 f=3.14159; echo $f; float -F f; echo $f; typeset -p f; typeset -FL10 g=-4.91; typeset -p g

--- export and readonly take array assignments, as typeset does (#469)
export a=(1 "2 3") b=4 c=(); typeset -p a b c; readonly d=(1 2); typeset -p d
readonly -A h=(k v); typeset -p h; export -U u=(x x y); typeset -p u; x=1 export e=([2]=q [1]=p); echo $e

--- exported, an array is global and a readonly one is local
f() { export a=(1 2); readonly b=(3); echo $b; }; f; echo $a ${b-none}
g() { local a=(0); export a=(5); echo $a; }; g; echo $a

--- export path sets PATH
export path=(/x /y); echo $PATH; f() { export path=(/z $path); }; f; echo $PATH

--- in $( ), through an alias and in a function's body as printed
echo $(export a=(1 2); echo $a) $(readonly b=(3); echo $b)
alias ex=export; eval 'ex a=(1 2)'; echo $a; f() { export a=(1 2); }; typeset -f f

--- a quoted or expanded command word takes no list
for c in '\export' '"readonly"' 'builtin export' '$e'; do e=export; (eval "$c a=(1 2)") 2>/dev/null; echo $?; done

--- what export and readonly refuse
a=(1)
(export a+=(2); echo on) 2>/dev/null; echo $?; (readonly a[1]=x; echo on) 2>/dev/null; echo $?
(export -A h=(k v); echo $?) 2>/dev/null; (readonly a=(2); a=(3); echo on) 2>/dev/null; echo $?
(readonly a=(2); readonly a=(3); echo on) 2>/dev/null; echo $?

--- typesettounset 1
(
$TESTEE -fc 'setopt typesettounset; x=1; f() { local x; echo ${x-unset}; x=2; echo $x; }; f; echo $x'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; f() { local -i i; echo ${i-unset}; i=3+4; echo $i; local -F f; echo ${f-u}; (( f=1.5 )); echo $f; }; f'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; f() { local -A h; echo ${h-unset} ${#h}; h[a]=b; echo $h ${(k)h}; }; f'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; f() { local -a a; echo ${+a} ${a-unset}; a+=(x y); echo $a; }; f'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; f() { local -a a; a[3]=x; typeset -p a; }; f'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; f() { local -U a; echo ${a-u}; }; f'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; typeset -x E; echo ${E-u}; typeset -p E; env | grep '\''^E='\''; E=1; env | grep '\''^E='\'''
echo "= $?"
$TESTEE -fc 'setopt typesettounset; readonly r; echo ${r-u}; r=1; echo no'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- typesettounset 2
(
$TESTEE -fc 'setopt typesettounset; typeset x=; echo ${x-u}'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; typeset -A h; for k in ${(k)h}; do echo no; done; h=(a b); echo $h'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; typeset -a a; for k in $a; do echo no; done; a=(a b); echo $a; echo ${(t)a}'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; typeset -A h; h+=(a b); echo $h; typeset -a a; print -l "${a[@]}" | wc -l'
echo "= $?"
$TESTEE -fc 'setopt typesettounset; typeset -A h; echo ${(t)h}; typeset -a a; echo ${(t)a}; typeset s; echo ${(t)s}'
echo "= $?"
$TESTEE -fc 'f() { local x; echo ${x-unset}; typeset -p x; }; f'
echo "= $?"
$TESTEE -fc 'setopt typesettounset nounset; f() { local x; echo $x; }; f'
echo "= $?"
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'
