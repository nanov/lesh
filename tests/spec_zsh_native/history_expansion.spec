# zsh's history expansion, in an interactive shell without the line editor
# (#347). Each case is some sessions, their standard output and the lines
# they report, run with nothing in the prompt.

--- events, and what is no event 1
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo one two three
echo a !! b
__
t <<'__'
echo one two
echo "x!$"
__
t <<'__'
echo q
echo \!x '!x' $'a!x\'!b'
__
t <<'__'
echo q
echo "a\!b"
__
t <<'__'
echo z
echo a !=x !(x)
__
t <<'__'
cat <<'E'
#!/bin/sh a!b
E
echo two
cat <<E
<!DOCTYPE>
E
__
t <<'__'
echo $((1!=2)) ; echo x
__
t <<'__'
echo 'a
!b'
__

--- events, and what is no event 2
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo q
echo `echo '!b'`
__
t <<'__'
echo q
echo $(echo '!c')
__
t <<'__'
echo q
echo "$(echo '!e')"
__
t <<'__'
setopt interactivecomments
echo hi # !zz
__
t <<'__'
echo a b
echo !!0 !!- !!2
__
t <<'__'
echo a
!!;echo y
__
t <<'__'
echo x!
echo x! y !
__
t <<'__'
echo ABC D
echo !?ABC
__

--- events, and what is no event 3
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo ABC D
echo !?ABC?-$
__
t <<'__'
echo ABC
FOO=!$ ; echo $FOO !'x'
__
t <<'__'
echo z
alias g=echo
g !!
__
t <<'__'
echo a!=b
__
t <<'__'
setopt nobanghist
echo a
echo !!
__
t <<'__'
echo a
if true; then echo !!
echo b
fi
echo c
!if
__
t <<'__'
echo a
f() { echo in !$; }
f
__
t <<'__'
echo a
eval 'echo !!'
__

--- events, and what is no event 4
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo a
echo b
fc -l
__
t <<'__'
echo a
echo $history[1] $HISTCMD
__
t <<'__'
echo one
   echo two
!!
__
t <<'__'
echo a > /dev/null
echo b !!
__
t <<'__'
echo
echo a!!*b
__
t <<'__'
echo
echo a!^b
__
t <<'__'
echo a
trap 'echo bye' EXIT
echo !$
__
t <<'__'
echo a
cat <<E | tr a b
x!!y
E
__

--- events, and what is no event 5
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo a
for i in 1 2; do
echo $i !!
done
__
t <<'__'
echo a
echo "$(echo "!!")"
__
t <<'__'
echo a
echo "x`echo !!`"
__
t <<'__'
echo a
echo {1..2}!$
__
t <<'__'
echo a
(( 1 != 2 )) && echo !$
__
t <<'__'
echo a; exit 3
echo !!
__
t <<'__'
echo a
echo !!! !!!!
__
t <<'__'
echo a
x=(1 2 !$); echo $x
__

--- events, and what is no event 6
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo a
!echo b
!! c
__
t <<'__'
echo abc
!?bc?
!?bc? d
__
t <<'__'
echo ls
ls!$ 2>/dev/null || echo no
__
t <<'__'
echo a
alias w='echo !!'
w
__

--- what cannot be found is an error and nothing runs 1
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo q
echo !nosuch
echo after $?
__
t <<'__'
false
echo !nosuch
echo after $?
__
t <<'__'
echo a
echo b
echo !99
__
t <<'__'
echo ABC
echo !!:c
__
t <<'__'
echo ABC
echo !!:z
__
t <<'__'
echo ABC
echo !!:gx
__
t <<'__'
echo ABC
echo !!:s/nope/x/
__
t <<'__'
echo a b
echo !-0
__

--- what cannot be found is an error and nothing runs 2
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo a b
echo !-99
__
t <<'__'
echo a
echo !&
__
t <<'__'
echo a
echo !|
__
t <<'__'
echo a
echo !%
__
t <<'__'
echo x y z
echo !!:2-9
__
t <<'__'
echo x y z
echo !!:3-1
__
t <<'__'
echo a b
^z^c
__

--- words and modifiers 1
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo one two three
echo !?two?% !?two?:$ !#:1
__
t <<'__'
echo a b
echo !{ech}x !-1:0
__
t <<'__'
echo /a/b.c /d/e.f
echo !$:h !$:t:r !!:$:e
__
t <<'__'
echo a b c d
echo !^ !:2 !:1-2 !:- !:* !*
__
t <<'__'
echo eb eb
echo !!:s/b/X/:& !!:gs/e/Y/ !:gs/b/c/
__
t <<'__'
echo eb eb
echo !!:gs/e/Y !!
__
t <<'__'
echo eb eb
echo !!:p
!!
__
t <<'__'
echo z
!e:p
!!
echo $(echo !!) `echo !$`
__

