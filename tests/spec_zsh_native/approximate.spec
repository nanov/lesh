# zsh's approximate matching, `(#aN)` (#347), in the lesh preset against `zsh -f`:
# up to N characters changed, swapped with the next, missing or too many.

--- one error of each kind
setopt extendedglob; for x in readme redame rdame reedme readm readmes xeadme eadme rxadmx; do [[ $x == (#a1)readme ]]; echo "$x $?"; done

--- the count is the pattern's
setopt extendedglob; for n in 0 1 2 3 4; do for x in abcd dcba abdc xyz '' abxxcd; do [[ $x == (#a$n)abcd ]]; echo "$n<$x> $?"; done; done

--- only written characters may be wrong or missing
setopt extendedglob; for x in a ab abc abcd abcde; do [[ $x == (#a1)??? ]]; echo "$x $?"; done; for x in ax cx x acx axx xa; do [[ $x == (#a1)[ab]x ]]; echo "$x $?"; done; for x in x3y x7y xy xx3y x33y x3yy; do [[ $x == (#a1)x<1-5>y ]]; echo "$x $?"; done

--- it may change within the pattern and ends with a group
setopt extendedglob; for x in catdogfox catdofox catdogfo catdogdox ctadogfox xcatdogfox; do [[ $x == (#a1)cat((#a0)dog)fox ]]; echo -n $?; [[ $x == (#a1)cat(#a0)dog(#a1)fox ]]; echo $?; done; for x in abc abcx abd; do [[ $x == ((#a1)abc) ]]; echo $?; done

--- each top-level alternative starts without, and an exclusion is exact
setopt extendedglob; for x in abc abd xyz xyw; do [[ $x == (#a1)abc|xyz ]]; echo -n $?; [[ $x == (#a1)(abc|xyz) ]]; echo $?; done; for x in README READ.ME READ_ME REDAME; do [[ $x == (#a1)README~READ_ME ]]; echo -n $?; [[ $x == (#a1)README~(#a1)READ_ME ]]; echo $?; done; [[ abc == (#a1)^abc ]]; echo $?

--- repeats
setopt extendedglob; for x in aabc bc aaxbc aac abx xbc; do [[ $x == (#a1)a#bc ]]; echo -n $?; done; echo; for x in ababc c ac axc abab abacc abbac; do [[ $x == (#a1)(ab)#c ]]; echo -n $?; done

--- it stands with the case flags and what a group captures
setopt extendedglob; [[ readmee == (#ia1)README ]]; echo $?; [[ xabxc == (#a1)(#b)x(ab)(c) ]]; echo $match; [[ xaybzc == (#ba2)(x)(a*)(b*)(c) ]]; print -rl -- "$match[@]"

--- the trims and the replacements take the first match, the short ones the shortest
setopt extendedglob; for p in '(#a1)abc' '(#a2)abc'; do for x in abcabd abdabc xabcx acbabc aabbcc ''; do print -r -- "$p <$x>: <${x#${~p}}> <${x##${~p}}> <${x%${~p}}> <${x%%${~p}}> <${x/${~p}/_}> <${x//${~p}/_}> <${x/#${~p}/_}> <${x/%${~p}/_}> <${(S)x#${~p}}> <${(S)x##${~p}}>"; done; done

--- arrays, case and subscripts
setopt extendedglob; a=(xabc yabd z); print ${a[(r)(#a1)yabc]} ${(M)a:#(#a1)xabd} ${a[(i)(#a1)q]}; case abd in (#a1)abc) echo y;; esac

--- files, the errors counted over the whole path
setopt extendedglob; d=$(mktemp -d); cd $d; mkdir -p foo/bar; touch readme redame xx; echo (#a1)readme; for p in '(#a1)foo/bar' '(#a1)foo/bax' '(#a1)fop/bar' '(#a1)fop/bax' '(#a2)fop/bax' '(#a1)*/bax' '(#a1)fop/(#a0)bar' '(#a1)foo/(#a0)bax' 'f(#a1)oo/bax' '(f(#a1)oox)/bar' '(f(#a1)oox)/ba'; do echo "$p: "${~p}(N); done; cd /; rm -rf $d

--- a number is asked for, and at most 254
setopt extendedglob; ( [[ a == (#a)a ]] ); echo $?; ( [[ a == (#a255)a ]] ); echo $?; [[ a == (#a254)b ]]; echo $?

--- the last character of a piece may be missing before another [divergence: zsh answers 1 for the first two and 0 for the third, although its manual has a character missing from the string as an error like the others]
setopt extendedglob; [[ abd == (#a1)ab(c)d ]]; echo $?; [[ abd == ((#a1)abc)d ]]; echo $?; [[ abd == (#a1)abc[d] ]]; echo $?
=== expect
0
0
0

--- a leading dot is matched by a dot alone [divergence: zsh's manual says so too, and zsh gives .abc for the pattern]
setopt extendedglob; d=$(mktemp -d); cd $d; touch .abc abc; echo (#a1)abc; cd /; rm -rf $d
=== expect
abc

--- errors inside a repeated character
setopt extendedglob
for s in aXab aXaab aXb Xaab aabX aaa aXXab; do
  for p in '(#a1)a#b' '(#a1)a##b' '(#a1)[a]#b' '(#a1)(a)#b' '(#a1)a(#c2)b'; do
    [[ $s = $~p ]]
    print -n $?
  done
  print
done
[[ aabaXaaabY = (#a1)(a#b)(a#b)Y ]]
echo $?
