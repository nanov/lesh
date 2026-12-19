# zsh grammar a %prep needs (#347), in the lesh preset, against `zsh -f`:
# the `function` keyword and a sole `}` closing a brace group (E02xtrace), a
# numeric range in `[[` (X04zlehighlight, and is-at-least), a parenthesised
# group inside a word (D02glob, Z03run-help), and a brace group in a
# redirection target (D02glob's `: >glob.tmp/{,{dir1,dir2}/}{a,b,c}`).

# --- function ---------------------------------------------------------------------

--- function name { ... }
function f { echo f "$@"; }; f a; function g() { echo g; }; g; function h () { echo h; }; h

--- the body may span lines
function xtf {
  local dummy
  print "$*"
}
xtf a b

--- function is a reserved word only in command position
echo function

# --- a sole } ---------------------------------------------------------------------

--- a } after a command closes the group
{ echo a; echo b } | cat; f() { echo y }; f

--- inside a function body and around a redirection
fx() { { print inner } 2>>/dev/null }; fx

--- a quoted } is a word
echo "}" \} '}'
