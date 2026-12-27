# zsh's redirections beyond POSIX's (#379, ztst A04redirect), in the lesh
# preset, against `zsh -f`: the clobbering and both-descriptor spellings,
# `{name}` descriptors, clobberempty, $NULLCMD and $READNULLCMD, a builtin
# writing to a closed descriptor, the status of a failed redirection and
# what a failed redirection on a special builtin does without posixbuiltins.
#
# Each case works in a fresh directory, so the names it prints are its own.
# Not here: the sh and bash presets, which keep POSIX's spellings and status;
# spec_dash and spec_bash run those.

# --- spellings ---------------------------------------------------------------

--- `>!` is `>|`, past noclobber
d=$(mktemp -d); cd $d; setopt noclobber; echo a >f; echo b >!f; cat f; rm -r $d

--- `>>|` and `>>!` append, and create under noclobber
d=$(mktemp -d); cd $d; setopt noclobber; echo a >>|f; echo b >>!f; cat f
echo c >>g; echo $?; rm -r $d

--- `>&|`, `&>!`, `>>&` and `&>>|` send both descriptors
d=$(mktemp -d); cd $d; setopt noclobber; echo x >f
{ echo o1; echo e1 >&2; } >&|f; { echo o2; echo e2 >&2; } &>!f
{ echo o3; echo e3 >&2; } >>&f; { echo o4; echo e4 >&2; } &>>|f
{ echo o5; echo e5 >&2; } >>&!g; cat f g; rm -r $d

--- clobberempty overwrites only an empty file
d=$(mktemp -d); cd $d; setopt noclobber clobberempty; : >|e; echo a >e; cat e
echo b >e 2>/dev/null; echo $?; cat e; rm -r $d

# --- {name} descriptors -------------------------------------------------------

--- a named descriptor is 10 or above and outlives the command
d=$(mktemp -d); cd $d; exec {fd}>log; (( fd >= 10 )) && echo big
echo hi >&$fd; exec {fd}>&-; cat log; rm -r $d

--- a here-document on a named descriptor
exec {h}<<'END'
body line
END
cat <&$h; exec {h}<&-

--- readonly and noclobber refuse a name
d=$(mktemp -d); cd $d; typeset -r ro=1; echo x {ro}>f; echo $?
setopt noclobber; exec {fd}>a; exec {fd}>b; echo $?; rm -r $d

--- closing a named descriptor twice fails
exec {fd}</dev/null; exec {fd}<&-; (read {fd}<&-); echo $?

# --- the null command ---------------------------------------------------------

--- NULLCMD writes, READNULLCMD reads
d=$(mktemp -d); cd $d; echo in >src; NULLCMD=cat; READNULLCMD=cat
>out <src; cat out; <src; rm -r $d

--- with NULLCMD unset a lone redirection is an error
d=$(mktemp -d); cd $d; unset NULLCMD; (>f); echo $?; rm -r $d

--- an assignment with a redirection runs no null command
d=$(mktemp -d); cd $d; x=1 >f; echo $x; cat f; rm -r $d

# --- failures -----------------------------------------------------------------

--- a failed redirection is status 1
echo x >/nonexistent/f; echo $?; { :; } </nonexistent/f; echo $?

--- without posixbuiltins a special builtin's redirection error is not fatal
exec >/nonexistent/f; echo $?; set >/nonexistent/f; echo $?; . /nonexistent/f; echo $?

--- a builtin writing to a descriptor it closed says nothing
echo foo >&-; echo $?; (exec >&-; print foo); echo $?

--- an assignment before `exec >file` is not kept
d=$(mktemp -d); cd $d; x=1; x=2 exec 3>f; echo $x; x=3 exec; echo $x; rm -r $d

# --- time and wait (#379) -----------------------------------------------------

--- time says nothing about a builtin, a function or a group
f() { :; }; { time :; time f; time { true; }; } 2>&1; echo done

--- wait on a disowned job is not a child
sleep 0.1 &!; wait $!; echo $?

--- assignments with a redirection are made and complain under it
readonly x=1; (x=2 2>/dev/null; print no); print $?; (x=(2) 2>/dev/null; print no); print $?; y=$(print a; print b >&2) 2>/dev/null; print $y; z=1 >/nonexistent/f 2>/dev/null; print $? "[$z]"; integer i; (i=1+ 2>/dev/null); print $?; set -x; w=1 2>/dev/null

--- a positional parameter names the descriptor (#488)
f() { exec {1}<&-; print $?; }; exec {fd}</dev/null; f fd; { : <&$fd } 2>/dev/null || print closed

--- a descriptor that is not open: zsh's words
exec 2>errors
print x >&17
print x 3>&17
ls >&17
{ print a; } >&17
print x >&17 | cat
f() { print x >&18; }
f
for i in 1; do print x >&17; done
x=$(print x >&17)
sed "s/^[^ ]*: //" errors
