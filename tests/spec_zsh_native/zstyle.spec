# zsh's `zstyle` (#372): the store and its lookups.

--- setting, listing, and the order of patterns
zstyle ':a:*' s 1 2 '3 4'; zstyle ':a:b' s x; zstyle '*' s star; zstyle ':a:b' t yes; zstyle ':a:b' t2 yes no
zstyle -e ':e:*' ev 'reply=(a "b c")'; zstyle '' empty 1; zstyle x y; zstyle -- p q "it's"; zstyle - p q2 r
zstyle; zstyle -L; zstyle -L ':a*'; zstyle -L ':a:b' s; zstyle -L nope; zstyle -L '*' s
zstyle ':a:b' s again; zstyle -L ':a:b'

--- which pattern wins
zstyle ':w:*:Sunday:*' p snow; zstyle ':w:europe:*' p rain; zstyle ':w:europe:Sunday:x' q 1; zstyle -s :w:europe:Sunday:foo p v; print $v
zstyle -s :w:europe:Monday:foo p v; print $v; zstyle -s :w:asia:Monday:foo p v; print $? "[$v]"
zstyle 'c?' f one; zstyle 'c*' f two; zstyle -s c1 f v; print $v; zstyle -s c12 f v; print $v
zstyle ':c:*' g all; zstyle ':c:x*' g part; zstyle ':c:xy' g text; for c in xy xz q; do zstyle -s :c:$c g v; print $v; done
zstyle ':c:*:(ssh|scp):*' h group; zstyle -s :c:a:scp:b h v; print $v; zstyle -s :c:a:sftp:b h v; print $?
zstyle ':c:*:<1-3>' n 1; zstyle -t :c:a:2 n; print $?; zstyle -t :c:a:4 n; print $?

--- extended patterns
setopt extendedglob; zstyle ':c:*^approximate*:functions' ignored '_*'; zstyle -s :c:x:functions ignored v; print $v
zstyle ':c:(#i)HO*' q 1; zstyle -t ':c:host' q; print $?

--- -s, -a and -b
zstyle ':a:*' s 1 2 '3 4'; zstyle ':a:*' on on; zstyle ':a:*' none; zstyle ':a:*' two yes yes; zstyle ':h:*' h k v k2 v2
zstyle -s :a:b s v; print $? $v; zstyle -s :a:b s v ,; print $? $v; zstyle -s :a:b s v ''; print $? $v
v=old; zstyle -s :a:b nope v; print $? "[$v]"; zstyle -s :a:b none v; print $? "[$v]"
zstyle -a :a:b s v; print $? $#v $v[3]; zstyle -a :a:b nope v; print $? $#v; zstyle -a :a:b none v; print $? $#v
for n in on s two none nope; do zstyle -b :a:b $n v; print $? $v; done
typeset -A h; zstyle -a :h:x h h; print $h[k2] ${#h}; a=(1 2 3); zstyle -s :a:b on 'a[2]'; print $a; zstyle -s :a:b on 'h[new]'; print $h[new]

--- -t, -T and -m
zstyle ':a:*' on on; zstyle ':a:*' s 1 2; zstyle ':a:*' two yes no; zstyle ':a:*' none
for o in -t -T; do for n in on s two none nope; do zstyle $o :a:b $n; print -n "$? "; zstyle $o :a:b $n x 2; print -n "$? "; done; print; done
zstyle -m :a:b on 'o*'; print $?; zstyle -m :a:b on 'x*'; print $?; zstyle -m :a:b nope '*'; print $?

--- -g and -d
zstyle ':a:*' s 1 2; zstyle ':a:*' t 3; zstyle ':b' s 4
zstyle -g v; print -l $v; zstyle -g v ':a:*'; print $? $v; zstyle -g v ':a:*' s; print $? $v; zstyle -g v ':a:*' no; print $? "[$v]"; zstyle -g v no; print $? "[$v]"
zstyle -d ':a:*' s no; zstyle -L; zstyle -d ':a:*'; zstyle -L; zstyle -d; zstyle; print $?; zstyle -d; print $?

--- a style that is code
zstyle -e ':e:*' s 'reply=(a "b c")' 'n=$((n+1))'; n=0; reply=mine; zstyle -a :e:x s v; print $? $#v $n ${+reply}
zstyle -e ':n:*' s 'n=9'; zstyle -s :n:x s v; print $? "[$v]" $n; zstyle -e ':z:*' s 'reply=yes; false'; zstyle -t :z:x s; print $?
f() { zstyle -s :d:x s v }; zstyle -e ':d:*' s 'reply=$ZSH_EVAL_CONTEXT'; f; print $v; zstyle -s :d:x s v; print $v
zstyle -e ':d:*' s 'zstyle -d; reply=${(j:,:)$(print a b)}'; zstyle -s :d:x s v; print $v; zstyle
zstyle -e ':l:*' s 'return 3; reply=1'; g() { zstyle -s :l:x s v; print in $? }; g; print $?
(zstyle -e ':l:*' s 'exit 4'; zstyle -s :l:x s v; print no); print $?
zstyle -e ':l:*' s 'nosuchcommand; reply=5'
zstyle -s :l:x s v; print $? $v

--- wrong calls
zstyle x; print $?; zstyle -s a b; print $?; zstyle -s a b c d e; print $?; zstyle -a a b c d; print $?; zstyle -t a; print $?; zstyle -m a b; print $?; zstyle -g; print $?
zstyle -q; print $?; zstyle -st a b c; print $?; zstyle -e a; print $?; zstyle '(a' b c; print $?; zstyle '[' b c; print $?; zstyle -L; print $?
readonly ro=1; zstyle a b c; (zstyle -s a b ro; print not here); (zstyle -s a b 1v; print not here); print end

--- in a substitution, a function, a trap and a pipeline
zstyle ':a:*' s 1; f() { local v; zstyle -s :a:x s v; print in $v }
print $(f; zstyle ':a:*' s 2; f; zstyle -L) $(zstyle -L); f; x=$(zstyle); print $x; cat <(zstyle) =(zstyle -L); zstyle -L | cat
trap 'zstyle ":a:*" s t; f' USR1; kill -USR1 $$; f; g() { zstyle ':a:*' s g }; g; f

--- its module
zmodload -e zsh/zutil; print $?; zstyle a b c; zmodload -e zsh/zutil; print $?; zmodload -Fe zsh/zutil +b:zstyle; print $?
print $builtins[zstyle]; whence -w zstyle; zmodload -ub zstyle; zmodload -F zsh/zutil -b:zstyle; whence -w zstyle; zstyle x y z
zmodload zsh/zutil; zstyle -L
