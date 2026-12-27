# What `${(e)...}` does with text that does not end (#347, zsh's D04parameter).

--- evaluated errors: an open parameter stops the script
a='${'; print ${(e)a} 2>/dev/null; echo after

--- evaluated errors: under eval the script goes on
a='${x'; eval 'print ${(e)a}' 2>/dev/null; echo "after $?"
a='$((1+'; eval 'print ${(e)a}' 2>/dev/null; echo "after $?"

--- evaluated errors: an open quote or substitution is quiet
a='`echo hi'; eval 'print ${(e)a}'; echo "after $?"
a='x $(echo '; eval 'print ${(e)a}'; echo "after $?"
