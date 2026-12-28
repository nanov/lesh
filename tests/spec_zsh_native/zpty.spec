# zsh/zpty (#347): commands on terminals of their own. Against `zsh -f`.
#
# The cases wait for what they expect and not for a time. macOS also drops what a
# command wrote when nobody has read it 0.6 s after its end, in every shell.
#
# zsh now and then loses output of a command that has ended, a line of about one
# terminal in a thousand (#521); lesh loses none. The cases that read such a
# command say what they expect instead of asking zsh. Otherwise zsh answers the same.

--- the module
{
zmodload zsh/zpty; echo $?; zmodload -lF zsh/zpty; whence -w zpty
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a line there and back
{
zmodload zsh/zpty; zpty cat cat; echo $? ${REPLY//[0-9]/N}; zpty -w cat a line; zpty -r cat l; echo $?; print -r -- ${(qqqq)l}; zpty -d cat; echo $?; zpty -d cat; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- every line, and the status after the last [divergence: zsh may lose output of a command that has ended]
{
zmodload zsh/zpty; zpty p 'echo one; echo two; echo three; exit 3'; while zpty -r p l; do print -r -- ${(qqqq)l}; done; echo $?; while zpty -t p; do sleep .01; done; zpty -t p; echo $?; zpty -r p; echo $?; zpty; zpty -d p; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'
=== expect
$'one\r\n'
$'two\r\n'
$'three\r\n'
0
1
2
(finished) p: 'echo one; echo two; echo three; exit 3'
0

--- commands that end at once, and every line of them [divergence: zsh may lose output of a command that has ended]
zmodload zsh/zpty; for i in {1..40}; do zpty p "echo $i"; zpty -r p l || echo lost $i; [[ $l == $i$'\r\n' ]] || echo "$i: ${(qqqq)l}"; zpty -d p; done; echo end
=== expect
end

--- without waiting
{
zmodload zsh/zpty; zpty -b p 'read x; echo got $x; read y'; zpty -r p l; echo $?; zpty -rt p l; echo $?; zpty -w p hello; a=; until [[ $a == *$'\n' ]]; do zpty -rt p l && a+=$l || sleep .01; done; echo ${(qqqq)a}; zpty -t p; echo $?; zpty -w p x; while zpty -t p; do sleep .01; done; zpty -t p; echo $?; zpty -r p l; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a read that finds nothing leaves the parameter empty [divergence: zsh may leave bytes of its own memory in it, pieces of the environment among them, so what it prints is not the same twice]
zmodload zsh/zpty; l=before; zpty -b p 'read x'; zpty -rt p l; echo $? "[$l]"; l=before; zpty -r p l; echo $? "[$l]"
=== expect
1 []
1 []

--- wrong calls
{
zmodload zsh/zpty; zpty; echo $?; zpty -d nosuch; echo $?; zpty -r nosuch; echo $?; zpty -w nosuch x; echo $?; zpty -t nosuch; echo $?; zpty x; echo $?; zpty a cat; zpty a cat; echo $?; zpty -x; echo $?; zpty -r; echo $?; zpty -dr a; echo $?
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- from standard input, and without a newline
{
zmodload zsh/zpty; zpty c cat; echo from stdin | zpty -w c; zpty -r c l; print -rn -- $l; zpty -w -n c abc; zpty -w c d; zpty -r c l;print -r -- ${(qqqq)l}; zpty -n -w c 1; zpty -w c 'a b' c; zpty -r c l; print -r -- ${(qqqq)l}
} 2>&1 | sed -E 's/^(zsh|lesh):/X:/'

--- a function, the shell's variables, and a terminal on all three descriptors [divergence: zsh may lose output of a command that has ended]
zmodload zsh/zpty; f() { echo in f $1 $v; [[ -t 0 && -t 1 && -t 2 ]] && echo tty }; v=val; zpty p f arg
while zpty -r p l; do print -r -- ${(qqqq)l}; done; zpty q 'print -r -- $1 $# $ZSH_SUBSHELL' a b; zpty -r q l; print -r -- ${(qqqq)l}
=== expect
$'in f arg val\r\n'
$'tty\r\n'
$'0 0 a b\r\n'

--- until a pattern
zmodload zsh/zpty; zpty p 'echo hello world; echo more; cat'; zpty -r p l '*wor'; print -r -- $? ${(qqqq)l}
zpty -r p l '*more*'; print -r -- $? ${(qqqq)l}; zpty -d

--- echo [divergence: zsh may lose output of a command that has ended]
zmodload zsh/zpty; zpty -e p 'read x; echo got $x'; zpty -w p a; zpty -r p l; print -r -- ${(qqqq)l}; zpty -r p l; print -r -- ${(qqqq)l}
=== expect
$'a\r\n'
$'got a\r\n'

--- a list
zmodload zsh/zpty; zpty p 'sleep 5'; zpty -b q sleep 6; zpty | sed 's/[0-9][0-9]*/N/' | sort; zpty -L | sort; zpty -d p q; zpty -L

--- the command has its own process id [divergence: zsh may lose output of a command that has ended]
(
zmodload zsh/zpty zsh/system; p=$$
zpty a 'print -r -- $$ $sysparams[pid] $PPID $ZSH_SUBSHELL'; zpty -r a l; x=(${=l%$'\r\n'}); print -r -- $(( x[1] == x[2] )) $(( x[1] == p )) $(( x[3] == p )) $x[4]
l=; zpty b 'kill -TERM $$; echo no'; while zpty -t b; do sleep .01; done; zpty -r b l; echo $? "$l"; echo alive
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'
=== expect
1 0 0 1
2 
alive

--- the end of a command that is not waited for [divergence: zsh may lose output of a command that has ended]
(
zmodload zsh/zpty; zpty -b a 'sleep .1; echo done'; zpty -t a; echo $?; until zpty -r a x; do sleep .01; done; print -r -- $? ${(qqqq)x}; while zpty -t a; do sleep .01; done; zpty -r a x; echo $?; zpty -t a; echo $?
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'
=== expect
0
0 $'done\r\n'
2
1

--- a word with a NUL, both ways
(
zmodload zsh/zpty
s() { print start; while IFS= read -r -d $'\0' q; do echo -nE "<$q>"$'\0'; done; }
zpty -b a s; until zpty -r a l '*'$'\n'; do sleep .01; done; echo $? ${(qqqq)l}
zpty -w -n a "one two"$'\0'; until zpty -rt a l '*'$'\0'; do sleep .01; done; echo $? ${(qqqq)l}
zpty -w -n a "x"$'\0'; until zpty -rt a l '*'$'\0'; do sleep .01; done; echo $? ${(qqqq)l}
) 2>&1 | sed -E 's/^([+]?)(zsh|lesh):/\1X:/'

--- jobs in a worker, as zsh-async runs them
zmodload zsh/zpty zsh/datetime zsh/zutil
_async_eval() {
	local ASYNC_JOB_NAME
	ASYNC_JOB_NAME='[async/eval]' _async_job "$(eval "$@" 2>&1)"
}
_async_job() {
	setopt localoptions noerr_return
	local -F duration=$EPOCHREALTIME
	local jobname=${ASYNC_JOB_NAME:-$1} out stdout stderr ret tok
	out="$(
		{
			stdout=$(eval "$@")
			ret=$?
			duration=$(( EPOCHREALTIME - duration ))
			print -r -n - $'\0'${(q)jobname} $ret ${(q)stdout} $(( duration >= 0 ))
		} 2> >(stderr=$(command cat) && print -r -n - " "${(q)stderr}$'\0')
	)"
	read -r -k 1 -p tok || return 1
	print -r -n - "$out"
	print -n -p $tok
}
_async_worker() {
	unsetopt xtrace
	setopt nohup norcs nomonitor
	exec 2>/dev/null
	typeset -A storage
	local unique=0 notify_parent=0 parent_pid=0 coproc_pid=0 processing=0
	local -a zsh_hooks zsh_hook_functions
	zsh_hooks=(chpwd periodic precmd preexec zshexit zshaddhistory)
	unfunction $zsh_hooks &>/dev/null
	zsh_hook_functions=(${^zsh_hooks}_functions)
	unset $zsh_hook_functions
	close_idle_coproc() {
		if [[ $#jobstates -gt 1 ]] || [[ $processing = 1 ]]; then return; fi
		if [[ $coproc_pid -ne 0 ]]; then coproc :; coproc_pid=0; fi
	}
	child_exit() { close_idle_coproc; (( notify_parent )) && kill -WINCH $parent_pid }
	trap child_exit CHLD
	while getopts "np:uz" opt; do
		case $opt in
			n) notify_parent=1;; p) parent_pid=$OPTARG;; u) unique=1;; z) notify_parent=0;;
		esac
	done
	shift $(( OPTIND - 1 ))
	terminate_jobs() {
		trap - CHLD
		coproc :
		coproc_pid=0
		if (( $#jobstates )); then trap '' HUP; kill -HUP -$$; trap - HUP; fi
		cancelled=1
	}
	killjobs() { terminate_jobs; }
	local request do_eval=0
	local -a cmd
	while :; do
		read -r -d $'\0' request || { [[ -z $request ]] && { terminate_jobs; break } }
		[[ -n $request ]] || continue
		case $request in
			_killjobs) killjobs; trap child_exit CHLD; continue;;
			_async_eval*) do_eval=1;;
		esac
		(( processing = 1 ))
		cmd=("${(z)request}")
		local job=$cmd[1]
		if (( unique )); then
			local p=
			for p in ${${(v)jobstates##*:*:}%\=*}; do
				if [[ ${storage[$job]} == $p ]]; then processing=0; continue 2; fi
			done
		fi
		if (( ! coproc_pid )); then
			coproc command cat
			coproc_pid=$!
			print -n -p "t"
		fi
		if (( do_eval )); then shift cmd; _async_eval $cmd; do_eval=0
		else _async_job $cmd & ; storage[$job]="$!"; fi
		processing=0
		if (( do_eval )); then do_eval=0; close_idle_coproc; fi
	done
}
typeset -gA ASYNC_PROCESS_BUFFER ASYNC_PTYS
async_process_results() {
	setopt localoptions unset noshwordsplit noksharrays noposixidentifiers noposixstrings
	local worker=$1 callback=$2 caller=$3 null=$'\0' data
	local -a items
	integer -l len pos num_processed has_next
	while zpty -r -t $worker data 2>/dev/null; do
		ASYNC_PROCESS_BUFFER[$worker]+=$data
		len=${#ASYNC_PROCESS_BUFFER[$worker]}
		pos=${ASYNC_PROCESS_BUFFER[$worker][(i)$null]}
		if (( ! len )) || (( pos > len )); then continue; fi
		while (( pos <= len )); do
			items=("${(@Q)${(z)ASYNC_PROCESS_BUFFER[$worker][1,$pos-1]}}")
			ASYNC_PROCESS_BUFFER[$worker]=${ASYNC_PROCESS_BUFFER[$worker][$pos+1,$len]}
			len=${#ASYNC_PROCESS_BUFFER[$worker]}
			if (( len > 1 )); then pos=${ASYNC_PROCESS_BUFFER[$worker][(i)$null]}; else pos=$(( len + 1 )); fi
			has_next=$(( len != 0 ))
			if (( $#items == 5 )); then items+=($has_next); $callback "${(@)items}"; (( num_processed += 1 ))
			elif [[ -z $items ]]; then :; else $callback "[async]" 1 "" 0 "bad $#items ${(q)items}" $has_next; fi
		done
	done
	(( num_processed )) && return 0
	[[ $caller = trap || $caller = watcher ]] && return 0
	return 1
}
async_job() {
	setopt localoptions noshwordsplit noksharrays noposixidentifiers noposixstrings
	local worker=$1; shift
	local -a cmd
	cmd=("$@")
	if (( $#cmd > 1 )); then cmd=(${(q)cmd}); fi
	zpty -w $worker "$cmd"$'\0'
}
async_flush_jobs() {
	local worker=$1; shift
	zpty -t $worker &>/dev/null || return 1
	zpty -w $worker "_killjobs"$'\0'
	local junk
	if zpty -r -t $worker junk '*'; then while zpty -r -t $worker junk '*'; do :; done; fi
	ASYNC_PROCESS_BUFFER[$worker]=
}
async_start_worker() {
	setopt localoptions noshwordsplit noclobber
	local worker=$1; shift
	local -a args; args=("$@"); zparseopts -D -E -a args n u z p:
	zpty -t $worker &>/dev/null && return
	[[ -o interactive ]] && [[ -o zle ]] && { unsetopt zle; }
	zpty -b $worker _async_worker -p $$ $args || { echo start failed; return 1; }
	[[ $REPLY == <-> ]] && echo "fd ok"
}
typeset -a got; integer n=0
cb() { got+=("$1|$2|$3|$4|$5"); (( n++ )); }
wait_for() { integer want=$1 i=0; while (( n < want && i++ < 300 )); do async_process_results w cb; sleep .02; done; }
hello() { print -r -- "hello $*"; print -u2 err "a b"; return 3; }
async_start_worker w -n
async_job w hello 'x y' "it's"; wait_for 1
async_job w 'print one; print two'; wait_for 2
async_job w print -r -- $'tab\there' '$HOME' "a\\b"; wait_for 3
for i in 1 2 3 4 5; do async_job w "echo job$i"; done; wait_for 8
async_job w 'sleep .3; echo late'; async_job w 'echo early'; wait_for 10
print -rl -- ${${(o)got}//|[01]$/|N}
async_job w 'sleep 3; echo never'; sleep .1; async_flush_jobs w; sleep .1; n=0; got=()
async_job w 'echo after flush'
# A signal reaches the members of a group one after another, so parts of the
# killed job may outlive its `sleep` and answer still, in zsh too.
integer i=0; while [[ ${(j::)got} != *after* ]] && (( i++ < 300 )); do async_process_results w cb; sleep .02; done
print -rl -- ${got:#*sleep*}
async_job w 'kill -TERM $$ 2>/dev/null; echo survived $(( $$ != '$$' ))'
n=0; while zpty -t w && (( n++ < 500 )); do sleep .02; done
zpty -t w; echo "alive $?"
zpty -d w; echo "del $?"; zpty -t w 2>/dev/null; echo "gone $?"

--- a server that answers the last question, as zsh-autosuggestions once had
zmodload zsh/zpty zsh/system
ZSH_AUTOSUGGEST_ASYNC_PTY_NAME=zsh_autosuggest_pty
_strategy() { sleep .05; suggestion="for:$1"; }
_server() {
	emulate -R zsh
	strategy=$1
	sleep 0.01
	print
	local last_pid
	while IFS='' read -r -d $'\0' query; do
		kill -KILL $last_pid &>/dev/null
		(
			local suggestion
			_strategy "$query"
			echo -n -E "$suggestion"$'\0'
		) &
		last_pid=$!
	done
}
zpty -b $ZSH_AUTOSUGGEST_ASYNC_PTY_NAME "_server _strategy"; fd=$REPLY
zpty -r $ZSH_AUTOSUGGEST_ASYNC_PTY_NAME line; echo "start $?"
sleep .1; zpty -r $ZSH_AUTOSUGGEST_ASYNC_PTY_NAME line '*'$'\n'; echo "first ${(q)line}"
for q in ec "echo a" "git commit -m 'x"; do zpty -w -n $ZSH_AUTOSUGGEST_ASYNC_PTY_NAME "$q"$'\0'; done
integer k=0; while ! zpty -rt $ZSH_AUTOSUGGEST_ASYNC_PTY_NAME s '*'$'\0' && (( k++ < 200 )); do sleep .01; done
print -r -- "got ${(q)s%$'\0'}"
zpty -d $ZSH_AUTOSUGGEST_ASYNC_PTY_NAME
exec {fd}< <(echo $sysparams[pid]; _strategy "exec"; echo -nE "$suggestion")
read pid <&$fd; kill -0 $pid; echo "kill0 $?"; IFS= read -rd '' -u $fd s; print -r -- "got $s"; exec {fd}<&-
