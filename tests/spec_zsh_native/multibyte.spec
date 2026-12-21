# Multibyte text where zsh counts characters (#395, D07multibyte): read's
# delimiter, IFS, -A, -k and -q; padding fills and flag and modifier
# delimiters; printf widths; tab stops of wide characters; (q) of a byte that
# is no character. Against `zsh -f`.

--- read -d takes a multibyte delimiter whole
printf 'first£second£' | { read -d £ one; read -d £ two; print -r -- $one $two; }

--- read -A splits on a multibyte IFS
printf 'dominus«illuminatio«mea»ignored' | { IFS=«; read -d » -A array; print -rl -- $array; print $#array; }

--- read -k counts characters, -q answers y or n
printf "«»ig" | { read -k2 -u0 two; print -r -- $two; read -k -u0 rest; print -r -- $rest; }
printf '«' | { read -q -u0 mb; print $? $mb; }
printf 'Y' | { read -q -u0; print $? $REPLY; }

--- padding with multibyte fills
foo=(κατέβην χθὲς εἰς Πειραιᾶ)
print ${(l.3..¥.r.3..£.)foo}
print ${(l.4..¥..«.r.4..£..».)foo}
print ${(l.4..¥..Σωκράτης.r.4..£..Γλαύκωνος.)foo}

--- multibyte delimiters in flags and modifiers
foo=bar; print ${(r£5££X£)foo} ${(l«10««Y««HI«)foo}
foo=picobarn; print ${foo:s£bar£rod£:s¥rod¥stick¥}

--- printf widths and precisions count characters
printf '%4.3s|%5s|%-3s|\n' főobar fő é

--- print -X steps over a wide character by its columns
print -X8 -r -- $'one\tＺＳＨ\tthree\nfour\tfive\tsix'

--- (q) spells a byte that starts no character as $'\NNN'
foo=$'X\xc0Y\x07Z\x7fTé'; print -r ${(q)foo}

--- printf %q prints nothing for a missing argument
printf '%q%q|\n' 你你

--- #name of a byte that starts no character is the byte
x=$'\xc5'; print $(( #x ))

--- a cdpath entry of . changes directory silently
d=$(mktemp -d); cd $d; mkdir ホ; cdpath=(.); cd ホ; print -r -- ${PWD:t}; cd /; rm -rf $d
