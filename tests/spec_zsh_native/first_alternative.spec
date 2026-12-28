# ${x##(a|ab)}, ${x//(a|ab)/r}: the first alternative that matches (#347).

--- a trim
v=abab; print ${v#(a|ab)} ${v##(a|ab)} ${v#(ab|a)} ${v##(ab|a)}
print ${v%(b|ab)} ${v%%(b|ab)} ${v%(ab|b)} ${v%%(ab|b)}
v=abcabc; print ${v##(a|(ab|abc))} ${v##((ab|a)c|a)} ${v##(a|ab)c} ${v##(a|ab)*c} ${v##(a|ab)?}
v=éaé; print ${v##(é|éa)} ${v##(éa|é)} ${v//(é|éa)/x}
v=foo.tar.gz; print ${v%%.(tar|tar.gz)} ${v##(foo|foo.tar)}

--- a substitution
v=abab; print ${v/(a|ab)/x} ${v//(a|ab)/x} ${v//(ab|a)/x} ${v/#(a|ab)/x} ${v/%(b|ab)/x}
print ${v:/(a|abab)/x} ${v/#%(a|abab)/x} ${v//(|a)/x} ${v//(a|)/x}
p='(a|ab)'; print ${v##$~p} ${v//$~p/x}; a=(abab ab); print ${a##(a|ab)} ${a//(a|ab)/x}

--- the match flags
v=xabab; print ${(S)v#(ab|a)} ${(S)v##(a|ab)} ${(S)v##(ab|a)} ${(S)v%(ab|a)} ${(S)v%%(a|ab)} ${(S)v//(ab|a)/-}
v=abab; print ${(M)v##(a|ab)} ${(BEN)v##(a|ab)} ${(SBEN)v##(b|ba)} ${(I:2:)v//(a|ab)/x}

--- extendedglob and kshglob
setopt extendedglob; v=aabab; print ${v##(a|ab)#} ${v##(ab|a)#} ${v//(a|ab)#/x} ${v#(a|ab)##}
v=aab; print "[${v##a#(ab)#}] [${v##a##(|b)}] [${v##a##(b|)}] [${v##(a|a#b)}]"
v=abab; print ${v//(#m)(a|ab)/<$MATCH>} ${v//(#b)(a|ab)(b|)/<$match[1],$match[2]>} ${v//(#i)(A|AB)/x} ${v//(a|ab)(#c1,2)/x}
setopt kshglob; print ${v##@(a|ab)} ${v//@(a|ab)/x} ${v##+(a|ab)} ${v##?(ab|a)}

--- a whole match and a subscript try every alternative
[[ ab = (a|ab) ]] && [[ abb = (a|ab)b ]] && print yes
v=xabab; print $v[1,(r)(a|ab)] $v[1,(R)(a|ab)]

--- an exclusion after alternatives [divergence: zsh gives up when the first alternative that matches is excluded, so that (a|ab)~a does not match ab and (ab|a)~a does]
setopt extendedglob; [[ ab == (a|ab)~a ]]; echo $?; [[ ab == (ab|a)~a ]]; echo $?; [[ a == (a|ab)~a ]]; echo $?
=== expect
0
0
1
