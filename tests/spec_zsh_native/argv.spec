# zsh's `$argv`, the positional parameters as an Array (C04funcdef, D04parameter),
# subscripts on `$@` and `$1`, and the `0=...` most plugins start with (#347).
# Against `zsh -f`.

--- $argv is the positional parameters
set -- a b c
print $argv; print ${argv[2]} $argv[-1] ${argv[2,3]} $#argv ${#argv} ${+argv} ${(t)argv}
print -l "$argv" "${argv[@]}" "${(@)argv[2,-1]}"
print ${argv[(r)b*]} ${argv[(I)c]} ${argv[(Ie)-h]} ${(j.-.)argv} ${argv:#a} ${argv:1} ${argv:0:2}[2] ${argv:1:1}
shift; print $argv

--- a write to $argv is a write to the positional parameters
set -- a b c
argv[2]=q; print $*; argv[5]=z; print $# $*; argv+=(x y); print $*; argv[1]=(); print $*
argv=(one two); print $# $1 $2; argv[1]+=s; print $1; argv[-1,-1]=(m n); print $*
shift argv; print $*; set -A argv 1 2; print $*; unset 'argv[1]'; print $#; unset argv; print $#
argv=one; print $# $1

--- a function has its own
f() { print $#argv $argv[1]; argv=(z y); print $1 $2; }
set -- p q r; f a b; print $argv
g() { while (( $#argv )); do case $argv[1] in -a) shift;; *) print rest $argv; return;; esac; done; }
g -a -a b c

--- typeset -p, and none in sh
set -- a 'b c'; typeset -p argv
emulate sh; argv=1; echo "$argv $#"

--- a subscript on $@ and $*, and on a numbered one in braces
set -- abc bcd c; print $@[2] $*[2,3] ${@[2]} ${*[1]} ${@[-1]} ${#@[1]} ${@[(r)b*]}
print -l "$@[2,3]" "${@[1,2]}" "$*[2,3]" "${(@)*[2,3]}" "${(j.:.)@[2,3]}"; print "$@[9]" ${1[1]} ${1[2,-1]} "${1[2]}" ${(U)1[1]} ${#1[1,2]} ${1[5]:-none}

--- ${@:#pattern} leaves out what matches
set -- foo bar baz; print ${@:#ba*} "${*:#foo}" ${(M)@:#ba*}; print -l "${@:#foo}"
f() { print $# }; f "${@:#*}"

--- 0= sets $0 until the function or file it is in ends
f() { 0=a; g; print $0; }; g() { 0=b; print $0; 0+=c; print $0; }; f
print 'typeset -g DIR=${0:h}; 0=/x/zz; print $0 $DIR' > "$TMPDIR/argv.$$"
cd $TMPDIR; source ./argv.$$; rm ./argv.$$
0=/a/b.zsh; print $0 ${0:h}; 0=; print "[$0]"; 0=q print x
