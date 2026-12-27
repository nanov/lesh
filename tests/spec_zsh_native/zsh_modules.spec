# zsh/datetime, zsh/mathfunc, zsh/stat, zsh/system and zsh/param/private (#347).

--- datetime: strftime and its options
export TZ=UTC; zmodload zsh/datetime
strftime '%Y-%m-%d %H:%M:%S %a %b %j' 1000000000
strftime -s v '%F %T' 86400; print -r -- "$? [$v]"
strftime -n '%s' 5; print '|'
strftime '%3. %6. %9. %.' 1 123456789; print
strftime -r '%Y-%m-%d %H:%M:%S' '2001-09-09 01:46:40'
strftime -r -s v '%Y' 1971; print $v
strftime '%K|%L|%f|%-d|%e' 5; print
strftime -q %Y 1; print $?
strftime; print $?
strftime %Y x; print $?
strftime -r %Y x; print $?

--- datetime: the parameters
zmodload zsh/datetime
print ${(t)EPOCHSECONDS} ${(t)EPOCHREALTIME} ${(t)epochtime} $#epochtime
(( EPOCHREALTIME - EPOCHSECONDS >= 0 && EPOCHREALTIME - EPOCHSECONDS < 2 )) && print close
[[ $EPOCHSECONDS == <1000000000-> && $epochtime[1] == $EPOCHSECONDS ]] && print number
f() { local EPOCHSECONDS=x; print $EPOCHSECONDS; }; f
x=$(print $((EPOCHSECONDS > 5))); print $x
zmodload -u zsh/datetime; print ${+EPOCHSECONDS}; EPOCHSECONDS=7; print $EPOCHSECONDS
zmodload zsh/datetime; print $?
(zmodload -u zsh/datetime; unset EPOCHSECONDS; zmodload zsh/datetime; EPOCHSECONDS=1; print no)

--- datetime: an assignment to one is refused
zmodload zsh/datetime; EPOCHREALTIME=1; print no

--- mathfunc: integers, floats and pairs
zmodload zsh/mathfunc
print $(( sqrt(16) )) $(( abs(-3) )) $(( abs(-3.5) )) $(( int(7.9) )) $(( int(-7.9) )) $(( float(3) ))
printf '%.6f\n' $(( sin(1) )) $(( atan(1) )) $(( atan(1, 2) )) $(( exp(1) )) $(( log10(1000) )) $(( gamma(5) ))
print $(( floor(2.5) )) $(( ceil(2.5) )) $(( rint(2.5) )) $(( fmod(7, 4) )) $(( ldexp(1, 4) )) $(( hypot(3, 4) )) $(( copysign(3, -1) ))
print $(( ilogb(8) )) $(( signgam )) $(( scalb(1, 3) )); s=; print $(( rand48() < 1 ))
print $(( sin(1, 2) ))
print no

--- mathfunc: a function that is not on
zmodload -F zsh/mathfunc f:sqrt; print $(( sqrt(4) )); (print $(( sin(0) ))); print $(( sin(0) ))

