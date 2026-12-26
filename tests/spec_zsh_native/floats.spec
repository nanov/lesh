# `float` and `typeset -E` and `-F` (#494) against `zsh -f`: the variable keeps
# the double, and the digits are used only when the value is written out.

--- the double is kept through every assignment
float a=1766770000.123456; echo $((a-1766770000)) $a
typeset -F 2 g; ((g=1.23456)); echo $((g*1000)) $g
typeset -E 3 e; ((e=1.23456)); echo $((e*1000)) $e
g=2.71828; echo $((g*1000)) $g; g=$g; echo $((g*1000))
f+=1.5; echo $f; g+=1.001; echo $((g*1000)) $g; g+=; echo $((g))

--- compound assignments and steps
typeset -F 2 f=1.23456
((f+=0.001)); echo $((f)) $f; ((f++)); echo $((f)); echo $((f++)) $((--f)) $f
((f*=2)); echo $((f)); ((f**=2)); echo $((f)); ((f/=3)); echo $((f)); ((f=3)); echo $((f)) $((f=4))
repeat 10 ((f+=0.001)); echo $f $((f))

--- a timer
zmodload zsh/datetime; float t=$EPOCHREALTIME
echo $((EPOCHREALTIME-t < 1 && EPOCHREALTIME-t >= 0)); ((t=EPOCHREALTIME-1.25)); echo $((EPOCHREALTIME-t > 1.2))
typeset -F 2 SECONDS=0; float s=SECONDS; sleep 0.05; echo $((SECONDS-s >= 0.045))

--- float SECONDS counts in full
typeset -F 1 SECONDS=3.123456; x=$((SECONDS)); echo $SECONDS ${x[1,4]}

--- changing the form or the digits shows other digits of the same number
typeset -F 2 f=1.23456; typeset -E 4 f; echo $f $((f)); typeset -p f
typeset -F f; echo $f; typeset -F 7 f; echo $f; typeset -p f; typeset -F 1 f; echo $f $((f))

--- +F and +E leave the text, +i the number in its base
typeset -F 2 f=1.23456; typeset +F f; echo $f $((f)) ${(t)f}; typeset -p f
typeset -E 2 f=1.23456; typeset +E f; echo $f ${(t)f}; typeset -p f
typeset -i 16 i=255; typeset +i i; echo $i ${(t)i}; typeset -p i

--- a variable whose type changes is a new one
typeset -F 2 f=1.23456; typeset -i f; echo $f $((f)); typeset -F f; echo $f
typeset -i 16 i=255; typeset -F 2 i; echo $i; typeset -i i; echo $i; typeset -p i
typeset -Z 8 -i n=12; typeset +i n; echo "[$n]"; typeset -p n
typeset -Z 8 z=255; typeset -i z; echo $z; typeset -p z
typeset -F 2 -L 6 l=3.456; typeset +F l; echo "[$l]"; typeset -p l

--- scopes
typeset -F 2 f=1.23456
x() { local f; echo "[$f]" ${(t)f}; f=3.99999; echo $f; }; x; echo $f $((f))
y() { local -F 1 f=9.87654; echo $f $((f)); ((f*=2)); echo $f $((f)); }; y; echo $f $((f)) ${(t)f}
z() { typeset -g f=2.34567; }; z; echo $((f)); w() { typeset -gF 3 f=3.45678; }; w; echo $f $((f))
v() { local f=$f; echo $((f)); local -F 5 g=f; echo $g; }; v

--- subshells
typeset -F 2 f=1.23456
echo $(f=2.71828; echo $f $((f)); ((f+=1)); echo $((f))) $((f))
echo $(typeset -E 5 f; echo $f $((f))) $((f)); typeset -p f
echo $(unset f; echo "[$f]") $((f)); echo $(/bin/echo x; ((f+=1)); echo $((f))) $((f))
(echo $((f)); f=9.87654; echo $((f))); echo $((f)) | cat; echo $((f))

--- unset
typeset -F 2 f=1.23456; unset f; echo "[$f]" $((f)) ${(t)f}; ((f=1.23456)); echo $f ${(t)f}

--- export gives a child the text
typeset -xF 2 f=1.23456; sh -c 'echo $f'; typeset -p f; ((f*=3)); sh -c 'echo $f'; echo $((f))
export -E 2 g=1.23456; sh -c 'echo $g'; echo $((g))