--- words and modifiers 2
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo q; echo r | cat; echo s
echo !:1 !:3 !:$ !:4*
__
t <<'__'
echo it "a 'b' !#:0" x
__
t <<'__'
echo a "b c" 'd e' f\ g
echo !!:q
__
t <<'__'
echo a "b c" 'd e' f\ g
echo !!:x
__
t <<'__'
echo a "b c" 'd e' f\ g
print -r - !!:Q
__
t <<'__'
echo a "b c" 'd e' f\ g
print -r - !-1:3:Q !-1:2:q
__
t <<'__'
echo /usr/../usr/bin !#:1:a !#:1:A !#:1:P
__
t <<'__'
echo ABC
echo !$:l !$:l:u
__

--- words and modifiers 3
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo ABC
echo !!:0:c
__
t <<'__'
echo a/b/c
echo !$:s/a\/b/-&\&-/ !!:$:s,/,-, !!:$:gs,/,-
__
t <<'__'
echo a b
echo !-1:1-
__
t <<'__'
echo
echo !* !!* ; echo !!:*
__
t <<'__'
echo ABC D
echo !?ABC?:% !%
__
t <<'__'
echo ABC D
echo !ec$ !ech:$ !ec:1
__
t <<'__'
echo a
echo !!:s/a/b/ !!:&:p
__
t <<'__'
echo
echo a!:*b
__

--- words and modifiers 4
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo
echo a!!:*b
__
t <<'__'
echo z
!e:p
!!
echo $(echo !!) `echo !$`
__
t <<'__'
echo a
echo b
echo !2:1 !1
__
t <<'__'
echo a
echo ${x:-!!}
__
t <<'__'
echo 'a b' "c d"
echo !:1 !$
__
t <<'__'
echo a;echo b
echo !:2 !:3
__
t <<'__'
echo a && echo b
!!:s/a/c/:gs/b/d/
__
t <<'__'
echo a
echo !1:0 !1:0-1 !1^ !1$ !1*
__

--- quick substitution 1
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
[[ ! a = b ]] && echo ok; [[ a != b ]] && echo ok2
^ok2^OK
__
t <<'__'
echo q; echo q
^q^Q^:G
^Q^&&^
^
__
t <<'__'
echo a b
 ^a^c
__
t <<'__'
echo a b
^a
__
t <<'__'
echo a b
^a^c^ d
__
t <<'__'
echo a b
^a^c^:p
__
t <<'__'
echo q; echo q
^q^Q^:G
^Q^&&^
^
__

--- modifiers that fail, and a word that is not there
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo abc
echo !$:h
echo !!:$:t
echo !$:r !$:e
echo $?
__
t <<'__'
echo ABC D
echo !?ABC?:%
echo !ec:%
__
t <<'__'
echo a b !#:1 !#:2* !:1
echo x=!#:0 "c d!#:1" e\ f!#:1
echo a !#:1-2= !:2*=
__

--- a nested quote is one word
print -rl -- ${(z)${:-'"$(p "a b")" "`p "c d"`" "${x:-"e f"}" g'}}

--- histchars
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
echo one two
histchars=@+
echo !! @$
+two+six
echo $histchars $HISTCHARS
unset histchars
echo x !$
__
t <<'__'
echo one two
HISTCHARS=
echo !! !$
^one^two
__
print -r - $histchars $HISTCHARS ${(t)histchars}

--- nothing but a typed line is expanded
print -r - 'echo script !! a!b' > s.sh; . ./s.sh; $TESTEE -f ./s.sh; $TESTEE -fc 'echo c !! a!b'; eval 'echo eval !! !$'
setopt banghist; echo on !! !$; [[ -o banghist ]] && echo yes

--- how a listing quotes the !
x='a!b'; print -r - ${(q)x} ${(qq)x} ${(q+)x}; typeset -p x; alias z='p !x'; alias z
unsetopt banghist; print -r - ${(q)x} ${(q+)x}; typeset -p x; alias z

--- the ! of $! is the parameter's [divergence: zsh looks for an event named `)` or `|cat` and refuses the line; nobody means one there (#513)]
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
print -r - $(print a$!) $!. "$!" "$!," $!- $!/x $!"y"
print -r - $!|cat
print -r - $!>/dev/null&&print b
x=($!); print $#x $!,!$
__
=== expect
a0 0. 0 0, 0- 0/x 0y
0
b
x=($!); print $#x $!,b
1 0,b
--

--- $! in front of an event's name is still one
t() { PS1= PS2= PROMPT_EOL_MARK= HISTFILE= $TESTEE -fis 2>&1 | tr -d '\r' | sed -E 's/^ *//; /^$/d; s/^[^ ]*(zsh|lesh):/X:/'; echo "--"; }
t <<'__'
x=5
print -r - $!!
print -r - $!pr
print -r - $!-2 $!{x} $!:0
: $!$
print -r - \$!)
print -r - $!nosuch
__
