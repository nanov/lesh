# bsdecho off (#341) - the lesh preset, what a plain lesh starts in - against
# `zsh -f`: echo reads backslash escapes unless -E came without -e. Its
# options are -n, -e and -E, clustered, in a word made only of those letters;
# a lone `-` ends them and is consumed, and any other word, `--` included, is
# printed. The escapes are zsh's echo set, not print's: an unknown one keeps
# its backslash and octal needs a leading `\0`. With bsdecho on - the sh and
# bash presets - echo is POSIX's, as tests/spec asserts; lesh keeps dash's
# grammar there, where zsh's echo would still take -e and -E.

--- escapes are read by default
echo 'a\nb'; echo 'tab\there'; x='c\nd'; echo $x; echo "$x"
echo 'a\cb' q; echo z

--- -E turns them off, -e wins over it
echo -E 'a\nb'; echo -eE 'a\nb'; echo -Ee 'a\nb'; echo -E -e 'a\nb'; echo -e -E 'a\nb'

--- the option grammar
echo -n x; echo; echo -nn y; echo; echo -ne 'a\n' -n
echo -- 'a\n'; echo - -n; echo -n -; echo -; echo -x a; echo -nx a; echo -enx 'b\n'
echo -1 a; echo +n x; echo '' -n; echo -n- x

--- octal, hex and unicode escapes
echo 'a\0101b' | od -An -c; echo 'a\01010' | od -An -c; echo 'a\101b'
echo 'ab\0' | od -An -c; echo 'a\08b' | od -An -c; echo 'a\0377b' | od -An -c
echo 'a\x41\x4g\x' | od -An -c; echo 'é\U0001F600'; echo '\u12' | od -An -c

--- unknown escapes keep their backslash
echo 'a\\b' 'x\qy' '\d' '\%' 'tail\'; echo '\M-a\C-a\E\^a\1b'
echo '\a\b\f\r\v\e' | od -An -c

--- setopt bsdecho stops escapes, unsetopt brings them back
setopt bsdecho; echo 'a\nb'; echo 'c\td'; unsetopt bsdecho; echo 'e\nf'
