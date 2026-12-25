# $COLUMNS and $LINES without a terminal (#486): zsh has them, as 0. The runner
# gives each case a session of its own, so /dev/tty is no terminal either.

--- both are 0 where there is no terminal
echo $COLUMNS-$LINES-${+COLUMNS}-${(t)COLUMNS}; (( x = COLUMNS / 2 )); echo $x; echo ${(l.COLUMNS..-.):-ab}

--- they can be set, unset and made local
f() { local COLUMNS=5; echo $COLUMNS; }; f; echo $COLUMNS; COLUMNS=7; echo $COLUMNS; unset COLUMNS; echo ${+COLUMNS}
