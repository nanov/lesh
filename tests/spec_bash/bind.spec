# bash's `bind` (#469). The keys the two line editors come with differ, so a
# case asks only about the ones it binds.

--- bind: the statuses of what is wrong
bind -Z 2>/dev/null; echo $?; bind -q 2>/dev/null; echo $?; bind -q nope; echo $?; bind -u nope; echo $?
bind -m nope; echo $?; bind; echo $?; bind garbage; echo $?; bind '"\C-ga": nope'; echo $?; bind -f nofile; echo $?
bind -x junk; echo $?; bind -x '"\C-g'; echo $?; bind -x '"\C-g"'; echo $?; bind 'set nope on'; echo $?

--- bind: a key and its function, there and back
bind '"\C-ga": copy-region-as-kill'; bind '"\C-ga": transpose-words' '"\C-gb":undo' '"\C-gc": UNDO  # why'
bind -q transpose-words | grep -o '"\\C-ga"'; bind -p | grep -F '\C-g' | grep -v abort | sort
bind -r '\C-ga'; echo $?; bind -p | grep -cF '\C-ga'; bind -u undo; bind -q undo; echo $?; bind -r '\C-ga'; echo $?
bind -l | grep -c .; bind -l | grep '^y'; bind -p dump-macros; bind -P dump-macros

--- bind: key strings and key names
bind '"\e\C-g": transpose-words' '"\001\x02": transpose-words' '"\\q": transpose-words' '"\"r": transpose-words'
bind '"\t\n": transpose-words' 'Control-w: transpose-words' 'C-ab: transpose-words' 'DEL: transpose-words'
bind -p | grep 'transpose-words' | grep -vE 'shell|"\\et"' | sort

--- bind: macros
bind '"\C-gm": "a \"b\" \\ \n\t\e[A"'; bind -s; bind -S; bind '"\C-gn": "open'; bind -s | grep -c .; bind -r '\C-gm'; bind -s

--- bind: commands
bind -x '"\C-gb": echo "$x" \\ '\''b'\'; bind -x '"\C-ga": "echo q"'; bind -x '"\C-gc" "echo \"r\""'; echo $?
bind -X; bind -x '"\C-ga": new'; bind '"\C-gb": undo'; bind -r '\C-gc'; bind -X
bind -m vi-command -x '"q": in vi'; bind -m vi-command -X; bind -X | grep -c vi; f() { bind -X; }; x=$(f | cat); echo "$x"

--- bind: variables
bind 'set completion-ignore-case on' 'set show-all-if-ambiguous' 'SET Colored-Stats 1' 'set mark-directories no'
bind 'set bell-style none' 'set comment-begin ;;' 'set completion-query-items 5'; bind 'set keymap nope'
bind -v | grep -E 'ignore-case|ambig|colored-stats|mark-dir|bell-style|comment|query'; bind -V | grep bell-style
bind 'set keymap vi-insert'; bind '"\C-gz": undo'; bind -m vi-insert -q undo | grep -c gz; bind -m emacs -q undo | grep -c gz

--- bind: the editing mode is set -o's
bind 'set editing-mode vi'; bind -v | grep -E 'editing-mode|keymap'
set -o emacs; bind -v | grep editing-mode; set -o vi; bind -v | grep editing-mode; bind 'set editing-mode foo'; echo $?

--- bind: a prefix keymap
bind -m emacs-ctlx '"g": transpose-words'; bind -m emacs-meta '"g": transpose-words'
bind -p | grep -E '"(\\C-x|\\e)g"'; bind -m emacs-ctlx -r g; bind -p | grep -cF '"\C-xg"'

--- bind: an inputrc file
printf '# c\n\n  "\\C-ga": transpose-words\n$if mode=vi\n"\\C-gb": transpose-words\n$else\n"\\C-gc": transpose-words\n$endif\n' > rc
printf '$if Bash\nset bell-style none\n$if term=nope\nset comment-begin a\n$else\nset comment-begin b\n$endif\n$endif\n$include inc\n' >> rc
echo '"\C-gd": transpose-words' > inc; bind -f rc; echo $?; bind -p | grep '"\\C-g.": trans'; bind -v | grep -E 'bell-s|comment'; rm rc inc