--- readonly
readonly -F 2 f=1.23456; echo $f $((f)); typeset -p f; typeset -F 2 g=2.34567; readonly g; echo $((g))

--- a prefix assignment puts the double back
typeset -F 2 f=1.23456; f=2.34567 eval 'echo $f $((f))'; echo $f $((f)); f+=2.00001 eval 'echo $((f))'; echo $((f))
x() { echo $((f)); }; f=3.45678 x; echo $((f))
integer j=5; j+=2 eval 'echo $j'; echo $j

--- where arithmetic reads a name
typeset -F 2 f=2.99999; a=(a b c); echo $a[f] ${a[f]}; integer i=f; echo $i; i=$f; echo $i
g=f; echo $((g)); h=g; echo $((h)); ((k=f)); echo $k; printf '%.5f %s\n' f $f; float -F 5 l=f; echo $l
[[ f -gt 2.999 ]] && echo gt; [[ $f -eq 3 ]] && echo eq; for ((f=0.1;f<0.35;f+=0.1)); do echo $f $((f)); done

--- other writers
typeset -F 2 f; for f in 1.111 2.226; do echo $f $((f)); done; read f <<< 1.23456; echo $((f))
print -v f 3.45678; echo $((f)); : ${f::=4.56789}; echo $((f))

--- text is what everything else sees
typeset -F 2 f=1.23456; echo ${f:-x} ${f/1/2} ${#f} "$f" ${f%%.*} $(($f)) $((${f})) ${f[1,3]} ${(l:8:)f}
[[ $f == 1.23 ]] && echo y; g=$f; echo $((g)) ${(t)g}

--- numbers of every kind
float f=1e300; ((f*=1e10)); echo $f $((f)); ((f=-f)); echo $f; ((f=f-f)); echo $f
typeset -F 2 f=-0.001; echo $f $((f)); f=12345678901234567; echo $f $((f)); f=0x10; echo $f; f=; echo $f $((f))
typeset -F 20 f=0.1; echo $f; typeset -p f; typeset -F 99 f; echo $f; typeset -F 0 f=1.55; echo $f; typeset -E0 f; echo $f

--- a width cuts what is shown and not the number
typeset -F 2 -L 1 f=3.7; echo "[$f]" $((f)); typeset -p f; typeset -F 2 -R 1 g=3.75; ((g++)); echo "[$g]" $((g))
typeset -F 1 -Z 8 z=-3.75; echo "[$z]" $((z)); typeset -L -F 2 l=1.23456; echo "[$l]"
integer -Z 2 i=1234; echo $i $((i)); ((i++)); echo $i $((i)); for ((i=98;i<102;i++)) echo $i; echo $((i)); i+=1; echo $((i))
i=5 eval 'echo $i $((i))'; echo $i $((i))

--- a math function's float
g() { (( 1.23456 )); }; functions -M g 0 0 g; x='g()'; float x; echo $x $((x)); typeset -F 3 x; echo $x; typeset -F 6 x; echo $x
zmodload zsh/mathfunc; float y='sqrt(2)'; echo $((y*y)); y+='sqrt(2)'; echo $((y))

--- the truth of a float is not its integer part
((0.5)); echo $?; typeset -F 2 z=0.001; ((z)) && echo y; if ((z)); then echo y; fi; z=0; ((z)); echo $?
i=0; while ((2.5-i)); do ((++i == 4)) && break; done; echo $i

--- [[ ]] compares floats as floats
[[ 1.5 -gt 1.2 ]] && echo a; [[ 1.5 -eq 1 ]] || echo b; x=1.7; [[ x -gt 1 ]] && echo c; [[ x -le 1.6 ]] || echo d
[[ 2.0 -eq 2 ]] && echo e; [[ 1.5 -ne 1.25 ]] && echo f; [[ 1.5 -lt 1.75 ]] && echo g; [[ 1.5 -ge 1.5 ]] && echo h

--- += of nothing adds nothing
integer i=3; i+=; echo $i; i+='  '; echo $i; i+=-4; echo $i; float f=1.5; f+=; echo $f

--- typeset -p shows a float that is not a number as arithmetic writes it [divergence: zsh prints nan and inf there, which read back as the variables of those names, 0; lesh's NaN and Inf read back as they are]
float f=1e300; ((f*=1e300)); typeset -p f; ((f=f-f)); typeset -p f
=== expect
typeset -E f=Inf
typeset -E f=NaN
