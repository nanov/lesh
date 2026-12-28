# `emulate` (#286), in the lesh preset (#329), against `zsh -f`. A plain
# lesh answers `zsh`, as zsh does (#486). These cases predate
# `[[` (#320), so an option is read off `setopt`'s listing, which zsh measures from
# the defaults of the emulation in force: after `emulate sh`, an on `banghist`
# is listed and an on `shwordsplit` is not. `opts` filters the listing to the
# options these cases move, since the two shells list different things about
# the rest (lesh's own `autosuggest`, zsh -f's `norcs`).

# --- the emulation in force -----------------------------------------------------

--- emulate with no operand names the emulation
emulate; emulate sh; emulate; emulate ksh; emulate; emulate csh; emulate; emulate zsh; emulate

--- a name is read as zsh reads a shell's name [divergence: zsh reads bash as sh; lesh has a bash preset (#329, D3)]
emulate bash; emulate; emulate rksh; emulate; emulate whatever; emulate
=== expect
bash
ksh
zsh

--- a name zsh's letter rule knows is read the same
emulate rksh; emulate; emulate sh5; emulate; emulate csh; emulate; emulate zsh; emulate

--- emulate sh resets the portability options and leaves the rest
opts() { setopt | grep -xE '(no)?(shwordsplit|banghist|globsubst|ksharrays|nomatch|equals)' | tr '\n' ' '; echo; }
opts; emulate sh; opts; emulate zsh; opts

--- emulate -R resets every settable option
opts() { setopt | grep -xE '(no)?(shwordsplit|banghist|promptsubst|interactivecomments)' | tr '\n' ' '; echo; }
emulate -R sh; opts; emulate -R zsh; opts

--- emulate sh turns errexit and nounset back off, as zsh does
set -e -u; emulate sh; false; echo still here ${nosuch-unset}

--- emulate in a function is not local to it
opts() { setopt | grep -xE '(no)?(shwordsplit|banghist)' | tr '\n' ' '; echo; }
f() { emulate sh; }; f; opts; emulate

--- emulate -L is local to the function
opts() { setopt | grep -xE '(no)?(shwordsplit|banghist|localoptions|localtraps)' | tr '\n' ' '; echo; }
emulate zsh; f() { emulate -L sh; opts; emulate; }; f; opts; emulate

--- emulate -l lists what the emulation would set
zshrows() { grep -vxE '(no)?(basharrays|errorabort|lastpipe|newerthanmissing|rematcherrorstatus|rematchquoteliteral|zsharithmetic|zshdiagnostics|zshexpansion)'; }
emulate -l sh | head -5; emulate -l sh | zshrows | wc -l; emulate -lR ksh | zshrows | wc -l; emulate -lL zsh | grep local

--- emulate -l lists lesh's own options too [divergence: zsh has none of the nine; lesh's options are rows like zsh's and every preset sets them (#329)]
emulate -l sh | grep -xE '(no)?(basharrays|errorabort|lastpipe|newerthanmissing|rematcherrorstatus|rematchquoteliteral|zsharithmetic|zshdiagnostics|zshexpansion)'
=== expect
nobasharrays
noerrorabort
nolastpipe
newerthanmissing
norematcherrorstatus
norematchquoteliteral
nozsharithmetic
nozshdiagnostics
nozshexpansion

--- emulate with flags but no -c applies both
opts() { setopt | grep -xE '(no)?(ignorebraces|extendedglob|cbases)' | tr '\n' ' '; echo; }
setopt ignorebraces; emulate zsh -o extendedglob +o nomatch -o cbases; opts

# --- emulate -c ----------------------------------------------------------------

--- emulate -c runs under the emulation and puts everything back
opts() { setopt | grep -xE '(no)?(shwordsplit|banghist|extendedglob)' | tr '\n' ' '; echo; }
emulate zsh; emulate sh -c 'opts; emulate'; opts; emulate -R sh -o extendedglob -c 'opts'; opts; emulate

--- emulate -c returns the command's status
emulate sh -c 'false'; echo $?; emulate sh -c 'return 3' 2>/dev/null; echo $?

--- under emulate sh -c an unbraced subscript is not one
s=abc; emulate sh -c 'echo $s[1]'; echo $s[1]

--- a bad flag changes nothing
emulate zsh; emulate zsh -o fixallmybugs 'print This was executed, bad' 2>/dev/null; echo $?; emulate

