# `path` is a builtin in lesh (#502) and only an array in zsh. A script written
# for zsh, which knows the array and perhaps a function of that name, must notice
# nothing of the builtin.

--- the array and PATH are one
path=(/usr/bin /bin); print -r -- $PATH $#path $path[1] ${path[-1]}
path+=(/a /b); print -r -- $PATH
path=(/first $path); print -r -- $PATH; path[1]=(); print -r -- $PATH
PATH=/usr/bin:/bin:/c; print -rl -- $path; path=(${path:#/c}); print -r -- $PATH
path+=/d; print -r -- "$path"; (( ${path[(I)/d]} )) && echo there; typeset -p path

--- the array's command table follows it
mkdir one two; for d in one two; do print "echo $d" >$d/cmd; chmod +x $d/cmd; done
path=($PWD/one $path); cmd; path=($PWD/two $path); cmd; path=(/usr/bin /bin); whence cmd || echo gone

--- typeset -U path keeps the first of each
typeset -U path; path=(/a /b /a /usr/bin /bin /b); print -r -- $PATH; path+=(/a /c); print -r -- $PATH
typeset -U PATH path; path=(/c $path); print -r -- $PATH; PATH=/z:/z:/bin; print -r -- $PATH

--- a local path, and one that is no list of commands
f() { local path; path=/some/file; print -r -- "$path"; print -r -- ${path:t} ${path:h} }; f; print -r -- $#path
g() { local -a path; path=(x y); print -r -- $path; }; g; print -r -- $#path
h() { local path=$1; [[ -n $path ]] && print -r -- "$path is"; for path in p q; do print -r -- $path; done; }; h /x
PATH=/usr/bin:/bin; k() { local -h path=/v; print -r -- $path $PATH }; k; print -r -- $path

--- path as a loop's and read's variable
( for path in /usr/bin /bin; do print -r -- $path $PATH; done )
( print -r -- '/bin' | read path; print -r -- $PATH )
print -r -- ${(t)path} ${+path} $+path ${(j.:.)path}

--- a scalar given to path is its one entry
path=/x; print -r -- $PATH $#path; PATH=/usr/bin:/bin; print -r -- $path

--- a function path wins, and unfunction takes it away
path() { print -r -- "mine: $*"; }
path; path has /bin; path basename a/b; print -r -- $(path dirname a/b) "$(path x | cat)"
echo a/b | path basename; path prepend /nowhere; print -r -- $+functions[path] ${PATH%%:*}
whence -w path; whence -f path; unfunction path; print -r -- $+functions[path]

--- an autoloaded path and an alias path win
mkdir fns; print -r -- 'print -r -- "loaded $*"' >fns/path; fpath=($PWD/fns $fpath); autoload -U path; path is x
unfunction path; alias path='print -r -- alias'
eval 'path basename a/b; print -r -- $(path basename a/b)'; whence -w path

--- the presets of other shells have no path
emulate zsh -c 'path basename a/b; print $?; whence -w path; print $+builtins[path]'

--- set -e goes on after basename of a name alone [divergence: zsh has no such builtin]
set -e; n=$(path basename x); print -r -- "$n"; n=$(path basename /); print -r -- "$n"
=== expect
x
/

--- set -e goes on after dirname of the root [divergence: zsh has no such builtin]
set -e; n=$(path dirname /); print -r -- "$n"; n=$(path dirname .); print -r -- "$n"
=== expect
/
.

--- set -e goes on after normalize of a normal path [divergence: zsh has no such builtin]
set -e; n=$(path normalize a/b); print -r -- "$n"; path normalize -q a//b; print -r -- on
=== expect
a/b
on
