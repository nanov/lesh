# Brace expansion (#283) against zsh. It is on in every preset but sh, whose
# `ignorebraces` turns it off (#329); this corpus runs neither shell as sh.

--- integer and letter ranges, lists, prefixes and suffixes
echo {1..3} {3..1} {1..5..2} {01..03} {a..c} {a,b}x pre{1,2}post

--- more ranges: negatives, steps, a reversed step, zero padding
echo {-2..2} {2..-2} {1..10..3} {10..1..3} {1..3..-1} {1..1} {001..3} {1..003}

--- a range endpoint is expanded first
n=3; echo {1..$n} {$n..1} {1..$((n+1))}
echo {1.."$n"} {1..${n}} {$(echo 1)..2}

--- an endpoint's side effect happens once
i=0; echo {1..$((i+=2))} $i

--- a range over an array's length
f=(a b c); echo {1..$#f}x; for i in {1..$#f}; do echo $i $f[i]; done

--- an empty array still makes a range of one and zero
f=(); for i in {1..$#f}; do echo "i=$i"; done

--- these are not ranges
echo {+1..3} {1...3} {1.5..3} {a..e..2} {a} {}

--- lists nest, take empty alternatives, and respect quoting
echo {a,b}{1..2} {{a,b},c} a{,b} {a,b\,c} {a,"b c",d}

--- an empty alternative is an empty word
n(){ echo "argc=$#"; }; n {a,"",b}; n {a,}

--- braces from a value are never structure
a="{1..3}"; echo $a; b="a,b"; echo {$b,c}

--- quoted braces, an assignment, a case pattern and a here-document are not expanded
echo "{1..3}"; x={a,b}; echo "$x"
case a in {a,b}) echo m;; *) echo nm;; esac
cat <<EOF
{a,b}
EOF

--- a brace that opens no group is text, and a later one may still be a group
echo {a}{b,c}

--- an escaped or quoted brace opens no group [divergence: zsh reports a parse error at the closing brace that is left; lesh prints the word, as bash does]
echo \{a,b} '{'a,b}
=== expect
{a,b} {a,b}

--- an array literal is brace-expanded
g=({1..3} x{a,b}); echo ${#g} $g

--- a grouping brace is still a keyword
{ echo grouped; }

--- a prefix is expanded once per alternative [divergence: zsh expands the word once and runs the substitution once; lesh, like bash, expands each generated word, so it runs twice. Accepted by the owner (#283)]
echo $(echo run >&2){a,b}
=== expect [stderr]
a b

--- a range too far apart for one word list is refused [divergence: zsh makes all two million words; lesh caps one word at 2^20 and stops]
echo {1..2000000} >/dev/null
echo not reached
=== expect [status: 2] [stderr]

--- an open-ended range is text [divergence: zsh drops the braces of {1..} and {1..3..0}; lesh keeps them, as bash does]
echo {1..} {1..3..0}
=== expect
{1..} {1..3..0}

--- a range of a digit and a letter is text [divergence: zsh walks the bytes between them; lesh keeps the word as written, as bash does]
echo {1..a}
=== expect
{1..a}
