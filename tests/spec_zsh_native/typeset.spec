# `local`, `typeset`, `declare`, `integer`, `setopt` and `unsetopt` (#285), with
# `set -o zsh` ON, against `zsh -f`. The scope is dynamic, as zsh's is: a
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

# --- readonly (#285 follow-up) ------------------------------------------------
#
# Inside an `eval`, because zsh abandons the rest of a script after a refused
# assignment and lesh, by the owner's decision, carries on: the eval is where
# the two agree, on the words, the place and the status.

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

--- readonly in a function is local
g=1; f() { readonly g=2 l=3; echo $g $l; }; f; echo $g ${l-unset}; g=4; echo $g

--- readonly -p prints typeset -r
readonly foo=bar novalue; a=(x y); readonly a; readonly -p; f() { readonly l=1; readonly -p; }; f

--- readonly lists the readonly names only
x=1; readonly foo=bar; readonly | grep -e '^x=' -e '^foo='

--- typeset reports in zsh's place
f() { typeset -p nosuch; }; eval f 2>&1; echo $?
