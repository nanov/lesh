# What zsh's redirection additions (#379) leave alone in the bash preset,
# against bash: `>!` names a file `!f`, a failed redirection is status 1,
# `time` reports a builtin too, and there is no NULLCMD or PROMPT.

--- `>!f` writes a file named `!f`
d=$(mktemp -d); cd $d; echo a >!f; ls; cat '!f'; rm -r $d

--- a failed redirection is status 1
echo x >/nonexistent/f; echo $?; { :; } </nonexistent/f; echo $?

--- a lone redirection only creates the file
d=$(mktemp -d); cd $d; >f; ls; echo "[${NULLCMD-unset}]"; rm -r $d

--- PROMPT is a plain variable
echo "[${PROMPT-unset}]"; PROMPT=x; PS1=y; echo "[$PROMPT]"

--- time reports a builtin
{ time :; } 2>&1 | grep -c real
