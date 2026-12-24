# $FUNCNAME, $BASH_SOURCE, $BASH_LINENO and `caller` (#469). Oils covers the
# arrays; here are the frames of a script, a dot script, a trap and `-c`.

--- callstack: functions, a dot script and `caller` in a script
ln -s "$TESTEE" bash
cat >inc <<'END'
st inc; h() {
  st h; caller 0; }
h; caller
echo "${FUNCNAME-unset}"
END
cat >s <<'END'
st() { echo "$1 ${FUNCNAME[*]} | ${BASH_SOURCE[*]##*/} | ${BASH_LINENO[*]}"; }
echo "${FUNCNAME-unset} $BASH_SOURCE $BASH_LINENO"; caller; caller 0; echo $?
f() {
  st f; caller; caller 0; caller 1; echo $?
  g; }
g() { eval '
st ev'; echo "$(st sub)"; (caller 1); }
f
. ./inc
h
trap 'st trap' ERR
false
main() { echo main; }; [[ ${BASH_SOURCE[0]} == "$0" ]] && main
declare -p FUNCNAME BASH_LINENO; k() { declare -p FUNCNAME; FUNCNAME=x; echo $FUNCNAME; }; k
caller x; echo $?
END
PATH=.:$PATH bash s; bash -c '. ./s; f() { caller; caller 0; echo $?; }; f; echo "${#BASH_SOURCE[@]} ${BASH_SOURCE-unset}"; caller; echo $?' 2>/dev/null | sed 's,/[^ ]*/,,g'

--- callstack: an operator on "${a[*]}" and "$*" works on each, joined after
a=(x/y z/w); set -- x/y z/w; echo "${a[*]##*/}" "${*%/*}" "${*/x/Q}"; IFS=:; echo "${a[*]%/*}" "${*##*/}"

--- callstack: an eval, a trap and a substitution are no calls of their own
f() { eval 'echo ${FUNCNAME[@]}'; g; echo $(echo ${FUNCNAME[@]}); }; g() { echo ${FUNCNAME[@]}; caller 0 | cut -d" " -f1,2; }; f
trap 'g; f' USR1; kill -USR1 $$; trap 'echo exit ${FUNCNAME[@]}' EXIT
