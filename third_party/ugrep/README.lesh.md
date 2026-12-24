# ugrep (its search part, ported)

Upstream: <https://github.com/Genivia/ugrep>
Commit: **`f2cc252c011460f6c75b1fb591813b4b6b59c225`**

Licence: BSD-3-Clause, `LICENSE.txt` in this directory, copied from that commit.
No upstream source file is kept here. What was taken is ported to lesh's own
types and lives in `src/leshnici/coreutils/grep/ugrep_search.h`, which carries
the notice.

## What is ugrep's

| in `ugrep_search.h` | upstream |
|---|---|
| `frequency`, how common each byte is | `Pattern::frequency`, `include/reflex/pattern.h` |
| `bihash`, the hash of two bytes | `Pattern::bihash`, `include/reflex/pattern.h` |
| `needle::find`, NEON search for the two rarest bytes of a string | `Matcher::advance_string` and `simd_advance_string_neon`, `lib/matcher.cpp` |
| `pair_filter`, a bitap over hashed byte pairs | `tap_` and `Matcher::advance_pattern_mink`, `lib/matcher.cpp` |

Changed in the port: the buffer is two pointers, a letter of the needle may
stand for both of its cases, and the pair table is 2 KiB, filled from lesh's NFA.
Looking for one needle per branch (`ERROR|WARN`) is `regex::next_of_set`, lesh's.

These four only say where a match could be. Whether a line matches is decided by
`grep/regex.cpp`: the parser, the NFA and the lazy DFA there are lesh's, and so
are the Unicode tables (`tools/gen_unicode_tables.py`) and the whole command
(`grep/grep.cpp`).

## What was not taken, and why

- **The DFA construction.** It builds the whole automaton before the search. To
  keep that small it cuts the pattern where it gets large, and the cut dropped
  matching lines for about 0.15 % of random patterns (`a?(c|c.){2,}.e` is one).
  With the cut turned off the answers were right, but the
  analysis took 2 to 15 ms per pattern and `(a|b)*a(a|b){20}` has no bound.
- **The matcher.** It starts again at every candidate, so `[a-z]+tion$` over
  100 MB took a second. lesh's DFA reads each character once.
- **The PM-k hash filter.** It is built from the DFA above.
- **The Unicode tables and converters.** lesh has one set of tables.

A pattern's DFA states are built as the text needs them, into a table of at most
1 MiB. `automaton::flush` in `regex.cpp` says what happens when it is full.
