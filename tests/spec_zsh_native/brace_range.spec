# zsh's brace ranges over any character, and the padding of a step (#347).

--- characters between any two
print {Z..a} {a..e} {e..a} {a..z..5}
print {^..a} left{[..]}right {!..%} {\!..\%} {A..C}{1..2}
print {1..2..3..4} {a..} {..b} {aa..b} {é..ë} "{a..b}" {'a'..c}

--- the first padded number of the three sets the width
print X{4..-4..02}Y X{01..5..2}Y X{1..5..02}Y X{-01..3}Y X{3..-01}Y X{1..003}Y X{10..1..-3}Y X{1..10..-3}Y {5..1..2}

--- zeros wider than any number
print -r -- {00000000000000000000000000000000000000000008..10} {-000000000000000000000000000000000000001..1}

--- words with nothing left to expand, and words with something
v=x; cd /
print -rl -- a{1..3}b a.b-{x,y}_/c {a,b}{1..2} {a,}{,b} $v{1,2} {1,2}$v '{1,2}'{3,4} \~{a,b} {~,/}/ \\{1,2} {1..2}{,} {a:b,c=d} x{=ls,b} {tm*,b}(N)
