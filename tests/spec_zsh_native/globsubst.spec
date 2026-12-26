# globsubst off (#337) - the lesh preset, what a plain lesh starts in -
# against `zsh -f`: the result of an unquoted expansion is not a pattern. A
# parameter's value and a command substitution's output are not globbed, and
# in a `case` pattern, a `${x#pat}` or a `${x/pat/rep}` they match themselves.
# A metacharacter the word spells out is still live beside one. With the
# option on (`setopt globsubst`, or the sh, bash and ksh presets) they are
# patterns, as tests/spec and tests/spec_zsh assert.

--- a value is not globbed
touch f1 f2; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
p='f*'; n $p; n ${p}; n "$p"; q='f?'; n $q; r='f[12]'; n $r

--- a command substitution is not globbed
touch f1 f2; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
n $(echo 'f*'); n `echo 'f?'`; n $(echo 'f* f?')

--- a metacharacter spelled in the word still globs beside a value
touch f1 f2 'f*x'; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
e=; q='*'; n f$e*; n f$q; n f$q*; n $(echo f)*

--- a bracket in a value is data to the glob beside it
touch '[x' f1; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
q='['; n $q*; n $(echo '[')*

--- a default word's own metacharacters glob, a value in it does not
touch f1 f2; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
p='f*'; n ${u:-f*}; n ${u:-$p}; n ${v=f*}; n ${p:+f?}

--- operator results and the positional parameters are not globbed
touch f1 f2; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
p='xf*'; n ${p#x}; n ${p/x/}; n ${p:1}; set -- 'f*' 'f?'; n $@; n $*

--- a backslash in a value is a byte
touch f1; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
z='a\*'; n $z; z='f\1'; n $z

--- a case pattern from a value matches itself
p='f*'; case fx in $p) echo glob;; *) echo text;; esac
case 'f*' in $p) echo same;; esac
case fx in $(echo 'f*')) echo glob;; *) echo text;; esac
case fx in ${u:-f*}) echo spelled;; esac
case fx in "$p") echo glob;; *) echo quoted;; esac

--- a trim or replacement pattern from a value matches itself
q='*'; y=abc; echo "${y#$q}|${y%$q}|${y/$q/Z}|${y//$q/Z}"
y='a*c'; echo "${y/$q/Z}|${y#a$q}"; q=a; y=abc; echo "${y#$q}|${y/$q/Z}"
echo "${y#$(echo '*')}|${y/${u:-*}/Z}"

--- [[ reads a value as text
p='f*'; [[ fx == $p ]] && echo glob || echo text; [[ 'f*' == $p ]] && echo same

--- for loops over the value
touch f1 f2; p='f*'; for i in $p; do echo "<$i>"; done

--- setopt globsubst makes a value a pattern, unsetopt goes back
touch f1 f2; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
p='f*'; setopt globsubst; n $p; n $(echo 'f?'); case fx in $p) echo glob;; esac
y=abc; q='*'; echo "${y/$q/Z}"
unsetopt globsubst; n $p; case fx in $p) echo glob;; *) echo text;; esac

--- shwordsplit without globsubst splits and does not glob
touch f1 f2; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
setopt shwordsplit; p='f* f?'; n $p; n $(echo 'f* x'); n ${u:-$p}

--- globsubst without shwordsplit globs one field
touch f1 f2; n(){ echo "argc=$#"; printf '<%s>' "$@"; echo; }
setopt globsubst; p='f*'; n $p; x='a b'; n $x

--- a value's groups and ranges are patterns too
mkdir d; cd d; : > a; : > b; : > 1.n; : > 25.n; x='(a|b)'; print $~x ${~x}; x='<1-9>.n'; print $~x; x='<->.n'; print ${~x}; x='(#i)A'; setopt extendedglob; print $~x

--- under globsubst without the ~
setopt globsubst; mkdir d; cd d; : > a; : > b; x='(a|b)'; print $x ${x}; y='<x>'; print "$x"

--- touch f1 f2; foo='f*'; print ${~:-${foo+"$foo"}} ${~foo:-"$foo"}; prin
touch f1 f2; foo='f*'; print ${~:-${foo+"$foo"}} ${~foo:-"$foo"}; print ${~bar:-"f*"} ${~bar-'f*'}

--- touch f1 f2; foo='f*'; setopt globsubst; print ${~foo+"$foo"} ; print 
touch f1 f2; foo='f*'; setopt globsubst; print ${~foo+"$foo"} ; print ${foo+"$foo"}; unsetopt globsubst; print ${~foo+"$foo"} ${~foo:+"$foo"}; print ${~foo+$foo}; print ${~foo+'f*'} ${~foo:+f*}; print ${~foo+"a b"}x x${~bar+f*}; print "${~foo+f*}"; [[ f7 == ${~foo+"f*"} ]] && print pat; [[ f7 == ${foo+"f*"} ]] || print no; case f7 in ${~foo+"f*"}) print c;; esac; x=${~foo+"f*"}; print -r -- $x; print ${~foo+\f*}

--- a=(f1 'f*'); touch f1 f2; print ${~a+"$a"}; print ${~a+"$a(@)"}; print
a=(f1 'f*'); touch f1 f2; print ${~a+"$a"}; print ${~a+"$a[@]"}; print ${~a:+$a}; print ${~a+"${a[@]}"}x; print ${~~a+f*}

--- touch f1 f2; b='f*'; print ${~x:-$b} ${~x:-"$b"y} ${~b:-"q"} ${~x-\f*}
touch f1 f2; b='f*'; print ${~x:-$b} ${~x:-"$b"y} ${~b:-"q"} ${~x-\f*} ${~x:-'f'*}; x=(a 'f*'); print -l ${~x:-"q r"} ${~z:-"q r"}; print ${~x[2]+"$b"}
