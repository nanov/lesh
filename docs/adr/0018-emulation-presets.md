# ADR-0018: Emulation presets

**Status:** Accepted
**Date:** 2026-12-19
**Supersedes:** ADR-0001's "brace expansion is always on"; ADR-0014's
Array-only fallback for `$f[i]` and `$#f`, and its `set -o zsh` defaults;
ADR-0016's `zsh` option and argv[0] rule; ADR-0017's keying of `[[` on
`set -o zsh`.

Issue #329. The design is `docs/research/emulation-presets-proposal.md`; the
owner's decisions on it are the issue's comment of 2026-12-19, and they accept
D1, D3, D4, D6-D11 and D13 as the proposal recommends.

## Context

Before this, one boolean, `set -o zsh`, chose between zsh's readings and sh's
for about twenty unrelated behaviours: how an Array element splits, whether
`readonly` is `typeset -r`, how a refused readonly write ends, how `=~` treats
a quoted byte, which wording a diagnostic uses. It was on at the prompt and off
in every script. `emulate` existed (ADR-0016) and set zsh's option rows, but
lesh's behaviour mostly read the boolean, so `emulate sh` and `set +o zsh`
did different subsets of the same job, and there was no way to ask for bash.

The owner's direction: every behavioural difference is an option, a preset
only sets options, and a plain lesh is fully zsh, scripts and `-c` included.

## Decision

**Six presets, one byte.** zsh's four emulations, zsh, sh, ksh and csh, plus
lesh's bash and lesh. Each option row's mask byte is `Z S K C B L E X`: one
bit per preset, then zsh's OPT_EMULATE and OPT_SPECIAL. The two new columns
are derived, not written out (`with_lesh_columns`, `runtime/zsh_options.h`):

- lesh = zsh on every row, with a `static_assert` that keeps it so until a row
  is meant to differ (D13);
- bash = sh, except that `ignorebraces` is off and `banghist` and `bashrematch`
  are on (D1).

**Lesh's own options.** Where zsh has no option for a difference, lesh adds
one, in a second table of the same shape, `kLeshTable`, kept apart so
`kTable` stays zsh 5.9's 185 rows:

