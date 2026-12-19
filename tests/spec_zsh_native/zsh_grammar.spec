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

# --- <N-M> in [[ ---------------------------------------------------------------------

--- a numeric range matches a run of digits
[[ 12 == <-> ]] && echo a; [[ x12 == <-> ]] || echo b; [[ '' == <-> ]] || echo c

--- with bounds
[[ 5 == <1-9> ]] && echo a; [[ 15 == <1-9> ]] || echo b; [[ 15 == <10-> ]] && echo c
[[ 3 == <-3> ]] && echo d; [[ 4 == <-3> ]] || echo e

--- with text around it
[[ 12abc == <->* ]] && echo a; [[ a1b == a<0-1>b ]] && echo b; [[ v10.2 == v<->.<-> ]] && echo c

--- a quoted range is text
[[ 12 == "<->" ]] || echo quoted; [[ '<->' == "<->" ]] && echo same

--- after != too
part=7; [[ $part != <-> ]] || echo number

# --- a group inside a word ----------------------------------------------------------

--- a word with a group parses
r() { print glob.tmp/**/*~(.)# ; }; echo parsed

--- an array assignment and a definition are not groups
a=(x y); echo $a[2]; a+=(z); echo $#a; f(){ echo def; }; f

# --- a brace group in a redirection target ------------------------------------------

--- each target is created [xfail: multios is refused until its writer exists (#353)]
d=$(mktemp -d); mkdir $d/dir1 $d/dir2; : >$d/{,{dir1,dir2}/}{a,b,c}
(cd $d && ls . dir1 dir2); rm -r $d

--- the output goes to every target [xfail: multios is refused until its writer exists (#353)]
d=$(mktemp -d); echo hi >$d/{r1,r2}; cat $d/r2; ls $d; rm -r $d
