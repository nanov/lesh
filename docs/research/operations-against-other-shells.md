# #334 everyday operations: is lesh the fastest shell?

2026-12-26, main 8c563996 and the fixes of #334 on top of it. macOS on arm64, 12 cores, release build. zsh 5.9 (`-f`),
bash 5.3.20 (Homebrew), the system's dash.

`tools/operations.py` makes both tables again: 121 operations in `tools/operations.tsv` (five minutes) and the same
operation at 10, 100, 1,000 and 10,000 times the size in `tools/operations.growth.tsv` (seven minutes, `--growth`).
Its header says how the time is taken. Each operation runs in lesh's own preset against zsh, and in the bash and sh
presets against bash and dash where they have it. All results were the same in every pair.

## 1. Where lesh stands

| pair | operations | median time ratio | half the time or less | faster | level (within 3%) | slower |
|---|---|---|---|---|---|---|
| lesh, zsh | 121 | 0.26 | 91 | 119 | 2 | 0 |
| lesh `--emulate bash`, bash | 117 | 0.16 | 89 | 117 | 0 | 0 |
| lesh `--emulate sh`, dash | 77 | 0.23 | 50 | 75 | 0 | 2 |

A ratio of 0.25 means lesh takes a quarter of the time. One row, `echo a b c` against dash, was too noisy to count.

Per turn, lesh first:

| operation | zsh | bash | dash |
|---|---|---|---|
| `x=$y` | 63 ns / 124 ns | 63 ns / 402 ns | 64 ns / 456 ns |
| `x+=c` | 67 ns / 145 ns | 69 ns / 539 ns |  |
| `${x##*/}` | 99 ns / 523 ns | 100 ns / 1.69 us | 98 ns / 2.55 us |
| `join an array` | 142 ns / 294 ns | 210 ns / 1.71 us |  |
| `[ "$x" = abc ]` | 83 ns / 883 ns | 84 ns / 972 ns | 84 ns / 709 ns |
| `[[ -f file ]]` | 482 ns / 500 ns | 487 ns / 868 ns |  |
| `for over 10 words` | 545 ns / 6.1 us | 518 ns / 7.37 us | 525 ns / 4.52 us |
| `f a b, two locals` | 413 ns / 3.91 us | 432 ns / 2.84 us | 416 ns / 1.63 us |
| `while read, 1,000 lines` | 1.27 ms / 12 ms | 1.27 ms / 3.21 ms | 1.27 ms / 11.9 ms |
| `cat file \| while read, 1,000 lines` | 8.77 ms / 10.3 ms | 9.3 ms / 11 ms | 9.21 ms / 10.3 ms |
| `echo \| read` | 742 us / 763 us | 1.2 ms / 1.3 ms | 1.18 ms / 1.05 ms |
| `$(echo a)` | 252 ns / 501 us | 246 ns / 537 us | 240 ns / 422 us |
| `$(cat file)` | 1.23 ms / 2.08 ms | 1.33 ms / 2.22 ms | 1.21 ms / 1.97 ms |
| `an external` | 1.04 ms / 1.85 ms | 1.04 ms / 1.9 ms | 1.1 ms / 1.81 ms |
| `external & wait` | 1.81 ms / 1.84 ms | 1.83 ms / 1.98 ms | 1.85 ms / 1.71 ms |
| `glob, 1,000 files` | 350 us / 2.46 ms | 349 us / 2.38 ms | 351 us / 429 us |
| `split 1,000 words` | 34.4 us / 234 us | 36.9 us / 156 us | 36.6 us / 67.7 us |
| `build 100 KB by append` | 764 us / 24.8 ms | 722 us / 13.7 ms | 41.5 ms / 304 ms |
| `source 4,500 lines of functions` | 1.15 ms / 3.07 ms | 1.12 ms / 2.82 ms | 1.11 ms / 1.29 ms |

The largest gaps are `$( )` and `( )` with shell code inside, which fork in the other shells and not in lesh. An
external command is ahead because lesh starts it with `posix_spawn`.

### Where it does not win

| operation | against | lesh | other | ratio | why |
|---|---|---|---|---|---|
| `echo \| read` | dash | 1.18 ms | 1.05 ms | 1.13 | a fork, below |
| `external & wait` | dash | 1.85 ms | 1.71 ms | 1.08 | a fork, below |

`echo | read` under sh: dash forks both stages and so does lesh, since POSIX's `read` must not set the shell's
variable there. The work is the fork, and dash is the smaller process. In the lesh preset the `read` runs in the
shell. The builtin stage could be fed as a here-string is, as `run_pipeline_without_fork` does before an external,
with the last stage in a layer. That is a change to pipelines and not to this operation, so it is not done here.

