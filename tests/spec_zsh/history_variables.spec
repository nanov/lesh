# The history variables (#262) against zsh. SAVEHIST and HISTSIZE are counts in
# both shells; lesh refuses a value that is not one, where zsh coerces it. lesh
# presets none of them: unset means lesh's own defaults.

--- an assigned count reads back
SAVEHIST=1000; HISTSIZE=50; echo "$SAVEHIST $HISTSIZE"

--- an unset count reads back unset, and assigning it again works
SAVEHIST=5; unset SAVEHIST; echo "${SAVEHIST-unset}"; SAVEHIST=7; echo "$SAVEHIST"

--- zero is a count
SAVEHIST=0; echo "$SAVEHIST"

--- a value that is not a count is refused and the old one kept [divergence: the owner's choice (#262); zsh coerces SAVEHIST=abc to 0 silently, and a history cap that quietly became 0 deletes history]
SAVEHIST=5; (SAVEHIST=abc) 2>/dev/null; echo "st=$? $SAVEHIST"
=== expect
st=1 5

--- a negative count is refused too [divergence: zsh coerces SAVEHIST=-3 to 0 and HISTSIZE=-3 to 1]
SAVEHIST=5 HISTSIZE=9; (SAVEHIST=-3) 2>/dev/null; echo "st=$?"; (HISTSIZE=-3) 2>/dev/null; echo "st=$? $SAVEHIST $HISTSIZE"
=== expect
st=1
st=1 5 9

--- the refusal names the variable and the value [divergence: zsh accepts the value silently]
(SAVEHIST=abc) 2>&1 | sed 's/^.*SAVEHIST/SAVEHIST/'
=== expect
SAVEHIST: 'abc' is not a non-negative integer

--- nothing is preset [divergence: zsh -f presets HISTSIZE=30 and SAVEHIST=0; lesh leaves them unset, meaning its own defaults - SAVEHIST=0 would save no history]
echo "${HISTSIZE-unset} ${SAVEHIST-unset} ${HISTFILE-unset} ${LESH_HISTDIR-unset}"
=== expect
unset unset unset unset
