# Tied parameters and `typeset -U` (#367), with the lesh preset, against
# `zsh -f`. zsh ties PATH to path, FPATH to fpath, CDPATH to cdpath, MANPATH
# to manpath, MODULE_PATH to module_path and MAILPATH to mailpath, and
# `typeset -T VAR var [sep]` ties a pair of the user's. A write to either side
# rewrites the other; only the scalar is ever exported.

# --- PATH and path ------------------------------------------------------------

--- path is PATH split at the colons
PATH=/a:/b:/c; echo ${#path} $path

--- an array write rewrites PATH
PATH=/a:/b; path=(/x $path); echo $PATH

--- element writes, appends and a scalar append, both ways
PATH=/a:/b; path[2]=/y; echo $PATH; path+=(/z); echo $PATH; PATH+=:/w; echo ${#path} $path

--- unset path unsets PATH
PATH=/a; unset path; echo "[${PATH-unset}] [${path-unset}]"

--- unset PATH unsets path, and either comes back tied
PATH=/a; unset PATH; echo "[${path-unset}]"; path=(/q /r); echo $PATH; unset path; PATH=/s:/t; echo ${#path}

--- an empty PATH is one empty element, an empty path an empty PATH
PATH=; echo ${#path}; PATH=a::b; echo ${#path}; path=('' x); echo "[$PATH]"; path=(); echo "[$PATH]"

--- a scalar written to path is its one element
PATH=/a; path=/x:/y; echo $PATH ${#path}

--- PATH written through path finds the commands there
PATH=/nowhere; path=(/bin /usr/bin); echo "$(echo found)"; ls / >/dev/null && echo ran

# --- local and typeset in functions -------------------------------------------

--- local PATH makes both sides local, and both come back
PATH=/a:/b; f() { local PATH=/l; echo $path; path+=(/m); echo $PATH; }; f; echo $PATH $path

--- local path makes both sides local
PATH=/a:/b; g() { local path=(/g /h); echo $PATH; }; g; echo $PATH

--- a bare local PATH is empty, and path one empty element
PATH=/a; f() { local PATH; echo "[$PATH]" ${#path}; }; f; echo $PATH

--- a bare local path is empty, and PATH too
PATH=/a; g() { local path; echo "[$PATH]" ${#path}; }; g; echo $PATH

# --- the other special ties ---------------------------------------------------

--- fpath and FPATH
fpath=(/f1 /f2); echo $FPATH; FPATH=/f3; echo $fpath; unset fpath; fpath+=(/f4); echo $FPATH

--- cdpath, manpath, mailpath and module_path
cdpath=(/a /b); echo $CDPATH; manpath=(/m); echo $MANPATH; mailpath=(/m1 /m2); echo $MAILPATH
module_path=(/q1); MODULE_PATH+=:/q2; echo $module_path

--- a local -x CDPATH is cdpath in the call
cdpath=(/a /b); k() { local -x CDPATH=/o; echo $cdpath; }; k; echo $CDPATH

--- the export follows the scalar, whichever side is written
cdpath=(/a); export CDPATH; cdpath=(/n /m); /usr/bin/env | /usr/bin/grep '^CDPATH='
typeset +x CDPATH; /usr/bin/env | /usr/bin/grep -c '^CDPATH='

--- exporting the array exports nothing
cdpath=(/a); export cdpath; /usr/bin/env | /usr/bin/grep -c CDPATH

--- typeset -p names both sides
cdpath=(/a /b); typeset -p CDPATH cdpath

# --- typeset -U ---------------------------------------------------------------

--- typeset -U path uniquifies PATH now, and every later path write
PATH=/a:/a:/b:/a; typeset -U path; echo $PATH; path+=(/b /c /a); echo $PATH

--- -U on path leaves a write through PATH alone
PATH=/a; typeset -U path; PATH=/c:/c:/d; echo $PATH ${#path}; path=($path); echo $PATH

--- -U on PATH uniquifies writes through PATH only
typeset -U PATH; PATH=/c:/c:/d; echo $PATH ${#path}; path=(/e /e); echo $PATH

--- typeset -U on an array keeps first occurrences on every assignment
typeset -U arr; arr=(a b a c b); echo $arr; arr+=(a d); echo $arr; arr[5]=a; echo $arr

--- typeset -U on a plain scalar does nothing
typeset -U s; s=a:a; echo $s

--- typeset -p shows -U on the array side
PATH=/a; typeset -U path; typeset -p path

# --- typeset -T ---------------------------------------------------------------

--- typeset -T ties a pair both ways
typeset -T FOO foo; foo=(a b c); echo $FOO; FOO=x:y; echo ${#foo} $foo

--- a separator joins and splits
typeset -T BAR bar ';'; bar=(1 2); echo $BAR; BAR='3;4;5'; echo ${#bar}

--- the separator is the first byte of the word
typeset -T F2 f2 xy; f2=(1 2); echo $F2

--- the scalar keeps a value it has
X=1:2:3; typeset -T X x; echo ${#x} $x

--- an array without a scalar is emptied
y=(7 8); typeset -T Y y; echo "[$Y]" ${#y}

--- a scalar or an array value in the declaration
typeset -T E1=a:b e1; echo $e1; typeset -T E2 e2=(c d); echo $E2

--- element writes and an element unset
typeset -T D d; D=a:b; d[3]=c; echo $D; unset 'd[1]'; echo "$D"; d+=(e); echo $D

--- unsetting either side unsets both, and the tie is gone
typeset -T FOO foo; foo=(a b); unset foo; echo "[${FOO-unset}]"; FOO=x:y; echo "[${foo-unset}]"

--- the export follows the scalar
typeset -T FOO foo; export FOO; foo=(e1 e2); /usr/bin/env | /usr/bin/grep '^FOO='

--- typeset -xT exports the scalar
typeset -xT XX xx; xx=(1 2); /usr/bin/env | /usr/bin/grep '^XX='

--- -U given with -T is on both sides
typeset -T -U U1 u1; U1=a:a:b; echo $u1; u1=(c c); echo $U1; typeset -UT U2 u2; u2=(c c); echo $U2

--- -U added to the array later uniquifies it now
typeset -T U3 u3; u3=(a a); typeset -U u3; echo $U3

--- typeset -T in a function ties a local pair
m() { typeset -T BAZ baz; baz=(1 2); echo $BAZ; }; m; echo "[${BAZ-unset}] [${baz-unset}]"

--- typeset -T in a function hides a global pair
typeset -T FOO foo; foo=(q)
n() { typeset -T FOO foo; echo "[$FOO]"; foo=(r s); echo $FOO; }; n; echo $FOO "$foo"

--- a local scalar side is a plain local, and the global follows its array
typeset -T FOO foo; foo=(a b)
h() { local FOO=z:w; echo "$foo"; foo=(q); echo $FOO; }; h; echo $FOO "$foo"

--- a local array side is a plain local
typeset -T FOO foo; foo=(a b)
k() { local foo=(m n); echo $FOO; }; k; echo $FOO "$foo"

--- tying a tied pair again changes only the separator
typeset -T C c; c=(1 2); typeset -T C c ';'; echo "$c"; c=(3 4); echo $C

--- tying a tied array to another scalar unsets the old one
typeset -T G g; g=(1 2); typeset -T H g; echo $? "[${G-unset}]" "[$H]" ${#g}; g=(3); echo $H

--- an already tied scalar cannot be tied again
typeset -T FOO foo; typeset -T FOO other; echo $?

--- a special parameter is tied only to its partner
typeset -T PATH foo2; echo $?; typeset -T NEWA path; echo $?; typeset -T PATH path; echo $?

--- -T needs two names and takes at most three words
typeset -T W; echo $?; typeset -T W w x y; echo $?

--- typeset +T with a name is refused
typeset -T R r; typeset +T R

--- typeset -p and +m show the tie
typeset -T Z z; z=(1 2); typeset -p Z z; typeset -U z; typeset -p z; export Z; typeset -p Z; typeset +m Z z

--- typeset -p shows a separator that is not a colon
typeset -T -U Q q ';'; q=(a b); typeset -p Q q; typeset -T E e; typeset -p E e

--- -U on the tied scalar deduplicates the array too
typeset -T S=l:o:c:a:l arr; typeset -U S; echo $S $arr; typeset -p S arr

--- tying again with a new separator joins the array with it and splits again
typeset -T V=a+b v; typeset -T V v +; echo $v; typeset -T W w=(a b a b); typeset -UuT W w +; echo $W

--- tied: a NUL separator is listed as an empty one
typeset -T S=$'l\0o' a $'\0'; typeset -p S a; typeset -T Q=1:2 q; typeset -p Q; typeset -T R=1+2 r +; typeset -p R; typeset -T Z=1 z ''; typeset -p Z
