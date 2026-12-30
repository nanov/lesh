# bash's reading of a variable in arithmetic, and of a slice (#469).

--- arithmetic: a variable's text is an expression
x=1+2; echo $((x*2)); x=y y=z z=7; echo $((x+1)); ((x+=1)); echo $x
x='i++'; i=3; echo $((x+x)) $i; x='a=5'; echo $((x)) $a
x=' 5 '; echo $((x)); x=; echo $((x)); x=0x1F; echo $((x)); x=-010; echo $((x)); x=64#Z_; echo $((x))
a=(1+1 2 3); echo $((a)) $((a[a])); x='a[a[0]]'; echo $((x))
declare -A m=(["a b"]=4); x="m['a b']"; echo $((x+1))
x=2+3; [[ x -eq 5 ]]; echo $?; declare -i n=x*2; echo $n

--- arithmetic: text that is none, only where it is read
x='1/0'; echo $((0 && x)) $((1 || x)); echo $((x)); echo no
x=x; echo $((x)); echo no
x=08; echo $((x)); echo no
x=1.5; echo $((x)); echo no
set -u; x=nosuch; echo $((x)); echo no

--- arithmetic: a slice's offset and length are expressions, a letter first or not
s=abcdef; x=2
for ((i=0; i<${#s}; i++)); do printf '%s,' "${s:i:1}"; done; echo
echo ${s:x} ${s:x+1:x} ${s:(x)} ${s:x>1?1:0:2} "${s:${#s}-2:1}" ${s:x:} ${s:h}
a=(1 2 3 4); echo ${a[@]:x} ${a[@]:1:x} ${s:a[0]:a[1]}; set -- p q r; echo ${@:x}

--- arithmetic: a constant past the range wraps
echo $((9223372036854775808)) $((18446744073709551616)) $((0xffffffffffffffff)) $((99999999999999999999))
a=9223372036854775808; echo $((a)) $((a + 1)) $((-9223372036854775808)); declare -i i=18446744073709551617; echo $i

--- a value that names itself twice ends at the recursion limit, wherever it is read (#481)
for x in x+x 'x+=x' 'x+=(0||x)' 'x?x:x' 'x&&x||x' '(x)*(x)' '1/0+x+x'; do (( x )); echo $?; [[ x -eq 1 ]]; echo $?; let x; echo $?; (echo $((x)); echo no); echo $?; (a=(1 2); echo ${a[x]}; echo no); echo $?; done 2>/dev/null

--- so does an element that names itself twice
b=('b[0]+b[0]'); (echo $((b[0])); echo no) 2>/dev/null; echo $?

--- a chain of names is 1,022 deep and no deeper
for ((i = 0; i < 1022; i++)); do printf -v "x$i" %s "x$((i + 1))"; done; x1022=5; echo $((x0)); x1022=x1023 x1023=5; (echo $((x0))) 2>/dev/null; echo $?

--- let with parentheses behind the = (#471)
let x=( 1 ); echo $? $x; let y=( x + 2 ) z=( y * 3 ); echo $y $z; let x+=(3) a[1]=("4"+$y); echo $x ${a[1]}
let x=( 0 ); echo $?; let x=(1 y=2) 2>/dev/null; echo $?; let x=( 1,
 5 ); echo $x; let x=( 2*3 ) && echo $x
