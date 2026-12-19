# The curated zsh layer where it meets the POSIX floor, pinned against dash.
#
# src/legacy/ carried brace expansion and array variables. #28 deleted it, and
# decision #86 put both in Phase 3, the curated zsh layer re-landed on the new
# core. #283 re-landed them, and arrays exist in every preset: each array case
# that used to assert dash's answer is a `[divergence: ...]` carrying zsh's,
# and ADR-0014 says why each one is safe for a POSIX script. Brace expansion is
# off in the sh preset this corpus runs under (#329). The zsh side of both features is tested against zsh itself, in
# tests/spec_zsh and tests/spec_zsh_native.
#
# Worth recording: legacy's brace expansion was BROKEN. `echo {a,b}` printed `b`
# rather than `a b`, `echo pre{1,2}post` printed `pre2post`, and
# `typeset -a a=(x y); echo $a` printed nothing at all.

# BRACES (#329, ADR-0018): this corpus runs lesh as `--emulate sh`, whose
# `ignorebraces` turns brace expansion off, as zsh's sh emulation and dash
# have it. These three were divergences while braces were always on.
--- a brace list is not an expansion under sh
echo {a,b}

--- a brace list with a prefix and a suffix is one word under sh
echo pre{1,2}post

--- a brace range is not an expansion under sh
echo {1..3}

# PERMANENT (#283, #329): under sh's `ksharrays` no unbraced subscript binds,
# whatever the name holds, so a scalar's `$a[1]` is POSIX text and this case
# stays asserted against dash.
--- a subscript after a parameter is literal text, not an array element
a=x
echo $a[1]

--- braces around a word list are a grouping keyword, not a list
{ echo grouped; }

--- an array assignment makes an array [divergence: dash reads the `(` as a syntax error and exits 2; lesh has zsh's arrays (#283), a syntax no POSIX script can contain, so no POSIX script changes meaning. Under sh's ksharrays `$a` is the first element (#345), as in zsh's sh emulation]
a=(x y)
echo ${#a} $a ${#a[@]} "${a[@]}"
=== expect
1 x 2 x y

# THE CONDITIONAL EXPRESSION (#320). `[[` is a reserved word in every mode, as in
# bash and zsh (owner, 2026-12-19), so a script that runs a command called `[[`
# gets the conditional where dash looks the name up and fails. ADR-0017 says why
# that is safe: no POSIX utility is called `[[`, and a script that relied on
# `[[: not found` was relying on an error. The semantics are pinned against zsh
# and bash in tests/spec_zsh_native and tests/spec_bash.
--- double brackets in command position are the conditional [divergence: dash runs a command called `[[`, which is not found, and exits 127 with a diagnostic]
[[ abc == a* && -n x ]] && echo yes
=== expect
yes

--- a malformed conditional is a syntax error [divergence: dash looks for a command called `[[` and reports it not found at 127]
[[ a b ]]
echo not reached
=== expect [status: 2] [stderr]

--- double brackets after a command name are arguments
echo [[ a ]]

# `$(<file)` is the file's contents (#296), read by the shell with no fork, as
# in ksh, zsh and bash. Pinned against both in tests/spec_zsh/capture_file.spec
# and tests/spec_bash/capture_file.spec.
--- a substitution of a lone input redirection is the file [divergence: dash runs the body as a command with only a redirection and substitutes nothing; ADR-0001 records it]
printf 'a\n\n' > f; x=$(<f); echo "[$x] $?"
=== expect
[a] 0
