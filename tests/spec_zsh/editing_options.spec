# The editing-mode pair (#262) against zsh. `vi` and `emacs` select one keymap,
# so turning either on turns the other off, and turning one off leaves both off.
# A script starts with neither, as zsh -f does. `set -o` is normalized through
# awk because zsh pads its listing wider than lesh does.

--- a script starts with neither mode
set -o | awk '$1 == "emacs" || $1 == "vi" { print $1, $2 }'

--- vi turns emacs off, and emacs turns vi off
set -o emacs; set -o vi; set -o | awk '$1 == "emacs" || $1 == "vi" { print $1, $2 }'
set -o emacs; set -o | awk '$1 == "emacs" || $1 == "vi" { print $1, $2 }'

--- turning the selected mode off leaves both off
set -o vi; set +o vi; set -o | awk '$1 == "emacs" || $1 == "vi" { print $1, $2 }'

--- turning the other mode off leaves the selected one on
set -o vi; set +o emacs; set -o | awk '$1 == "emacs" || $1 == "vi" { print $1, $2 }'

--- the restorable listing puts the mode back
set -o vi; saved=$(set +o); set -o emacs; eval "$saved"; set -o | awk '$1 == "emacs" || $1 == "vi" { print $1, $2 }'
