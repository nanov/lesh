# Glob qualifiers that run code or add words, `(#q)` in a condition (#347).

--- e: keeps, renames or multiplies a match
touch a b c; mkdir d; print *(e:'[[ $REPLY == a ]]':) *(.e^'reply=( $REPLY $REPLY )'^:t) *(e:'reply=($REPLY x)':) *(e{'REPLY=x$REPLY'})
reply=(q); REPLY=z; print *(e:'true':) $reply $REPLY; print *(Ne:'reply=()':) x
x='e:[[ $REPLY = a ]]:'; print *($~x) *(e:"[[ \$REPLY = a ]]":) *(e:[[ \$REPLY = a ]]:); false; print *(e:'print -n $? ; true':)

--- + runs a function
touch a b; nt() { [[ $REPLY = b ]] }; print *(+nt) *(^+nt); f() { return 1 }; print *(N+f) x; print *(e:'print $ZSH_EVAL_CONTEXT':)
print *(+nosuch); print x

--- oe and o+ sort by what the code leaves
touch a b c; print *(oe:'[[ $REPLY = b ]] && REPLY=0':) *(Oe:'REPLY=$REPLY':); s() { REPLY=${${REPLY/a/z}} }; print *(o+s)

--- the code may leave the shell
touch a; print *(e:'exit 3':); print next

--- P puts words around a match
touch a b; print -l *(P:one word:P:"another word":) ; print *(^P:x:) *(P:x:^P:y:) *(P:x::u) *(P:x:N)

--- modes, links, owners
touch a b c; chmod 755 a; chmod 600 b; ln c d; print *(f755) - *(f+111) - *(f:u+x:) - *(f:go-r,u+w:) - *(l2) - *(l+1) - *(u$UID) - *(f6?0) - *(f=600)
print *(u:$USERNAME:); print *(f+007N) z; print *(e:true)

--- (#q) globs in a condition
setopt extendedglob; touch ab ac
[[ -n a*(#qN) ]] && print 1; [[ -z z*(#qN) ]] && print 2; [[ -n z*(#qN) ]] || print 3; [[ -f ab(#q.N) ]] && print 4
[[ -n a*(#qN.) && -z q*(#qN) ]] && print 5; if [[ -n $HOME/nosuch*(#qNmh-20) ]]; then print fresh; else print stale; fi
f=ab; [[ $f(#qN) == ab ]] && print y; [[ "a*"(#qN) == 'a*' ]] || print quoted; [[ ab == a(#q)b ]]; [[ -n z*(#q) ]]; print x

--- [[:IDENT:]]
setopt extendedglob; for i in MY_ID A:B é; do [[ $i = [[:IDENT:]]## ]] && print $i; done
