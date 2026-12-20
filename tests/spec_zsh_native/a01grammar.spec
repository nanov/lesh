# zsh grammar A01grammar.ztst exercises, in the lesh preset, against `zsh -f`:
# try/always, `for` with several names, select, the brace forms of `case` and
# `if`, `;|`, several function names, zsh's case patterns, `&>`, the precommand
# modifiers, and what a parse error costs an `eval` and a dot script.

# --- always -----------------------------------------------------------------------

--- the always list runs after the try list
{ echo try } always { echo always }; echo "st=$?"

--- the status is the try list's
{ false } always { true }; echo "st=$?"

--- TRY_BLOCK_ERROR is 0 after a clean try list and -1 outside
{ : } always { echo "in=$TRY_BLOCK_ERROR" }; echo "out=$TRY_BLOCK_ERROR"

--- break in the try list still runs the always list
for i in 1 2 3; do { echo $i; break } always { echo always $i }; done; echo after

--- an always list inside a function runs before return goes on
f() { { return 3 } always { echo cleanup }; echo not reached }; f; echo "st=$?"

--- an empty try list
{ } always { echo empty try }

# --- for ------------------------------------------------------------------------

--- for with several names takes the words in turn
for k v in a 1 b 2 c; do echo "$k=$v"; done

--- in may be a name
for in in a b; do echo $in; done

--- the arithmetic for takes an empty expression
for (( $(true); ; )) do echo once; break; done

# --- select ---------------------------------------------------------------------

--- select reads a number and sets the name and REPLY
print -l 2 x | { select w in one two three; do echo "$w/$REPLY"; done } 2>/dev/null

--- select with nothing to read ends
select w in a b; do echo never; done </dev/null 2>/dev/null; echo "st=$?"

# --- case -----------------------------------------------------------------------

--- case with braces
case x { x) echo braces ;; }

--- ;| goes on testing the next patterns
case abc in a*) echo a ;| *c) echo c ;| *) echo all ;; esac

--- ;& and ;| mixed
case artichoke in [a]*) echo a ;& [A-Z]*) echo upper-or-a ;| *e*) echo e ;; esac

--- a pattern in parentheses with spaces
case grumph in ( no | (grumph) ) echo nested ;; esac

--- a group inside a pattern
case grumph in gr(u|a)mph) echo group ;; esac

--- an empty alternative
case '' in (spurble|) echo empty ;; esac

--- || between patterns is two separators and an empty alternative
case '' in a||b) echo empty ;; esac; case b in a||b) echo b ;; esac; case x in ||x) echo lead ;; esac

--- a group after a plain first pattern, and a plain list in command mode
case ab in x|a(b|c)) echo later ;; esac; case c in a | b | c ) echo plain ;; esac

--- a group in [[
[[ grumph == (no|(grumph)) ]] && echo cond

# --- if and functions -----------------------------------------------------------

--- if with braces
if { true } { echo yes } else { echo no }

--- short if
if [[ -n x ]] echo short

--- several names define one body
function n1 n2 { echo "body $0" }; n1; n2

--- several names before ()
m1 m2() { echo m }; m1; m2

--- an empty subshell and an empty brace group
( ); echo "st=$?"; { }; echo "st=$?"

# --- redirections ---------------------------------------------------------------

--- &> sends both streams
{ echo out; echo err >&2 } &>/dev/null; echo "st=$?"

--- >& with a file name
{ echo out; echo err >&2 } >&/dev/null; echo done

# --- precommand modifiers -------------------------------------------------------

--- noglob leaves patterns alone
noglob echo /bin/s*

--- noglob before a declaration and after an assignment
noglob export A=/bin/s*; echo "$A"; x=1 noglob echo /bin/s*

--- exec -a names the command
(exec -a /bin/SPLATTER /bin/sh -c 'echo $0')

--- exec -a with no space
(exec -a/bin/SPLOOSH /bin/sh -c 'echo $0')

--- exec -l puts a dash before the name
(exec -l /bin/sh -c 'echo $0')

--- exec -c clears the environment
(export FOO=bar; exec -c /bin/sh -c 'echo x${FOO}x')

--- the - modifier puts a dash before the name
true; - /bin/sh -c 'echo $0'

--- builtin bypasses a function
cd() { echo function cd }; builtin cd /; pwd; unfunction cd

--- builtin refuses a name that is no builtin
{ builtin nosuch; } 2>/dev/null; echo "st=$?"

--- unfunction removes a function and refuses an unknown name
f() { :; }; unfunction f; f 2>/dev/null || echo gone; unfunction f 2>/dev/null; echo "st=$?"

--- command -v names a builtin by its name
command -pv echo; command -pV echo

--- print -u writes to the descriptor
print -u2 hidden 2>/dev/null; print -u1 shown

# --- errors ---------------------------------------------------------------------

--- a parse error in eval fails the eval with 1 and the shell goes on
eval 'if' 2>/dev/null; echo "st=$?"

--- the parse error's words
eval 'if true;
  :
fi' 2>&1; eval '! | cat' 2>&1

--- an unmatched quote
eval "echo 'a" 2>&1

--- a dot script that is missing returns 127
. ./nonexistent_a01 2>/dev/null; echo "st=$?"

--- a dot script with a parse error returns 126
echo '[[' >bad_syntax_a01; . ./bad_syntax_a01 2>/dev/null; echo "st=$?"; rm -f bad_syntax_a01
