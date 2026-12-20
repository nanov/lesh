# ADR-0021: Associative arrays

**Status:** Accepted
**Date:** 2026-12-20

Issue #365. zsh -f and bash 5.3 are the oracles.

## Context

lesh refused `typeset -A`, so every zsh or bash script that keeps a map
failed at its first line, and `${(k)h}`, `${(v)h}` and `${!h[@]}` had nothing
to list. #283 (ADR-0014) built indexed Arrays: a variable holds a slot number
in what was padding, and the slot's elements are packed into one byte buffer
and one table of end offsets. A hash needs keys, a key lookup that is not a
scan, and writes to single keys that do not repack the rest.

## Decision

**A hash is an Array whose slot points at its entries.** `typeset -A h` takes
an Array slot as `h=(...)` does, and the slot's `array_storage` gets one more
member, a pointer to a `hash_storage`. Null is an indexed Array. So a scalar
pays nothing: the variable struct does not grow, and the scalar paths test
`array_slot` as before. An indexed Array pays one pointer test where the two
part ways. Every place that hides, frees, saves or restores an Array slot
(`local`, a function's return, `unset`, a prefix assignment) does the same for
a hash with no code of its own, apart from freeing the entries.

**The entries are a `tl::insertion_map`** (`src/leshtl/insertion_map.h`),
built for this. Neither name table fits. `name_table` reuses a freed slot, so
`unset 'h[a]'; h[z]=1` would list z where a was, and each one costs a 64-slot
chunk, too much for the three-key hash a function makes. `ordered_name_table`
sorts by name, an O(n) insert. The map is CPython's compact dict: entries in
insertion order in a `tl::vector` (key, value, hash), an erase leaves a
tombstone, and when the dead outnumber the live, one pass packs them out. The
index is `name_table`'s: 8-byte buckets holding the hash and the entry's
position, linear probing at most half full, deletion by backward shift.

**Readers.** Every reader of a whole Array sees a hash's values as its
elements, so `${h[@]}`, `${#h}`, `$h`, `${(o)h}`, slices and the operators
on a whole Array read a hash as zsh does with no code of their own. The keys
come from a port call of their own, `lookup_keys`, so `parameter_value`, which
every expansion fills, does not grow. Those readers take an `array_view`,
packed bytes and end offsets, which the entries are not. The hash therefore
keeps a listing, packed keys and packed values, rebuilt on the first whole
read after a write. A key's read must never pay for that, so it has a port
call of its own, `lookup_key`.

`select_subscripts` asks the port whether the name holds a hash before it
evaluates anything, because a hash's subscript is a key and an indexed
Array's is arithmetic. The shell answers from a count of the hashes that
exist, so while there are none it looks nothing up. When there are some and
the name is not one, the subscript costs one lookup more.

**Writers.** `h[k]=v` and `h[k]+=v` in the executor, `typeset h[k]=v`, and
`unset 'h[k]'` in the builtin. `h=(k v ...)`, `h+=(...)` and the
`([k]=v ...)` form go through `set_array` and `append_array`, which take
pairs when the name holds a hash. A list whose elements are all `[k]=v` as
written is read as pairs before expansion, so a key is never a glob. A list
that mixes the two forms is refused, as in zsh. Every write that inserts
copies its key and value first, since either may view the hash it changes
(`h[$h[a]]=$h[b]`).

**Ordering: insertion order.** zsh lists a hash in its hash order and bash in
its own. Neither order is specified, so a script cannot depend on one, and
insertion order is deterministic and what fish and Python users expect. A
re-assigned key keeps its place; an unset one that comes back goes last.
**A test that compares a hash's listing against zsh or bash must sort it:**
`${(ok)h}`, `${(ov)h}`, `${(o)h[(I)pat]}`, or `| sort` on its lines in a spec
file. A `typeset -p`/`declare -p` case uses one entry.

**Keys and quoting.** A hash subscript is a key and is never arithmetic:
`h[1+1]` is the key `1+1`, in zsh and bash alike. The two shells part on
quotes. zsh keeps them, so `h['a b']=1` stores the key `'a b'` and
`h["$k"]` the key `"value"`; a backslash comes off only before `[`, `]` and
a backslash (and before `"` inside double quotes). bash removes quotes as
any word's are. lesh does each preset's: zsh's in the lesh, zsh, sh, ksh and
csh presets, bash's under the new option `basharrays`, which only the bash
preset sets. In a `([k]=v ...)` list both shells remove the key's quotes.

**`basharrays`**, a lesh option like the six of ADR-0018, carries every
difference between bash's hashes and zsh's: the key quoting above, an odd
`(k v k)` list that gives its last key an empty value (zsh refuses it), the
refusal of `declare -A` on an indexed Array and of `declare -a` on a hash
(zsh converts each to an empty one of the other kind), a scalar kept as key
`0` by `declare -A`, and `declare -p` in bash's format,
`declare -A h=([k]="v" )`, for scalars and indexed Arrays too.

**Subscript flags.** On a hash, `(r)` and `(R)` match the values against the
pattern, `(i)` and `(I)` match the keys and give keys, and `(k)` and `(K)`
take each key as a pattern for the text. The lower-case flags take the first
match in insertion order, the upper-case ones every match. A search that
finds nothing is set and empty, as in zsh. With `(k)`, `(v)` or `(kv)` around
a subscripted hash, each match gives its key, value or both.

**Where it exists.** In every preset, as Arrays do: `zsh --emulate sh` has
`typeset -A` too, and no POSIX script can make a hash. `${!h[@]}` is bash's
and stays under ksharrays with the index list it extends (#348).

## Consequences

- A refused hash write exits 2 where zsh exits 1, as every refused Array write
  does (ADR-0014). The spec cases record both as divergences.
- Not built: `${h[k]=v}` and `${h[k]::=v}` (refused like `${f[9]=x}`), the
  search flags as assignment subscripts (`h[(i)k]=v`, except `(e)`), a hash
  element inside `$(( ))` without `$`, `typeset -A` with no operands as a
  listing, `typeset +A`, integer hashes (`typeset -iA`), and bash's
  `([a b]=1)` with a blank between the brackets, which lesh's lexer splits.
- zsh's `typeset -p` quotes a key or value that begins or ends with a quote
  without the empty `''` at that end; `put_quoted` now does the same for every
  listing.
- `emulate -l` lists seven lesh options.

## Performance

Release, `/usr/bin/time -l` instructions retired, median of 5 runs, against a
release build of 7d40608 in the same environment.

| case | before | after | change |
|---|---:|---:|---:|
| #322 loop, `[ $i -lt 1000000 ]` and `i=$((i+1))` | 6,821,420,923 | 6,817,689,514 | -0.05% |
| `lesh -c true` | 22,446,667 | 22,507,047 | +0.27% |
| a function called 1M times | 8,287,740,255 | 8,293,186,636 | +0.07% |
| 300k of `s=${a[i%4+1]}; a[2]=$i` | 2,745,987,099 | 2,760,183,150 | +0.52% |
| 300k of `s=${a[2]}` | 1,704,722,469 | 1,711,454,879 | +0.40% |
| 300k of `a[2]=$i` | 1,607,096,187 | 1,613,685,274 | +0.41% |
| 300k of `(( i++ ))` with an Array set | 891,565,115 | 894,068,780 | +0.28% |

A scalar pays nothing that the noise shows. A subscript of an indexed Array
pays about 20 instructions: the port call that asks for a hash, and the
inliner's choices around the new branches. Cycles did not move.

Three things cost more than that on the way here, and each would come back
if undone. Members added to `expander` grew the object every command builds,
about 20 instructions a command, so what a hash's subscript selected is
taken from the expander's blocks and pointed at from `selection`. Reading a
hash before every subscript's evaluation added a zeroed `parameter_value`
and a second branch to the indexed path. `_live_hashes` sits after `_vars`,
for the reason `_vars` is last.

100,000 keys written (`h[k$i]=$i`), then each read back in `$(( ))`, in one
script:

| shell | instructions | wall |
|---|---:|---:|
| lesh | 1,450,730,238 | 0.06 s |
| zsh 5.9 -f | 3,856,695,267 | 0.18 s |
| bash 5.3 | 6,168,364,538 | 0.26 s |