| option | on in | when on |
|---|---|---|
| `errorabort` | zsh, lesh, ksh, csh, bash | a refused readonly write is zsh's error abort (status 1, contained by `eval`, `.` or a subshell); an external command's prefix fails only that command |
| `lastpipe` | zsh, lesh, ksh, csh | a pipeline's last stage runs in the shell (#399) |
| `newerthanmissing` | sh, ksh, bash | `-nt`/`-ot`: an existing file is newer than a missing one, in `[[`, `test` and `[` alike (D7) |
| `rematcherrorstatus` | bash | a `=~` regex that does not compile is status 2, not 1 |
| `rematchquoteliteral` | bash | a quoted byte in a `=~` operand matches itself |
| `zsharithmetic` | zsh, lesh, ksh, csh | arithmetic as zsh reads it: floating point, `#c`, `[#16]`, `^^`, a value read as an expression |
| `zshdiagnostics` | zsh, lesh, ksh, csh | diagnostics worded as zsh words them, `(eval):1: read-only variable: r` |
| `zshexpansion` | zsh, lesh, csh | expansion as zsh reads it: `${x:t}`, `$=x`, `$~x`, `$+x`, `$[1+1]`, an empty last field where a value ends at a separator (#499); `[]` is a set of nothing and `[!]` any one character, a `[` or `(` that nothing closes is a bad pattern (#511), and a stage of a pipeline is placed by the word past `noglob` and `-` (#510) |

Each carries OPT_EMULATE, so `emulate sh` resets it as it resets zsh's
behaviour rows. Rows are numbered across both tables (zsh's first), and
`setopt`, `emulate`, `emulate -l`, `[[ -o ]]` and the listing read both.

**What lesh reads is one word.** The thirty rows lesh's behaviour reads
(`kOptNames` in `runtime/zsh_options.h`, among them `shwordsplit`,
`globsubst`, `ksharrays`, the three `local*` rows, the six above and the
nine of #338-#344) live in `options::flags`, a `uint32_t`
indexed by `zsh_opt::opt`. A read is one AND. The expander copies the word once
when it is built, and `[[` no longer looks anything up per evaluation:
`zsh_option_on()`'s row-to-home table is built at compile time from the two
tables, so the function-local static and its guard are gone. Every other row
is lesh's own `set -o` field (`errexit`, `clobber` as `noclobber`, ...) or a
recorded bit, as before.

**Every branch reads its option.** The proposal's section 1 lists the 23
places: Array elements split under `shwordsplit` and are patterns under
`globsubst`, separately; an unbraced `$f[i]` takes no subscript under
`ksharrays` and `$#f` no count under `posixidentifiers`, whatever `f` holds
(D6: the Array-only fallback of ADR-0014 is gone, as zsh has none); a `[[`
pattern's expansion is text without `globsubst`; `readonly` is `typeset -r`
without `posixbuiltins`, which also decides `typeset +r`; and the lesh options
above. Brace expansion is off under `ignorebraces`, which only the sh preset
sets (D5 as the owner decided it).

**Selection.** `emulate NAME`, `--emulate NAME` and argv[0]'s basename all read
a name the same way (D3): `lesh`, `zsh`, `bash`, `sh`, `ksh`, `csh` exactly,
and `dash` as sh; after a leading `r`, the exact names again; then zsh's first
letter, `c` csh, `k` ksh, `s` sh, `b` bash and `z` zsh; anything else is lesh.
A shell started under any other name, `lesh` included, is the lesh preset, at
the prompt, in a script and under `-c`. `emulate` alone prints the preset in
force, and for the lesh preset that is `zsh` (D10, changed by #486): oh-my-zsh
and other zsh code compare it with `zsh` and stop on anything else. For the same
reason `$ZSH_VERSION` is `5.9` in the lesh and zsh presets. `$LESH_VERSION` is
set beside it, and tells lesh from zsh.

**Where the lesh and zsh presets differ.** In a script and under `-c`, nowhere:
every option row is equal (the `static_assert` above), and no code asks which of
the two is in force. At a prompt a plain lesh starts with `autocd`,
`autopushd`, `pushdignoredups` and `pushdminus` on (#415), and `--emulate zsh`
does not.

**`set -o zsh` is kept as an alias.** `set -o zsh` is `emulate zsh` and
`set +o zsh` is `emulate sh`, the same on the command line. It is no longer an
option: `set -o` does not list it, so `set +o`'s re-inputtable listing cannot
restore a preset by accident.

**The command line applies over the preset.** `main` installs the preset
(`-R`), then `-o zsh`/`+o zsh` if given, then only the options the command
line named. It used to assign the whole option struct after the preset, which
put back every row the preset had set: `lesh --emulate csh` lost csh's
`nounset`, and a plain lesh lost zsh's `notify`. The parser finds which options
were named with the two-seed probe it already used for `-i`: the probe starts
with every option inverted, and a row that comes back equal in both was
written. `-o` and `+o` also take any zsh option name (#319 item 8), applied
after lesh's own.

**The corpora run under their preset (D11).** spec_dash runs lesh as
`--emulate sh`; spec_bash as `--emulate bash`; spec_zsh runs both shells as
`-o shwordsplit -o globsubst +o nomatch`, which is not a preset, since sh would
also turn on `ksharrays`; spec_zsh_native runs a plain lesh. The yash suite
already invokes the testee as `sh`. A default-constructed `shell_state` is the
lesh preset; a unit test asserting POSIX's answer installs sh.

## Consequences

- **Scripts are zsh now.** A plain `lesh script` or `lesh -c` reads as zsh
  wherever an option decides: an unquoted scalar or Array element is one
  field and is not globbed (#336, #337); `$s[1]` and `$#s` subscript and count a scalar; a refused
  readonly write is status 1 and an `eval` contains it, worded `(eval):1:
  read-only variable: r`; `readonly` in a function is local; `[[ ==` takes an
  expansion as text; a quoted `=~` byte loses only its quotes; a bad regex is
  status 1; `-nt`/`-ot` with a missing file are false, in `test` and `[` too;
  `$-` carries `b` (`notify`). A script that wants sh says `emulate sh` or
  runs as `sh`.
- **The seven behaviours that existed only the sh way are built** (#338-#344).
  `nomatch` (with `nullglob` and `cshnullglob`), `octalzeroes`,
  `cprecedences`, `bsdecho`, `equals`, `functionargzero` and `shortloops`
  (with `shortrepeat`) are each read from the word, so the lesh preset behaves
  as `zsh -f` does and the sh and bash presets as before. `echo` in the sh
  preset has been dash's since 2026-12-24 (owner, #468): `-n` is its only option
  and it always reads backslash escapes, where zsh's `emulate sh` turns them
  off. zsh's alternate loop
  forms (`for x (a b)`, a brace body, `repeat`, `foreach ... end`) are its
  grammar rather than an option, and zsh takes them under every emulation;
  real bash and ksh take a for loop's brace body too. Every preset parses
  them except sh's, which refuses them as dash does. That is the one place
  the sh preset parts from `zsh -c 'emulate sh'` on grammar: setting
  shortloops or shortrepeat there brings the forms back with the short
  bodies, which follow the option bit in any preset, as zsh's do. Before these, `shwordsplit` and `globsubst` were
  built for every expansion (#336, #337):
  without them an unquoted scalar, an operator's result and each positional
  parameter are one field, an empty one none, and a value is never a pattern,
  to a glob or to a `case`, trim or replacement pattern. A command substitution
  still splits, as zsh's does; arithmetic does not. `${=x}` and `${~x}` force either for one expansion.
- **`ksharrays` is built in full** (#345; this bullet said it was not, until
  then). Under it subscripts count from 0 and a name without one is its first
  element, `$a` = `${a[0]}`, for reads, element writes, `typeset`, `unset`,
  arithmetic, and a scalar write or `+=` without a subscript. Where bash and
  zsh disagree, `ksharrays` alone follows zsh, whose option it is:
  `unset 'a[i]'` blanks the element, a scalar's subscript is a character, a
  write past the end fills the gap, `${a[i,j]}` is a range.
- **The bash preset takes bash's array rules** (#349, the owner's decision of
  2026-12-24, which replaced zsh's there). `a[9]=x` sets element 9 and nothing
  before it, `unset 'a[i]'` takes the element away, `${s[0]}` is the whole
  scalar and `${s[1]}` is unset, and `${a[1,3]}` is arithmetic's comma, element
  3. They hang on `basharrays` (ADR-0022), so there is no new option and the
  other presets keep their rules.
  - Storage: an Array holds its set elements packed, as before. One with a gap
    also has a sorted list of their indices, which goes when the last gap
    closes. A dense Array pays one null test for it.
  - Only `basharrays` opens a gap, and how an Array is read depends on whether
    it has one. `emulate` therefore converts nothing, and an Array with gaps
    comes back unchanged from a function that says `emulate -L zsh`. In the
    other presets `$a[5]` on such an Array is the element at that place,
    `$#a` counts the set ones and a write to one element goes to its place. A
    write of a list or a range fills the gaps with empty elements first, and is
    refused as "array too large" when there would be too many.
  - `typeset -U` closes an Array's gaps, since it removes elements anyway.
- **Any switch into the bash preset sets `bashrematch`, and `banghist` at a
  prompt**, plain
  `emulate bash` and `emulate bash -c` included (#346). In zsh neither is
  OPT_EMULATE, so only `emulate -R`, `--emulate` and argv[0] set them, but
  lesh's bash preset is its own. The rule is one-way: leaving bash for another
  preset follows zsh, where a plain `emulate` leaves non-OPT_EMULATE options alone.
- **`shopt` is a builtin of the bash preset alone** (#469), over the table in
  `src/runtime/shopt.h`. A name that says what an option of zsh's says
  (`nullglob`, `dotglob`, `extglob`, `failglob`, `nocasematch` and others)
  sets that option's bit. The names only bash has are bits of `options::shopts`,
  set while a value is not bash's default, so the word is zero in every script
  that asks for none. Names of the line editor, the history and completion are
  accepted and do nothing. A name whose other value would change what a script
  computes, and that lesh does not implement (`compat31` to `compat44`,
  `localvar_unset` and others), is refused with status 1.
- Three more rows of the bash column part from sh for it: `aliases`,
  `appendhistory` and `posixbuiltins` are off. At a prompt `aliases` is turned
  on, as bash's `expand_aliases` is, and `banghist` is on only there.
- **bash's command line** (#469) is read by its own parser
  (`parse_bash_options`), and only when the name lesh was started as, or
  `--emulate`, says bash. A plain bash prompt still reads `$ENV` or `~/.leshrc`,
  not `~/.bashrc`: that file is read where `--rcfile` names it. `-l` reads
  `/etc/profile` and the first of `~/.bash_profile`, `~/.bash_login` and
  `~/.profile`; a script reads `$BASH_ENV`. `-r` and `-D` are refused.
  An exported `$SHELLOPTS` or `$BASHOPTS` is computed for each child, so the
  environment block is built anew for every command while one is exported.
- **Errors, traps and scope in the bash preset** (#469) are bash's. Too many
  operands to a special builtin go back to the top of the script; a failed
  expansion takes the rest of its line. ERR, DEBUG and RETURN are off inside a
  function unless `set -E` or `set -T` passes them on. An assignment before a
  function, `eval`, `.` or `unset` is a binding of its own that `unset` can
  take away. `set -o posix` turns on `posixbuiltins` and `aliases`, and with
  them POSIX's list of errors that end a script. `keyword` and `onecmd` are
  refused. A function lists in lesh's own layout, as in every preset.
- **bash's `complete`, `compgen`, `compopt`, `history`, `fc` and `bind`** (#469)
  are commands of the bash preset. `complete` keeps its specs in a table that
  `compgen`, scripts and Tab read (#487, ADR-0026). `history`
  is a list of its own beside lesh's store, which `history -c` and `-d` never
  touch, and `$HISTFILE` is read and written only where a script or the user
  sets it. `bind` reads and writes lesh's keymaps: a readline function lesh has
  no action for is accepted and the key keeps what it had. lesh's own
  `bind KEYS ACTION`, `-a`, `-N` and `-r '<C-x>'` work there too, while a bare
  `bind` and `bind -l` answer as bash does.
- **Namerefs** (`declare -n`, #469) are the bash preset's too. A nameref is an
  entry of the variable table that is not assigned, so a read of any other
  variable never meets the test, and a write shares the one test a layered
  `$( )` already has (`src/runtime/nameref.cpp`). The questions "is it
  readonly, an array, a hash" test one word more. One that names itself in a
  function, `local -n x=x`, is reported and unset, where bash reaches the
  outer x.
- **`banghist` is on and `rmstarsilent` off in the lesh preset, as in zsh, and
  both now act at the prompt** (#512). Until then only a shell on a pipe
  (`lesh -fis`) expanded a `!`. The terminal session expands an accepted line
  before it is recorded, so the history, `preexec` and the shell see the result;
  `next_typed` does it for the pipe. Neither is on the way of `-c`, a script,
  `eval`, `.` or `lesh.cmd`. The bash preset's editor still expands nothing,
  although its `banghist` is on. Where lesh parts from zsh:
  - A `!` before a closing `"` is text (`"hi!"`), where zsh reads on into the
    next line. A `!` in a comment is text with `interactivecomments` off too,
    because lesh always reads comments at a prompt.
  - The `!` of a `$!` is the parameter's (#513): `$(ps -p $!)`, `$!|cat`,
    `kill $!||:`, `$!>f`. zsh looks for an event there, and reads on after
    `"$!"`. `$!` stays an event as in zsh before a letter, a digit or one of
    `! $ ? # { * ^ : % _`, and before a `-` with a digit behind it (`$!-2`).
    The rule is `ends_parameter` in `runtime/history_expand.h`; the expansion,
    the highlighter and the automatic popup all read it.
  - An event's number is its place in `history`, where lesh lists a repeated
    line once.
  - After an event that is not there, lesh prints the message alone; zsh also
    prints what it had expanded so far.
  - `rm *` in an empty folder fails with "no matches found" and no question.
    `rm {a,b}/*` asks once and shows the folder as typed. Ctrl-C at the question
    is status 130, in zsh 1.
- `emulate -l` lists lesh's seven options too, so its line counts are seven more
  than zsh's; tests/spec_zsh_native/emulate.spec records that as a divergence.
- Conformance runs the testee as `sh`, whose preset differs from the old
  sh start in one way that reaches a script: brace expansion is off.

## Performance

Measured on release, median of nine runs of a 1e6-iteration loop, before
(1bbb6b0) and after, back to back on the same machine:

| loop | before | after |
|---|---|---|
| `while [[ $i -lt 1000000 ]]; do i=$((i+1)); done` | 192.8 ms | 188.9 ms |
| `while [ $i -lt 1000000 ]; do :; i=$((i+1)); done` | 391.2 ms | 384.7 ms |