`external & wait` forks on purpose: `posix_spawn` cannot set the SIGINT and SIGQUIT ignore that POSIX requires for `&`
without job control.

`[[ -f file ]]` is one `stat` in both shells, and that is nearly all of its time.

Sorting an array is level with zsh. Nearly all the time is the C library's `strcoll`, which both call.

## 2. Growth

One operation was quadratic in lesh and linear in zsh, `${s#*text}`, and `x+=` copied the whole value at each turn.
Both are fixed (section 3). What still grows faster than its size does so in the other shells too:

| operation | lesh at 1,000 / 10,000 | other at 1,000 / 10,000 |
|---|---|---|
| `x=${x}abc`, N times (sh) | 360 us / 11.2 ms | dash: 2.77 ms / 103 ms |
| `x=a$x`, N times | 120 us / 2.55 ms | zsh: 658 us / 39.4 ms |
| `a=("${a[@]:1}")` until empty (at 100 / 1,000) | 109 us / 8.76 ms | bash: 1.88 ms / 229 ms |

`x=${x}abc` and `x=a$x` build a new string each time. `a=("${a[@]:1}")` copies the array.

The reverse, linear in lesh and quadratic elsewhere: `x+=abc` in zsh, `${s#*text}` for a text that is not there in bash
and dash, `${s%/*}` in zsh, one character of a string at a time in zsh and bash, and `a+=(x)` in zsh. bash and zsh also
take the square of the number of words in `for i in <literal words>`: 20,000 words with one assignment in the body take
bash 5 seconds.

## 3. What was fixed

Before is main 8c563996. Each has its own commit.

| operation | before | after |
|---|---|---|
| `while read` over a file, 1,000 lines | 11 ms | 1.3 ms |
| `while IFS=: read a b c` over a file, 1,000 lines | 13.4 ms | 1.4 ms |
| build 100 KB by `x+=` | 32.6 ms | 0.8 ms |
| `${s#*text}`, no such text in 10,000 bytes | 12.8 ms | 0.6 us |
| `x=$y` in a loop over 600 words or more | 3,580 instructions | 1,810 |
| `x=${p##*/}` | 6,130 instructions | 2,750 |
| `x=${(j:,:)a}`, ten elements | 210 ns | 150 ns |

`read` took one byte per `read(2)`. From a regular file it now takes a block and puts the offset back after the line,
as bash does. From a pipe or a terminal it still takes one byte at a time, as every shell must: nothing can be given
back there, and the next command may read on. That is why `cat file | while read` costs eight times `while read` from
the file.

`x+=value` copied the whole value out and back. A variable with nothing on it now grows in place.

A trim whose pattern is text with a `*` before or after it is a search. It was a match of the whole pattern at every
split point.

The loop over many words was found by the tool itself: the same body cost 1,850 or 4,200 instructions depending on the
shape of the loop around it. All commands take their memory from one pool of 32 KB. The word list of a few hundred
words filled it, and each request in the body was then a `malloc` and a `free`. A loop that finds less than 8 KB left
now sets the pool aside for a new one. Starting a loop costs 15 instructions more, 0.06% of a loop over ten words.

`x=$y` and the join were profiles with `memchr` and `memmove` on top, called for texts of a few bytes. Up to sixteen
bytes are now looked at and copied without a call.

The start of the shell takes the same instructions as on main: medians of 40 runs lie between -0.5% and +0.3%, and
two copies of main lie as far apart. `${x/a/b}` takes 20 instructions more of 3,380, and its time is not longer. No other
operation is dearer beyond the noise.

## 4. Noise

Each time is the lowest of nine rounds (five for the growth), the shells of a pair one after the other. The load average was between 3 and 10, and up to 18 at
the start of the growth run.
The median of the rounds lies about 5% above the lowest, so a difference under 5% says nothing about time. A row whose
spread is over a third of its time is marked `unsure` in the file and not ranked. Instructions repeat to about 0.2% but
leave out the kernel's and the children's work.

Two mistakes of the tool's first version are worth knowing for the next one. It took the lowest difference between a
long and a short run, which picks the round whose short run was disturbed. And it repeated an operation with a `for`
over a literal list of up to 20,000 words, whose own quadratic cost in bash and zsh was then counted as theirs.

## 5. Differences seen on the way

Not fixed, all small:

- `$#$9` in zsh is the length of `$$` and then `9`. In lesh it is `$#` and then `$9`.
- `x=${(o)a}` does not sort in zsh, since the value is a scalar. It sorts in lesh.
