# What dash alone refuses about functions: local outside one, and a name that
# could not be a variable's (#347). Answers from dash.

--- f() { local x=1; echo "$x"; }; f; (local y); echo "$?"; echo 'local q=
f() { local x=1; echo "$x"; }; f; (local y); echo "$?"; echo 'local q=2; echo "$q"' > s; g() { . ./s; }; g; . ./s; echo no

--- local x || echo or; echo no
local x || echo or; echo no

--- f() { :; }; f; trap 'echo bye' EXIT; local x; echo no
f() { :; }; f; trap 'echo bye' EXIT; local x; echo no

--- a_b1() { echo ok; }; a_b1; a-b() { echo no; }; echo no
a_b1() { echo ok; }; a_b1; a-b() { echo no; }; echo no

--- if false; then 9x() { echo; }; fi; echo no
if false; then 9x() { echo; }; fi; echo no

--- (eval 'a.b() { echo; }'; echo no); echo "$?"
(eval 'a.b() { echo; }'; echo no); echo "$?"
