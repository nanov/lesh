# zsh's shift (B08shift): `-p` takes from the end, names are Arrays shifted in
# place of the positional parameters, the count is arithmetic, and a refusal is
# status 1 that the shell goes on from. Against `zsh -f`.

--- shift and shift -p on the positional parameters
set -- one two three four five six seven eight nine ten
shift; print $*; shift 2; print $*; shift -p 3; print $*; shift -p; print $*

--- shift and shift -p on an Array, and on several
array=(yan tan tether mether pip azer sezar akker conter dick)
shift 2 array; print $array; shift array; print $array
shift -p 3 array; print $array; shift -p array; print $array
a=(1 2 3) b=(x y z w); shift 2 a b; print -r -- "$a|$b"

--- the count is arithmetic
set -- 1 2 3 4; n=1; shift n+1; print $*

--- a name that is no Array is passed over
s=str; shift s; echo $? $s; shift nosuch; echo $?

--- too many, a negative count and a bad option are status 1, and the shell goes on
f() {
  set -- 1 2 3; shift 4; echo $? $*
  shift -1; echo $? $*
  shift -x; echo $?
  e=(); shift e; echo $? $#e
}
f 2>&1; echo after