--- emulate's diagnostics
for args in '-o' '-c' '-L zsh -c :' '-l zsh extra' 'zsh extra' '-Q' 'zsh -o nosuch'; do
  eval "emulate $args" 2>&1; echo $?
done

# --- sticky emulation ----------------------------------------------------------

--- a function defined under emulate -c runs under that emulation
opts() { setopt | grep -xE '(no)?(shwordsplit|banghist|cshnullglob)' | tr '\n' ' '; echo; }
emulate zsh; emulate -R sh -c 'shf() { opts; emulate; }'; opts; shf; opts; emulate

--- sticky emulations nest and come back
opts() { setopt | grep -xE '(no)?(shwordsplit|banghist|cshnullglob)' | tr '\n' ' '; echo; }
emulate -R sh -c 'shf() { opts; }'
emulate csh -c 'cshf() { opts; echo nested; shf; }'
cshf; opts

--- the same sticky emulation does not reinstall on entry
isalp() { setopt | grep -qx noalwayslastprompt && echo off || echo on; }
emulate sh -c 'inner() { setopt alwayslastprompt; }'
emulate csh -c 'cinner() { setopt alwayslastprompt; }'
emulate sh -c 'outer() { unsetopt alwayslastprompt; inner; isalp; unsetopt alwayslastprompt; cinner; isalp; }'
outer

--- the flags are part of the sticky emulation
opts() { setopt | grep -xE '(no)?(extendedglob|bareglobqual)' | tr '\n' ' '; echo; }
emulate zsh -o extendedglob -c 'inner() { setopt nobareglobqual; }'
emulate zsh -o extendedglob -c 'outer() { inner; opts; }'
outer; opts
emulate zsh -o extendedglob -o cbases -c 'outer2() { inner; opts; }'
outer2

--- a function defined inside a sticky function is sticky too
emulate zsh; emulate sh -c 'maker() { made() { emulate; }; }'; maker; made; emulate

# --- LOCAL_OPTIONS and LOCAL_TRAPS ---------------------------------------------

--- localoptions puts back the options the call was entered with
opts() { setopt | grep -xE '(no)?(cbases|extendedglob)' | tr '\n' ' '; echo; }
f() { setopt cbases; g; setopt localoptions; }; g() { setopt extendedglob; }; f; opts

--- localoptions counts as it is when the call returns
opts() { setopt | grep -xE '(no)?(cbases)' | tr '\n' ' '; echo; }
f() { setopt localoptions cbases; unsetopt localoptions; }; f; opts

--- localtraps puts back a trap the call set
trap 'echo outer' USR1
f() { setopt localtraps; trap 'echo inner' USR1; trap 'echo hup' HUP; trap; }; f; trap

--- without localtraps a trap the call set stays
f() { trap 'echo hup' HUP; }; f; trap

# --- how the shell was started ---------------------------------------------------

--- started as sh, the shell emulates sh
d=$(mktemp -d); ln -s "$TESTEE" "$d/sh"; "$d/sh" -c 'emulate; s=abc; echo $s[1]'; rm -r "$d"

--- --emulate names the emulation, and must come first with its argument
for m in ksh sh zsh; do "$TESTEE" --emulate $m -c 'emulate; s=abc; echo $s[1]'; done
"$TESTEE" -f --emulate sh 2>/dev/null; echo $?; "$TESTEE" --emulate 2>/dev/null; echo $?

--- plain emulate bash sets bashrematch, and banghist only at a prompt [divergence: zsh's bash is sh and neither is OPT_EMULATE; lesh's bash preset is its own (#346)]
emulate -R sh; emulate bash; [[ ab =~ (a)b ]]; echo "${BASH_REMATCH[@]}"; [[ -o banghist ]]; echo $?
emulate -R sh; emulate bash -c '[[ -o banghist ]]; echo $?; [[ ab =~ (a)b ]]; echo "${BASH_REMATCH[@]}"'
=== expect
ab a
1
1
ab a

--- a lone - ends emulate's options in every emulation (#347)
emulate sh; emulate - zsh; emulate; emulate ksh; emulate -L - zsh; emulate; emulate sh; emulate -; emulate zsh -; echo $?; emulate; emulate sh -o extendedglob -; echo $?; emulate
