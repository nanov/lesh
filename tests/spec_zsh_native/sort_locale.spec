# `${(o)...}`, `${(ok)...}` and `print -o` sort by the locale, as zsh's do
# (#486): LC_ALL, then LC_COLLATE, then LANG, read when the sort runs.

--- letters of both cases stand together
LC_ALL=en_US.UTF-8; x=(b B a _ A é f); print -r -- ${(o)x} / ${(O)x} / ${(oi)x} / ${(Oi)x}

--- the keys of a hash
LC_ALL=en_US.UTF-8; typeset -A h; h=(b 1 B 2 a 3 _ 4 A 5); print -r -- ${(ok)h}; print -rl -- F\ ${(ok)^h}

--- numbers first, the locale where they do not decide
LC_ALL=en_US.UTF-8; x=(a10 a9 B2 b1 A1 a09 a9b); print -r -- ${(on)x} / ${(oin)x} / ${(On)x}; x=(-3 5 -10 2 a-5 a-3); print -r -- ${(o-)x} / ${(n)x}

--- punctuation
LC_ALL=en_US.UTF-8; x=(a-b ab a_b a.b aB 'a b' b_1 b1 B-1 _x x x1 X .a 'a z' az); print -rl -- ${(o)x}

--- C is byte order, also for one function
LC_ALL=C; x=(B a C b); print -r -- ${(o)x}; LC_ALL=en_US.UTF-8; print -r -- ${(o)x}; f() { local LC_ALL=C; print -r -- ${(o)x}; }; f; print -r -- ${(o)x}

--- LC_COLLATE comes before LANG
unset LC_ALL; LANG=en_US.UTF-8; x=(B a C b); print -r -- ${(o)x}; LC_COLLATE=C; print -r -- ${(o)x}

--- print -o, -O and -i
LC_ALL=en_US.UTF-8; x=(B a C b); print -ro -- $x; print -rO -- $x; print -rio -- $x

--- equal numbers written differently go by the words
LC_ALL=C; x=(000 0 00 0-0 01 1 001 0x 00x a00 a0 a01b a1a 0b 00a); print -r -- ${(n)x} / ${(On)x} / ${(in)x} / ${(o-)x}; x=(-01 -1 -001 1 01 -0 0 -00); print -r -- ${(n)x} / ${(o-)x} / ${(O-)x}
