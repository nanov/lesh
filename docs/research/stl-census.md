# #335 Phase 1: std-library census on lesh's hot paths

Tree: `main` at `1bbb6b0`, read-only. Method: grep for the types the issue names,
then reading every hit on a path that runs per command, word, variable access,
function call, keystroke, glob entry, completion candidate, history step or Lua
crossing. Nothing was built or run. Every saving below is an estimate from reading
the code plus the #322 profile shares; Phase 2 replaces them with numbers.

## 0. What is already done (so nobody re-does it)

Most of the obvious work has already landed. The census is narrower than the
issue's raw counts (1063 `std::string`, 437 `std::vector`) suggest:

| Area | State today | Where |
|---|---|---|
| Expander, arithmetic, pattern, glob, lexer | no `std::string` / `std::vector` at all; arena + `arena_array` + `arena_blocks` | `runtime/expander.cpp`, `arithmetic.cpp`, `pattern.cpp`, `glob.cpp`, `syntax/lexer.cpp` |
| Builtin lookup | constexpr perfect hash (`find_core`), function-pointer handlers, no map | `runtime/builtins.cpp:3385` |
| Heterogeneous lookup | every `shell_state` and `command_hash` map already uses `transparent_string_hash` + `std::equal_to<>`; keymaps/actions use `std::less<>` | `substrate/traits.h`, `runtime/shell_state.h:1506-1528` |
| `set(name, int64)` | `std::to_chars` into the stack (#327) | `shell_state.cpp:692` |
| `$LINENO` | `std::to_chars` into a member | `shell_state.cpp:516` |
| Variable re-set | assigns into the existing string, no allocation (#276) | `shell_state.cpp:806` |
| Write hooks | one length switch, `has_write_hook` (#327) | `shell_state.cpp:752` |
| IFS | entry pointer cached (#327), relies on node stability | `shell_state.cpp:559` |
| Function call | `function_definition` copy is an intrusive refcount, not `shared_ptr` | `shell_state.h:973` |
| Keystroke path | zero-heap pins (`AKeystrokeStepCostsNoHeap` and others) | `tests/unit/allocation_tests.cpp:647` |
| Completion | `directory_cache` is a sorted listing over one name arena + rows | `ui/directory_cache.h:92` |
| History dedup | hand-rolled open-addressing set with generations (`seen_commands`) | `ui/history/store.cpp:183` |
| Fiber scheduler / loop callbacks | function pointer + `void*`, explicitly not `std::function` | `fiber/scheduler.h:109`, `ui/loop.h:645` |
| Lua ABI verbs | flat C, copy-in/copy-out, no per-call strings | `runtime/abi.cpp:13` |
| printf | reused static buffers | `runtime/builtin_printf.cpp:218` |

So what is left is the container shapes: node-based hash maps, `vector<string>`
for positional parameters, `shared_ptr` snapshots in the history store, and
`std::function` on the history walk. Plus a handful of small per-call strings.

## 1. Census by path

Cost key: **A** = heap allocation, **H** = hash, **N** = node chase / cache miss,
**C** = copy, **At** = atomic, **I** = indirect call, **L** = lock.

### 1.1 Per variable read/write (the #322 "variable table ~7%")

| # | Site | Type | Runs | Cost | Replacement |
|---|---|---|---|---|---|
| V1 | `runtime/shell_state.h:1506` `_vars`; read in `shell_state::lookup` (`shell_state.cpp:474`), `lookup_value` (`:1465`), `read_number` (`:662`); written in `set_variable` (`:745`) | `std::unordered_map<std::string, variable, transparent_string_hash>` | every `$x`, every arithmetic variable read, every assignment. L1 (`i=$((i+1))`) does at least one read and one write per iteration | **H** (libc++ `std::hash<string_view>` = cityhash64) + prime-bucket **modulo** (a hardware divide) + **N** (bucket array, then node, then a separate SSO/heap key) + memcmp | flat open-addressing **index** (name → `uint32_t` slot) over a **stable slot array**. See §3 for why the values must not live in the flat table itself |
| V2 | `shell_state::make_local` (`:1953`) / `leave_function_scope` (`:2005`) | same map: `emplace` of a fresh node, then `erase_variable` at return | per `local NAME` of a name with no global binding, per call | **A** node malloc + free per local per call (+ key heap if name > 22 B); `_shadowed` `std::string name` (SSO) | slot table with a free list: a re-created name reuses its slot and allocates nothing once warm |
| V3 | `shell_state::save_value` (`:1494`) / `restore_value` (`:1513`) with `unset` | `saved_value` holds `std::string name, value` + `vector<char>`, `vector<uint32_t>` | per prefixed command (`FOO=x cmd`, `IFS= read -r l`) | **C** name and value (SSO for short ones); when FOO was unset: **A** node create, then **A** free at restore | the free list in V1 removes the node churn; the caller-side vector is X1 |
| V4 | `shell_state::environment_block` (`:1532`) | iterates `_vars` | only when `_export_gen` moved (export write, PATH change) | **N** walk over every node | free with V1 (dense slots iterate linearly). Env **order** changes with the container; check tests comparing `env` output |
| V5 | `_attribute_extras` (`shell_state.h:1428`) | `unordered_map<string, attribute_extra>` | only for `typeset -i/-u/-L...` variables | H+N | same container as V1, or a slot-indexed side array (the slot id is the key) |
| V6 | startup env import (`shell_state.cpp:121`) | `_vars.emplace(std::string(...))` per env entry | once per process, ~50-150 entries | **A** per node (+ key, + value > 22 B) | slot table + one name/value byte arena: allocations per start O(1) instead of O(env). #334 path 1 |

### 1.2 Per simple command / per function call

| # | Site | Type | Runs | Cost | Replacement |
|---|---|---|---|---|---|
| F1 | `runtime/executor.cpp:2093` `try_run_function` | `std::vector<std::string> arguments` built from argv, `saved = take_positional()` | every function call with arguments | **A** vector block + **A** per argument > 22 B; + `free` of both at return (the old vector is moved back) | **positional frame stack**: one packed `bytes` + `ends` buffer (the `array_storage` shape `shell_state` already uses for arrays) plus a frame-mark stack; a call pushes a frame, return pops it. Zero allocation warm. #326(e) is the zero-argument special case of this |
| F2 | `shell_state.h:1537` `_positional` | `std::vector<std::string>` | `$1`, `"$@"`, `shift`, `getopts` | `$@` of 100k fields = 100k `std::string` (24 B each, heap when > 22 B) | same packed frame as F1. `set -- $(seq 100000)` becomes ~2 allocations. #334 path 6 |
| F3 | `runtime/builtins.cpp:1368` `builtin_set` | `std::vector<std::string> positional` | each `set -- ...` | **A** per argument > 22 B + vector | write straight into the packed frame |
| F4 | `shell_state.h:1527` `_functions`, read by `has_function` (`executor.cpp:4280`, `:4591`) then `lookup_function` (`:2093`) | `unordered_map<string, function_definition>` | every non-special simple command: 1-2 hashes of `argv[0]` even when the table is empty (libc++ hashes before testing `bucket_count`) | **H** x2, **N** | same flat index as V1; look the name up ONCE per command and carry the result. That fits #326(c)'s "one descriptor per command" |
| F5 | `shell_state.h:1523` `_aliases`, read by the parser (`syntax/parser.cpp:1230`, `:1880`) | `unordered_map<string, alias_entry>` | per command-word token at parse time. A loop body is parsed once; interactive re-parses per keystroke for highlighting | H+N | same container as V1; low traffic, so it is here for uniformity |
| F6 | `runtime/command_hash.h:103` `_entries` | `unordered_map<string, entry>` + `path_value != _path` compare | per external command | H+N + memcmp of the whole `$PATH` value | fine against fork/spawn; take the V1 container when it exists. The `std::function` in `for_each_on_path` (`command_hash.cpp:38`) is per PATH dir, next to an `access()` syscall: fine |
| X1 | `executor.cpp:3593, 3935, 4296, 4373, 4621` + `apply_prefix` (`:3175`) | `std::vector<saved_variable>`, with `reserve(n)` | every command with an assignment prefix and `persist == false` (`IFS= read -r line`, `LC_ALL=C sort`, `foo=3 f`) | **A** one ~100 B-per-entry block + free per command; plus name/value strings (SSO for short) | `inline_vector<saved_value, 2>`, or an `arena_array` of a trivially-copyable record whose name and value are views into `arena_blocks`. The array case keeps its vectors and stays rare |
| X2 | `executor.cpp:3960` `eval` | `std::string joined` | per `eval` | **A** when the joined text > 22 B | `arena_blocks` (argv is already in the arena) |
| X3 | `executor.cpp:613` `apply_here_doc` | `std::string stripped`, `std::string expanded` | per here-doc **execution** (in a loop, every iteration) | **A** + **C** of the body, twice for `<<-` with expansion | `expanded` copies an arena result that already outlives the call: drop the copy; `stripped` into `arena_blocks` |
| X4 | `executor.cpp:2305, 4827` `$!` | `std::to_string(pid)` | per background job | SSO, no allocation; next to a fork | `to_chars`, for consistency only |
| X5 | `executor.cpp:1343` trap body | `const std::string command{trap_command(signo)}` | per trap delivery | **C** (copy is load-bearing: the body may reset its own trap) | fine |

### 1.3 Per builtin call on script hot paths

| # | Site | Type | Runs | Cost | Replacement |
|---|---|---|---|---|---|
| B1 | `builtins.cpp:1852` `input_line` + `read_input_line` (`:1859`) | two `std::string` grown one byte at a time (`text`, `escaped`) | per `read` (every `while read` iteration) | **A**: for a line > 22 B, ~log2(len/22) reallocations of each string, freed at return | a per-shell reused scratch (two buffers kept in `shell_state` or the builtin, `clear()` per call), or `arena_blocks`. NOTE: `read_byte` (`:1825`) does a `read(2)` **per byte** plus a cooperation wait per byte. That dominates this builtin by an order of magnitude and is not a std problem: a separate ticket (buffered read for regular files with `lseek` back, as bash does) |
| B2 | `builtins.cpp:1909` `split_line` | returns `std::vector<line_field>` | per `read` with operands | **A** vector growth | `inline_vector<line_field, 8>` or `arena_array` |
| B3 | `builtins.cpp:2006` `const std::string ifs{state.ifs()}` | copy | per `read` | SSO for the default IFS | fine (the copy is a #271 B-1 fix) |
| B4 | `builtins.cpp:2062` `getopts_arguments` | builds a `std::vector<std::string_view>` of **every** positional parameter | per `getopts` call, so a `while getopts` loop over n args is O(n²) and 1 malloc per step | **A** + O(n) copy per call | index `positional_at(OPTIND)` directly; no vector |
| B5 | `shell_state.cpp:1022` `set_optind` | `std::to_string(index)` | per `getopts` call | SSO, no allocation; `to_string` + temporary | `to_chars` into a stack buffer, as `set(name, int64)` already does |
| B6 | `shell_state.cpp:1743` `derive_value` | `out = std::to_string(number)` | per write to a `typeset -i` variable | SSO; small | `to_chars` |
| B7 | `builtins.cpp:207` `canonicalize_logical` | `std::vector<std::string_view> parts` + output strings | per `cd` | **A** a few | `inline_vector<string_view, 16>`; low priority |
| B8 | `conditional.cpp:213` `[[ -v NAME ]]` | `std::string text` = `"${NAME+1}"` | per `-v` test | **A** when NAME > 17 B | `arena_blocks` (#320 owns `[[`, so coordinate) |

### 1.4 Per keystroke / repaint (`src/leshper`, `src/ui`)

The keystroke path is pinned allocation-free. What remains is lookup cost: a few
hundred nanoseconds per key, against a 100 µs budget.

| # | Site | Type | Runs | Cost | Replacement |
|---|---|---|---|---|---|
| K1 | `leshper/keymap.h:269` `_maps`, read by `walk_stack` (`keymap.cpp:1117`) and `indicator_of` (`:1201`) per layer | `std::map<std::string, keymap, std::less<>>` | per key, once per stack layer (1-3) | N + ~3-4 string compares per layer | resolve layer names to keymap indices when pushed; `keymap_stack::layers` (`state.h:132`, `vector<std::string>`) holds ids |
| K2 | `leshper/registry.h:134` `actions`, read by `lesh_action_invoke` (`registry.cpp:674`) through `invoke_action` (`editor.cpp:168`) | `std::map<std::string, action_entry, std::less<>>` | per dispatched key | N + ~8 string compares (~250 actions) | flat map, or an action id stored in the keymap entry at bind time |
| K3 | `leshper/keymap.h:338` `resolution::action` | `std::string` copied from the keymap entry (`keymap.cpp:1157`) | per dispatched key | **C**; **A** when the name > 22 B. `accept_suggestion_or_forward_char` (33 B) is bound to `<Right>`/`<C-f>`, so those keys allocate. The existing pin covers a different motion | carry an action id or a `string_view` (the copy guards a rebind during dispatch: an id survives that, a view does not) |
| K4 | `leshper/surface.h:222` `cluster_pool` | `deque<string>` + `unordered_map<string_view, uint32_t>` | per non-ASCII cell per render (ASCII skips the map) | H+N | fine; the flat container would do if it existed |
| K5 | `leshper/state.h:644` `std::shared_ptr<editing_context>` | shared_ptr | copied only when a `state` is copied (`ui/loop.cpp:2625`, vared/nested read) | At, rare | fine (unique ownership by the loop + raw borrow is cleaner but buys nothing measurable) |
| K6 | `ui/shell_state_knowledge.h` `classify` | alias, function, builtin lookups through V1/F4 maps | per command word per highlight pass | H x2 | improves with V1/F4; no change needed here |

### 1.5 Per completion candidate

| # | Site | Type | Runs | Cost | Replacement |
|---|---|---|---|---|---|
| C1 | `ui/completion.cpp:165` `add_candidate` → `candidate::text` | `std::string` per matching candidate, `std::vector<candidate>` growth | per candidate per Tab | **A** per candidate > 22 B; vector reallocations | names into one byte buffer + `{offset, length, kind}` rows (the `directory_listing` shape already in `directory_cache.h`); `tidy` sorts rows |
| C2 | `ui/shell_state_knowledge.h:132` `enumerate` → `ui/completion.cpp:478` `gather_names` | copies **every** builtin/function/alias/variable name into `vector<std::string>`, then prefix-filters | per Tab | **A** per name > 22 B, **C** all names; `variables()` additionally builds and sorts a `vector<variable_row>` | filter before copying (pass the typed prefix down, or enumerate as views through a callback) |
| C3 | `ui/completion.cpp:101` `posix_reader::read` | `std::string` per directory entry | only the uncached reader (tests, or no `directory_cache`) | **A** per entry | fine: production takes the cached path (#249) |

### 1.6 Per history entry / search step (`src/ui/history`)

| # | Site | Type | Runs | Cost | Replacement |
|---|---|---|---|---|---|
| H1 | `ui/history/store.h:513-528, 593-610, 676`, `store::publish` (`store.cpp:1070`) | `view` holds `vector<shared_ptr<const item>> own` + 3 `shared_ptr` members; `_new_items` is `deque<shared_ptr<const item>>` | `publish` runs twice per command (`add` at `:720`, `resolve_pending` at `:756`) plus on watch drains | **A** `make_shared<view>` + vector; **At** one refcount increment per session item per publish, and the same number of decrements when the old view dies, so O(session items) atomics per command until a vacuum resets it; `make_shared<item>` 2-3 times per command (`add`, `replace_pending`, `resolve_pending` each copy the item and both its strings) | ADR-0011 makes this single-threaded: items in stable chunked storage (or one byte arena + rows), `view` = `{own_count, logged_count, blob*}` indices taken by value; a held cursor keeps counts plus a generation. Mutate the pending item in place, so there is no copy-on-write |
| H2 | `store::snapshot` (`store.cpp:1095`) | `std::atomic_load(&shared_ptr)` | per walk: every autosuggest keystroke, every Up, every picker refresh | **L**: libc++ implements the free `atomic_load` for `shared_ptr` with a global spin-mutex pool, plus **At** inc/dec | gone with H1 (plain read) |
| H3 | `store::for_each_newest_first` (`store.cpp:1279`) wrapping `for_each_merged_newest_first` (`:1217`), called from `history_search::run` (`ui/history_search.cpp:225`) | `const std::function<bool(...)>&` twice, nested | per history entry walked: an autosuggest miss or a Ctrl-R pass walks the whole history (100k) | **I** x2 per entry (not inlinable), on a loop measured at ~4 ns per entry (`history_search.h` comment) | `function_ref` (a substrate one is ~20 lines), or expose the existing `walker` / `history_cursor` and loop in the caller |
| H4 | `seen_commands::insert` (`store.cpp:183`) via `hash_bytes` (`:157`) | own flat set (good), but FNV-1a **one byte per step** | per entry walked | ~1 cycle per byte of command, serial multiply chain; a 60 B command ≈ 60 dependent multiplies | rapidhash/wyhash (8 B per step) in the substrate, shared with V1's index |
| H5 | `ui/history/vacuum.cpp:231` `_index`; `ui/history/import.cpp:117, 131` | `unordered_map<string_view, size_t/uint64_t/bool>` | per vacuum (rewrites up to the 100k-entry save cap) and per import | **A** one node per distinct command (~100k mallocs per vacuum) | the same flat index (keys are already views); #334 measures vacuum |
| H6 | `ui/history/sqlite_reader.h:104, 109`, `:70, 83` | `unordered_map<uint32_t, ...>`, `std::function` row callbacks | atuin import only (#251) | cold | fine |
| H7 | `ui/history/log.cpp:194`, `blob.cpp:297` `sink` | `std::function<void(const record&)>` | per record at log read / startup | **I** per record, next to I/O | fine; `function_ref` if H3 adds one anyway |

### 1.7 Per Lua crossing (`src/lua`)

| # | Site | Type | Runs | Cost | Replacement |
|---|---|---|---|---|---|
| L1 | `lua/reload.h:58-74` `journal::undo/done` + `remember_*` (`api.cpp:256-310`, `key_bindings.cpp:333`) | `vector<std::function<void()>>` capturing `vector<was{std::string...}>` | per table write **during a reload only** | **A** per write (heap-captured lambdas) | config time, so not a perf target. It is #316 item 7 (ADR-0013 contract mismatch): fix it there, with one save/restore token (#316 item 3) |
| L2 | `lua/key_bindings.cpp:333, 401, 431`, `registered_record(const std::string&)` | `std::string{name}` to get a NUL for the C ABI | per registration / `action_origin` query | **C** | config time; #316 item 4 (take ptr,len) removes it |
| L3 | `lua/reactors.cpp:53` `record::scratch`, `key_bindings.cpp:82` | `std::string` scratch reused per compute | per reactor call per keystroke | already reused, keeps capacity | fine |
| L4 | `lua/run.cpp:130` `lesh.run` | copies the whole environment into `vector<std::string>`, `erase_if` per override | per `lesh.run` / job spawn | **A** O(env) per spawn | fine next to fork/spawn; could reuse `shell_state::environment_block(prefix)` |
| L5 | `lua/cache.cpp:93`, `lazy.cpp:283`, `timers.cpp:80`, `run.cpp:83` | `std::to_string` | load / registration / error paths | cold | fine |

## 2. Ranked tickets

Ranked by expected win against effort and risk. The "#322 L1" figure is the
per-iteration instruction count of `[ ];:;i=$((i+1))`: 27.6k at the profile,
16.9k with the two scratch fixes that became #323/#324, target ~12-13k. The
profile put the variable table at ~7% of the loop.

| Rank | Ticket | Sites | Expected saving | Risk | Size |
|---|---|---|---|---|---|
| **1** | **Substrate `name_table`: flat open-addressing index + stable slots for `_vars`** (then `_attribute_extras`). Index = `{hash, slot}` pairs, linear probe, power-of-two mask, fast byte hash (rapidhash/wyhash). Slots = chunked stable storage + free list, names in a byte arena. Lookups stay `string_view`-keyed | V1-V6 | L1: most of the ~7% variable share, so ≈ 3-5% of the loop (one read + one write per iteration lose the modulo, the node chase and cityhash). `local` in a called function: −1 malloc/free per new local per call. Startup: O(env) node mallocs → O(1) | **Medium.** Three stability contracts must survive: the cached IFS entry pointer (`shell_state.cpp:559`), `variable*` from `array_target`/`element_target` held across a write, and every `string_view` `lookup()` hands out, which today survives inserts of other names. Stable slots keep all three (see §3). Env-block and `set` order changes (`variables()` sorts, env does not) | M (container ~200 lines + `shell_state` port; the call sites keep their shape) |
| **2** | **Positional parameters as a packed frame stack** (`bytes` + `ends` + frame marks, the `array_storage` shape) | F1, F2, F3, B4 | Function call with args: −1 vector malloc/free and −1 per argument > 22 B, so ~0 allocations warm. `set -- $(seq 100000)`: 100k strings → 2 buffers (#334 path 6). `getopts` loop: O(n²) → O(n) and −1 malloc per step | **Medium.** `positional_at` returns views: a push that reallocates `bytes` must not invalidate views still held for the caller's frame (`f "$@"` copies argv into the arena first; audit `shift`, `"$@"` mid-expansion, `set --` inside a function). Coordinate with #326(e), which is the zero-arg case | M |
| **3** | **Functions, aliases and the command hash on `name_table`, and one function lookup per command** | F4, F5, F6 | 1-2 fewer hash+node lookups per simple command (≈ 100-200 instructions); most visible in command-heavy loops. Folds into #326(c)'s one-descriptor-per-command | Low once #1 exists. `try_run_function` already copies the definition for rehash safety | S |
| **4** | **History store without `shared_ptr` / atomics / `std::function`** (ADR-0011: one thread) | H1-H4 | Per command: 2× O(session items) atomic inc/dec, 3-5 `make_shared`, and a view vector → O(1). Per autosuggest keystroke: drop the libc++ `atomic_load` spin-lock. Per entry walked: 2 indirect calls → 0, FNV byte loop → 8-byte hash. Ctrl-R over 100k at ~4 ns/entry: estimated 30-50% off the walk | **Medium.** ADR-0010 snapshot semantics (a held Up cursor must not see later appends, a vacuum must not move what a walk reads). Tests: `UiHistorySearch`, `UiAutosuggest`, history store suites | M-L |
| **5** | **Prefix-assignment save/restore without heap** | X1 (+ V3 via #1) | −1 malloc/free per prefixed command; `while IFS= read -r line` pays it every line | Low | S |
| **6** | **`read` builtin scratch** (reuse `text`/`escaped`/fields buffers) | B1, B2 | −2..6 mallocs per line > 22 B | Low. Small next to the per-byte `read(2)`: open a separate non-std ticket for buffered reads on seekable input, which is the real `while read` cost | S |
| **7** | **Completion candidates as rows over one name buffer; filter before copying names** | C1, C2 | Per Tab: −1 malloc per candidate > 22 B and no full-table name copy; matters for `$<Tab>` with many variables and for big PATH command completion (#334 path 4) | Low-Medium (`candidate` is in the pager ABI path: check `lesh_pager_open`'s consumers) | S-M |
| **8** | **Small sweep: `to_chars` and arena where a string is built per call** | B5, B6, X2, X3, X4, B7, B8 | Each small: `getopts` step, `typeset -i` write, `eval`, here-doc per iteration (2 body copies), `[[ -v ]]` | Low | S |
| **9** | **Editor dispatch by id** | K1-K3 | Per key: ~10-20 string compares and (for `<Right>`/`<C-f>`/`<End>`/`<A-f>`) one heap copy → id indexing. Sub-microsecond per key, so it is about the zero-heap pin rather than latency | Low-Medium (bind/unbind during a dispatch; the id must survive what the string copy survives today) | M |
| **10** | **History vacuum/import maps → flat index** | H5 | −1 malloc per distinct command per vacuum (~100k) | Low | S (after #1 provides the container) |
| **11 (later)** | **Interned names: cache the slot id on the AST** (`$name`, `name=`, arithmetic names) validated by a table generation | V1 | Removes hashing from L1 entirely: the rest of the variable share after #1, maybe 1-2% of L1 | **Medium-High** (eval'd and dot-sourced trees, `unset` freeing a slot, function bodies copied by `owned_subtree`). Only if Phase 2 shows #1 left a meaningful share | M |

Ordering notes:
- #1 → #3 → #10 share one container; build it once.
- #2 overlaps #326(e) and #1 overlaps #326(d) and the closed #327: whoever lands
  second rebases, so keep them as separate tickets with a stated order.
- Phase 2 benches for #1/#2/#4 should run after #333 (the allocator) reports, as the
  issue says: a faster malloc shrinks V2, F1, X1 and H1, and the ranking above
  assumes the system allocator.

## 3. The design constraint that decides #1

`ankerl::unordered_dense` and `boost::unordered_flat_map` both store values
**inside** the table. A rehash moves them. For `std::string` values with SSO, the
character data moves too. ankerl's `erase` also swaps the last element into the
hole. Three things in `shell_state` depend on today's node stability:

1. `_ifs_entry` caches `&it->second` and says so (`shell_state.cpp:560`: "_vars is
   node-based, so the address of IFS's entry holds across every insert and
   rehash").
2. `lookup()`/`lookup_value()` return `string_view`s into `variable::value`. The
   expander's `pin_value` (`expander.cpp:1674`) protects only against a write to the
   **same** variable. A flat table would also invalidate the view when **any other**
   name is inserted (`"$a${b=x}"`, or `$((b=1))` inside `${a#...}`).
3. `array_target`/`element_target` return `variable*` that callers hold across work.

Therefore: **flat index, stable values.** The index maps name → `uint32_t` slot.
Slots live in chunked storage that never moves (fixed-size blocks, a free list for
reuse). That is the same split `directory_listing` and `array_storage` already use
in this codebase, and it gives #11 its slot ids for free.

With that split the index is a simple job: a power-of-two `{uint64 hash, uint32
slot}` array with linear probing, about the size of `seen_commands` in
`store.cpp:183`, which is already one. Recommendation: **a substrate container**
(move and generalise `seen_commands` there, give it rapidhash/wyhash), with
`ankerl::unordered_dense` (MIT, header-only, ADR-0005-compatible) as the Phase 2
comparator for the index. `boost::unordered_flat_map` is not worth the boost
dependency for a job this size.

## 4. Where the std type is fine (leave it)

- **Config time / reload time:** `lua/reload.h` journal (fix for #316 contract
  reasons, not speed), `leshper/keymap.cpp` default tables and
  `keymap_registry::create`, `ui/prompt/prompt.h:1348` module maps (the prompt is
  compiled once and renders from a program), `runtime/signals.cpp` signal table
  (built once), `shell_state::merge_extension_builtins`, `lua/lazy.cpp`,
  `lua/cache.cpp`, `ui/consoles.h:78` `deque<bound_function>` (stable addresses are
  the point).
- **Next to a syscall or a fork that dwarfs it:** `command_hash::for_each_on_path`
  `std::function` + candidate string (an `access()` per dir),
  `search_path_for`/`search_path_for_dot` candidate strings, `run_dot_script`'s
  `std::string source`, `lua/run.cpp` env copy, `$!`'s `to_string`,
  `posix_reader::read`.
- **Already shaped right:** `seen_commands`, `directory_listing`,
  `ui/history/directories.h` slots table, `leshnici/coreutils/ls.cpp` (reused
  scratch strings, own arena), `builtin_printf` static buffers, Lua reactor/key
  scratch strings, `keymap::entries` (sorted vector + `lower_bound`), the trap-body
  copy (load-bearing), `read`'s IFS copy (load-bearing, #271 B-1).
- **Rare:** `leshper::state::context` `shared_ptr` (copied only for vared/nested
  read), `cluster_pool`'s map (non-ASCII cells only), `_user_homes` (cached
  `~user`), `sqlite_reader` maps (atuin import), test-only `std::function` hooks
  (`store.h:663`, `directories.h:287`, `import.cpp:19`), `builtin_bind`/`prompt`/
  `help`/`hash`/`fc`/`ulimit` listing vectors.
- **One substrate wrinkle, not a hot-path issue:** `inline_vector<T, N>`
  (`substrate/inline_vector.h`) default-constructs all N inline elements and keeps
  them after spilling. That is fine for trivially-constructible `T`, but for X1 with
  a `std::string`-holding record, use an arena record of views rather than
  `inline_vector<saved_value, N>`.
