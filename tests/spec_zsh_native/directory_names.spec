# zsh_directory_name naming a directory for the prompt and `(D)` (#347).

--- directory names: the function is asked in %~ and (D)
mkdir -p foo/bar/rod; mydir=$PWD/foo
zsh_directory_name() { if [[ $1 = d && $2 = */bar/rod ]]; then reply=(barmy $((${#2}-4))); else return 1; fi }
cd ~mydir/bar/rod; print -P %~; print -P '%1~ %2~'; hash -d q=$mydir/bar; print -P %~; unfunction zsh_directory_name; print -P %~; print ${(D)PWD}

--- directory names: any directory
zsh_directory_name() { [[ $1 = d ]] || return 1; reply=(all ${#2}) }
cd /usr; print -P %~; print ${(D)PWD}; print -P '%/ %d %c %.'; HOME=/usr; print -P %~

--- directory names: the function in a trace, and only where the directory is shown
mkdir long; cd long; zsh_directory_name() {
 emulate -L zsh
 [[ $2 = */long ]] && reply=(L ${#2})
}
fn() { PS4='+%N:%i> '; setopt localoptions xtrace
 local d=${(%):-%~}
 print $d; }
fn 2>&1 | sed "s:/[^ ]*/long :DIR :;s/L [0-9]*/L N/"
