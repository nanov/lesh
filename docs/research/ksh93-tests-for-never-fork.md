# ksh93u+m's regression tests that guard never-fork, and what lesh should port

Date: 2026-12-22. Sources: the ksh93u+m clone of 2026-12-19
(`src/cmd/ksh93/tests/*.sh`; there is no `comsub.sh`, the command-substitution
tests live in `subshell.sh`, `basic.sh`, `io.sh`, `signal.sh` and others) and
lesh at `8e75652`. File:line references below are to that clone.

This is a companion to two existing studies and does not repeat them:

- [ksh93-virtual-subshells.md](ksh93-virtual-subshells.md) section (c) lists
  ksh's subshell bugs from `NEWS` with L-numbers. Most of the tests here are the
  regression tests for those bugs.
- [never-fork.md](never-fork.md) section 8 numbers the phases used in the
  "Phase" column: **1** pipelines of externals and pure builtins without fork
  (done), **2** #420, exec the last command of `-c` in place (done), **4** #331,
  the undo layer for `$( )` and functions plus lazy fork, **5** virtual `( )` in
  scripts, **9** concurrent shell-code pipeline stages on fibers. A case marked
  "4,5" guards both `$( )` and `( )` going in-process.

Every PORT case was run against `build/release/lesh` (sh preset as `--emulate
sh`, zsh preset plain), `/bin/zsh -f` (with `--emulate sh` for the sh preset),
`/bin/dash` and bash 5.3 (`--posix` for the sh preset), stdin `/dev/null`, each
in a fresh empty directory exported as `$T`, under `ulimit -u` (process count +
256). The whole set was run twice, once with `LESH_SPAWN=fork`; both lanes gave
identical results. The probe harness is in the session scratchpad
(`kshprobe/cases.py`, `kshprobe/probe.py`) and is not part of the repo.

## 1. What the tests guard

ksh runs `( )`, `$( )`, `${ ...; }` and function calls inside them in-process
and forks lazily. Its tests cluster around the state that has to come back when
that in-process body ends, and around the cases where it must fork after all.

