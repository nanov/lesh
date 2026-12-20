# zsh's tied parameters (#367) are not bash's: under lesh's bash preset PATH
# is a plain variable and path, fpath and cdpath are ordinary names, as in
# `zsh --emulate sh` and in bash itself.

--- path is no view of PATH
PATH=/a:/b; echo "[${path-unset}] [${fpath-unset}] [${cdpath-unset}]"

--- an array named path leaves PATH alone
PATH=/usr/bin:/bin; path=(/x /y); echo "$PATH" "${path[@]}"

--- unset path leaves PATH alone
PATH=/usr/bin:/bin; path=(/x); unset path; echo "$PATH"

--- a scalar named cdpath leaves CDPATH alone
CDPATH=/a; cdpath=/b; echo "$CDPATH $cdpath"
