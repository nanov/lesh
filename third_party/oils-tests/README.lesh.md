# Oils spec tests (vendored)

Upstream: <https://github.com/oils-for-unix/oils>
Commit: **`0dd2955763abbd8db115fa2b0d5ae4672afb58e9`** (2026-12-23)
Licence: **Apache License 2.0**, copied here as `LICENSE.txt`.

These are the cases the Oils project uses to compare its own shell with bash,
dash, zsh and mksh. lesh scores itself on them with `tools/oils.py` (#465).
They stay a separate suite: no case here is copied into `tests/`.

## What is here

| path | what |
|---|---|
| `spec/*.test.sh` | 138 case files, unmodified |
| `spec/testdata/` | the files those cases read, unmodified |
| `spec/bin/` | the helpers those cases call, unmodified |

The helpers in `spec/bin/` are Python 2, which macOS no longer has. The runner
puts `tools/oils_bin/` before them in PATH: our own Python 3 and Perl programs
with the same names and the same output.

`.gitattributes` marks the directory `-text`, because some cases contain bytes
that a line-ending conversion would change.

## What is not here

85 files with 1167 cases test YSH, Oils' own language, or the Oils test harness:
every `ysh-*` file, `hay`, `hay-isolation`, `hay-meta`, `osh-bugs` and
`spec-harness-bug`. Also left out are `spec/stateful/` (it needs a terminal and
pexpect), the `*.ysh` test data, and all of Oils' source, build and runner.

Some OSH or YSH cases remain inside the 138 files. The runner skips those by
name; `tools/oils.py --left-out` lists them with the reason.

## Running

    cmake --preset release && cmake --build --preset release -j4
    python3 tools/oils.py                  # all three pairs, against the baseline
    python3 tools/oils.py arith            # one file
    python3 tools/oils.py --show arith:15  # one case, both answers

It needs macOS (`sandbox-exec`), dash, zsh, and bash 5 from Homebrew. The score
depends on the version of each shell, so the header prints them. It is a
scoreboard and not a gate; ctest does not run it.

| file in `tools/` | what |
|---|---|
| `oils.baseline` | the stored result of every counted case; `--update` rewrites it |
| `oils.causes` | why each failing case fails, and the issue that already covers it |
| `oils.unstable` | cases where the real shell does not repeat its own answer |
| `oils.overlap` | cases that ask what a case of ours or of the yash suite asks |

## Re-vendoring

Copy the same paths from the new commit, change the commit above, and run
`python3 tools/oils.py --probe 6` for `oils.unstable`. A case is named by its
file and line, so rows in the other three files move when upstream inserts lines.
