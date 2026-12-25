# An IFS that is no white space keeps empty elements, with an operator on the
# Array as without one (#469).

--- unquoted ${a[@]#x} and its kin keep empty elements
p() { printf '%s:' $#; printf '[%s]' "$@"; echo; }; a=(one "" two "" axxb "" ""); for IFS in x ' x' x' '; do
p ${a[@]}; p ${a[@]#o}; p ${a[@]/t/q}; p Q${a[@]%o}Q; p "${a[@]#o}"; p ${a[@]:1}; p ${a[@]^^}; done; unset IFS; p ${a[@]#o}

--- what a value holds splits as it does without the operator
p() { printf '%s:' $#; printf '[%s]' "$@"; echo; }; cd /; IFS=:; a=("a::b" "" ":c" "d:" "/b*n" ""); p ${a[@]#z}; p x${a[@]%z}y
b=(); p ${b[@]#z}; p x${b[@]#z}y; b=(""); p ${b[@]#z}; for i in ${a[@]##*/}; do printf '<%s>' "$i"; done; f() { local IFS=,; p ${a[@]/:/,}; }; f
set -eu; x=$(p ${a[@]#a}); echo "$x"; (IFS=; p ${a[@]:0:1})
