# zsh's `+=` into a subscript, the whole-name subscripts, positional
# parameters by number, a scalar written to a hash, and GLOB_ASSIGN (#395,
# A06assign). Against `zsh -f`. A write counted back past the start stays
# refused (spec_zsh/arrays.spec records the divergence).

--- += after an element, a range's end, or before the start
a=(1 2 3); a[2]+=(a b); print -r -- $a
a=(a b c); a[-1]+=(d); print -r -- $a
a=(1 2 3 4); a[-1,-3]+=(x); print -r -- $a
unset u; u[-34,-2]+=(a z); print -r -- $u

--- += of a scalar onto a range appends to its last element or character
a=(a b c d); a[2,-1]+=oom; print -r -- $a
s=append; s[2,6]+=age; print -r -- $s
s=123456789; s[3,-5]+=X; print -r -- $s

--- a list into a scalar or a number, and += into a number, are refused
s=string; s[2]+=(a b); print $?
integer i=365; i[2]+=(1 2); print $?
integer j=123; j[2]+=6; print $?

--- [@] and [*] are the whole name
a=(1 2); a[@]+=3; a[*]+=4; typeset -p a; a[@]=x; typeset -p a; s=abc; s[@]+=d; typeset -p s

--- a positional parameter assigned by its number
set -- a b c; 2=x; 3+=y; 5=z; print -r -- $# $*

--- a scalar written to a hash makes it that scalar
typeset -A h; h=(one 1); h+=string; typeset -p h; typeset -A g; g=(a 1); g=str; typeset -p g

--- an odd list for a hash names no parameter
typeset -A h; h=(one 1 two); print $?

--- (I) on a hash is a slice, refused
typeset -A h; h=(one a two b); h[(I)*o*]+=append; print $?

--- GLOB_ASSIGN globs the value, an Array when more than one word
d=$(mktemp -d); cd $d; touch tmpfile1 tmpfile2
setopt globassign; foo=tmpf*; print -r -- $foo; integer x; x=*2; typeset -p x; n=tmpf*; typeset -p n
unsetopt globassign; foo=tmpf*; print -r -- $foo; cd /; rm -rf $d
