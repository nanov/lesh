# zsh's extended patterns (extendedglob, kshglob) in the matcher: [[ = ]],
# case, the trims and ${x/pat/rep}, against `zsh -f`.

--- off, the operators are literal
for p in 'a#' '?~b' '^aa'; do for s in a aa b 'a#' '?~b' '^aa'; do
  [[ $s = ${~p} ]] && echo "$s $p"; done; done

--- on, they are operators
setopt extendedglob
for p in 'a#' '?~b' '^aa' 'a##' '(ab)#' '*~*.o'; do for s in '' a aa b ab abab x.o x.c; do
  [[ $s = ${~p} ]] && echo "$s $p"; done; done

--- repetition and alternation
setopt extendedglob
[[ fofo = (fo#)# ]] && echo 1
[[ foooofof = (fo##)# ]] || echo 2
[[ abcd = (ab|ab#)c#d ]] && echo 3
[[ ofoooxoofxoofoooxoofxofo = ((ofo#x)#o)# ]] || echo 4

--- negation takes the rest of the branch
setopt extendedglob
[[ axc = a^b* ]] && echo 1
[[ abc = a^b* ]] || echo 2
[[ foo = (^foo)# ]] && echo 3
[[ foob = (^foo)b* ]] || echo 4
[[ foobb = (^foo)b* ]] && echo 5

--- exclusion
setopt extendedglob
[[ foo.c = *.c~boo* ]] && echo 1
[[ foo.c = *.c~boo*~foo* ]] || echo 2
[[ moo.cow = (*~*.*).(*~*.*) ]] && echo 3
[[ foo~ = foo~ ]] && echo 4

--- case-insensitive flags
setopt extendedglob
[[ fooxx = (#i)FOOXX ]] && echo 1
[[ fooxx = (#l)FOOXX ]] || echo 2
[[ FOOXX = (#l)fooxx ]] && echo 3
[[ fooXx = (#i)FOO(#I)X(#i)X ]] && echo 4
[[ fooGRUD = (#i)(bar|(#I)foo|(#i)rod)grud ]] && echo 5
[[ FOOGRUD = (#i)(bar|(#I)foo|(#i)rod)grud ]] || echo 6

--- start and end anchors
setopt extendedglob
for s in test test/path path/test atest testy path/atest/ohyes; do
  [[ $s = *((#s)|/)test((#e)|/)* ]] && echo "$s yes" || echo "$s no"; done

--- counted repetition
setopt extendedglob
[[ XabcdabcY = X(ab|c|d)(#c5)Y ]] && echo 1
[[ XabcdabcY = X(ab|c|d)(#c6,)Y ]] || echo 2
[[ froofroo = (fro(#c2))(#c2) ]] && echo 3
[[ test.bash = *.?(#c1,2)sh ]] && echo 4
a=1_2_3_4_5_6
print ${a#(*_)(#c2)} ${a#(*_)(#c5)} ${a#(*_)(#c7)}

--- numeric ranges
setopt extendedglob
[[ 633 = <1-1000>33 ]] && echo 1
[[ 633 = <->33 ]] && echo 2
[[ 12345678901234567890123foo = <42->foo ]] && echo 3

--- a misplaced or unknown flag is a bad pattern
setopt extendedglob
[[ foo = (#c0)foo ]]

--- backreferences from a trim
setopt extendedglob
string='look for a match in here'
[[ ${string%%(#b)(match)*} = "look for a " ]] && print $match[1] $mbegin[1] $mend[1]
print $#match $#mbegin $#mend

--- the whole match from a substring trim
setopt extendedglob
string='and look for a MATCH in here'
[[ ${(S)string%%(#m)M*H} = "and look for a  in here" ]] && print $MATCH $MBEGIN $MEND

--- the replacement is expanded per match
setopt extendedglob
string='this is a string'
print ${string//(#m)s/$MATCH $MBEGIN $MEND}
file=aleftkept
print ${file//(#b)(*)left/${match/a/andsome}}
print ${${~:-*}//(#m)*/$MATCH=$MATCH}

--- backreferences from [[ = ]]
setopt extendedglob
[[ "ce fichier n'existe pas" = (#b)ce\ (f[^ ]#)\ *s(#q./) ]] && print $match[1]

--- the trims with a repeated character
setopt extendedglob
foo=pws; print ${foo%s#} ${foo%%s#}
foo="this string has a : colon in it"; print ${foo%% #:*}

--- the match flags with an extended pattern
setopt extendedglob
string="where is the white windmill, whispered walter wisely"
print ${(SI:1:)string##w[^[:space:]]# }
print ${(SI:1+1:)string##w[^[:space:]]# }
print ${(MSI:1:)string##w[^[:space:]]# }
print ${(R)string//w[a-z]# #}

--- case with extended patterns
setopt extendedglob
for f in a.c a.h b.o; do case $f in (^*.h~b*) echo "$f in";; (*) echo "$f out";; esac; done

--- a group in a substitution
x=abcabc; print ${x/(b|c)/X} ${x//(b|c)/X}

--- quoted operators are data
setopt extendedglob
[[ 'a#' = "a#" ]] && echo 1
[[ '^a' = '^a' ]] && echo 2
[[ 'a~b' = a'~'b ]] && echo 3
[[ 'a(b' = a"("b ]] && echo 4

--- kshglob
setopt kshglob
[[ fofo = *(f*(o)) ]] && echo 1
[[ foooofof = *(f+(o)) ]] || echo 2
[[ abcd = ?@(a|b)*@(c)d ]] && echo 3
[[ foo = !(foo)* ]] && echo 4
[[ foob = !(foo)b* ]] || echo 5
[[ +fours = +* ]] && echo 6

--- a case flag holds for the later parts of a path (#486)
setopt extendedglob; print -l (#i)/USR/BIN/AWK (#i)/U*/(#I)bin /(#i)USR/BIN (#i)/USR/**/AWK(N)
print -l /usr/(#i)BIN/AWK (#l)/USR/usr(N) end
