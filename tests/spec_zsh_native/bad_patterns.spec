# A `[` or a `(` with no other half is a bad pattern wherever a pattern is written
# (#511), and not text that happens to match nothing.

--- [[ ]] answers 2 and ends the line
[[ a == [a ]]; echo no
[[ '[a' == [a ]]; echo no
[[ a != a[ ]]; echo no
[[ a = *[ ]]; echo no
[[ ! '[' == [ ]]; echo no
[[ a == [[:foo:] ]]; echo no

--- its status
eval '[[ a == [a ]]'; echo $?; ( [[ a == [a ]] ); echo $?; ( [[ a == [a || a == a ]]; echo no ); echo $?; [[ a == a || a == [a ]]; echo $?

--- an operand's
v=ab; ( [[ -n ${v#[a} ]] ); echo $?; ( [[ ${v#[a} == a ]] ); echo $?

--- the option is not asked
unsetopt badpattern; ( [[ a == [a ]] ); echo $?; ( v=ab; echo ${v#[a} ); echo $?

--- partly quoted, and from a value
v=a; ( [[ a == [$v ]] ); echo $?; ( [[ a == "$v"[ ]] ); echo $?; [[ a == [$v] ]]; echo $?; v=']'; ( [[ a == [a$v ]] ); echo $?; [[ a == [a$~v ]]; echo $?

--- what is quoted, closed or alone is none
[[ '[a' == \[a ]]; echo $?; [[ '[a' == '['a ]]; echo $?; [[ a == "[a" ]]; echo $?; [[ ']' == ] ]]; echo $?; [[ a == [a-] ]]; echo $?; [[ ']' == []a] ]]; echo $?; [[ '[' == [[] ]]; echo $?

--- a value is text without globsubst
p='[a'; [[ '[a' == $p ]]; echo $?; case '[a' in $p) echo y;; esac; v='[ab'; echo ${v#$p}; ( [[ a == $~p ]] ); echo $?; ( echo ${v#$~p} ); echo $?

--- case ends the line, and answers 0
case a in [a) echo y;; *) echo n;; esac; echo no
case a in b) ;; b|[a) echo y;; *) echo n;; esac; echo no
case '[' in [) echo y;; esac; echo no
f() { case a in [a) ;; esac; echo no; }; f; echo no

--- its status
eval 'case a in [a) ;; esac'; echo $?; ( false; case a in [a) ;; esac ); echo $?; case a in a) echo y;; [a) ;; esac; echo $?; case a in a|[a) echo y;; esac

--- a trim, a replacement and a filter
v=ab; echo "${v#[a}"; echo no
v=ab; echo ${v%%a[}; echo no
v=ab; echo ${v#(a}; echo no
v=ab; echo "${v/[a/x}"; echo no
v=ab; echo ${v//[a/x}; echo no
v=ab; echo ${v:#[a}; echo no
v=(ab c); echo ${v[@]:#[a}; echo no
set -- ab; echo ${@#[a}; echo no

--- in a substitution, an assignment, a pipeline and a function
v=ab; ( x=${v#[a}; echo no ); echo $?; x=$(echo ${v#[a}; echo no); echo "$? [$x]"; echo ${v#[a} | cat; echo $? $pipestatus; f() { echo ${v#[a}; echo no; }; ( f; echo no ); echo $?

--- patterns that are whole
v='f(x)[1]'; echo ${v%%\(*} ${v%%'['*} ${v#*\[} ${v%\]} ${v#*[(]} ${v#[[:alpha:]]} ${v%[]1]} ${v#[^]a]} ${v#(f|g)} ${v#f\(x)} ${v/[(]/<} ${v//[][]/_}

--- a ) alone is text
v='a)b'; echo ${v#a)} ${v/)/x}

--- the message has the text without the escapes
v=']'; ( [[ a == [a$v ]] ) 2>&1 | sed 's/.*bad/bad/'

--- a[] and h[] are no elements
a[]=3; echo no
typeset -A h; h[]=1; echo no
a[]=(1 2); echo no
a[]+=1; echo no
eval 'a[]=3'; echo $?; typeset -A h; h[""]=1; echo ${(k)h}; k=; h[$k]=2; echo $?; true || a[]=3; echo $?

--- of a parameter that is not set
echo ${nosuch#[a}; echo no
echo "${nosuch%%(a}"; echo no
echo "[${nosuch#a}${nosuch%[a]}${nosuch##(a|b)*}]"

--- [] is read as an open set [divergence: zsh ends the word at the parenthesis, a parse error; lesh reads the pattern on]
[[ a == []() ]]; echo $?
=== expect
1
