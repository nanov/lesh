# The curated zsh layer where it meets the POSIX floor, pinned against dash.
#
# src/legacy/ carried brace expansion and array variables. #28 deleted it, and
# decision #86 put both in Phase 3, the curated zsh layer re-landed on the new
# core. #283 re-landed them: brace expansion is always on, and arrays exist in
# every mode. Each case that used to assert dash's answer is now a
# `[divergence: ...]` carrying zsh's, and ADR-0014 says why each one is safe for
# a POSIX script. The zsh side of both features is tested against zsh itself, in
# tests/spec_zsh and tests/spec_zsh_native.
#
# Worth recording: legacy's brace expansion was BROKEN. `echo {a,b}` printed `b`
# rather than `a b`, `echo pre{1,2}post` printed `pre2post`, and
# `typeset -a a=(x y); echo $a` printed nothing at all.

--- a brace list is an expansion [divergence: dash prints the word as written; brace expansion is always on in lesh (#283), as it is in bash and zsh, and ADR-0001 records it]
echo {a,b}
=== expect
a b

--- a brace list takes a prefix and a suffix [divergence: as above]
echo pre{1,2}post
=== expect
pre1post pre2post

--- a brace range is an expansion [divergence: as above]
echo {1..3}
=== expect
1 2 3

# PERMANENT (#283): an unbraced subscript binds only to a name that holds an
# Array, or to anything at all under `set -o zsh`, which is off in every script.
# A scalar's unbraced subscript is POSIX text in this mode for good, so this case
# stays asserted against dash.
--- a subscript after a parameter is literal text, not an array element
a=x
echo $a[1]

--- braces around a word list are a grouping keyword, not a list
{ echo grouped; }

--- an array assignment makes an array [divergence: dash reads the `(` as a syntax error and exits 2; lesh has zsh's arrays (#283), a syntax no POSIX script can contain, so no POSIX script changes meaning]
a=(x y)
echo ${#a} $a
=== expect
2 x y
