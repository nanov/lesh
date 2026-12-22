# declare -u / -l and [[:class:]] beyond ASCII (#397), against bash 5 under a
# UTF-8 locale. Arabic-Indic digits and U+2028 are left out on purpose: bash
# asks macOS libc, which calls `٣` [:digit:] and U+2028 [:print:]; lesh follows
# zsh and ISO C (digit is 0-9) and calls LINE SEPARATOR no print.

--- declare -u and -l map every character, and leave ß and CJK
declare -u up='ténébreux Ωμέγα привет straße 漢字'
declare -l low='TÉNÉBREUX ΩΜΈΓΑ ПРИВЕТ ẞ İ'
echo "$up / $low"

--- the attribute applies on every later assignment
declare -u up
up='ølaf ödd'; echo "$up"
up+=' éa'; echo "$up"

--- [[ ]] and case with classes on letters of several scripts
for c in é É ß Ω ω Ж ж 漢 ホ ª ½ € § «; do
  line="$c:"
  for k in alpha upper lower alnum punct graph; do
    [[ $c == [[:$k:]] ]] && line="$line $k"
  done
  echo "$line"
done
case Ж in [[:lower:]]) echo lower;; [[:upper:]]) echo upper;; esac

--- negated classes and trims take whole characters
x='Ἐν ἀρχῇ ἦν'
echo "${x//[[:alpha:]]/.}"
echo "${x//[![:alpha:]]/_}"
echo "${x#[[:upper:]]}" "${x%[[:lower:]]}"
