# #329 emulation presets: proposed contents for approval

Research only; no source was changed. Tree: `main` at 5a2d12e. Shells measured
on this machine: `zsh -f` 5.9, `/opt/homebrew/bin/bash` 5.3.20, `/bin/ksh`
93u+ 2012-08-01, `/bin/dash`, and `build/release/lesh` (built from HEAD at
13:06, one minute after the last commit).

Binding direction (issue #329, owner comments of 2026-12-19): presets lesh,
zsh, bash, sh, ksh, plus csh from #286; no dash preset; every behavioural
difference is an option and a preset only sets options; a zsh option where zsh
has one, otherwise a lesh option named for the behaviour; `[[` is reserved in
every preset; a plain `lesh script` starts in the lesh preset, which equals zsh
for now.

How each column was filled:

- **zsh, sh, ksh, csh** on zsh rows: `zsh -f -c 'emulate -lR X'`. I re-derived
  all four columns live and compared them with `src/runtime/zsh_options.h`:
  0 mismatches over 185 rows.
- **lesh** = zsh on every row, as the owner ruled.
- **bash** on zsh rows: what bash 5.3 does by default (`shopt -p`, `set -o`,
  measured behaviour), mapped onto the zsh option of the same meaning. Where
  bash has no counterpart, the sh value.
- **lesh-only rows**: zsh/lesh = `zsh -f`; bash = bash 5.3; sh = POSIX as the
  yash suite and spec_dash measure it; ksh = zsh's `emulate ksh` unless noted.

---

## 1. Where lesh branches today

Every reader of `opts().zsh`, of `current_emulation()`, and of the zsh rows.
"Key on" is the option the branch should read instead.

| # | file:line | behaviour today | key on |
|---|---|---|---|
| 1 | `src/runtime/expander.cpp:929` | Unquoted Array element: with `zsh`, one field each, empties dropped, not globbed; without, split and globbed as `$@` | **`shwordsplit`** for the split, **`globsubst`** for the glob. They are separate options in zsh (`setopt shwordsplit` alone gives `<x><y><z>`, no glob), so the branch becomes two tests. Both drop empty elements. |
| 2 | `src/runtime/expander.cpp:1200` | Same rule for a single element `$a[i]` / `${a[i]-x}` | **`shwordsplit`** (+ `globsubst`) |
| 3 | `src/runtime/expander.cpp:1124` | Unbraced `$f[i]` takes a subscript: always with `zsh`, otherwise only when `f` holds an Array | **`ksharrays`** (off: subscript; on: `$f[1]` is `$f` then `[1]`). Measured: `zsh -f -o ksharrays` and bash both print `x[1]`. See decision D6 on the Array-only fallback. |
| 4 | `src/runtime/expander.cpp:1135` | `$#f` is a count: always with `zsh`, otherwise only for an Array | **`posixidentifiers`** (on: `$#` then `f`). Measured: `zsh -f -o posixidentifiers` prints `0a`, as bash and zsh's sh/ksh emulation do. |
| 5 | `src/runtime/expander.cpp:2605` | `[[ x == $p ]]`: the expansion is text when `zsh && !globsubst` | **`globsubst`** only; the `zsh` term goes. With globsubst on in sh/ksh/bash the result is the same as today. |
| 6 | `src/runtime/expander.cpp:2606` | `=~` operand: quoted bytes are literal (escaped for regcomp) without `zsh`; quotes simply removed with it | new **`rematchquoteliteral`** (on: bash). Measured `[[ abc =~ a"."c ]]`: bash 1, zsh/zsh-sh/zsh-ksh/ksh93 0. |
| 7 | `src/runtime/conditional.cpp:289` | `[[ a -nt missing ]]`: false with `zsh`, true without | new **`newerthanmissing`** (on: an existing file is newer than a missing one). D7 asks whether it also governs `test`. |
| 8 | `src/runtime/builtins.cpp:613-639` | `test`/`[`: `-nt`/`-ot` against a missing file always uses the bash/POSIX answer, in every mode. Not keyed today. | **`newerthanmissing`** (see D7). yash's `test-p.tst` asserts the bash answer, as POSIX.1-2024 does; zsh and dash both answer false. |
| 9 | `src/runtime/conditional.cpp:317` | A regex that does not compile: status 1 with `zsh`, 2 without | new **`rematcherrorstatus`** (on: status 2, bash). zsh in all emulations returns 1; ksh93 returns 1. |
| 10 | `src/runtime/conditional.cpp:335-337` | `BASH_REMATCH` instead of `MATCH`/`match` when the emulation is sh or ksh, or `bashrematch` is set | **`bashrematch`** only. #319 item 9 already says zsh 5.9 fills it only with the option. The emulation test goes. |
| 11 | `src/runtime/conditional.cpp:310` | `=~` case-blind when `casematch` is off | already **`casematch`**; on in every preset (bash `nocasematch` is off). No change. |
| 12 | `src/runtime/builtins.cpp:987` | `readonly` is `typeset -r` with `zsh` (local in a function, listed as `typeset -r`) | **`posixbuiltins`** (off: zsh's). zsh's manual says this, and `f() { readonly q=1; }; f; echo $q` prints `1` under zsh's sh and ksh emulation, empty under zsh. |
| 13 | `src/runtime/builtin_typeset.cpp:644` | `typeset +r` on a readonly name: silently unmarks with `zsh`, refuses without | **`posixbuiltins`**. zsh-sh and zsh-ksh refuse, as the code comment already says. |
| 14 | `src/runtime/builtins.cpp:1029`, `:1160`, `:3845`; `src/runtime/executor.cpp:3451` | A refused readonly write (assignment, `export`, `readonly`, `unset`, `typeset`, `read`, `printf -v`): with `zsh`, zsh's error abort, status 1, contained by the nearest `eval`, `.` or subshell; without, POSIX 2.8.1, exit status 2, and `eval` does not contain it | new **`errorabort`** (on: zsh's). Not `posixbuiltins`: zsh with posixbuiltins on (its sh emulation) still aborts with status 1 and still lets `eval` contain it. See D8 for bash. |
| 15 | `src/runtime/executor.cpp:4209` | `readonly r; r=2 /bin/echo`: with `zsh` only that command fails (status 1) and the script goes on, because zsh applies the prefix in the child | **`errorabort`**, same family (zsh does this in every emulation). bash prints a warning and runs the command; dash exits 2. D8. |
| 16 | `src/runtime/shell_state.cpp:895` | Readonly refusal worded `(eval):1: read-only variable: r` with `zsh`, `r: is read only` without | new **`zshdiagnostics`**. D9. |
| 17 | `src/runtime/builtin_typeset.cpp:67` | `typeset`/`local`/`setopt`/`emulate` diagnostics prefixed `(eval):local:1:` with `zsh` | **`zshdiagnostics`** |
| 18 | `src/runtime/executor.h:369` | `make_expander` snapshots `opts().zsh` into the expander for rows 1-6 | snapshots the option word instead (section 4) |
| 19 | `src/runtime/shell_state.cpp:2122` | `install_emulation` sets `zsh` on for zsh/csh, off for sh/ksh | goes away: the preset's rows set the options rows 1-17 read |
| 20 | `src/main.cpp:310-320`, `src/runtime/invocation.cpp:150` | `-o zsh` on the command line; default on interactively, off in scripts, or by named emulation | goes away (D2). A plain script and an interactive shell both start in the lesh preset. |
| 21 | `src/main.cpp:68-82`, `src/runtime/zsh_options.h:139-150` | argv[0]/`--emulate`: zsh's letter rule; `b...` → sh, anything else → zsh | `bash` → bash preset, `lesh` → lesh preset (D3) |
| 22 | `src/runtime/builtin_typeset.cpp:912`, `:1057` | `setopt` listing measured from the current emulation; `emulate` prints its name | measured from the current **preset**; prints `lesh` in a plain shell (D10) |
| 23 | (to be built, #331) | Last pipeline stage always forks today: `echo a \| read v` leaves `v` empty in every mode | new **`lastpipe`** (bash's own `shopt` name, which names the behaviour; zsh has no option). Measured: zsh forks the last stage only under `emulate sh`. That is keyed on the emulation inside zsh, not on an option: setting every sh option by hand in zsh mode keeps it in the shell. |

Not branches, but found on the way:

- **`src/main.cpp:289-291` loses part of an emulation.** It installs the
  emulation and then assigns `mutable_opts() = inv.options`, which overwrites
  the rows whose home is lesh's own table. `lesh --emulate csh` has `nounset`
  off where `zsh -f -c 'emulate -R csh'` has `unset` off (nounset on). A plain
  `lesh` has `notify` off where `zsh -f` has it on. The presets work will hit
  this immediately: the install must come after the command-line defaults, and
  the command line's explicit `-o`/`+o` after that.
- **`src/runtime/builtins.cpp:61-64`, the comment on `echo`, is stale.** It says
  echo interprets escapes as dash does. It does not: `lesh -c 'echo "a\nb"'`
  prints `a\nb` in every mode. That is `bsdecho` on (bash, zsh-sh, ksh93); dash
  and zsh mode print two lines.
- `[[ a =~ $re ]]` with a bad regex under `emulate zsh` prints
  `lesh:1:9: failed to compile regex`, not zsh's `zsh:1:` form. That is a #319
  item, not a preset question.

---

## 2. Preset table

`on`/`-` = the option's value. **Impl** says what lesh does with the row today:
**R** = lesh reads it (or will, after section 1); **fixed: X** = lesh behaves
one way in every mode, shown as X, and the preset only sets an inert bit until
the behaviour is built; **inert** = editor, history or job-control setting, no
visible effect in a script.

### 2a. zsh rows that differ between presets (the 59 of 185 where zsh, sh, ksh and csh disagree, plus `bashrematch`)

| option | lesh | zsh | bash | sh | ksh | csh | impl | note |
|---|---|---|---|---|---|---|---|---|
| aliasfuncdef | - | - | on | on | on | - | fixed | |
| appendcreate | - | - | on | on | on | - | fixed | bash `set -C; : >>new` creates |
| badpattern | on | on | - | - | - | on | fixed | |
| banghist | on | on | on | - | - | on | inert | bash `histexpand` on interactively |
| bareglobqual | on | on | - | - | - | - | fixed: off | |
| bgnice | on | on | - | - | - | on | inert | |
| **bashrematch** | - | - | **on** | - | - | - | **R** | not a zsh/sh/ksh difference; listed because bash differs |
| bsdecho | - | - | on | on | - | - | fixed: **on** | lesh's echo never interprets escapes, so zsh/lesh mode is wrong today |
| checkjobs | on | on | - | - | - | - | inert | |
| checkrunningjobs | on | on | - | - | - | - | inert | |
| cprecedences | - | - | on | on | on | on | fixed: **on** | `$((x<<1+1))`, x=1: zsh 3, others 4; lesh 4 in zsh mode |
| cshjunkiehistory | - | - | - | - | - | on | inert | |
| cshjunkieloops | - | - | - | - | - | on | fixed: off | |
| cshjunkiequotes | - | - | - | - | - | on | fixed: off | |
| cshnullcmd | - | - | - | - | - | on | fixed: off | |
| cshnullglob | - | - | - | - | - | on | fixed: off | |
| equals | on | on | - | - | - | - | fixed: **off** | `echo =ls`: zsh `/bin/ls`, lesh `=ls` |
| evallineno | on | on | - | - | - | - | fixed | |
| extendedhistory | - | - | - | - | - | on | inert | |
| functionargzero | on | on | - | - | - | on | fixed: **off** | `$0` in a function: zsh `f`, lesh the script |
| globalexport | on | on | - | - | - | - | fixed | |
| globassign | - | - | - | - | - | on | fixed: off | |
| **globsubst** | - | - | on | on | on | on | **R** in `[[`; fixed: **on** elsewhere | lesh globs every unquoted expansion's value; `case $p` and `x=/*; set -- $x` are wrong in zsh mode today (#328) |
| hup | on | on | - | - | - | - | inert | |
| ignorebraces | - | - | **-** | on | - | - | fixed: **off** | bash braceexpand on. Today lesh always expands braces (ADR-0014). D5 |
| interactivecomments | - | - | on | on | on | - | fixed: on | zsh -f takes `#` comments in a script anyway; only the interactive prompt differs |
| **ksharrays** | - | - | on | on | on | - | **R** (row 3); fixed: **off** otherwise | 0-based subscripts, `$a` = `${a[0]}`: not built. D6 |
| kshautoload | - | - | on | on | on | - | fixed | no autoload |
| kshglob | - | - | - | - | on | - | fixed: off | bash's `[[ == ]]` takes `@(a\|b)` even with extglob off (measured); #328 |
| kshoptionprint | - | - | - | - | on | - | fixed | |
| localoptions | - | - | - | - | on | - | R | |
| localtraps | - | - | - | - | on | - | R | |
| multifuncdef | on | on | - | - | - | - | fixed | |
| multios | on | on | - | - | - | - | fixed: off | |
| nomatch | on | on | - | - | - | on | fixed: **off** | `echo /nonexist*`: zsh errors, lesh prints the word |
| notify | on | on | - | - | - | - | inert (lesh `-b`) | main.cpp bug above leaves it off |
| octalzeroes | - | - | on | on | - | - | fixed: **on** | `$((010))`: zsh 10, zsh-ksh 10, others 8, lesh 8 everywhere |
| pathscript | - | - | on | on | on | - | fixed | |
| posixaliases | - | - | on | on | on | - | fixed | |
| **posixbuiltins** | - | - | on | on | on | - | **R** (rows 12-13) | |
| posixcd | - | - | on | on | on | - | fixed | |
| **posixidentifiers** | - | - | on | on | on | - | **R** (row 4) | |
| posixjobs | - | - | on | on | on | - | inert | |
| posixstrings | - | - | on | on | on | - | fixed | `$'a\0b'`: bash length 1, zsh 3 |
| posixtraps | - | - | on | on | on | - | fixed | |
| promptbang | - | - | - | - | on | - | inert | |
| promptpercent | on | on | - | - | - | on | inert | bash prompts use `\u`, not `%n` |
| promptsubst | - | - | on | on | on | - | inert | bash `promptvars` on |
| rmstarsilent | - | - | on | on | on | - | inert | |
| sharehistory | - | - | - | - | on | - | inert | |
| shfileexpansion | - | - | on | on | on | - | fixed | |
| shglob | - | - | on | on | on | - | fixed | |
| shnullcmd | - | - | on | on | on | - | fixed: on | `> f` alone: zsh runs `cat` |
| shoptionletters | - | - | on | on | on | - | fixed | |
| shortloops | on | on | - | - | - | on | fixed: **off** | `for i in 1 2; echo $i`: zsh runs it, lesh refuses |
| **shwordsplit** | - | - | on | on | on | - | **R** (rows 1-2); fixed: **on** for scalars | `x="a b"; printf '<%s>' $x`: zsh `<a b>`, lesh `<a><b>` in every mode |
| singlelinezle | - | - | - | - | on | - | inert | |
| typesetsilent | - | - | on | on | on | - | fixed | |
| typesettounset | - | - | on | on | on | - | fixed | |
| unset | on | on | on | on | on | - | R (`nounset`) | main.cpp bug above for csh |

### 2b. lesh-only rows

| option (proposed) | lesh | zsh | bash | sh | ksh | csh | behaviour when on | evidence |
|---|---|---|---|---|---|---|---|---|
| `lastpipe` | on | on | - | - | on | on | the last stage of a pipeline runs in the shell | #331 decision (3); zsh forks it only under `emulate sh`; bash `shopt lastpipe` off; ksh93 and zsh-csh run it in the shell |
| `rematchquoteliteral` | - | - | on | - † | - | - | a quoted byte in a `=~` operand matches itself | bash 1, every zsh emulation and ksh93 0 |
| `newerthanmissing` | - | - | on | on | on ‡ | - | `-nt`/`-ot`: an existing file is newer than a missing one | bash, ksh93, POSIX.1-2024 and yash `test-p.tst`: true. zsh (every emulation) and dash: false |
| `rematcherrorstatus` | - | - | on | - † | - | - | a `=~` regex that does not compile is status 2, not 1 | bash 2; zsh and ksh93 1 |
| `errorabort` | on | on | on § | - | on | on | a refused readonly write is zsh's error abort: status 1, unwound to the nearest `eval`, `.` or subshell; a prefix on an external command fails only that command | zsh (every emulation) 1 and contained by `eval`; dash exits 2 through `eval` |
| `zshdiagnostics` | on | on | - | - | on | on | diagnostics in zsh's form, `(eval):1: read-only variable: r` | zsh prints this form in every emulation; ksh93/dash/bash each have their own |

† the sh column for the `[[` rows has no POSIX or dash reference, since dash has
no `[[`. I put zsh's sh emulation; D4 gives the alternative.
‡ zsh's ksh emulation says off; ksh93 and POSIX say on. D4.
§ bash is not modelled exactly; D8.

### 2c. Rows that do NOT differ, and why they are not options

- `[[` reserved: every preset, by ruling. No option.
- `casematch` on in all five.
- `leshnici`, `emacs`, `vi`, `autosuggest`, `highlight`: decided by interactivity
  (#165, #262), not by a preset. They stay out of the table.
- `16#ff` arithmetic (#319 item 15): bash, zsh (all emulations) and ksh93 all
  take it; only dash refuses. No option; build it in every preset.

### 2d. The presets in one line each

- **lesh** = zsh, every row. A plain `lesh script` and an interactive `lesh`
  both start here.
- **zsh** = `zsh -f`.
- **sh** = zsh's `emulate -R sh`, plus `lastpipe` off, `errorabort` off,
  `zshdiagnostics` off, `newerthanmissing` on (POSIX and yash, not zsh).
- **ksh** = zsh's `emulate -R ksh`, plus the lesh rows in 2b.
- **bash** = **sh** with four changes: `bashrematch` on, `ignorebraces` off,
  `banghist` on, and bash's three `[[` rows on (`rematchquoteliteral`,
  `rematcherrorstatus`; `newerthanmissing` is already on in sh). `errorabort`
  per D8.
- **csh** = #286, plus the lesh rows in 2b.

---

## 3. Decisions for the owner

**D1. Is bash "zsh's sh emulation plus bashrematch/ksharrays"?**
`ksharrays` is already on in zsh's sh emulation, so it is not a bash addition.
Measured, bash differs from zsh-sh on: `bashrematch`, brace expansion
(`ignorebraces` off), interactive history expansion (`banghist`), the three
`[[` rules, error disposition (D8) and wording (D9).
*Recommend:* bash = sh + `bashrematch` + `noignorebraces` + `banghist` + the
three `[[` rows, as in 2d.

**D2. What happens to `set -o zsh`?** Every one of its readers moves to an option
(section 1), so it decides nothing.
*Recommend:* remove it from lesh's option table and from `-o` on the command
line; `setopt zsh` and `set -o zsh` then fail as unknown names. Keeping it as an
alias for `emulate zsh` would make `set +o zsh` mean nothing sensible.

**D3. Names accepted by argv[0], `--emulate` and `emulate`.** zsh's rule reads
the first letter, after an optional `r`.
*Recommend:* exact names first (`lesh`, `zsh`, `bash`, `sh`, `ksh`, `csh`,
and `dash` → sh, since spec_dash runs under sh); for any other name keep zsh's
letter rule, with `b` → bash. A name matching nothing → lesh.

**D4. `[[` rules and `newerthanmissing` under sh and ksh.** These are lesh rows,
so zsh's masks do not decide them. The sh column has no dash reference for `[[`.
Two ways:
- (a) sh follows zsh's sh emulation for the `[[` rows (quotes removed in
  `=~`, bad regex 1). ksh follows zsh's ksh emulation. *Recommended:* one
  principle (sh = zsh's sh, corrected only where POSIX or the yash suite
  speaks), and `emulate bash` exists for bash's rules.
- (b) sh takes bash's `[[` rules, as #329's first owner comment said ("bash
  behaviour under sh/ksh"), and as macOS's `/bin/sh` (bash 3.2 in POSIX mode)
  does.
For `newerthanmissing`: sh on is forced by yash `test-p.tst`. For ksh I
recommend on (ksh93 and POSIX agree; only zsh's emulation of ksh says off).

**D5. Brace expansion under sh.** zsh's sh emulation sets `ignorebraces`, and
dash expands nothing. ADR-0001 and ADR-0014 record "always on" as a
divergence. Under the every-difference-is-an-option rule, `ignorebraces` would
be implemented and the sh preset would stop expanding braces.
*Recommend:* implement `ignorebraces` (the lexer's `flag_brace` test becomes
`flag_brace && !ignorebraces`), sh turns it on. The three divergence cases in
`tests/spec/curated_layer.spec` become plain dash agreements. Supersede the
ADR-0001 line.

**D6. `ksharrays` and `posixidentifiers` in full, and ADR-0014's fallback.**
Under sh, bash and ksh today, lesh subscripts `$f[i]` and counts `$#f` when `f`
holds an Array. bash and zsh's emulations never do: `$a[1]` is `x[1]`, `$#a`
is `0a`. Full `ksharrays` also means 0-based subscripts and `$a` = `${a[0]}`.
*Recommend:* follow zsh exactly: drop the Array-only fallback when the option
says so, and implement 0-based indexing under `ksharrays`. Until 0-based
indexing is built, the bash preset is not bash for arrays, and spec_bash cases
with subscripts should be marked accordingly. The scope is large enough for its
own ticket.

**D7. Does `newerthanmissing` govern `test` and `[` as well as `[[`?** In zsh
mode today lesh's `test` gives bash's answer and zsh's gives false.
*Recommend:* yes, one option for all three. zsh parity comes before POSIX
(ADR-0001), and lesh = zsh. Cost: under the lesh preset, `[ out -nt in ]` with
no `out` becomes false, which the comment at `builtins.cpp:623-633` argues
against. If the owner keeps that argument, the lesh column of this row should
be on and lesh diverges from zsh here on purpose.

**D8. Readonly error disposition for bash.** Three behaviours measured:
zsh aborts (status 1, `eval` contains it, external prefix fails only that
command); dash exits 2 through `eval`; bash makes a plain assignment fatal with
status 1 (contained by `eval`), but `export`/`unset`/`typeset` refusals
return 1 and the script goes on, and `r=2 /bin/echo x` warns and runs the
command.
*Recommend:* bash gets `errorabort` on (status 1, `eval` contains it) and the
non-fatal builtin refusals stay unmodelled. spec_bash compares stdout and
status, so a case that hits them would need a divergence marker. The
alternative is a second option, `readonlybuiltinnonfatal`, used by bash
alone.

**D9. Error wording per preset.** spec_run compares only whether stderr is
empty (`tools/spec_run.py:393`), so wording matters for ztst and for people.
*Recommend:* one boolean, `zshdiagnostics`: on for lesh/zsh/ksh/csh, off for
sh and bash, which keep lesh's present POSIX form. Do not build bash's
`bash: line 1: r: readonly variable` form, and do not build ksh93's. Wording
then needs no three-valued setting.

**D10. What `emulate` with no argument prints in a plain shell.** zsh started
as zsh prints `zsh`. *Recommend:* `lesh`. ztst's prelude runs `emulate -R zsh`
first, so B07 still sees `zsh`. This closes #319 item 7.

**D11. How each corpus selects its preset.** A plain `lesh -c` switching from
sh-like to zsh moves every runner:
- spec_dash (`tests/spec`): `--shell-arg=--emulate --shell-arg=sh`.
- spec_bash: `--emulate bash`.
- spec_zsh_native: drop `-o zsh`; the default is the lesh preset.
- spec_zsh runs zsh as `-f -o shwordsplit -o globsubst +o nomatch`. This is
  not a preset. *Recommend:* run lesh the same way, `-o shwordsplit -o
  globsubst +o nomatch`, which needs zsh option names on the command line
  (#319 item 8). Do not fold it into sh, which would also turn on `ksharrays`.
- yash conformance already runs the testee as `sh`: no change.
- Unit tests: a default-constructed `shell_state` should be the lesh preset
  (what `lesh script` gets). Tests asserting POSIX readonly exits and the like
  install sh explicitly.

**D12. Fixed-one-way rows that the lesh preset now contradicts.** Before this
change scripts ran sh-like, so `shwordsplit`, `globsubst`, `nomatch`,
`octalzeroes`, `cprecedences`, `bsdecho`, `equals`, `functionargzero` and
`shortloops` being fixed the sh way went unnoticed. In the lesh preset, each
one reads zsh's value while lesh does sh's. *Recommend:* the preset work sets
the bits only, and each behaviour becomes its own ticket, `shwordsplit` for
scalars and `globsubst` for ordinary words first, because those decide what a
plain script does with `$x`. Until they land, `setopt` reports zsh's values for
behaviour lesh does not have.

**D13. The `lesh` column: a stored bit, or an alias of zsh?** *Recommend:* a
stored bit (section 4), with a `static_assert` that it equals the zsh bit on
every row until the owner wants a difference.

---

## 4. Hot-path cost: where the bits live

**Today.**
- lesh's own options are `bool` fields in `shell_state::options`
  (`shell_state.h:758-797`). A read is `opts().x`, one byte load.
- zsh rows lesh does not implement are bits in
  `_recorded_options[3]` (192 bits, 185 used), stored as "flipped from zsh's
  default". A read is a shift, AND and XOR against a constexpr default.
- `zsh_option_on(row)` (`shell_state.cpp:2095`) is NOT a bit test. It calls
  `lesh_homes()`, a function-local static with a thread-safe init guard, indexes
  a 185-entry table, tests a pointer-to-member, and only then reaches either
  field or bit. `run_conditional` calls it for `globsubst` on every `[[`
  (`conditional.cpp:459`), so the 1e6-iteration `while [[ $i -lt N ]]` loop
  in ADR-0017 pays it a million times. `condition_regex` calls it twice per
  `=~` (casematch, bashrematch).
- The expander gets `_zsh` as one bool at construction (`executor.h:369`).

**Proposed.**
1. Every option lesh reads in behaviour gets a home in `options`: the rows lesh
   reads (`shwordsplit`, `globsubst`, `ksharrays`, `posixidentifiers`,
   `posixbuiltins`, `bashrematch`, `casematch`, `ignorebraces` if D5 is taken)
   and the six lesh rows of 2b. One `uint32_t` bitset in `options`, indexed
   by a constexpr enum, rather than more bools. `emulate` and LOCAL_OPTIONS
   then save and restore one word, and the expander snapshots that word in
   `make_expander` in place of `_zsh`. Each read is `(flags & bit) != 0`, one
   AND on a register the expander already holds.
2. Callers on a hot path never use `zsh_option_on(row)`. Either read
   `opts().flags` directly, or make `lesh_homes()` a `constexpr` table built at
   compile time from the two constexpr tables, so `zsh_option_on(kGlobSubst)`
   folds to the same load. `option_table()` is already `static constexpr`;
   the home table can be too.
3. The mask byte: zsh uses Z S K C plus E and X, six bits of the `uint8_t`.
   Adding B (bash) and L (lesh) fills it exactly: `Z S K C B L E X`. No
   widening, `zsh_option` stays two words. A seventh preset later needs
   `uint16_t`.
4. lesh-only rows go in a second constexpr table of the same `zsh_option`
   shape. They do not go into `kTable`, which stays "zsh 5.9's 185, sorted"
   and keeps its static_assert. `setopt`, `emulate`, `[[ -o ]]` and the listing
   search both tables. Since all six lesh rows live in `options`, they need no
   recorded bits; 3 words still cover the 185.
5. `lastpipe` is read once per pipeline, `errorabort` and `zshdiagnostics`
   only on error paths, `newerthanmissing`/`rematch*` once per `[[`/`test`
   operator: all are the bitset load. The `bashrematch` check moves from a
   compare on `current_emulation()` plus `zsh_option_on` to one bit.

Measurement for the build ticket: ADR-0016's 300k `f() { :; }` calls and
ADR-0017's 1e6 `[[ $i -lt N ]]` loop, release, median of five, before and
after. The `[[` loop should get slightly faster, since the `lesh_homes()`
guard leaves it.
