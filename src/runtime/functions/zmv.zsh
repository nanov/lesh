# zmv [options] pattern replacement: renames the files the pattern matches,
# with $1, $2 ... in the replacement for its groups and $f for the whole name.
# Called as zcp it copies and as zln it links.
emulate -L zsh
setopt extendedglob nobareglobqual
local help="Usage: $0 [-finqQsvwW] [-C | -L | -M | -p program | -P program] [-o options] pattern replacement
  $0 '(*).txt' '\$1.md'
  $0 -W '*.txt' '*.md'
  $0 '* *' '\${f// /_}'"
local letter force ask dry sure=-- symbolic verbose wild both
local -a run more
case $0 in
	(*zcp) run=(cp) ;;
	(*zln) run=(ln) ;;
	(*) run=(mv) ;;
esac
while getopts :finqQsvwWCLMp:P:o: letter; do
	case $letter in
		(f) force=1 ;;
		(i) ask=1 ;;
		(n) dry=1 ;;
		(q) unsetopt bareglobqual ;;
		(Q) setopt bareglobqual ;;
		(s) symbolic=1 ;;
		(v) verbose=1 ;;
		(w) wild=1 ;;
		(W) wild=1 both=1 ;;
		(C) run=(cp) sure=-- ;;
		(L) run=(ln) sure=-- ;;
		(M) run=(mv) sure=-- ;;
		(p) run=(${=OPTARG}) sure=-- ;;
		(P) run=(${=OPTARG}) sure= ;;
		(o) more=(${=OPTARG}) ;;
		(:) print -ru2 -- "$0: option -$OPTARG needs an argument"; return 1 ;;
		(*) print -ru2 -- "$0: unrecognized option: -$OPTARG"; return 1 ;;
	esac
done
shift $(( OPTIND - 1 ))
if (( $# != 2 )); then
	print -ru2 -- $help
	return 1
fi
if [[ -n $symbolic ]]; then
	if [[ $run[1] != ln ]]; then
		print -ru2 -- "$0: invalid option: -s"
		return 1
	fi
	run+=(-s)
fi
local pattern=$1 replacement=$2

# One wildcard of a pattern: **/, a run of stars, ?, [...] or <...>, and the
# # that may follow it.
local one='((\*)##/|\*##|\?|\[[\!\^]#\]#[^]]##\]|\<[0-9]#-[0-9]#\>)\##'
if [[ -n $wild ]]; then
	local rest=$pattern text=
	local -i count=0
	pattern=
	while [[ -n $rest ]]; do
		if [[ $rest == (#b)(\\?)(*) ]]; then
			pattern+=$match[1] rest=$match[2]
		elif [[ $rest == \(* ]]; then
			# A group as it is written, up to its own end.
			local -i depth=0 at=0
			while (( ++at <= $#rest )); do
				case $rest[at] in
					(\\) (( ++at )) ;;
					(\() (( ++depth )) ;;
					(\)) (( --depth )) || break ;;
				esac
			done
			pattern+=$rest[1,at] rest=$rest[at+1,-1]
			(( ++count ))
		elif [[ $rest == (#b)(${~one})(*) ]]; then
			pattern+="($match[1])" rest=$match[-1]
			(( ++count ))
		else
			pattern+=$rest[1] rest=$rest[2,-1]
		fi
	done
	if [[ -n $both ]]; then
		rest=$replacement
		count=0
		while [[ -n $rest ]]; do
			if [[ $rest == (#b)(\\?)(*) ]]; then
				text+=$match[1] rest=$match[2]
			elif [[ $rest == (#b)(${~one})(*) ]]; then
				text+="\${$(( ++count ))}" rest=$match[-1]
			else
				text+=$rest[1] rest=$rest[2,-1]
			fi
		done
		replacement=$text
	fi
fi

# To find the files, `**/` stands bare; to match one, it is a group that takes
# whole directories, and the qualifiers at the end are gone.
local find=${pattern//(#b)\(((\*)##\/)\)/$match[1]}
local fit=${pattern//(#b)(\((\*)##\/\)|(\*)##\/)/(*\/|)}
fit=${fit%\(\#q[^\)]#\)}
[[ -o bareglobqual ]] && fit=${fit%\([^\)\|\~]#\)}
local -a pairs complaints words
local -A source
local f new why
# First every name is worked out and looked at, so that nothing is renamed when
# one of them is wrong.
for f in ${~find}; do
	[[ $f == (#b)${~fit} ]] || continue
	() { new=${(e)replacement} } "$match[@]"
	[[ $new == $f ]] && continue
	why=
	if [[ -z $new ]]; then
		why="\`$f' expanded to an empty string"
	elif (( $+source[$new] )) && [[ ! -d $new ]]; then
		why="$f and $source[$new] both map to $new"
	elif [[ -f $new && -z $force ]] && ! [[ $f -ef $new ]]; then
		why="file exists: $new"
	fi
	[[ -z $why ]] || complaints+=($why)
	[[ -z $new ]] || source[$new]=$f
	pairs+=("$f" "$new")
done
if (( $#complaints )); then
	print -rlu2 -- "$0: error(s) in substitution:" $complaints
	return 1
fi
local -i failed=0
for f new in "$pairs[@]"; do
	words=($run $more $sure $f $new)
	[[ -z $dry$verbose$ask ]] || print -r -- ${(q-)words}
	[[ -z $dry ]] || continue
	if [[ -n $ask ]] && ! read -q 'letter?Execute? '; then
		print
		continue
	fi
	[[ -z $ask ]] || print
	$words || failed=1
done
return failed
