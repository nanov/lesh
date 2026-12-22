# Case mapping and POSIX classes beyond ASCII (#397, D07multibyte 137, 150,
# 248): (U) (L) (C), :u :l, typeset -u -l, [[:class:]] and (#i), read from the
# substrate's UnicodeData.txt tables. Against `zsh -f` under a UTF-8 locale.
# Titlecase digraphs (U+01C5) and U+FEFF / U+2061 are left out on purpose:
# macOS libc, which this zsh asks, maps and classes them differently from
# Unicode, and lesh answers Unicode's way.

--- (U) and (L) on Latin-1, Greek, Cyrillic and Greek Extended
x='ténébreux ØLAF encyclopædia Ωμέγα ΣΑΣ привет ЖУК Ἐν ἀρχῇ'
print -r -- ${(U)x}
print -r -- ${(L)x}

--- (U) leaves ß, (L) folds ẞ to ß, and Σ is σ wherever it stands
x='straße ẞ ΣΑΣ ς'
print -r -- ${(U)x} / ${(L)x}

--- dotted and dotless i change length, and the result is still read as text
x='İı'
print -r -- ${(L)x} ${(U)x} ${#${(L)x}} ${#${(U)x}}

--- a mapping that crosses from two bytes to three, and back
x='Ⱥ ⱥ ɐ Ɐ'
print -r -- ${(L)x} / ${(U)x}

--- CJK, marks and symbols are copied as they are
x='漢字 a̐ é ﬁ € ½ «ab»'
print -r -- ${(U)x}
print -r -- ${(L)x}

--- (C) starts a word after any character that is not alnum
desdichado="Je suis le ténébreux, le veuf, l'inconsolé"
print -r -- ${(C)desdichado}
lxiv="l'état c'est moi"
print -r -- ${(C)lxiv}
x='ølaf«ødd»éa 漢x ٣ab éa_b'
print -r -- ${(C)x}

--- (C) on arrays, and (U) then (L) round-trips
array=(ølaf ødd øpened án encyclopædia)
print -r -- ${(C)array}
print -r -- ${(L)${(U)array}}

--- :u and :l modifiers
x='ténébreux Ωμέγα привет'
print -r -- ${x:u} / ${x:l} / $x:u

--- typeset -u and -l
typeset -u up='ténébreux Ωμέγα привет'
typeset -l low='TÉNÉBREUX ΩΜΈΓΑ ПРИВЕТ'
print -r -- $up / $low
up='straße ab é'; print -r -- $up

--- [[:alpha:]], [[:upper:]] and [[:lower:]] on letters of every script
for c in é É ß Ω ω Ж ж 漢 ホ א ก ª ʰ; do
  print -n -- "$c:"
  for k in alpha upper lower alnum; do
    [[ $c = [[:$k:]] ]] && print -n " $k"
  done
  print
done

--- marks, numbers and symbols are not letters
for c in $'́' ¹ ½ Ⅳ ٣ € × © ° 😀; do
  print -n -- "$c:"
  for k in alpha alnum digit xdigit punct graph print; do
    [[ $c = [[:$k:]] ]] && print -n " $k"
  done
  print
done

--- NBSP, U+3000, EM SPACE, ZWSP, SHY, « » ¿ § and EM DASH in space, blank, punct, cntrl, print, graph
n=0
for c in   　   ​ ­ « » ¿ § —; do
  print -n -- "$((++n)):"
  for k in space blank punct cntrl print graph; do
    [[ $c = [[:$k:]] ]] && print -n " $k"
  done
  print
done

--- negated classes take a whole character
x='Ἐν ἀρχῇ ἦν'
print -r -- ${x//[[:alpha:]]/.}
print -r -- ${x//[^[:alpha:]]/_}
print -r -- ${x//[[:upper:]]/U}

--- classes in case and in a glob
case ж in [[:upper:]]) print upper;; [[:lower:]]) print lower;; esac
case Ж in [[:upper:]]) print upper;; [[:lower:]]) print lower;; esac
d=$(mktemp -d); cd $d; touch é É 1 ホ; print -r -- [[:lower:]] [[:upper:]] [[:alpha:]]; cd /; rm -rf $d

--- trims with classes and extendedglob repetition
setopt extendedglob
ioh="Ἐν ἀρχῇ ἦν ὁ λόγος, καὶ θεὸς ἦν ὁ λόγος"
print -r -- ${ioh#[[:alpha:]]##}
print -r -- ${ioh##[[:alpha:]]##}
print -r -- ${ioh%[[:alpha:]]##}
print -r -- ${ioh%%[[:alpha:]]##}

--- (#i) and (#l) fold by the simple case mapping
setopt extendedglob
for p in é É ж Ж ẞ ß i ς σ k; do
  for s in É é Ж ж ß ẞ İ Σ K; do
    [[ $s = (#i)$p ]] && print -n "$s~$p "
  done
done
print
[[ Ж = (#l)ж ]] && print l-yes; [[ ж = (#l)Ж ]] || print l-no
x=ЖжЖ; print -r -- ${x//(#i)ж/x}