| Category | What can go wrong in-process | ksh tests (examples) | Cases | Gates phase |
|---|---|---|---|---|
| Variable values, arrays, unset | an assignment, element write or `unset` survives the layer; nested layers restore the wrong level | subshell.sh:1012-1033, arrays.sh:288-306, 690-712, arrays2.sh:330-348, variables.sh:255-265 | A01-A08, A17, A18 | 4, 5 |
| Environment block | an `export` or exported value changed in the layer reaches later children, or the env cache is stale after restore | basic.sh:537-539, subshell.sh:478-482, attributes.sh:620-634 | A09-A11 | 4, 5 |
| Attributes, readonly | `readonly`, `typeset -i` set in the layer stay after it | basic.sh:485, variables.sh:229-232, 1131-1166, subshell.sh:807-820 | A12-A16 | 5 |
| Functions and aliases | a definition, redefinition or `unset -f`/`unalias` leaks out, or a nested layer sees the wrong level | subshell.sh:657-769, alias.sh:281-293, functions.sh:114-118 | B01-B11 | 4, 5 |
| Command hash and PATH | the layer's `hash`, `hash -r`, PATH change or a PATH lookup (lesh's spawn lanes hash since #425) reaches the parent's table | subshell.sh:771-791, path.sh:285-291, 759-765 | B12-B14 | 4, 5 |
| Special variables with hooks | IFS (and lesh's `_ifs_entry`), RANDOM's state, SECONDS, LINENO, OPTIND (`_getopts_offset`), PWD/OLDPWD, locale, `$!` | variables.sh:88-140, 398-408, 546-555, 770-785, 1503-1524, functions.sh:888-900, locale.sh:250-261, builtins.sh:1393-1419 | C01-C17 | 4, 5 |
| cwd and `cd` failure | restore by path lands in the wrong directory after a rename; a deleted or re-created cwd; unset PWD; the saved-cwd fd leaking into children | builtins.sh:719-731, subshell.sh:951-972, 1231-1259, path.sh:1006-1011 | E01-E07 | 5 (4 for `cd` in `$( )`) |
| Resource limits | `ulimit` and `umask` changed in the layer; a lowered hard limit cannot be raised again by an unprivileged process, so ksh forks for `ulimit` | basic.sh:215-219, subshell.sh:1060-1064, 1264-1329 | F01-F03 | 4, 5 |
| File descriptors | `exec N>` inside the layer persists; `exec N>&-` in the layer closes the parent's fd; fds the layer opens or saves are not close-on-exec | io.sh:290-297, 655-673, 1068-1103, subshell.sh:895-936, 1519-1560 | G01-G10, G25-G27 | 4, 5 |
| Output capture and ordering | output lost after a function redirects stdout, after a builtin forks lazily, or with stdout closed outside; stderr-to-stdout order with an external in between; the capture pipe reachable through `2>&N`; `/dev/stdout` and `/dev/fd/1` not reaching the capture | subshell.sh:822-854, 1139-1148, 1188-1203, 1423-1442, io.sh:945-961, 1023-1065, 230-248, subshell.sh:649-654 | G11-G24, N01 | 4 |
| Large output | the shell is both writer and reader of its own capture and deadlocks at the pipe buffer (64 KiB); `set` and loops of `echo` are builtins | subshell.sh:112-145, 182-211, 497-506, 512-525, 556-573, 874-892, 1100-1113 | H01-H06, H14 | 4 |
| Background writers | the capture must read until every writer closes, including `&` children of the body; it must stop blocking once they close or redirect stdout, and keep blocking while they hold it | basic.sh:526-536, subshell.sh:1384-1498 | H07-H09, H15, H16 | 4 |
| stdin sharing | a `$( )` reads the caller's stdin; a `read` and an external share one pipe | subshell.sh:1150-1161, basic.sh:400-403, io.sh:298-312, subshell.sh:1081-1097 | H10-H13 | 4, 9 |
| Traps and EXIT | EXIT trap of the body runs when the layer ends (also as the script's last command); a trap reset or set in the layer leaks; `exit` in an EXIT trap | subshell.sh:240-244, basic.sh:990-1000, exit.sh:66-75, 252-256, return.sh:151-163, builtins.sh:656 | I01-I11, I30, I32 | 4, 5 |
| Signals sent to `$$` from inside | with no fork, `$$` IS the body: a signal it sends itself must reach the parent's trap after the layer, not the layer's own trap, and must not be lost to a `trap ''` (SIG_IGN) the layer set | signal.sh:450-481, 529-539, 627-640, 782-847, subshell.sh:1182-1185, builtins.sh:291 | I07, I15-I22 | 4, 5 |
| Exit status | 8-bit trimming of `return 267`; 128+n for a signalled last command, with or without an EXIT trap | subshell.sh:1116-1121, 1164-1180, 1219-1228, exit.sh:195-214 | I12-I14, I25 | 4, 5 |
| Options | `set -e`, `-u`, `-f`, `pipefail`, `ignorebraces` set in the layer stay set | options.sh:384-389, 595-616, return.sh:151-163 | I06, I24, I26, I31 | 4, 5 |
| Last command exec'd in place | a trap still pending forbids the exec; a "last" command inside `. script` within `( )` is not last | basic.sh:1048-1132, subshell.sh:636-639 | I27-I29 | 2, 5 |
| Process identity, jobs | `$$`, `$PPID`, `$!` unchanged; `wait` in the layer must not reap the parent's job, and the parent must not know the layer's jobs; a body's `( : & )` must not resume the parent's program flow | builtins.sh:478-488, jobs.sh:80-90, subshell.sh:540-547, 1072-1078, variables.sh:783-785 | J01-J07, C14 | 4, 5 |
| exit, return, break, continue | they end only the layer; `return` in `( )` inside a function ends the `( )` | return.sh:248-249, functions.sh:100-127, subshell.sh:296-336 | K01-K06 | 4, 5 |
| `exec` inside `$( )` | `exec cmd` in an in-process body cannot replace the shell: it must fork first; it also bypasses a function of the same name | subshell.sh:1205-1216 | B15 | 4 |
| Lazy fork mid-body | the body starts in-process and forks at `ulimit` (or another trigger) after defining functions or redirecting stdout | subshell.sh:712-723, 1264-1329, io.sh:1023-1034, signal.sh:826-833 | B05, F03, G12, I17 | 4 |
| Nesting, here-docs, eval, scripts | nested and backquoted `$( )`; here-documents holding `$( )`; `eval` of pipelines; a script without a shebang run from inside the layer must start fresh (#330) | subshell.sh:337-351, 489-495, 529-533, 628-635, heredoc.sh:122-128, 560-581, basic.sh:346-352, posix.sh:80-90 | M01-M07 | 4 |
| Recursion depth | 257 nested `$( )` inside a recursive function | functions.sh:1036-1056 | L01 | 4 |
| Memory per iteration | functions defined/unset, `exit` from a function, dot scripts, aliases, hash, traps: each in a loop of virtual subshells, checked for growth | leaks.sh:211-285, 424-470, 631-638, 1054-1069 | (functional halves in I32; the growth checks are a release measurement, section 4) | 4, 5 |

## 2. The most critical cases

Ranked by how likely an in-process implementation is to get them wrong and how
quietly it fails. All pass today, because lesh forks.

1. **I19** (signal.sh:450-467): `trap 'echo SIGUSR1; exit 0' USR1; (trap "" USR1; kill -USR1 $$)` must print `SIGUSR1`. If the layer installs SIG_IGN on the real process, the kernel discards the signal and the parent's trap never runs. The layer has to record `trap ''` without calling `sigaction`, or fork.
2. **I20** (signal.sh:468-481): `trap 'echo parent' USR1; (trap 'echo wrong' USR1; kill -USR1 $$)` must print `parent`. In-process, the signal arrives while the layer's trap table is current.
3. **I16** (signal.sh:782-791): `trap 'n=$((n+1))' USR1; x=$(kill -s USR1 $$; sleep .1; echo value)` must give `x=value n=1`. The trap runs after the layer and its assignment must survive the rollback; run inside, `n` is undone and its output lands in `x`.
4. **J01** (builtins.sh:478-488): `false & pid1=$!; $(wait $pid1)` must answer 127 and leave the job for the parent's `wait` (status 1). An in-process `wait` reaps the parent's job.
5. **J04** (subshell.sh:540-547): `( err 12 ) & pid=$!; : $(/bin/date); wait $pid` must give 12. The capture's child reaping must not collect another job's status.
6. **E05** (builtins.sh:719-731): `( cd t1; ( cd ..; mv t1 t2; mkdir t1 ); [ -f real_t1 ] )` must find the file. Restoring the cwd by path lands in the new empty `t1`; restore by a saved directory fd.
7. **E02/E03/E04** (subshell.sh:951-972): cwd deleted or deleted and re-created. `(cd ..)` from a deleted cwd, then the parent's `$PWD` and status must be unchanged, and after re-creation the parent stays in the old inode (`old-inode`, as every forking shell does).
8. **H03/H06** (subshell.sh:497-506, 182-211, 1100-1113): 60000 `echo`s or a 100 KB `set` into `$( )` from builtins. If the shell writes its own capture pipe, it blocks at 64 KiB with nobody reading.
9. **H07/H08** (basic.sh:526-536, subshell.sh:1384-1421): `$(printf fore; (sleep .01; echo back)&)` is `foreback`, and `<now\nafter>` in five variants (subshell, external, `exec 2>&1`, fd 5, `eval`). The capture ends at EOF from every writer, not when the body returns.
10. **G17** (subshell.sh:1423-1435): `/bin/sh -c 'echo hi' 2>&$fd` for fd 4-9 inside `$( )` must fail. The capture's own fd must not be reachable by a redirection.
11. **G18/G20** (subshell.sh:1437-1442, 840-854): `$(exec 2>&1; /bin/sh -c 'echo err >&2'; echo out; echo last >&2)` is `err out last`. A buffer-backed capture for builtins reorders around an external that writes the fd directly.
12. **I13/I14/I12** (subshell.sh:1116-1121, 1219-1228, 1164-1180): `(f() { return 267; }; f)` is 11; `$(fn() { return 9; }; echo ok | fn)` is 9; a body whose last command dies of USR1 is 158 with or without an EXIT trap.
13. **F02** (subshell.sh:1060-1064): soft limits restore, and `(ulimit -S -n 100; ulimit -H -n 200)` leaves the parent's hard limit alone. An unprivileged process cannot raise a hard limit again, so `ulimit` (at least `-H`, and any lowering) has to fork.
14. **B12** (subshell.sh:771-791): `(hash ls)`, `(ls /)`, `(hash -r)`, `(PATH=$PATH)` and `(unset PATH)` leave the parent's hash table as it was. #425 now writes PATH hits into the hash from the spawn lanes; in a layer that write is a leak unless it is undone or kept off the layer.
15. **A10/A11** (subshell.sh:478-482, attributes.sh:620-634): `export H=outer; (H=inner; env)` then `env` shows `H=outer`; `$(proxy)` exporting `myvar` is invisible to the next `$(child)`'s external. This is the `_export_gen` env-block cache being re-derived on restore.

Close behind: **I28** (trap pending in `( )` forbids exec-in-place of its last
command, phase 2 meets 5), **B15** (`exec` inside `$( )`), **C08** (RANDOM state:
lesh matches zsh, the parent's sequence continues as if the body never ran, so
the layer must snapshot the generator), **C11** (OPTIND), **I24** (options),
**G23/G24** (`/dev/fd/2` and `/dev/stdout` inside `$( )` must reach the capture
and must not truncate it).

## 3. Results today

157 PORT cases: **143 pass**, **10 have no single expected answer** (lesh agrees
with at least one reference shell; each has a note), **4 fail**. None of the
failures is caused by forking; each is a feature lesh does not have yet, and the
same output appears with `LESH_SPAWN=fork`:

- **C09** `SECONDS` does not exist in any preset (`[: Illegal number`).
- **C13** `${#var}` does not change with `LC_ALL=C` (prints 5 5 5; zsh and bash 5 10 5). No locale hook.
- **C17** `ZSH_SUBSHELL` does not exist. When it lands, the layer must increment it (zsh: `0 1 2 1 2`, then 1).
- **J02** `jobs` in a script lists nothing (zsh, dash and bash list the running `sleep`), with or without a `$( )` before it; `kill %1` answers "not a process id". This is #275.

Two lesh behaviours forced a change in the translation and are recorded, not
counted as failures: lesh refuses `6<&2` on a write-only fd (POSIX 2.7.5, a
deliberate check in `src/runtime/executor.cpp:1028`; dash, zsh and bash accept
it), so G03 uses `6>&2`; and the sh preset gives an `&` job `/dev/null` as stdin
(H12), as dash does.

In the table, **Crit** is 1 (critical, 37 cases), 2 (important, 55) or 3
(regression coverage, 65). Within each category the rows are sorted by it.
Snippets are written as run; `$T` is the per-case temporary directory.

## 4. The cases


### A. Variables, arrays, attributes, environment

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| A10 | 1 | subshell.sh:478-482 | sh | <code>export H=outer; (H=inner; /usr/bin/env &#124; grep '^H='); /usr/bin/env &#124; grep '^H='</code> | <code>H=inner<br>H=outer</code> | 4,5 | PORT | PASS |  |
| A11 | 1 | attributes.sh:620-634 | sh | <code>child() { /bin/sh -c 'echo "myvar=$myvar"'; }<br>proxy() { export myvar=bla; child; }<br>echo "$(child)"; echo "$(proxy)"; echo "$(child)"</code> | <code>myvar=<br>myvar=bla<br>myvar=</code> | 4 | PORT | PASS |  |
| A01 | 2 | subshell.sh:1012-1033 | sh | <code>v=main<br>got=$( (v=sub1; (v=sub2; (v=sub3; echo $v; unset v; echo "[${v-unset}]"); echo $v); echo $v); echo $v )<br>echo "$got"</code> | <code>sub3<br>[unset]<br>sub2<br>sub1<br>main</code> | 4,5 | PORT | PASS |  |
| A02 | 2 | subshell.sh:793-805 | sh | <code>c=0<br>set_ac() { a=1; c=1; }<br>set_abc() { ( set_ac; b=1 ); }<br>set_abc<br>echo "a=$a b=$b c=$c"</code> | <code>a= b= c=0</code> | 4,5 | PORT | PASS |  |
| A09 | 2 | basic.sh:537-539 | sh | <code>( fx() { export X=123; }; fx ); echo "[$X]"; /usr/bin/env &#124; grep -c '^X=' &#124;&#124; :</code> | <code>[]<br>0</code> | 4,5 | PORT | PASS |  |
| A12 | 2 | basic.sh:485 | sh | <code>( readonly foo=bar ); foo=baz; echo $foo</code> | <code>baz</code> | 5 | PORT | PASS |  |
| A13 | 2 | variables.sh:1131-1152 | sh | <code>(readonly IFS PS4 OPTIND); IFS=:; PS4=x; OPTIND=1; echo ok</code> | <code>ok</code> | 5 | PORT | PASS |  |
| A14 | 2 | variables.sh:1155-1166 | sh | <code>for v in IFS PS4 OPTIND HOME CDPATH PS1 PPID; do<br>  eval "($v=bug)"; eval "[ \"\${$v}\" = bug ] &amp;&amp; echo leak $v"<br>done; echo done</code> | <code>done</code> | 5 | PORT | PASS |  |
| A16 | 2 | subshell.sh:807-820 | sh | <code>PATH=/dev/null/1; (PATH=/dev/null/2; readonly PATH); echo $PATH; PATH=/bin:/usr/bin; echo ok</code> | <code>/dev/null/1<br>ok</code> | 5 | PORT | PASS |  |
| A17 | 2 | subshell.sh:976-1010 (translated: ${ } -> function) | sh | <code>setv() { v=shared; }<br>v=main; (setv &gt;/dev/null; echo $v); echo $v<br>v=main; (v=sub; (setv); echo $v); echo $v<br>v=main; d=$(setv; echo $v); echo $d $v</code> | <code>shared<br>main<br>sub<br>main<br>shared main</code> | 4,5 | PORT | PASS |  |
| A03 | 3 | variables.sh:255-265 | sh | <code>foo=bar; (unset foo; echo "[$foo]"); echo $foo</code> | <code>[]<br>bar</code> | 5 | ALREADY partly: spec/posix_gaps.spec:213 (plain var; the unset form is new) | PASS |  |
| A04 | 3 | arrays.sh:288-306 | zsh | <code>x=(1 2 3); (x[2]=8; x+=(9); echo ${#x[@]} $x[2]); echo ${#x[@]} $x[2]</code> | <code>4 8<br>3 2</code> | 5 | PORT | PASS |  |
| A05 | 3 | arrays.sh:297-306 | zsh | <code>typeset -A x; x=(one 1 two 2); (x[two]=8; x[four]=4; echo ${#x}); echo ${#x} $x[two]</code> | <code>3<br>2 2</code> | 5 | PORT | PASS |  |
| A06 | 3 | arrays.sh:690-712 | zsh | <code>unset foo; (typeset -a foo=(1 2 3)); echo ${+foo}<br>(typeset -A foo; foo=(a b)); echo ${+foo}</code> | <code>0<br>0</code> | 5 | PORT | PASS |  |
| A07 | 3 | arrays.sh:228-236 | zsh | <code>: $(list=(foo bar)); echo ${#list}<br>list=(foo bar bam); (list=(one two three four)); echo $list[2]</code> | <code>0<br>bar</code> | 4 | PORT | PASS |  |
| A08 | 3 | arrays.sh:1087-1092 | zsh | <code>typeset -a a; a=(1 2 3); (typeset -A b; b=(k v); a=(x)); echo ${(t)a} $a</code> | <code>array 1 2 3</code> | 5 | PORT | PASS |  |
| A15 | 3 | variables.sh:229-232 | zsh | <code>typeset -i x=3; y=1/0; ( x=y ) 2&gt;/dev/null &amp;&amp; echo assigned &#124;&#124; echo refused; echo $x</code> | <code>refused<br>3</code> | 5 | PORT | PASS |  |
| A18 | 3 | arrays2.sh:330-348 | zsh | <code>typeset -A a; a=(k1 v1 k2 v2); (unset 'a[k1]'; echo ${#a}); echo ${#a} $a[k1]</code> | <code>1<br>2 v1</code> | 5 | PORT | PASS |  |

### B. Functions, aliases, the command hash

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| B05 | 1 | subshell.sh:712-723 (#228) | sh | <code>fail() { echo Failure; }<br>got=$(foo() { true; }; ulimit -t unlimited 2&gt;/dev/null; unset -f fail; fail 2&gt;/dev/null &#124;&#124; echo Success); echo $got</code> | <code>Success</code> | 4 | PORT | PASS |  |
| B12 | 1 | subshell.sh:771-791 | sh | <code>hash -r; (hash ls); hash &#124; grep -c /ls<br>hash -r; (ls / &gt;/dev/null); hash &#124; grep -c /ls<br>hash ls; (hash -r); hash &#124; grep -c /ls<br>(PATH=$PATH); (unset PATH); hash &#124; grep -c /ls</code> | <code>0<br>0<br>1<br>1</code> | 4,5 | PORT | PASS |  |
| B15 | 1 | subshell.sh:1205-1216 | sh | <code>echo 1; ( x=$(sh() { echo BADFUN; }; foo=BADOUTPUT exec sh -c 'echo $foo'; echo BADEXEC); echo "in=$x" ); echo x=$x 2</code> | <code>1<br>in=BADOUTPUT<br>x= 2</code> | 4 | PORT | PASS |  |
| B01 | 2 | subshell.sh:661-664 | sh | <code>func() { echo main; }<br>(unset -f func; func 2&gt;/dev/null &#124;&#124; echo gone); v=$(unset -f func; func 2&gt;/dev/null &#124;&#124; echo gone2); echo $v; func</code> | <code>gone<br>gone2<br>main</code> | 4,5 | PORT | PASS |  |
| B02 | 2 | subshell.sh:667-670 | sh | <code>func() { echo main; }<br>(func() { echo sub; }; func); v=$(func() { echo sub2; }; func); echo $v; func</code> | <code>sub<br>sub2<br>main</code> | 4,5 | ALREADY partly: spec/harder.spec:42 (definition only) | PASS |  |
| B04 | 2 | subshell.sh:686-710 (${ } dropped) | sh | <code>func() { echo main; }<br>v=$( ( func() { echo sub1; }; ( func() { echo sub2; }; ( func() { echo sub3; }; func; unset -f func; func 2&gt;/dev/null &#124;&#124; echo gone ); func ); func ); func )<br>echo "$v"</code> | <code>sub3<br>gone<br>sub2<br>sub1<br>main</code> | 4,5 | PORT | PASS |  |
| B06 | 2 | subshell.sh:725-729 | sh | <code>got=$( f() { echo WRONG; }; ( unset -f f; f 2&gt;/dev/null &#124;&#124; echo notfound ) ); echo $got</code> | <code>notfound</code> | 4,5 | PORT | PASS |  |
| B09 | 2 | alias.sh:281-286, subshell.sh:745-751 | sh | <code>alias al='echo main'<br>(unalias al; alias al &gt;/dev/null 2&gt;&amp;1 &amp;&amp; echo leaked &#124;&#124; echo gone)<br>v=$(unalias al; alias al &gt;/dev/null 2&gt;&amp;1 &amp;&amp; echo leaked &#124;&#124; echo gone2); echo $v<br>eval al<br>(unalias -a); alias al &gt;/dev/null &amp;&amp; echo kept<br>(alias foo=bar); alias foo &gt;/dev/null 2&gt;&amp;1 &#124;&#124; echo nofoo</code> | <code>gone<br>gone2<br>main<br>kept<br>nofoo</code> | 4,5 | PORT | PASS |  |
| B13 | 2 | path.sh:285-291 | sh | <code>a=$(command -v ls); : $(PATH=/nonexistent); x=$(PATH=/nonexistent; command -v ls &#124;&#124; echo none); b=$(command -v ls)<br>[ "$a" = "$b" ] &amp;&amp; echo same $x</code> | <code>same none</code> | 4 | PORT | PASS |  |
| B14 | 2 | path.sh:759-765 (translated: ${ } -> function in ( )) | sh | <code>ls / &gt;/dev/null; f() { PATH=/nonexistent; }; (f; command -v ls &#124;&#124; echo notfound); command -v ls &gt;/dev/null &amp;&amp; echo found</code> | <code>notfound<br>found</code> | 4,5 | PORT | PASS |  |
| B03 | 3 | subshell.sh:675-684 | sh | <code>true() { echo WRONG; }<br>(true() { echo ok; } &amp;&amp; true &amp;&amp; unset -f true &amp;&amp; true) &#124;&#124; false</code> | <code>ok</code> | 5 | PORT | PASS |  |
| B07 | 3 | subshell.sh:731-739 (#287) | sh | <code>notafunc() { echo Failure; }<br>got=$(unset -f notafunc; command -v notafunc &gt;/dev/null 2&gt;&amp;1 &#124;&#124; echo Success); echo $got</code> | <code>Success</code> | 4 | PORT | PASS |  |
| B08 | 3 | functions.sh:114-118 | sh | <code>abc() { echo hi; }; ( unset -f abc ); abc</code> | <code>hi</code> | 5 | PORT | PASS |  |
| B10 | 3 | subshell.sh:758-766 | sh | <code>alias al='echo main'<br>(alias al='echo sub'; eval al); v=$(alias al='echo sub2'; eval al); echo $v; eval al</code> | <code>sub<br>sub2<br>main</code> | 4,5 | PORT | PASS |  |
| B11 | 3 | alias.sh:288-293 | sh | <code>alias foo='echo "$? $$"'<br>got=$(alias foo='echo "$? $$"'; eval foo); [ "$got" = "0 $$" ] &amp;&amp; echo ok1<br>got=$(unalias foo; echo "$? $$"); [ "$got" = "0 $$" ] &amp;&amp; echo ok2</code> | <code>ok1<br>ok2</code> | 4 | PORT | PASS |  |

### C. Special variables

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| C08 | 1 | variables.sh:88-95 (zsh semantics: no reseed) | zsh | <code>RANDOM=7; a=$(echo $RANDOM); b=$RANDOM; [ $a = $b ] &amp;&amp; echo same &#124;&#124; echo differ</code> | (reference shells) | 4,5 | PORT | see note | lesh = zsh (`same`); bash reseeds (`differ`). The layer must save the RNG state. |
| C11 | 1 | functions.sh:888-900 | sh | <code>sub() { ( OPTIND=1; while getopts :abc o "$@"; do echo OPTIND=$OPTIND; done ); }<br>sub -a; sub -a; echo $OPTIND</code> | <code>OPTIND=2<br>OPTIND=2<br>1</code> | 4,5 | PORT | PASS | lesh = dash = bash; zsh prints OPTIND=1 (zsh getopts). |
| C01 | 2 | variables.sh:398-408, subshell.sh:1350-1355 | sh | <code>x='a:b'; (IFS=:; set -- $x; echo $#); y=$(IFS=:; :); set -- $x; echo $#</code> | <code>2<br>1</code> | 4,5 | PORT | PASS |  |
| C02 | 2 | variables.sh:546-555 (BUG_KUNSETIFS) | sh | <code>IFS=''; : ${foo-}; ( unset IFS; v="one two three"; set -- $v; echo $# ); v="a b"; set -- $v; echo $#</code> | <code>3<br>1</code> | 5 | PORT | PASS |  |
| C03 | 2 | subshell.sh:576-586 | sh | <code>func2() { IFS=BAR; }<br>func1() { local IFS; : $(func2); echo END; }<br>func1; func1; x='a b'; set -- $x; echo $#</code> | <code>END<br>END<br>2</code> | 4 | PORT | PASS |  |
| C05 | 2 | heredoc.sh:122-128 | sh | <code>got=$(IFS=:; cat &lt;&lt;EOF<br>$IFS$(echo hi)$IFS<br>EOF<br>); echo "$got"</code> | <code>:hi:</code> | 4 | PORT | PASS |  |
| C12 | 2 | builtins.sh:1393-1419 | sh | <code>cd /usr; cd /usr/bin; (cd /etc; cd /bin; cd - &gt;/dev/null); echo $OLDPWD $PWD $(pwd)</code> | <code>/usr /usr/bin /usr/bin</code> | 5 | ALREADY partly: spec_zsh_native/hooks.spec:13 (chpwd in $( )) | PASS |  |
| C04 | 3 | subshell.sh:601-606 | sh | <code>g() { IFS= ; }; f() { local IFS; (g); : $V; }; f; f; echo ok</code> | <code>ok</code> | 5 | PORT | PASS |  |
| C06 | 3 | variables.sh:770-781 | sh | <code>x='a&#124;b'; IFS='&#124;'; ( IFS= ); set -- $x; echo $2</code> | <code>b</code> | 5 | PORT | PASS |  |
| C07 | 3 | variables.sh:118-127 | zsh | <code>RANDOM=456; a="$RANDOM $RANDOM"; RANDOM=456; : $(: $RANDOM $RANDOM); b="$RANDOM $RANDOM"; [ "$a" = "$b" ] &amp;&amp; echo same</code> | <code>same</code> | 4 | PORT | PASS |  |
| C09 | 3 | variables.sh:1503-1510 | zsh | <code>(SECONDS=20); [ "$SECONDS" -lt 5 ] &amp;&amp; echo ok</code> | <code>ok</code> | 5 | PORT | **FAIL** | GAP: lesh has no SECONDS in any preset (`[: Illegal number`). Not a fork bug. |
| C10 | 3 | variables.sh:1512-1524 | sh | <code>(<br>&nbsp;&nbsp;unset LINENO<br>&nbsp;&nbsp;:<br>)<br>echo $LINENO</code> | (reference shells) | 5 | PORT | see note | all four print 5 (zsh also warns LINENO is read-only). |
| C13 | 3 | locale.sh:250-261 | zsh | <code>unset LANG LC_CTYPE; export LC_ALL=en_US.UTF-8; var=äëïöü; echo ${#var}; (LC_ALL=C; echo ${#var}); echo ${#var}</code> | <code>5<br>10<br>5</code> | 5 | PORT | **FAIL** | GAP: lesh prints 5 5 5; `${#var}` ignores LC_ALL=C (no locale hook). Not a fork bug. |
| C14 | 3 | variables.sh:783-785 | sh | <code>: &amp; pid=$!; ( : &amp; ); [ $pid = $! ] &amp;&amp; echo same; wait</code> | <code>same</code> | 5 | PORT | PASS |  |
| C15 | 3 | path.sh:1006-1011 | sh | <code>(unset PWD; (cd /); :); echo ok</code> | <code>ok</code> | 5 | PORT | PASS |  |
| C16 | 3 | variables.sh:1194-1219 | sh | <code>(unset PATH IFS; (ulimit -t unlimited; [ -n "${PATH+x}" ] &amp;&amp; echo PATHset); :); command -v ls &gt;/dev/null &amp;&amp; echo ok</code> | <code>ok</code> | 5 | PORT | PASS |  |
| C17 | 3 | variables.sh:640-673 (zsh: ZSH_SUBSHELL) | zsh | <code>f() { echo $ZSH_SUBSHELL; }<br>echo $ZSH_SUBSHELL $(echo $ZSH_SUBSHELL) $( (echo $ZSH_SUBSHELL) ) $(f) $( (f) ); (echo $ZSH_SUBSHELL)</code> | <code>0 1 2 1 2<br>1</code> | 4,5 | PORT | **FAIL** | GAP: lesh has no ZSH_SUBSHELL (prints empty). Not a fork bug; once added, the layer must bump it. |

### E. Working directory

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| E02 | 1 | subshell.sh:951-960 (#153) | sh | <code>mkdir "$T/del"; cd "$T/del"; rmdir "$T/del"<br>(subshfn() { bad; }; cd ..; echo "sub: $PWD"); command -v subshfn &gt;/dev/null &#124;&#124; echo nofn; echo "main: $PWD"</code> | <code>sub: $T<br>nofn<br>main: $T/del</code> | 5 | PORT | PASS | lesh = zsh = dash; bash cannot `cd ..` from a deleted directory. |
| E03 | 1 | subshell.sh:962-965 | sh | <code>mkdir "$T/del"; cd "$T/del"; rmdir "$T/del"<br>(cd /; (cd /)); echo "PWD=$PWD status=$?"</code> | <code>PWD=$T/del status=0</code> | 5 | PORT | PASS |  |
| E04 | 1 | subshell.sh:966-972 | sh | <code>mkdir "$T/rec"; cd "$T/rec"; /bin/sh -c 'cd /; rmdir "$T/rec"; mkdir "$T/rec"'<br>(cd /); echo "PWD=$PWD"; (: &gt; f) 2&gt;/dev/null; [ -e "$T/rec/f" ] &amp;&amp; echo new-dir &#124;&#124; echo old-inode</code> | <code>PWD=$T/rec<br>old-inode</code> | 5 | PORT | PASS |  |
| E05 | 1 | builtins.sh:719-731 | sh | <code>mkdir "$T/t1"; cd "$T"<br>( cd t1; : &gt; real_t1; ( cd ..; mv t1 t2; mkdir t1 ); [ -f real_t1 ] &amp;&amp; echo found &#124;&#124; echo lost )</code> | <code>found</code> | 5 | PORT | PASS |  |
| E01 | 2 | functions.sh:126-146 | sh | <code>f() { x=2; (x=3; cd /tmp; echo bar); echo $x; }<br>d=$PWD; x=1; f; [ "$PWD" = "$d" ] &amp;&amp; [ "$(pwd)" = "$d" ] &amp;&amp; echo samedir</code> | <code>bar<br>2<br>samedir</code> | 5 | PORT | PASS |  |
| E06 | 2 | builtins.sh:1012-1018 | sh | <code>got=$({ a=$(cd; pwd); } &gt;&amp;-; echo "$a"); [ "$got" = "$HOME" ] &amp;&amp; echo ok<br>got=$({ a=`cd; pwd`; } &gt;&amp;-; echo "$a"); [ "$got" = "$HOME" ] &amp;&amp; echo ok</code> | <code>ok<br>ok</code> | 4 | PORT | PASS |  |
| E07 | 2 | subshell.sh:1231-1259 (fd leak via PWD fds) | sh | <code>n0=$(/bin/sh -c 'ls /dev/fd' &#124; wc -l)<br>m=$( (cd /; (cd /usr; (cd /tmp; (cd /bin; /bin/sh -c 'ls /dev/fd' &#124; wc -l)))) )<br>[ $n0 = $m ] &amp;&amp; echo nofdleak &#124;&#124; echo "leak $n0 $m"</code> | <code>nofdleak</code> | 4,5 | PORT | PASS |  |

### F. umask and ulimit

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| F02 | 1 | subshell.sh:1060-1064 (#289) | sh | <code>ulimit -S -t unlimited 2&gt;/dev/null; (ulimit -S -t 100); ulimit -S -t<br>h=$(ulimit -H -n); (ulimit -S -n 100; ulimit -H -n 200; ulimit -H -n); [ "$(ulimit -H -n)" = "$h" ] &amp;&amp; echo hard-restored</code> | <code>unlimited<br>200<br>hard-restored</code> | 4,5 | PORT | PASS |  |
| F03 | 1 | subshell.sh:1264-1329 (bug 951) | sh | <code>echo_devnull() { echo DEVNULL &gt;/dev/null; }<br>func() { echo_devnull &gt;&amp;2; echo FUNC; }<br>OUT=$(func); echo "OUT: $OUT"<br>ul() { ulimit -c 0; }; func2() { ul &gt;&amp;2; echo FUNC2; }<br>OUT=$(func2); echo "OUT: $OUT"<br>OUT=$(ulimit -c 0 &gt;&amp;2; echo OK); echo "OUT: $OUT"</code> | <code>OUT: FUNC<br>OUT: FUNC2<br>OUT: OK</code> | 4 | PORT | PASS |  |
| F01 | 3 | basic.sh:215-219 | sh | <code>umask 022; (umask 0777; : &gt; a); : &gt; b; ls -l b &#124; cut -c1-10; umask</code> | (reference shells) | 5 | PORT | see note | lesh = dash = bash (0022); zsh prints 022. |

### G. File descriptors and redirections

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| G08 | 1 | subshell.sh:1519-1531 | sh | <code>got=$(<br>for i in a b c<br>do read A; printf %s "$A"; E=$(&lt;/dev/null)<br>done &lt;&lt;EOF<br>y<br>y<br>y<br>EOF<br>); echo $got</code> | <code>yyy</code> | 4 | PORT | PASS |  |
| G17 | 1 | subshell.sh:1423-1435 | sh | <code>got=$(exec 3&gt;&amp;1 2&gt;/dev/null; for fd in 4 5 6 7 8 9; do /bin/sh -c 'echo hi' 2&gt;&amp;$fd &#124;&#124; echo fail; done); echo $got</code> | <code>fail fail fail fail fail fail</code> | 4 | PORT | PASS |  |
| G18 | 1 | subshell.sh:1437-1442 | sh | <code>got=$(exec 2&gt;&amp;1; /bin/sh -c 'echo err &gt;&amp;2'; echo out; echo last &gt;&amp;2); echo $got</code> | <code>err out last</code> | 4 | PORT | PASS |  |
| G23 | 1 | io.sh:230-248 (/dev/fd/N must not truncate) | sh | <code>got=$({ printf 1; printf 2 &gt; /dev/fd/2; printf 3; printf 4 &gt; /dev/fd/2; } 2&gt;&amp;1); echo $got</code> | <code>1234</code> | 4 | PORT | PASS |  |
| G24 | 1 | subshell.sh:649-654 | sh | <code>x=$(/usr/bin/tee /dev/stdout &lt;/dev/null 2&gt;/dev/null) &amp;&amp; echo ok1<br>x=$(echo hi &gt; /dev/stdout); y=$(printf yo &gt; /dev/fd/1); echo $x $y</code> | <code>ok1<br>hi yo</code> | 4 | PORT | PASS |  |
| G01 | 2 | io.sh:657-666 | sh | <code>exec 3&gt;&amp;-; (exec 3&gt;"$T/f"); { echo bug &gt;&amp;3; } 2&gt;/dev/null; [ -s "$T/f" ] &amp;&amp; echo leaked &#124;&#124; echo ok</code> | <code>ok</code> | 5 | PORT | PASS |  |
| G03 | 2 | io.sh:1068-1076 (#161) | sh | <code>exec 2&gt;&amp;1 9&gt;&amp;1; ( { exec 9&gt;&amp;1; } 6&gt;&amp;2 9&lt;&amp;- ); echo test &gt;&amp;9</code> | <code>test</code> | 5 | PORT | PASS | ksh uses `6<&2`; lesh refuses `<&` on a write-only fd (POSIX 2.7.5, executor.cpp:1028), so the port uses `6>&2`. |
| G06 | 2 | subshell.sh:895-910 (rhbz1116072) | sh | <code>get_value() { /dev/null/foo 2&gt;/dev/null; exec 3&gt;&amp;-; echo return-value; }<br>a=$(get_value); echo $a; a=`get_value`; echo $a</code> | <code>return-value<br>return-value</code> | 4 | PORT | PASS |  |
| G07 | 2 | subshell.sh:912-936 | sh | <code>: &gt; "$T/x"<br>gv() { exec 3&lt; "$T/x"; exec 4&lt; "$T/x"; exec 6&lt; "$T/x"; /usr/bin/true; exec 3&lt;&amp;- 4&lt;&amp;- 6&lt;&amp;-; echo "return value"; }<br>got=$(gv); echo "$got"</code> | <code>return value</code> | 4 | PORT | PASS |  |
| G10 | 2 | subshell.sh:1544-1560 (>; -> >) | sh | <code>printf "one\ntwo\n" &gt; "$T/in"<br>exec 0&lt;&lt;EOF<br>one<br>two<br>EOF<br>( X=$(0&gt;"$T/out"); exec &lt; "$T/in"; read B )<br>read A; echo $A</code> | <code>one</code> | 4,5 | PORT | PASS |  |
| G11 | 2 | io.sh:945-961, basic.sh:360-364 | sh | <code>{ got=$(echo 'Foo bar' 2&gt;/dev/null); } &gt;&amp;-; echo "$got"<br>exec 9&gt;&amp;1; exec 1&gt;&amp;-; x=$(echo hello); y=$( (/bin/echo sub) ); exec &gt;&amp;9; echo $x $y</code> | <code>Foo bar<br>hello sub</code> | 4 | PORT | PASS |  |
| G12 | 2 | io.sh:1023-1034 (#416) | sh | <code>x="$(ulimit -t unlimited &gt;/dev/null 2&gt;&amp;1; echo "ok $$")"; [ "$x" = "ok $$" ] &amp;&amp; echo ok</code> | <code>ok</code> | 4 | PORT | PASS |  |
| G14 | 2 | io.sh:1049-1065 (#784) | sh | <code>exec 2&gt;&amp;1; BugFunction() { { echo funA &gt;&amp;2; } &gt;&amp;2; echo A; }; Result=$(BugFunction); echo $Result</code> | <code>funA<br>A</code> | 4 | PORT | PASS |  |
| G15 | 2 | subshell.sh:1195-1203 | sh | <code>{ v=$(exec 2&gt;&amp;1 1&gt;&amp;9); } 9&gt;&amp;1; echo ok</code> | <code>ok</code> | 4 | PORT | PASS |  |
| G19 | 2 | subshell.sh:1139-1148 | sh | <code>fun() { foo=$(/bin/echo foo); printf stdout=$foo; printf stderr=$foo &gt;&amp;2; }; x=$(fun 2&gt;&amp;1); echo $x</code> | <code>stdout=foostderr=foo</code> | 4 | PORT | PASS |  |
| G20 | 2 | subshell.sh:840-854 (rhbz1036802) | sh | <code>exec 2&gt;&amp;1<br>foo() { /bin/echo hello &gt;/dev/null 2&gt;&amp;1; /bin/echo aaa &#124; /bin/cat; echo END1; echo END2 &gt;&amp;2; }<br>echo "$(foo)" &gt;&amp;2; echo END3 &gt;&amp;2</code> | <code>END2<br>aaa<br>END1<br>END3</code> | 4 | PORT | PASS |  |
| G02 | 3 | io.sh:290-297 | sh | <code>exec &lt;&lt;EOF<br>foo<br>bar<br>EOF<br>(exec 0&lt;/dev/null)<br>read line; echo $line</code> | <code>foo</code> | 5 | PORT | PASS |  |
| G04 | 3 | io.sh:1077-1084 | sh | <code>exec 2&gt;&amp;1 9&gt;&amp;1; exec 9&gt;&amp;-; v=$( { exec 9&gt;&amp;1; } ); echo test &gt;&amp;9 &#124;&#124; echo failed</code> | (reference shells) | 4 | PORT | see note | all four: "9: Bad file descriptor" then `failed`. |
| G05 | 3 | io.sh:1085-1090 | sh | <code>openfd() { exec 6&gt;&amp;1; }; openfd; echo test &gt;&amp;6</code> | <code>test</code> | - | PORT | PASS |  |
| G09 | 3 | subshell.sh:1533-1542 | zsh | <code>got=$(<br>for i in a b c<br>do read A; printf %s "$A"; X=$(&lt;&amp;-)<br>done &lt;&lt;EOF<br>y<br>y<br>y<br>EOF<br>); echo $got</code> | (reference shells) | 4 | PORT | see note | lesh = zsh (yyy, cat complains); bash quiet. |
| G13 | 3 | io.sh:1037-1046 | sh | <code>alias foo=bar; echo $(alias foo &gt;/dev/null; echo line)</code> | <code>line</code> | 4 | PORT | PASS |  |
| G16 | 3 | subshell.sh:1188-1192 | sh | <code>{ got=$(eval 'echo some output &#124; cat'); } &gt;/dev/null; echo "$got"</code> | <code>some output</code> | 4 | PORT | PASS |  |
| G21 | 3 | subshell.sh:822-838 (#104) | sh | <code>actual=$(<br>cat &lt;&lt;EOF<br>$(ls /dev/null)<br>`ls /dev/null`<br>EOF<br>); echo $actual; a=$(cat /dev/null &#124; /bin/echo `ls /dev/null`); echo $a</code> | <code>/dev/null /dev/null<br>/dev/null</code> | 4 | PORT | PASS |  |
| G22 | 3 | io.sh:1394-1397 | sh | <code>{ got=$(/bin/sh -c 'kill -s KILL $$' 2&gt;&amp;1); } 2&gt;/dev/null; [ -z "$got" ] &amp;&amp; echo empty &#124;&#124; echo "[$got]"</code> | (reference shells) | 4 | PORT | see note | all four: empty. |
| G25 | 3 | io.sh:183-188 | sh | <code>printf 'read -r a; printf %%s "$a" &gt;&amp;$1\n' &gt; mycat; chmod +x mycat<br>for i in 3 4 5 6 7 8 9; do eval "a=\$(echo foo &#124; ./mycat $i $i&gt;&amp;1 &gt;/dev/null &#124; cat)"; printf %s "$a"; done; echo</code> | <code>foofoofoofoofoofoofoo</code> | 4 | PORT | PASS |  |
| G26 | 3 | io.sh:536-538 | zsh | <code>n=$(exec {n}&lt;/dev/null; echo $n); [ -r /dev/fd/$n ] &amp;&amp; echo open &#124;&#124; echo closed</code> | <code>closed</code> | 5 | PORT | PASS |  |
| G27 | 3 | subshell.sh:643-647 | sh | <code>echo $( ( dd if=/dev/zero bs=1 count=1 2&gt;/dev/null &#124; ( wc -c ) 3&gt;&amp;1 ) 3&gt;&amp;1)</code> | <code>1</code> | 4 | PORT | PASS |  |

### H. Output capture: size, background writers, stdin

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| H03 | 1 | subshell.sh:497-506 | sh | <code>x=$( ( i=0; while [ $i -lt 60000 ]; do echo $i; i=$((i+1)); done ) ); echo ${#x}<br>y=$( i=0; while [ $i -lt 60000 ]; do echo $i; i=$((i+1)); done ); echo ${#y}</code> | <code>348889<br>348889</code> | 4 | PORT | PASS |  |
| H06 | 1 | subshell.sh:197-211, 1100-1113 (#316) | sh | <code>i=0; while [ $i -lt 2048 ]; do eval "A$i=1234567890123456789012345678901234567890"; i=$((i+1)); done<br>b=`set 2&gt;&amp;1`; a=$(set 2&gt;&amp;1); [ ${#a} -gt 65536 ] &amp;&amp; [ ${#b} -gt 65536 ] &amp;&amp; echo ok</code> | <code>ok</code> | 4 | PORT | PASS |  |
| H07 | 1 | basic.sh:526-536 | sh | <code>got=`printf fore; (sleep .01; echo back)&amp;`; echo $got<br>got=$(printf fore; (sleep .01; echo back)&amp;); echo $got<br>abc() { sleep .01; echo back; }; abcd() { abc &amp; }; got=$(printf fore; abcd); echo $got</code> | <code>foreback<br>foreback<br>foreback</code> | 4 | PORT | PASS |  |
| H08 | 1 | subshell.sh:1384-1421 (#124) | sh | <code>got=$(echo "&lt;$( ( (sleep .05; echo after) &amp; ); echo now)&gt;"); echo "$got"<br>got=$(echo "&lt;$( /bin/sh -c '(sleep .05; echo after) &amp;'; echo now)&gt;"); echo "$got"<br>got=$(echo "&lt;$( exec 2&gt;&amp;1; /bin/sh -c '(sleep .05; echo after &gt;&amp;2) &amp;'; echo now)&gt;"); echo "$got"<br>got=$(echo "&lt;$( { /bin/sh -c '(sleep .05; echo after) &gt;&amp;5 &amp;'; } 5&gt;&amp;1; echo now)&gt;"); echo "$got"<br>got=$(echo "&lt;$( eval '/bin/sh -c '\''(sleep .05; echo after) &gt;&amp;7 &amp;'\' 7&gt;&amp;1; echo now)&gt;"); echo "$got"</code> | <code>&lt;now<br>after&gt;<br>&lt;now<br>after&gt;<br>&lt;now<br>after&gt;<br>&lt;now<br>after&gt;<br>&lt;now<br>after&gt;</code> | 4 | PORT | PASS |  |
| H15 | 1 | subshell.sh:1465-1498 (redirect -> exec; timing: must finish well under 2 s) | sh | <code>: $( (exec &gt;&amp;-; sleep 2) &amp; ); : $( (exec &gt;/dev/null; sleep 2) &amp; ); : $( /bin/sh -c 'exec &gt;&amp;-; sleep 2' &amp; ); echo done</code> | <code>done</code> | 4 | PORT | PASS | timed by hand: 0.03 s in lesh, dash, zsh, bash. |
| H16 | 1 | subshell.sh:1493-1498 (timing: must take >= 1 s) | sh | <code>: $( (exec 3&gt;&amp;1; exec 1&gt;&amp;3; sleep 1) &amp; ); echo done</code> | <code>done</code> | 4 | PORT | PASS | timed by hand: 1.04 s in lesh and dash. |
| H04 | 2 | subshell.sh:556-573 | sh | <code>foo() { echo foobar &gt;&amp;2; i=0; while [ $i -lt 8000 ]; do echo abcdefghijk; i=$((i+1)); done; echo done &gt;&amp;2; }<br>out=$(eval "foo &#124; cat" 2&gt;&amp;1); echo ${#out}</code> | <code>96011</code> | 4,9 | PORT | PASS |  |
| H09 | 2 | subshell.sh:1444-1456 | sh | <code>got=$(echo "&lt;$( ( (sleep .05; got=$(echo "&lt;$( ( (sleep .05; echo after) &amp; ); echo now)&gt;"); echo "$got"; echo after) &amp; ); echo now)&gt;"); echo "$got"<br>got=$(echo "&lt;$( ( (sleep .05; echo not_after) &amp; wait ); echo now)&gt;"); echo "$got"</code> | <code>&lt;now<br>&lt;now<br>after&gt;<br>after&gt;<br>&lt;not_after<br>now&gt;</code> | 4 | PORT | PASS |  |
| H10 | 2 | subshell.sh:1150-1161 | sh | <code>echo 'echo OK' &#124; ( got=$(/bin/sh); echo $got )<br>echo 'echo OK' &#124; ( out=$(/bin/sh 2&gt;&amp;1); echo "$out$?" )</code> | <code>OK<br>OK0</code> | 4 | PORT | PASS |  |
| H01 | 3 | subshell.sh:112-115 | sh | <code>for n in 65535 65536; do x=$(head -c $n /dev/zero &#124; tr '\0' x); echo ${#x}; done</code> | <code>65535<br>65536</code> | 4 | PORT | PASS |  |
| H02 | 3 | subshell.sh:117-145 | sh | <code>set -- $(head -c 65536 /dev/zero &#124; tr '\0' x &#124; dd bs=1 2&gt;/dev/null); echo ${#1}</code> | <code>65536</code> | 4 | PORT | PASS |  |
| H05 | 3 | subshell.sh:874-892 (rhbz1062296, 1138751) | sh | <code>H=`dd if=/dev/zero bs=1k count=117 2&gt;/dev/null &#124; tr '\0' x`; echo ${#H}</code> | <code>119808</code> | 4 | PORT | PASS |  |
| H11 | 3 | basic.sh:400-403 | sh | <code>word=$(printf 'foo\nbar\n' &#124; ( read line; cat )); echo $word</code> | <code>bar</code> | 1,9 | PORT | PASS |  |
| H12 | 3 | io.sh:298-312 | sh | <code>{<br>read -r line; echo "$line"<br>( read -r line; echo "$line" ) &amp; wait "$!"<br>while read -r line; do echo "$line"; done<br>} &lt;&lt;EOF<br>line 1<br>line 2<br>line 3<br>EOF</code> | (reference shells) | 5 | PORT | see note | lesh = dash (async stdin is /dev/null, blank line 2); zsh/bash read line 2. sh-preset POSIX answer. |
| H13 | 3 | subshell.sh:1081-1097 (#305) | sh | <code>i=0; while [ $i -lt 2048 ]; do echo $i; i=$((i+1)); done &#124; ( foo=`: &amp;`; while read -r line; do :; done; echo done )</code> | <code>done</code> | 4 | PORT | PASS |  |
| H14 | 3 | subshell.sh:512-525 (configure hang) | sh | <code>i=0; while [ $i -lt 1000 ]; do eval "foo$i=$i"; i=$((i+1)); done<br>{ : $( (ac_space=' '; set &#124; grep ac_space) 2&gt;&amp;1); } &lt;/dev/null &#124; cat &gt;/dev/null; echo ok</code> | <code>ok</code> | 4 | PORT | PASS |  |

### I. Traps, signals, exit status, options

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| I12 | 1 | subshell.sh:1164-1180 | sh | <code>(:; /bin/sh -c 'kill -s USR1 $$'); echo $?<br>(trap : EXIT; /bin/sh -c 'kill -s USR1 $$'); echo $?<br>(:; exit 286); echo $?</code> | <code>158<br>158<br>30</code> | 4,5 | PORT | PASS |  |
| I13 | 1 | subshell.sh:1116-1121 | zsh | <code>e1=$( (f() { return 267; }; f); echo $? ); e2=$( (ulimit -t unlimited; f() { return 267; }; f); echo $? ); echo $e1 $e2</code> | <code>11 11</code> | 4,5 | PORT | PASS |  |
| I14 | 1 | subshell.sh:1219-1228 | sh | <code>x=$(fn() { return 9; }; echo ok &#124; fn); echo exited $?</code> | <code>exited 9</code> | 4,9 | PORT | PASS |  |
| I15 | 1 | subshell.sh:1182-1185 | sh | <code>trap "echo OK" TERM; (kill -s TERM $$)</code> | <code>OK</code> | 5 | PORT | PASS |  |
| I16 | 1 | signal.sh:782-791 | sh | <code>n=0; trap 'n=$((n+1))' USR1; x=$(kill -s USR1 $$; sleep .1; echo value); echo "x=$x n=$n"</code> | <code>x=value n=1</code> | 4 | PORT | PASS |  |
| I17 | 1 | signal.sh:826-833 | sh | <code>n=0; trap 'n=$((n+1))' USR1; x=$(kill -s USR1 $$; ulimit -c 0; echo value); echo "x=$x n=$n"</code> | <code>x=value n=1</code> | 4 | PORT | PASS |  |
| I18 | 1 | signal.sh:835-847 | sh | <code>n=0; trap 'n=$((n+1))' USR1; (echo one; kill -s USR1 $$; echo two); echo n=$n</code> | <code>one<br>two<br>n=1</code> | 5 | PORT | PASS |  |
| I19 | 1 | signal.sh:450-467 | sh | <code>trap 'echo SIGUSR1; exit 0' USR1; (trap "" USR1; kill -USR1 $$); echo done</code> | <code>SIGUSR1</code> | 5 | PORT | PASS |  |
| I20 | 1 | signal.sh:468-481 | sh | <code>trap 'echo parent' USR1; (trap 'echo wrong' USR1; kill -USR1 $$); echo done</code> | <code>parent<br>done</code> | 5 | PORT | PASS |  |
| I24 | 1 | options.sh:384-389 | zsh | <code>( set -o pipefail; false &#124; true; echo $? ); false &#124; true; echo $?<br>(set -e); false; echo still; (set -u); echo "[$nosuch]"; (set -f); echo /bi?</code> | <code>1<br>0<br>still<br>[]<br>/bin</code> | 4,5 | PORT | PASS |  |
| I28 | 1 | basic.sh:1103-1132 | sh | <code>( trap 'echo T1' EXIT; /bin/echo x1 ); x=$(trap 'echo T2' EXIT; /bin/echo x2); echo $x<br>( trap 'echo T3' TERM; /bin/sh -c 'kill -TERM $PPID'; echo after3 )</code> | <code>x1<br>T1<br>x2 T2<br>T3<br>after3</code> | 2,4,5 | ALREADY partly: unit LastInPlace.WhatStillHasToRunKeepsTheShell (-c level, not inside ( ) / $( )) | PASS |  |
| I01 | 2 | subshell.sh:240-244 | sh | <code>(trap 'echo bar' EXIT; printf foo)</code> | <code>foobar</code> | 5 | PORT | PASS |  |
| I02 | 2 | basic.sh:990-1000 | sh | <code>got="$(trap 'echo virtual EXIT trap okay' EXIT)"; echo $got<br>got="$(ulimit -t unlimited 2&gt;/dev/null; trap 'echo forked EXIT trap okay' EXIT)"; echo $got</code> | <code>virtual EXIT trap okay<br>forked EXIT trap okay</code> | 4 | PORT | PASS |  |
| I03 | 2 | exit.sh:66-75 | sh | <code>trap 'code=$?; echo $code; trap - EXIT; exit $code' EXIT; ( trap - EXIT; exit 123 )</code> | <code>123</code> | 5 | ALREADY partly: spec/signals.spec:241 | PASS |  |
| I04 | 2 | exit.sh:66-68 | sh | <code>x=$(trap 'code=$?; echo $code; trap - EXIT; exit $code' EXIT; exit 123); echo "$x $?"</code> | <code>123 123</code> | 4 | PORT | PASS |  |
| I06 | 2 | return.sh:151-163 | sh | <code>x=$(set -e; false; echo bad); echo "[$x] $?"<br>x=$(set -e; trap 'exit 0' EXIT; false; echo bad); echo "[$x] $?"</code> | <code>[] 1<br>[] 0</code> | 4 | PORT | PASS |  |
| I07 | 2 | builtins.sh:291 | sh | <code>( trap "" TERM ); kill $$; echo bad</code> | (empty) | 5 | PORT | PASS |  |
| I22 | 2 | signal.sh:627-640 | sh | <code>trap "echo OK" USR2; (kill -s USR2 $$); trap - USR2</code> | <code>OK</code> | 5 | PORT | PASS |  |
| I26 | 2 | options.sh:613-616 (#121) | zsh | <code>set -e -o pipefail; (exit 3) &#124; true; echo "still here"</code> | (empty) | 1,5 | PORT | PASS |  |
| I27 | 2 | subshell.sh:636-639 | sh | <code>x=$( { trap "echo foobar" EXIT; ( /usr/bin/printf "" ); } &amp; wait ); echo $x</code> | <code>foobar</code> | 2,5 | PORT | PASS |  |
| I29 | 2 | basic.sh:1071-1090 (#507) | sh | <code>printf '( echo B1 ) &#124; cat\n( echo B2 ) &#124; cat\n' &gt; B; printf '( echo C1 ) &#124; cat\n( echo C2 ) &#124; cat\n' &gt; C<br>( . ./B; . ./C ) &#124; cat</code> | <code>B1<br>B2<br>C1<br>C2</code> | 2,5 | ALREADY partly: unit LastInPlace* (top level only) | PASS |  |
| I30 | 2 | functions.sh:1146-1158 (zsh: function-scoped EXIT trap) | zsh | <code>A() { trap 'echo TRAP A' EXIT; }; B() { trap 'echo TRAP B' EXIT; A; }; x=$(B); echo $x</code> | <code>TRAP A<br>TRAP B</code> | 4 | PORT | PASS |  |
| I32 | 2 | leaks.sh:631-638 + 1054-1069 (functional half) | sh | <code>trap ': long trap action' USR1; v=`echo a`; w=$(echo b); (echo c); ( trap "exit 0" 0; exit 1 ); echo "$v$w $?"<br>x=$(set -e; trap 'exit 1' ERR 2&gt;/dev/null; false); echo $?</code> | <code>c<br>ab 0<br>1</code> | 4,5 | PORT | PASS |  |
| I05 | 3 | exit.sh:252-256 | sh | <code>(trap 'false; exit' EXIT; exit 9); echo $?</code> | <code>9</code> | 5 | PORT | PASS | lesh = dash = bash (9); zsh prints 1. |
| I08 | 3 | builtins.sh:656 | sh | <code>trap 'echo foo' TERM; (trap; (trap))</code> | (reference shells) | 5 | ALREADY yes: spec/signals.spec:295 (documented divergence; lesh = bash) | see note | lesh = bash print the trap twice; zsh/dash print nothing; ksh prints it once (outer level only). |
| I09 | 3 | subshell.sh:938-948 (rhbz1117404) | sh | <code>trap "" HUP; i=0; while [ $i -lt 300 ]; do (trap ": foo" HUP); i=$((i+1)); done; echo ok</code> | <code>ok</code> | 5 | PORT | PASS |  |
| I10 | 3 | basic.sh:803-815 | sh | <code>trap ': main' EXIT; ( trap ': LEAK' EXIT ); trap; trap - EXIT</code> | (reference shells) | 5 | PORT | see note | all four identical. |
| I11 | 3 | basic.sh:831-838 | zsh | <code>trap ':' DEBUG; (exit 123); echo $?; r=$(exit 123); echo $?; trap - DEBUG</code> | <code>123<br>123</code> | 4,5 | PORT | PASS |  |
| I21 | 3 | signal.sh:529-539 | sh | <code>trap "echo GNAW" URG; echo 1; ( sleep .1; kill -URG $$; sleep .1; echo S1 ); echo 2</code> | <code>1<br>S1<br>GNAW<br>2</code> | 5 | PORT | PASS |  |
| I23 | 3 | signal.sh:513-525 | sh | <code>set -o pipefail 2&gt;/dev/null<br>foobar() { i=0; while [ $i -lt 10000 ]; do echo abcdefghijklmnopqrstuvwxyz; i=$((i+1)); done &#124; head &gt;/dev/null; }<br>foobar; echo ok</code> | <code>ok</code> | 1,9 | PORT | PASS |  |
| I25 | 3 | exit.sh:195-214 | sh | <code>foo() { echo foo &#124; read x; return 1; }; o=$(foo); echo $?<br>x=$({ sleep .1; false; } &#124; true); echo $?</code> | <code>1<br>0</code> | 4 | PORT | PASS |  |
| I31 | 3 | options.sh:595-608 | zsh | <code>set -o ignorebraces; echo $(echo {a,b}) $( (echo {a,b}) ) `echo {a,b}`</code> | <code>{a,b} {a,b} {a,b}</code> | 4,5 | PORT | PASS |  |

### J. Jobs and process identity

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| J01 | 1 | builtins.sh:478-488 | sh | <code>false &amp; pid1=$!<br>pid2=$(wait $pid1 2&gt;/dev/null; echo "sub=$?" &gt;&amp;2; sleep 0 &amp; echo $!) 2&gt;&amp;1<br>wait $pid1; echo "parent=$?"; wait ${pid2##*[!0-9]} 2&gt;/dev/null; echo "subjob=$?"; echo "${pid2%%[!a-z=0-9]*}" &#124; head -1</code> | (reference shells) | 4,5 | PORT | see note | all four: sub=127 parent=1 subjob=127 (line order differs by stderr). |
| J04 | 1 | subshell.sh:540-547 | sh | <code>err() { return $1; }; ( err 12 ) &amp; pid=$!; : $(/bin/date); wait $pid; echo $?</code> | <code>12</code> | 4 | PORT | PASS |  |
| J03 | 2 | subshell.sh:1072-1078 | sh | <code>( ( : &amp; ) ); echo "this should be run once"</code> | <code>this should be run once</code> | 5 | PORT | PASS |  |
| J05 | 2 | basic.sh:418-442 | sh | <code>for i in foo bar; do ( t=$(echo $i); echo $t ); done<br>o=foobar; for x in foo bar; do (o=save); echo $o; done</code> | <code>foo<br>bar<br>foobar<br>foobar</code> | 4,5 | PORT | PASS |  |
| J02 | 3 | jobs.sh:80-90 (translated) | sh | <code>sleep 1 &amp; p=$!; : $(:) $(:) $(true); jobs &gt; j; wc -l &lt; j &#124; tr -d ' '; kill $p; wait 2&gt;/dev/null; echo ok</code> | <code>1<br>ok</code> | 4 | PORT | **FAIL** | GAP: lesh `jobs` lists nothing in a script (0 vs 1), with or without $( ); `kill %1` says "not a process id". Tracked by #275. Not a fork bug. |
| J06 | 3 | subshell.sh:470-477 | sh | <code>( sleep 3 &lt;/dev/null &gt;/dev/null 2&gt;&amp;1 &amp; ); echo quick</code> | <code>quick</code> | 5 | PORT | PASS |  |
| J07 | 3 | (pid identity, cf. alias.sh:290, subshell.sh:810-820) | sh | <code>[ "$(echo $$)" = "$$" ] &amp;&amp; [ "$( (echo $$) )" = "$$" ] &amp;&amp; echo same; p=$PPID; [ "$( (echo $PPID) )" = "$p" ] &amp;&amp; echo ppid</code> | <code>same<br>ppid</code> | 4,5 | ALREADY partly: spec/posix_gaps.spec:427 (PPID) | PASS |  |

### K. exit, return, loop control

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| K02 | 2 | functions.sh:100-110 | sh | <code>f() { (return 3); echo "after $?"; }; f; g() { x=$(return 4; echo no); echo "g $? [$x]"; }; g</code> | <code>after 3<br>g 4 []</code> | 5 | PORT | PASS |  |
| K03 | 2 | functions.sh:120-127 | sh | <code>( f() { exit 1; }; f; echo notreached ); echo $?</code> | <code>1</code> | 5 | PORT | PASS |  |
| K01 | 3 | return.sh:248-249 | sh | <code>foo() { false; (exit); }; foo &amp;&amp; echo bad &#124;&#124; echo good</code> | <code>good</code> | 5 | PORT | PASS |  |
| K04 | 3 | subshell.sh:296-336 | sh | <code>if $(expr NOMATCH : '.*Z' &gt;/dev/null); then echo error; else echo ok; fi<br>if $( (false) ); then echo error; else echo ok; fi<br>if `false`; then echo error; else echo ok; fi<br>bar() { pipeout=$(printf Ok &#124; tr O o); echo $pipeout; return 0; }; foo=$(bar) &#124;&#124; foo="status $?"; echo $foo</code> | <code>ok<br>ok<br>ok<br>ok</code> | 4 | PORT | PASS |  |
| K05 | 3 | basic.sh:525, 537-541 | sh | <code>foo=$(false) &gt; /dev/null &amp;&amp; echo bad1; x=$(/usr/bin/false) &amp;&amp; echo bad2; $(false) &gt; /dev/null &amp;&amp; echo bad3; echo done</code> | <code>done</code> | 4 | PORT | PASS | lesh = dash = bash; zsh prints bad3 (empty command with redirection is 0 in zsh). |
| K06 | 3 | (loop control, cf. posix_gaps.spec:1417) | sh | <code>for i in 1 2; do x=$(continue; echo no); echo "[$x]"; done</code> | <code>[]<br>[]</code> | 4 | ALREADY partly: spec/posix_gaps.spec:1417 (break) | PASS |  |

### M. Nesting, here-documents, eval, scripts

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| M07 | 2 | basic.sh:346-352 + posix.sh:80-90 (script without shebang) | sh | <code>f() { echo leaked; }; v=inner; printf 'f 2&gt;/dev/null &#124;&#124; echo "fresh [$v]"\n' &gt; s; chmod +x s<br>x=$(./s); echo $x; ( ./s ) &#124; cat</code> | <code>fresh []<br>fresh []</code> | 4 | PORT | PASS |  |
| M01 | 3 | subshell.sh:337-351 (att/ast#478) | sh | <code>foo=$(echo `/bin/echo bar`); echo foo=$foo</code> | <code>foo=bar</code> | 4 | PORT | PASS |  |
| M02 | 3 | subshell.sh:628-635 | sh | <code>x=$( (dot=$(cat &lt;&lt;EOF<br>$(ls -d .)<br>EOF<br>); echo $dot) ); echo $x</code> | <code>.</code> | 4,5 | PORT | PASS |  |
| M03 | 3 | heredoc.sh:560-581 | sh | <code>f1() { cat &lt;&lt;EOF<br>&nbsp;&nbsp;one<br>EOF<br>}<br>f3() { cat &lt;&lt;EOF<br>&nbsp;&nbsp;$(f1)<br>EOF<br>}<br>f3</code> | <code>&nbsp;&nbsp;&nbsp;&nbsp;one</code> | 4 | PORT | PASS |  |
| M04 | 3 | subshell.sh:529-533 | sh | <code>(eval 'true 2&gt;&amp;1<br>: $(true &#124; true)<br>: $(true &#124; true)<br>/usr/bin/true'); echo ok</code> | <code>ok</code> | 4,5 | PORT | PASS |  |
| M05 | 3 | subshell.sh:548-551 | zsh | <code>x="$(sed 's/^/Hello /' &lt;(echo Fred &#124; sort))"; echo $x<br>for i in 1 2; do echo "$(cat &lt;(echo n$i))"; done</code> | <code>Hello Fred<br>n1<br>n2</code> | 4 | PORT | PASS |  |
| M06 | 3 | subshell.sh:489-495 | sh | <code>eval 'for i in 1 2; do eval "/bin/echo x"; done'</code> | <code>x<br>x</code> | 4 | PORT | PASS |  |

### N. Other

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| N01 | 3 | subshell.sh:447-468 | sh | <code>exec 5&gt;/dev/null; echo "[$(eval ls -d . 2&gt;&amp;1 1&gt;&amp;5)]"</code> | <code>[]</code> | 4 | PORT | PASS |  |

### L. Recursion depth

| ID | Crit | ksh test | Preset | Snippet | Expected | Phase | Verdict | lesh today | Notes |
|---|---|---|---|---|---|---|---|---|---|
| L01 | 2 | functions.sh:1036-1056 (257 levels; probe uses 60) | sh | <code>f() { if [ $1 -gt 1 ]; then x=$(f $(($1-1))) &#124;&#124; exit 1; fi; return 0; }; f 60 &amp;&amp; echo ok</code> | <code>ok</code> | 4 | PORT | PASS | probe uses 60 levels; ksh uses 257. Never on the debug binary while $( ) forks. |

## 5. KSH-ONLY: tests not ported, and why

| ksh test | What it guards | Why it is not ported |
|---|---|---|
| subshell.sh:39-106, comvar.sh:686, treemove.sh:186, arrays.sh:740-820, 1670-1703, arrays2.sh (compound parts), subshell.sh:1500-1517 | compound variables and nested compound arrays restored after a virtual subshell | ksh compound variables (`z=(a=1 b=2)`, `${z.bar}`); lesh has none. The plain-array halves are A04-A08, A18. |
| subshell.sh:1356-1373, types.sh:68, 428, 667, enum.sh:156 | `typeset -T` instances and types defined inside a subshell | ksh types |
| variables.sh:700-715, 844-845, 1935-1942, arrays.sh:1360-1365, functions.sh:1669, subshell.sh:1130-1136, signal.sh:805-823, leaks.sh:706-925 | discipline functions (`x.get`, `x.set`, `x.unset`, `.sh.value`) across subshells | ksh disciplines |
| subshell.sh:508-509, variables.sh:640-673, 841-875, 1494-1500, 1885-1895, sh_match.sh:1580-1593, tilde.sh:141 | `.sh.*` variables (`.sh.subshell`, `.sh.match`, `.sh.tilde`) in subshells | ksh namespace. zsh's `ZSH_SUBSHELL` is the port of `.sh.subshell` (C17). |
| variables.sh:1221-1236, basic.sh:1048-1068, subshell.sh:807-820 (pid half), jobs.sh:21 | `${.sh.pid}`: the virtual subshell's pid equals `$$` until it forks | ksh-only variable. If lesh ever exposes `sysparams[pid]` or `BASHPID`, it must change exactly when a layer forks. |
| subshell.sh:527-528, 665, 671-672, 753-756, 768-769, 976-1010, 1044-1068, 1331-1348, basic.sh:487-523, io.sh:669-673, 1099-1103, path.sh:759-765, jobs.sh:80-90, builtins.sh:1408-1419 | `${ cmd; }` shared-state substitution: no subshell, but the output is captured | lesh does not parse `${ cmd; }` (`bad substitution`; bash 5.3 has it). Where the semantics carry over (a function's changes inside a layer), they are translated: A17, B14, G05, J02. If lesh adopts `${ cmd; }`, every row here becomes a case. |
| subshell.sh:353-445 | output sizes 1 KiB-1 MiB through `$( )` and `${ }` with `builtin cat`, `builtin -d cat`, `read v <file` | libcmd `builtin` loading. The size sweep itself is worth a unit test once a builtin can write the capture (H01-H06 cover 64 KiB-350 KB). |
| subshell.sh:238-239, functions.sh:1120-1133, 1650, path.sh:409, leaks.sh:440-465 | autoloaded functions loaded inside a subshell must not stay loaded; the FPATH file must not stay open | ksh FPATH autoload. zsh's `autoload` has the same hazard; port when lesh's `autoload` (spec_zsh_native/autoload.spec) can run inside a layer. |
| subshell.sh:271-294, builtins.sh:1836, leaks.sh:582 | `getopts --man` callouts and self-documentation inside `$( )` | ksh AST self-doc |
| subshell.sh:641 | `set -o restricted` inside `( )` | restricted mode |
| coprocess.sh:160-381 | `|&` coprocesses created in or queried from subshells | ksh coprocess syntax. zsh's `coproc` differs; relevant to phase 9 if lesh adds it. |
| namespace.sh:208-303, functions.sh:1586-1602 | `unset -f .ns.name` in a subshell | ksh namespaces |
| io.sh:578 | IOREWRITE `<#` in a subshell | ksh-only redirection |
| functions.sh:1146-1158 | EXIT trap scoped to a `function` | ksh `function` keyword scope; the zsh equivalent is ported as I30. |
| basic.sh:844-975 | DEBUG trap inheritance by subshells and functions | each shell differs here (zsh, bash and ksh disagree); only the status half is ported (I11). |
| variables.sh:362, 2030-2042 | TMOUT in a virtual subshell | interactive-only special variable |
| variables.sh:1797-1801 | SRANDOM upper bound leaking out | ksh/bash `SRANDOM` |
| bracket.sh:370-405, jobs.sh:96-119, subshell.sh:857-872 | `test -t 1` inside `$( )`; `( )` leading its own process group under `set -m`; `-i` backtick crash | need a terminal or job control. Port into `UiPty` (section 6). |
| heredoc.sh:105-112, 240-245, 495-526, 600-609, quoting*.sh, basic.sh:771-775, 1140-1167, subshell.sh:1150-1151 | parsing of `$( )` bodies (here-doc boundaries, `case` in `$( )`, line continuation) | parser tests, not fork-related; lesh's spec/expansion.spec and word_boundaries.spec already cover them |

## 6. Porting plan

The 157 cases are written in the snippet-plus-expected form spec_run.py reads
(`--- name`, body, `=== expect` only for a divergence), so most drop straight
into a corpus. The plan below splits them by where the reference shell agrees.

**Caution for the spec corpora.** `ctest --preset debug` runs spec_dash and
spec_zsh_native on the ASan binary. While `$( )` and `( )` still fork, every
nesting level is a debug-binary process (CLAUDE.md: ~40-60 nested levels can
panic the machine). The cases below nest at most 6 levels; L01 (recursion) and
the leak loops stay out of the spec corpora until phase 4 makes `$( )`
in-process, and then run on release only.

| Destination | Cases | Count | Phase it guards |
|---|---|---:|---|
| new `tests/spec/subshell_layer.spec` (sh preset, dash is the reference) | A01-A03, A09-A14, A16, A17, B01-B15, C01-C06, C10-C12, C14-C16, E01-E07, F01-F03, G01-G03, G05-G08, G10-G25, G27, H01-H14, I01-I07, I09, I10, I12, I14-I22, I25, I27-I29, I32, J03-J07, K01-K06, M01-M04, M06, M07, N01 | 128 | 4 and 5 (each row's Phase column) |
| new `tests/spec_zsh_native/subshell_layer.spec` (lesh preset vs zsh) | A04-A08, A15, A18, C07, C08, G09, G26, I11, I13, I24, I26, I30, I31, M05 | 18 | 4 and 5 |
| `tests/spec_bash/` or a `[divergence: ...]` case | I08 (documented divergence, lesh = bash), I23 (dash has no `pipefail`), G04 and J01 (same answer everywhere, but diagnostics and line order on stderr differ by shell: assert stdout only) | 4 | 4, 5, 9 |
| gtest, a new `ExecutorLayer*` suite run in both lanes like `ExecutorSpawnEquivalence` | H15, H16 (timing: the capture unblocks in under 0.2 s when the `&` child closes or redirects stdout, and blocks while it holds it); E07 and G17 fd-exposure checks against `/dev/fd` | 2 (+2 also in spec) | 4 |
| release-only, run at merge like `dynamic_surface.py` | L01 at ksh's 257 levels; the leaks.sh loops (functions defined and unset, `exit` from a function, dot scripts, aliases, `hash`, traps; each run 10 000 times in `( )` and `$( )`, RSS flat) | 1 + 8 loops | 4, 5 |
| `UiPty` | `test -t 1` false in `$( )`, true after `exec >/dev/tty` (bracket.sh:370-405); interactive `( )` keeps its own process group (jobs.sh:104-119) | 2 | 5, 8 |
| hold until the feature exists | C09 (SECONDS), C13 (locale), C17 (ZSH_SUBSHELL), J02 (`jobs`, #275) | 4 | 4, 5 |

By phase, using the Phase column (a case can count twice): 99 cases guard
phase 4, 87 guard phase 5, 4 phase 9, 3 phase 1 and 3 phase 2. Phase 4's
first ticket should land with at least the 37 critical rows that name phase 4
or 5 already in the corpus, run under both `LESH_SPAWN` lanes, so the first
in-process `$( )` is measured against them.

Two design points the cases make concrete, for #331:

- **What has to fork, never mind the layer:** `exec` (B15), `ulimit` that
  lowers a hard limit (F02), a `trap ''` whose signal can be sent to `$$` from
  the body (I19), and any `wait` for a pid the layer did not start (J01) unless
  the job table is layered too. ksh forks for `ulimit`, `exec`, `trap` in some
  forms and `builtin` (ksh93-virtual-subshells.md section b).
- **Signals sent to `$$`:** I15-I22 all assume the parent's trap runs after the
  body, in the parent's scope. With the body in-process the signal is pending
  during the layer; the layer's own `trap` for that signal must not catch it,
  and the action must run after the rollback.
