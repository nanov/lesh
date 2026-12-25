# zrecompile [-qt] [name ...]
# zrecompile [-qt] -p arg ... [-- arg ...]
# zsh's brings compiled files up to date. lesh reads and writes no .zwc file,
# so one is never out of date: without -p there is nothing to do. With -p each
# group of arguments, up to a --, is checked as zcompile's would be.
emulate -L zsh
local opt check=0 quiet=0 groups=0 failed=0
local -a one

while getopts :pqt opt; do
  case $opt in
    p) groups=1 ;;
    q) quiet=1 ;;
    t) check=1 ;;
    *) print -ru2 -- "zrecompile: bad option: -$OPTARG"
       return 1 ;;
  esac
done
shift $((OPTIND - 1))

# -t asks whether something would be compiled again: 0 would be yes.
(( check )) && return 1
(( groups )) || return 0

while (( $# )); do
  one=( "${@[1,${@[(i)--]}-1]}" )
  shift $(( $#one < $# ? $#one + 1 : $# ))
  (( $#one )) || continue
  if (( quiet )); then
    zcompile "$one[@]" 2>/dev/null || failed=1
  else
    zcompile "$one[@]" || failed=1
  fi
done
return failed
