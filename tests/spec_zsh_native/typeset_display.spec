# `typeset -H`, `-t`, `-h`, `typeset +` and the tie refusals (#347).

--- -H leaves the value out of a listing
typeset -gH a=1; print $a; typeset -p a; typeset -H b=2 c; typeset -p b; set | grep '^[abc]='; print ${(t)b}
typeset -aH arr=(1 2); typeset -p arr; typeset -gAH h=(k v); print $h[k]; typeset -p h; print ${(t)h} ${(t)arr}
typeset -m 'h' arr; typeset +H b; typeset -p b

--- -t tags, and typeset + lists names
fn() {
  typeset -h +g -m \*
  unset -m \*
  integer i=9
  float -H f=9
  declare -t scalar
  declare -H -a array
  typeset
  typeset +
}
fn
typeset -t foo=1; print ${(t)foo}; typeset -p foo

--- -h makes a local of a special name an ordinary one
f() { local -h path; path=(x y); print $PATH $path }; f; print $PATH
f() { local -h +x HOME=q; env | grep ^HOME; print ${(t)HOME} }; f; f() { local +h HOME=q; print ${(t)HOME} }; f
(){ typeset -h path; typeset -T PATH path=(x) }
(){ typeset -h PATH; typeset -T PATH path=(x) }

--- a letter with no name lists what has it
integer i=3; typeset -A h=(k v); f() { typeset -A | grep '^h='; typeset -E e=2; typeset -E; typeset -l lo; typeset -l; }; f
export Q=1; typeset -x | grep Q=; readonly R=2; typeset -r | grep R=

--- ties that are refused
(readonly -T VAR var=(a b); readonly -T VAR var +)
(typeset -T tied1 tied2 +;  typeset -T tied2 tied1 +)
typeset -T MANPATH manpath +

--- typeset +g -m makes locals
y=2 a=(1 2); typeset -i i=4
f() { typeset +g -m "[yai]"; echo "$y|$a|$i|${(t)y} ${(t)a} ${(t)i}"; y=5 a=(9) i=8; echo $y $a $i }; f; echo $y $a $i
f() { typeset -h -m y; y=6; echo ${(t)y} }; f; echo $y