--- stat: elements, arrays and hashes
zmodload -F zsh/stat b:zstat
print -n hello > f && chmod 640 f && ln -s f l
zstat +size f; zstat +mode f; zstat -s +mode f; zstat -o +mode f; zstat -L +link l; zstat +link l
zstat -A a +size f l; print $? $a; zstat -H h f; print $h[size] ${(k)#h}; zstat -n +size f l
zstat -N +size f; zstat -t +size f; zstat -T +size f; zstat -r +mode f
zstat -l; zstat -F %Y -g +mtime f > /dev/null; print $?
exec 5<f; zstat -f 5 +size; zstat +size < /dev/null nosuch; print $?; zstat +nosuch f; print $?; zstat; print $?
print $(zstat +size f; zstat -A b +size f; print $b) "[$b]"
whence -w stat

--- system: descriptors
zmodload zsh/system
sysopen -w -o creat,excl -m 600 -u fd f; print $? $((fd > 9)); syswrite -o $fd -c n 'hello world'; print $? $n
sysopen -w -o creat,excl -u fd2 f; print $?; exec {fd}>&-
sysopen -r -u 4 f; sysread -i 4 -s 5 x; print "$? $x"; print $(( systell(4) )); sysseek -u 4 -w current 1; sysread -i 4 -c n x; print "$? $n $x"
sysread -i 4 x; print "$? [$x]"; sysseek -u 4 0; sysread -i 4 -o 1; print " $?"; sysread -i 9; print $?
sysopen -a -u fd f; syswrite -o $fd '!'; print "$(<f)"
print one | sysread; print -n "$? $REPLY"; print two | { sysread -t 5 x; print -n $x }; sleep 1 | { sysread -t 0.1 x; print $? }
x=$(print -n abc | sysread -o 1; syswrite def); print $x; cat <(syswrite sub)
f() { sysread -s 2 ${1:-REPLY}; print "f $1 $REPLY" }; print abcd | { f; f y; print $y }
sysopen nosuch; print $?; sysopen -u fd nosuch; print $?; syswrite; print $?; sysread a b; print $?; sysseek -w x 1; print $?

--- system: errors, $errnos and $sysparams
zmodload zsh/system
syserror 2; syserror -p 'x: ' ENOENT; syserror -e v 1; print $v; syserror NOPE; print $?; print $errnos[2] ${errnos[(I)EINVAL]}
[[ $sysparams[pid] == $$ && $sysparams[ppid] == $PPID ]] && print mine
( (( sysparams[pid] != $$ )) && print subshell ); f() { [[ $sysparams[pid] != $$ ]] && print other }; x=$(f); print $x
print $sysparams[procsubstpid]; : <(:); print $(( sysparams[procsubstpid] > 0 ))
zsystem supports flock; print $?; zsystem supports x; print $?; zsystem x; print $?; zsystem; print $?

--- system: $sysparams[pid] under another name is the subshell's too
zmodload zsh/system; r() { [[ $1 == $$ ]] && print -r -- "$2 same" || print -r -- "$2 other" }; a=sysparams; b='sysparams[pid]'
x=$(echo ${${(P)a}[pid]}); r $x nested; x=$(echo ${(P)b}); r $x element; x=$(print one; print -r -- "${(P)b}"); r ${x#*$'\n'} later; print ${x%%$'\n'*}
x=$(: >f1; y=${(P)b}$(print hi >>log); print -r -- $y); r $x effects; cat log; x=$(for i in ${(P)b}; do print $i; print again >>log2; done); r $x for; cat log2
x=$(case ${(P)b} in $$) print same;; *) print other;; esac); print $x; x=$([[ ${(P)b} == $$ ]] && print same || print other); print $x
x=$(print $(( b ))); r $x arithmetic; x=$(echo hi >f.${(P)b}); [[ -e f.$$ ]] && print bad; f() { print ${(P)1} }; x=$(f $b); r $x function
( r ${(P)b} subshell; exit 3 ); print $?; x=$(r ${(P)b} status; exit 4); print $? $x; r ${(P)b} top
x=$({ print ${(P)b} } always { print once >>log3 }); r $x always; cat log3; x=$(trap 'print in >>log4' EXIT; print ${(P)b}); r $x trap; cat log4

--- system: $sysparams[pid] in an alias [stdin]
zmodload zsh/system; r() { [[ $1 == $$ ]] && print -r -- "$2 same" || print -r -- "$2 other" }
alias q='print $sysparams[pid]'
x=$(q); r $x alias; x=$(print a
q); r ${x#a?} line; g() { q }
x=$(g); r $x function; q | { read x; r $x stage }; r $(eval q) eval

--- system: a lock
zmodload zsh/system
f=lock; : > $f
zsystem flock -f fd $f; print $? $((fd > 9)); (zsystem flock -t 0.1 -i 0.05 $f; print $?)
zsystem flock -u $fd; print $?; (zsystem flock -t 0 $f; print $?)
(zsystem flock $f; sleep 1) & sleep 0.3; zsystem flock -t 0.1 $f; print $?; wait; zsystem flock -t 0 $f; print $?
zsystem flock; print $?; zsystem flock nosuch/x; print $?; zsystem flock -u 3; print $?; zsystem flock -x $f; print $?

--- private: hidden from what the function calls
zmodload zsh/param/private
x=G; g() { print "g $x"; x=H }; f() { private x=1 y=2; g; print "f $x"; () { print "anon $x ${y-none}" }; x=3; g; print $x }; f; print $x
f() { private n=$1; (( n )) && f $((n - 1)); print -n "$n " }; f 4; print
f() { local -Pa x=(a b c); local -PA h=(k v); local -P z=1; g; print $x ${(kv)h} $z }; g() { local x=in; k; print $x }; k() { print "k $x"; x=k }; f; print $x
f() { private x=1; print $(g; x=2; g; print $x) $x; cat <(g; print $x); (x=5; print $x); trap 'print trap $x' USR1; kill -USR1 $$; eval 'x=8'; print $x }; g() { print "g[$x]" }; f; print $x
f() { private -x e=1; sh -c 'echo $e'; g; print $e }; g() { sh -c 'echo $e'; print ${e-unset} }; f; print ${e-gone}
f() { private x=1; x=5 g; print $x }; f
f() { private x; for x in 1 2; do g; done; read x <<< r; print $x; unset x; print ${x-u}; g }; f; print $x
f() { private x=1; print ${(t)x}; typeset -p x; private x; print $?; private PATH; print $?; local -Ph path=(q); print $path ${#PATH[1]} }; f

--- private: the type stays
f() { private x; x=(a b); print no }; f; print no

--- private: no array over a scalar's local
f() { private -a x; local x=s; print no }; f; print no

--- private: elements
f() { private 'h[a]'; print no }; typeset -A h; f; print no

--- strftime keeps a NUL of its format
zmodload zsh/datetime; TZ=UTC strftime $'%Y\0%m\0\0x' 1000000000 | od -c | head -1; strftime -s v $'%Y\0%m' 1000000000; print ${#v}
