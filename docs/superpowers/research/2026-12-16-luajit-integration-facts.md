# LuaJIT integration for lesh: the facts

Research for a design decision. It records facts and options; it makes no
decisions. Repo state: `main` at `9d80393` (2026-12-16). File references are
1-based `path:line`. Measurements were taken on this machine (arm64 macOS,
Homebrew LLVM) unless noted. Web facts are in §5, §6 and §8 with their URLs;
the raw web notes are in `web-facts.md` beside this file.

---

## 0. What the repo already decided about Lua

- **ADR-0006** (`docs/adr/0006-luajit-as-the-extension-runtime.md`): LuaJIT is
  the extension runtime. Three decisions: `jit.off()` by default, with a pragma
  to opt in; cache bytecode (`string.dump` / `luajit -b`), not source; attack
  environment construction, not compilation (lazy bindings behind `__index`,
  and a zygote with a warmed `lua_State` only if that is not enough). It also
  says **`.leshrc` stays shell** and the editor stays configurable from shell
  (`bind`). The owner's "init.lua for settings" request reopens that sentence.
- **Lua was removed once** (ADR-0003, sol2 + PUC Lua 5.4, 24 MB). ADR-0006 says
  sol2 is "probably unnecessary" because the FFI replaces binding glue, and the
  scope spec lists "does sol2 survive?" as open
  (`docs/superpowers/specs/2026-08-20-lesh-scope-design.md:271`).
- **The rc lookup is already specified** (#101), leshper architecture spec
  `docs/superpowers/specs/2026-08-25-leshper-architecture.md:182`: "neovim's
  model, staged. Non-interactive reads no rc, ever. Interactive reads
  `~/.leshrc` now; when Lua lands, the nvim lookup (`~/.config/lesh/init.lua`
  preferred), the owner's stated biggest win. `$ENV` honored per POSIX when
  set. Dot-script error semantics; state → rc → first read; **no config
  store**: configuration is builtins (now) and capability calls (later)
  mutating the registries."
- **The ABI was designed for this binding.** ADR-0008 and issue #93: one
  C-shaped registry, built-ins register through it with the signatures a
  binding would use ("no native side door"). #93's acceptance test was a Lua
  sketch that needs "two C trampolines (action + reactor), userdata = the Lua
  registry ref, every method a 1:1 wrap of an accessor, `lua_pcall` errors
  mapped to negative status. Zero new entry points."
- **Requirements**, `docs/superpowers/specs/2026-08-25-leshper-requirements.md`:
  NG-3 (`:172`): no editor-owned config format; leshper settings ride lesh's rc
  mechanism ("likely Lua"). NG-4 (`:173`): the ABI must stay language-neutral;
  Lua is the second binding, "added later without ABI change". §8 (`:180`)
  lists the deferred Lua work: Lua actions, Lua reactors, Lua providers for A-13
  (completer/history/prompt override points), hook table (buffer-changed,
  cursor-moved, pre-prompt, timers, fd-readable), async jobs, namespaced plugin
  state. "Plugin-facing API freezes only then."
- **Scope spec §2.4** (`2026-08-20-lesh-scope-design.md:52-59`): "A plugin API
  for actions, key bindings, hooks, and completion functions, authorable without
  recompiling lesh. LuaJIT is the first and primary runtime ... The capability
  surface is a flat C ABI. LuaJIT's FFI consumes that directly."
- **Fibers + LuaJIT were researched already**:
  `docs/superpowers/research/2026-08-26-stackful-fibers-tarantool-minicoro.md`
  §4 (lines 366-530) covers Tarantool's LuaJIT-on-fibers model in detail. Its
  conclusions are summarised in §4 below and confirmed by a prototype.

---

## 1. Extension surfaces today: what Lua would bind to

### 1.1 The leshper C ABI, `src/leshper/abi.h` (1075 lines, 81 `lesh_*` functions)

Flat C in an `extern "C"` block (`:70`). Opaque handles: `lesh_registry`
(long-lived, `:122`), `lesh_editor` (valid only during an action call, `:126`),
`lesh_request` (reactor token, `:130`). One `int32_t` status space: 0 ok,
`LESH_ERR_*` negatives at `:81-105`, positives pass through.
Conventions that suit the FFI: copy-in/copy-out only, no lent pointers
(`char* out, size_t capacity, size_t* length_out`); optional args in by-value
structs frozen at birth; lists are pointer + count, never `...` (`:36-57`).

| Group | Verbs (line) | Notes |
|---|---|---|
| Actions | `lesh_action_fn` `:157`; `lesh_action_register` `:178`, `_exists` `:184`, `_invoke` `:192` | `int32_t fn(lesh_editor*, const lesh_invocation*, void* userdata)`. Registration replaces; the first registration mints an unshadowable `.name` (`:160-177`). |
| Buffer/cursor/selection | `:216-258` (`lesh_buffer_get/read/replace/set`, `lesh_cursor_get/set`, `lesh_selection_*`, `lesh_generation`) | Writes stage; the loop commits atomically on return (one undo entry). |
| Motions | `lesh_motion` enum `:273`, `lesh_position_move` `:326` | |
| Loop outcomes | `lesh_accept_line/cancel_line/exit/recursive_edit` `:336-339` | Requested, never performed. |
| Shell from the editor | `lesh_run_shell_function` `:347` | `bind -x`'s door: the host runs a shell function with the terminal, then applies `$BUFFER`/`$CURSOR` back as one edit. |
| Undo, input | `lesh_undo/redo` `:357-358`, `lesh_push_input` `:362` | |
| Reactors | `lesh_reactor_fn` `:377`, `lesh_reactor_register` `:388`, `lesh_request_*` `:398-411`, `lesh_request_command_kind` `:448` | Events: BUFFER_CHANGED, CURSOR_MOVED, SELECTION_CHANGED (`:369-371`). |
| Emission (token only) | `lesh_emit_span` `:455`, `lesh_emit_virtual_text(_styled)` `:459/474`, `lesh_propose` `:485` | Proposal kinds: AUTOSUGGESTION, COMPLETION, HISTORY_MATCH (`:480-483`). |
| Styles | `lesh_style_intern` `:503`, `lesh_style_name` `:507` | |
| Timers | `lesh_timer_start/stop` `:539/544` | Repeating; dispatches an action BY NAME at expiry. |
| Proposals/completion/history | `lesh_proposal_read/dismiss` `:577/590`, `lesh_complete` `:620`, `lesh_completion_range/candidate` `:629/643`, `lesh_history_move` `:667` | `lesh_complete` drives the host's completer; it does not register a source. |
| Picker | `lesh_picker_*` `:702-735`; sources HISTORY, DIRECTORIES (`:682-683`) | Built-in sources only. |
| Modes/keymaps | `lesh_mode_get/set` `:766/773`, `lesh_keymap_push/pop` `:776/780` | **No verb creates a keymap or binds a key.** |
| vi support | pending operator, numeric arg, kill registers, `lesh_match_pair`, `lesh_span_at`, last-change (`:789-910`) | |
| Pager | `lesh_pager_open/add/commit/accept/close/status/range/selected/move/show/filter_push/pop` `:982-1052` | A Lua action can fill the pager itself, so a completion *source* is already possible this way. |

**Lifecycle and threads.** The header says "Registration, lookup, and every
action run on the loop thread. A reactor's compute call and its token live on a
worker" (`:59-63`; "worker" now means a fiber, ADR-0011). Concretely:

- **Actions** are dispatched by the event loop on the **host stack**
  (`event_loop::run`). Timer expiries arrive as `timer_fired` events and take the
  same path. Actions are not dispatched while a command runs: the tty and timer
  topics leave the poll set during `executing` (ADR-0011).
- **Reactors**: each registered reactor gets **its own fiber** in the `emitters`
  group, spawned lazily by `event_loop::lane_for` (`src/ui/loop.cpp:1570-1590`).
  The stack is 512 KB, 1 MB under ASan (`src/fiber/stack.cpp:145-150`). The fiber
  loops for ever on its slot (`loop.cpp:1592-1600`). **`lesh_request_superseded`
  yields the fiber**: "THE POLL IS ALSO THE YIELD"
  (`src/leshper/registry.cpp:1319-1326`, wired at `src/ui/reactor_call.cpp:78`).
  So a Lua reactor that polls for cancellation suspends its fiber in the middle
  of a `lua_pcall`.
- Registration is legal at any time, including from inside a command (an rc).
  A reactor registered during execution spawns into the parked group
  (`loop.cpp:1580-1583`).

**FFI-friendliness: yes in shape, with one practical catch.** Every signature is
plain C. But **`ffi.C.lesh_*` will not resolve in the shipped binary**: the
release build (ThinLTO, `CMakePresets.json` release) exports only 26 of the
~95 `lesh_*` symbols (`nm -gU build/release/lesh | grep _lesh_`). The others
were inlined or dead-stripped, and Linux executables export no dynamic symbols
without `-Wl,-E`. LuaJIT's own Makefile links its `luajit` executable with
`-Wl,-E` on Linux for this reason (`src/Makefile:347`). The options:
(a) mark the ABI `__attribute__((visibility("default"), used))` and export it
(`-Wl,-exported_symbols_list` on macOS, `--export-dynamic-symbol=lesh_*` or `-E`
on Linux); (b) do not use `ffi.C`. Hand Lua one C struct of function pointers
(a vtable) and `ffi.cast` it, so nothing depends on the dynamic symbol table, LTO
or static linking. The prompt header's worked FFI example
(`src/ui/prompt/abi.h:300-313`) assumes `ffi.C`, so it would not run against
today's release binary either.

### 1.2 The prompt ABI, `src/ui/prompt/abi.h` (390 lines)

Includes `leshper/abi.h` for the status codes and handle conventions (`:60`).
Two halves: **registry operations** (long-lived, on `lesh_registry*`) and
**module calls** (on `lesh_prompt_context*`, valid only during the call).

- Modules: `lesh_prompt_module_fn` `:125` (`int32_t fn(lesh_prompt_context*,
  void* userdata)`), returning OMITTED/READY/PENDING/NEUTRAL (`:101-107`).
  Register with `lesh_prompt_module_register` `:165`, or
  `lesh_prompt_module_register_with` `:184` plus a set-time type-slot validator
  (`lesh_prompt_validate_fn` `:140`). Re-registration replaces, effective next
  render; the old userdata is never called again, so a binding may free it
  (`:146-152`, #252).
- Inside a module: `lesh_prompt_write` `:197`, `_arg` `:203`, `_tick` `:210`,
  `_wake_in` `:217` (async repaint), `_variable` `:222` (a shell variable),
  `_last_status` `:226`.
- Configuration: `lesh_prompt_set` `:371` (template string),
  `lesh_prompt_set_placements` `:347` (a tree of `lesh_prompt_placement`
  `:265`, with an FFI example at `:300-313`), `lesh_prompt_text` `:383`,
  `lesh_prompt_clear` `:233`, `lesh_prompt_use_default` `:236`. Surfaces: LEFT,
  CONTINUATION (`:111-112`).
- Every verb answers `LESH_ERR_NOTFOUND` when no engine is wired, as in a
  non-interactive shell (`:84-88`).
- C++ side: `engine::register_abi_module` (`src/ui/prompt/prompt.cpp:361`,
  `prompt.h:1065`); the C verb delegates there (`prompt.cpp:961`). Built-in
  modules: path, status, time, duration, jobs, mode, env
  (`src/ui/prompt/module_*.h`), plus leshnici's `git`
  (`src/leshnici/prompt/modules.cpp:13`).
- Lifecycle: modules run during **render**. `session::refresh_prompt` runs at
  the end of every `execute`, `port_call` and `run_function`
  (`src/ui/session.cpp:1172, 1203, 1240`), which is **on the execution fiber**
  in fiber mode and on the host stack otherwise. The `prompt_tick` timer action
  renders on the host stack (`session.cpp:862, 1104`). A module cannot park.

### 1.3 `bind`, `bind -x`, `leshper`, `prompt` builtins

These are runtime builtins in `kBuiltinRegistry` (`src/runtime/builtins.h:167`;
`bind` `:208`, `leshper` `:229`, `prompt` `:238`). `lesh_runtime` must not link
the editor, so each one reaches the UI through a **console**: an abstract C++
class declared in the runtime, implemented in the UI, and installed on
`shell_state` by the session.

- **`binding_console`** (`builtins.h:276-337`): `keymap_names`, `action_names`
  (`bind -a`), `create_keymap` (`-N`), `bind_key` (empty action = unbind, `-r`),
  `lookup_key`, `list_bindings`, `bind_function` (`bind -x`), `function_of`.
  Key notation is vim-style (`'<S-Right>'`). The implementation is
  `src/ui/consoles.cpp`, installed at `session.cpp:735-736`.
  `builtin_bind` is `builtins.cpp:2231`, with its option spec at `:2196-2210`.
  **Keymap creation and key binding exist ONLY on this C++ console. There is no
  C ABI verb for them**, so a Lua `keymap.set` needs either a new additive C verb
  or a call through the shell (`bind ...`).
- **`bind -x KEYS FUNC`** binds to an action whose body is
  `lesh_run_shell_function`. The host runs the function through
  `session::run_function` (`session.cpp:1209-1245`): `$?` is preserved, nothing
  goes into history, and the function sees `$BUFFER/$LBUFFER/$RBUFFER/$CURSOR`
  through **`editor_console`** (`builtins.h:495-540`, installed at
  `session.cpp:756`).
- **`leshper VERB`** (`builtins.cpp:2533`): `accept-line`, `reset-prompt`
  (queued through `editor_console::queue_action`), and `import atuin|zoxide
  [path]` (`:2500-2531`).
- **`prompt`** (`builtins.cpp:2580-2700`): `prompt TEMPLATE`, `prompt -c
  TEMPLATE`, `-l` (module names), `-r` (reset both). It goes through
  **`prompt_console`** (`builtins.h:372-460`), which is a separate C++ door from
  the C ABI verbs ("the two are deliberately not layered on one another",
  `:366-370`).
- Without a session (non-interactive), each says "no line editor in this
  shell" and returns non-fatally (`builtins.cpp:2612-2615`).
- Lifecycle: these run wherever builtins run (§1.4).

### 1.4 leshnici's extension builtins

`struct extension_builtin { name; builtin_result (*fn)(shell_state&, char**);
usage; write_failure; }` (`src/runtime/builtins.h:684-689`).
`shell_state::set_extension_builtins(std::span<const extension_builtin>)`
(`shell_state.h:843`, implemented at `builtins.cpp:3219-3240`) **borrows one
table and replaces the previous one**. A table that collides with a core name is
refused whole. The table is consulted only when `set -o leshnici` is on, which is
the default only for interactive shells (`main.cpp`:
`state.opts().leshnici = inv.leshnici.value_or(interactive)`; the option is at
`shell_state.h:450-457`). `install_builtins` is `src/leshnici/leshnici.h`.

For Lua this means:
- **There is no userdata in the fn pointer.** A Lua builtin needs one
  trampoline that dispatches on `argv[0]` to a Lua registry, or a new
  `void* userdata` field. The struct is C++, not ABI-frozen, so a field can be
  added.
- There is one table slot, so Lua builtins need a merged, owned table (leshnici
  plus Lua) or a second slot.
- The `leshnici` gate hides them from scripts by default, which is right for
  conformance and wrong if a user wants a Lua builtin in a script.
- **Where they run**: `try_run_builtin` from the executor. That is the
  **execution fiber** (8 MB stack, 16 MB under ASan) in interactive fiber mode,
  the host stack with `LESH_EXECUTION=inline`, and the main stack for `-c` and
  scripts. They also run **inside forked children** (pipeline stages,
  `$( )`, `( )`), which get a COW copy of the Lua state. The parent never sees
  a child's Lua mutations.
- The executor's waits on this path park the execution fiber
  (`cooperation::wait_child`, ADR-0011). So a Lua builtin that runs a command
  and waits for it parks **in the middle of a `lua_pcall`**.

### 1.5 Themes and styles

- `src/leshper/theme.h`: the default theme is a constexpr table from semantic
  name to pen (`:86-126`). Names: `command.path/builtin/function/alias/unknown`,
  `keyword`, `comment`, `string.single/double/ansi_c`,
  `expansion.parameter/command/arithmetic/tilde`, `redirect.target`,
  `error.syntax`, `suggestion`. Colours are palette indices, not RGB.
- User overrides are **shell variables** `LESH_COLOR_<NAME>`, read live on
  every repaint through `shell_knowledge` (`src/ui/loop.cpp:61-101`,
  `derive_color_variable`). The rule is generic: `rainbow.sparkle` →
  `LESH_COLOR_RAINBOW_SPARKLE`, so plugin styles are themeable for free.
- `src/leshper/style_grammar.h`: prmt's spellings (`"cyan.bold"`, `"#89dceb"`,
  `"#fff+#333"`, `purple`=magenta, `undercurl`), strict lowercase, validated
  at set time. The same parser serves the prompt and the theme.
- FFI-friendliness: styles cross the ABI as interned ids
  (`lesh_style_intern`) and as strings in prompt options. **No C verb sets a
  theme colour.** The only route is to set the `LESH_COLOR_*` shell variable.

---

## 2. Configuration today: what an init.lua would configure

### 2.1 How the rc is found and loaded (#101)

- `src/main.cpp:166-172` (inside `run_interactive`): `$ENV` if set and
  non-empty, otherwise `$HOME/.leshrc`. There is no XDG config path. Only the
  interactive path computes it; `-c`, scripts and stdin read no rc
  (`main.cpp:283-299`).
- `session::source_rc` (`src/ui/session.cpp:1355-1376`) reads the whole file and
  runs it with `_executor.run_input(source)` on the session's executor, so its
  functions and traps belong to the session. A missing file is silent and there
  is no watchdog. Then `refresh_prompt()`.
- Order in `session::run` (`session.cpp:1378-1440`): `install_fatal_restore_
  handlers` → `_loop.start_job_control()` (#236/#243: take the terminal first)
  → `source_rc` → `_signals.install()` (after the rc, so an rc `trap` is seen,
  #142) → `_loop.run()` → `recorder->save()` → EXIT trap → `end_job_control`.
- By the time the rc runs, the session constructor (`session.cpp:663-830`) has
  installed leshnici prompt modules, built-in reactors and actions, and every
  console, and has attached the registry. So `bind` and `prompt` in an rc reach
  real registries. **The rc runs on the host stack, before `_loop.run()`**:
  `source_rc` calls `run_input` directly, not through the execution fiber.
- The owner's `~/.leshrc` today has 5 effective lines: one `bind`, two `prompt`
  templates (one chosen by `[ "$(id -u)" -eq 0 ]`, which costs a fork at
  startup), one `prompt -c`, and two `LESH_COLOR_*` assignments.

### 2.2 Every user-settable setting, and where it is read

**Shell options** (`shell_state::options`, `src/runtime/shell_state.h:428-458`;
one table `option_table()` with 16 rows, `shell_state.cpp:~615-635`). They are
set by `set`, the command line, and `$-`.
- Honoured: `-a` allexport, `-C` noclobber, `-e` errexit, `-f` noglob, `-n`
  noexec, `-u` nounset, `-v` verbose, `-x` xtrace, `-o pipefail`.
- Inert but accepted: `-b`, `-m`, `-h`, `-o ignoreeof`, `-o nolog`, `-o vi`
  (`shell_state.cpp:627`). **`set -o vi` does not switch the editor to vi**;
  the mode is `emacs` by default (`src/leshper/state.h:170`), and vi is entered
  through keymaps and actions (`lesh_mode_set`).
- lesh's own: `-o leshnici` (default on iff interactive).

**Environment / shell variables read by lesh**:

| Variable | Read at | Meaning |
|---|---|---|
| `ENV`, `HOME` | `main.cpp:169-171` | rc path |
| `TERM`, `COLORTERM`, `NO_COLOR` | `session.cpp:644` (`terminal_capabilities::from_env`); `main.cpp:240` (TERM on entry; `main.cpp` then **overwrites `TERM=xterm-256color`**) | capabilities, terminal floor |
| `LESH_EXECUTION=inline` | `session.cpp:657` | run accepted lines on the host stack instead of the execution fiber |
| `LESH_LOG`, `LESH_LOG_FILE`, `LESH_REPLAY_FILE`, `XDG_STATE_HOME` | `substrate/log.cpp:579-581`; default `${XDG_STATE_HOME:-~/.local/state}/lesh/log` (`log.cpp:171-181`) | diagnostics |
| `LESH_COLOR_*` | `ui/loop.cpp:89` (live, shell table) | theme overrides |
| `PS1`, `PS2` | `session.cpp:84,89`; defaults `shell_state.cpp:105-106` | the fallback prompt when no template is set |
| `PS4` | `executor.cpp:2530` | xtrace prefix |
| `XDG_DATA_HOME`, `HOME` | `ui/history/store.cpp:326-332` | history and directories data dir (`$XDG_DATA_HOME/lesh` only if absolute, else `~/.local/share/lesh`) |
| `LS_COLORS`, `LSCOLORS` | `ui/loop.cpp:1840` (completion pager file colours), `leshnici/coreutils/ls.cpp:2148` | file palette |
| `ATUIN_DB_PATH`, `XDG_DATA_HOME` | `runtime/builtins.cpp:2473-2477` | `leshper import atuin` |
| `_ZO_DATA_DIR` | `ui/session.cpp:249` | `leshper import zoxide` |
| `CDPATH`, `OLDPWD`, `PWD`, `IFS`, `OPTIND`, `PATH` | runtime (POSIX) | |
| `COLUMNS`, `TABSIZE`, `BLOCK_SIZE`, `LS_BLOCK_SIZE`, `BLOCKSIZE`, `TIME_STYLE`, `QUOTING_STYLE`, `CLICOLOR(_FORCE)`, `POSIXLY_CORRECT` | `leshnici/coreutils/ls.cpp:1921-2257` | `ls` builtin |

**Prompt**: `prompt` templates, or the C verbs (§1.2). `PS1`/`PS2` are the
fallback.

**Keymaps**: `bind` (§1.3). The default keymaps are emacs, vi_insert and
vi_command, plus the vi sub-modes (`src/leshper/keymap.h:191-200`). Line actions
are bound in `session::bind_line_keys`.

**History**: **nothing is user-settable.** There is no `HISTSIZE`, `HISTFILE` or
`SAVEHIST`. The location is derived (above). The caps are compile-time
constants: `k_history_save_max = 256 * 1024` (`src/ui/history/vacuum.h:80`),
`k_directory_max_age = 10000` (`ui/history/directories.h:62`), and the
`directory_cache` limits (`ui/directory_cache.h:137-141`). The files are
`history.data`, `history.new.log` (`store.cpp:360`) and `directories.log`
(`directories.h:161`).

**Autosuggest and highlight**: **there are no toggles.** Both are reactors
registered unconditionally in the session constructor (`session.cpp:714-715`).
The only knobs are the colours (`LESH_COLOR_SUGGESTION`, ...) and the bindings
(`accept_suggestion_char_or_forward_char` etc.). An `enable = false` would need
a way to unregister a reactor, and the ABI has none: registration replaces, but
there is no `lesh_reactor_unregister`.

**Completion**: a C++ override point only (`ui::completer`,
`src/ui/completion.h:175-185`; `provider_bundle.completion`, chosen in the
session constructor at `session.cpp:672-675`). There is no C registration verb;
#94's "provider access" is the recorded future door (`abi.h:31-34`).

---

## 3. Running shell code and state: the two directions

### 3.1 Lua → shell (entry points that exist)

| Need | C++ entry point today | Where |
|---|---|---|
| Run a command line | `tree_walking_executor::run_input(source)`; the session's `_executor` | `session.cpp:1154`, `:1198`, `:1373` |
| Same, through the loop | `shell_side::execute(line)` (history, duration, refresh, signals), `shell_side::port_call(code)` (#92's port: "nothing calls it yet", lanes not enforced), `shell_side::run_function(name)` | `src/ui/shell_side.h:41-75`; `session.cpp:1188-1245` |
| How the loop picks a stack | `event_loop::run_the_line` (inline or execution fiber) | `src/ui/loop.cpp:2482-2510` |
| Get/set a variable | `shell_state::lookup`, `set`, `set_exported`, `unset`, `mark_exported/readonly`, `variables()` | `shell_state.h:99-216` |
| Options | `opts()`, `apply_option_name/letter` | `shell_state.h:474-478` |
| Aliases | `set_alias`, `unset_alias`, `lookup_alias`, `aliases()` | `shell_state.h:488-506` |
| Functions | `define_function(name, const syntax::tree&, ...)`, `lookup_function`, `unset_function`, `function_names()` | `shell_state.h:566-593`. Defining needs a parsed tree, so a Lua-defined *shell* function is simplest as `run_input("name() { ... }")`. |
| Status | `last_status`, `set_last_status` | `shell_state.h:220-221` |
| From an action, run a shell function | `lesh_run_shell_function` (C ABI) | `abi.h:347` |
| Prompt / keymap / directories / history | the consoles: `binding_console`, `prompt_console`, `editor_console`, `history_console`, `directory_console` | `builtins.h:276-630`; installed at `session.cpp:735-756` |

**None of the shell-state surface is C.** `shell_state` is C++. The C ABI
reaches the shell only through `lesh_run_shell_function`,
`lesh_prompt_variable` (a read inside a prompt module), and
`lesh_request_command_kind`. Lua → shell is therefore **new surface**: either
new additive C verbs (`lesh_shell_run`, `lesh_var_get/set`, ...) on some
handle, or a classic `lua_CFunction` binding written in C++ (the ADR-0006 "FFI
deletes glue" argument does not apply to C++ objects).

**Constraints on running shell code from Lua:**
- **Fork discipline.** The architecture spec (`leshper-architecture.md:29-31,
  46-52`) says only the loop forks, with the editor quiesced. The port maps an
  action's shell code onto three lanes: builtins/functions in-process, externals
  via spawn, and fork-requiring forms (subshells, `&`, shell-code `$( )`) refused
  loudly. Recursion ceiling 64. `port_call` does not enforce the lanes yet.
- **Phase.** Running shell code from an action (host stack, `editing` phase)
  without going through `execute`/`run_the_line` skips `quiesce()`. The emitters
  are not parked, the terminal is not handed over, and signals are not
  re-asserted. `run_function` (`session.cpp:1209`) is the precedent for "run
  shell code on behalf of the editor": it is called by the host after the action
  returns, not from inside the action.
- `shell_executing_flag` is the tripwire for "the shell is running"
  (`src/ui/shell_knowledge.h:121`). Reactors read shell state through
  `shell_knowledge`, and are safe only because they never run while the shell
  writes (`reactor_call.h:38-48`).

### 3.2 Shell → Lua (callbacks Lua would register)

| Lua function as ... | Mechanism today | Runs on |
|---|---|---|
| an editor action / key binding | `lesh_action_register` with one C trampoline, userdata = registry ref; then `bind KEYS name` | host stack, editing phase |
| a timer | `lesh_timer_start(interval, "action_name")` | host stack |
| a reactor (highlight, suggest) | `lesh_reactor_register` with one trampoline | its own 512 KB fiber, which may park at every `superseded` poll |
| a prompt module | `lesh_prompt_module_register(_with)` with one trampoline | render: the execution fiber or the host stack |
| a completion source | today, only an action that fills the pager (`lesh_pager_open/add/commit`); a real provider needs #94's door | host stack |
| a builtin | `extension_builtin` row + trampoline on `argv[0]` (§1.4) | the execution fiber / main stack / forked children |
| a hook (pre-prompt, chpwd, preexec) | **none exists.** The natural sites are `session::execute` (before and after `run_input`, `session.cpp:1140-1172`), `refresh_prompt`, and `note_working_directory` (#251) | host/execution |

---

## 4. Fibers and blocking

### 4.1 What the scheduler imposes (ADR-0011, `src/fiber/`)

- There is one OS thread. Fibers are minicoro (vendored, unpatched, pinned
  `02dad0f8`, `third_party/minicoro/README.lesh.md`) with a guarded mmap stack
  allocator (`src/fiber/stack.cpp`).
- Inventory: one fiber per reactor (512 KB / 1 MB ASan) and one execution fiber
  (8 MB / 16 MB ASan, spawned on the first accepted line). The **host** (the
  loop) is not a fiber.
- Cooperative: there is **no preemption**. A slice that runs past 50 ms triggers
  the debug watchdog, which only **logs** in the shell and aborts in
  `lesh_tests` (`scheduler.h:136-158`). A Lua infinite loop in an action, a
  reactor or a prompt module freezes the terminal. With `jit.off()`, a
  `lua_sethook` count hook (installable from a signal handler) can interrupt it;
  compiled traces do not check hooks.
- **No fiber cancellation that unwinds.** Destroying a parked fiber leaks
  whatever its stack owned (`scheduler.h:92-97`; `FiberLsanPositiveControl`).
  So a Lua call parked on a reactor fiber at shutdown must be finished or the
  state closed with care. ADR-0007 requires zero leaks.
- **ASan + fibers is already delicate.** ADR-0011's Consequences say minicoro
  hands ASan the stack bounds back only on coroutine-to-coroutine switches;
  lesh restores the host bounds after every resume and registers every fiber
  stack as an LSan root region. A LuaJIT error is a no-return unwind, and on a
  fiber it will exercise `__asan_handle_no_return`. The prototype below printed
  ASan's "ignoring requested __asan_handle_no_return ... False positive error
  reports may follow" warning. That prototype does not do lesh's bounds
  restore, so whether lesh's scheduler silences it needs checking in the gate.

### 4.2 Can a lua_State run on a fiber? Yes, with Tarantool's rules

From the repo's research note (§4.2-4.4, lines 429-530), on Tarantool's
production design:
1. **One Lua thread (`lua_newthread`) per fiber**, anchored by a registry ref.
   Use it only as a value stack. Never call `lua_yield`/`lua_resume` to switch;
   **the C stack swap happens under a live `lua_pcall`** (`fiber.sleep` → C →
   `coro_transfer`). Nothing unwinds, and `L->cframe` points into the parked
   fiber's stack.
2. **Two fibers may never share one lua thread**, because a thread's cframe
   chain is threaded through one C stack. Calls on the host stack use the main
   state or a dedicated thread.
3. **A fiber switch inside JIT-compiled code is fatal.** Tarantool's
   `cord_on_yield` panics when `g->jit_base != NULL`, and calls `lj_trace_abort`
   on every switch (it reaches private `lj_obj.h`). With `jit.off()` this cannot
   happen. If a `jit.on()` pragma ships, a yielding C call reached via FFI from
   a trace is the hazard. Calls through `lua_CFunction` are never compiled
   into traces.
4. Yielding inside a `__gc` finalizer is forbidden (hookmask check).
5. Stack size: Tarantool uses plain 512 KB fibers for Lua, 1 MB under
   Clang+ASan+Debug. These are the same numbers lesh already uses.

**Confirmed by a prototype** (`fiberproto/proto.cpp` in the scratchpad: LuaJIT
2.1 built with ASan, lesh's vendored `minicoro.h`). Two fibers each run
`lua_pcall` on their own `lua_newthread`. A `lua_CFunction` calls `mco_yield`
from inside the pcall; host-stack Lua runs on the main state between slices;
`pcall(error)` runs inside the fibers; one fiber ends in an uncaught `error()`
that is caught by its own `lua_pcall` on the fiber stack; and a C++ exception
is thrown from a `lua_CFunction` through Lua. Results with JIT on and with JIT
off: correct values, no ASan error, no leak (LSan on), clean exit. The C++
exception was caught at the `lua_pcall` boundary and surfaced as the Lua error
"C++ exception" (LuaJIT's external unwinding on arm64), so it did not escape to
the C++ `try`. The one finding is the ASan warning about
`__asan_handle_no_return` described in §4.1.

### 4.3 LuaJIT coroutines vs minicoro fibers

- A LuaJIT coroutine is a Lua thread with its own Lua value stack. It does
  **not** have its own C stack: `coroutine.resume/yield` happen inside the VM,
  and LJ_ERR_CYIELD ("attempt to yield across C-call boundary") fires when a C
  frame sits between resume and yield. LuaJIT does allow yielding across pcall
  and metamethods inside Lua code.
- So the two compose as orthogonal layers. Lua coroutines are fine **inside**
  one fiber's Lua code, for plugin-level async. Fiber parks happen under C
  frames, invisible to Lua (Tarantool's model). The one thing not to do is
  `lua_yield` from a C function to emulate a fiber park.
- Two API shapes for "await" in Lua:
  - (a) **Fiber-park**: `lesh.run("cmd")` parks the execution fiber or the
    reactor fiber inside C. This is synchronous-looking Lua, and needs
    one-thread-per-fiber plus `jit.off` on that path.
  - (b) **Coroutine-park**: `lesh.run` does `coroutine.yield` back to a Lua
    scheduler, which needs every entry trampoline to `lua_resume` instead of
    `lua_pcall`. (a) fits ADR-0011's `block_or_park` with no new machinery.

### 4.4 arm64 macOS specifics

- **C stack**: LuaJIT does not need its own C stack. It uses whatever stack
  calls `lua_pcall`. It has **no C-call depth guard at all**: grepping v2.1 HEAD for
  `MAXCCALLS`/`nCcalls` finds nothing. The only limits are on the Lua stack
  and on parser nesting (`LJ_MAX_XLEVEL 200`, `lj_def.h:65`). Deep
  C→Lua→C recursion is bounded only by the real C stack, so on a fiber it runs
  into the guard page (SIGSEGV) rather than raising a Lua error (the research note calls the guard page
  "non-negotiable with LuaJIT on the stack"); lesh already has guard pages.
- **Split stacks**: not used by LuaJIT or by lesh. Nothing to break.
- **Error unwinding**: the Makefile forces `-DLUAJIT_UNWIND_EXTERNAL` on
  Darwin (`src/Makefile:325`). On Linux it is set if the toolchain emits unwind
  tables (`:339-345`), which clang does. With external unwinding, `lua_error`
  uses the system unwinder (`_Unwind_RaiseException`) and stops at the
  `lua_pcall` cframe **on the same fiber stack**, so it never walks past
  minicoro's entry frame. A CMake port **must** pass `LUAJIT_UNWIND_EXTERNAL`
  the same way, or errors fall back to internal unwinding (setjmp-like) and C++
  interop changes.
- **`lua_call` crossing fibers**: not allowed (rule 2 above). Each call nests
  and completes on the stack that started it, or parks with that stack.

---

## 5. Vendoring LuaJIT

### 5.1 What lesh does with third-party code today

- `third_party/` holds **plain vendored files, not submodules**. The only
  submodule is googletest (`.gitmodules`). Each tree has a `README.lesh.md`
  with upstream URL, pinned commit or tag, per-file SHA-256 or tarball SHA-256,
  licence, and "NOTHING HERE IS MODIFIED"
  (`third_party/minicoro/README.lesh.md`, `third_party/flatbuffers/README.lesh.md`).
  `third_party/ucd/` holds the Unicode data files plus a README, used by a
  generator and tests (`CMakeLists.txt:614-618, 704`).
- Policy at the top of `CMakeLists.txt:33-40`: sanitizers and warnings are
  attached **per target via `lesh_options`**, "so vendored dependencies are
  neither instrumented nor held to our warning policy." **The exception is
  minicoro**, which is deliberately ASan-instrumented
  (`CMakeLists.txt:341-362`) because its fiber annotations are compiled from
  `__has_feature(address_sanitizer)`. It is built as one TU
  (`src/fiber/minicoro.cpp`) with `-w` and SYSTEM includes.
- flatbuffers is header-only, with SYSTEM PUBLIC includes on `lesh_ui`
  (`CMakeLists.txt:450-471`).
- Debug = `-fsanitize=address,undefined -fno-sanitize-recover=undefined`
  (`CMakeLists.txt:76-78`). Release = O3 + ThinLTO + `-Werror`
  (`CMakePresets.json`). The presets pin `/opt/homebrew/opt/llvm/bin/clang`;
  Linux CI (`tools/linux-check.sh`) symlinks apt.llvm.org clang-23 to that path
  in an Ubuntu 24.04 container. **No `CMAKE_OSX_DEPLOYMENT_TARGET` is set**,
  and LuaJIT's Makefile *errors* without `MACOSX_DEPLOYMENT_TARGET`
  (`src/Makefile:321-323`).
- The project languages are `CXX C` (`CMakeLists.txt:3`), so C is already
  enabled.

### 5.2 LuaJIT's build (from the v2.1 checkout)

- Upstream `https://github.com/LuaJIT/LuaJIT`, branch `v2.1`. HEAD on
  2026-12-16 is `b82d612f` (2026-11-28, "Reset buf->L after __tostring
  metamethod call"). 3093 commits. `src/` is 4.1 MB.
- **Version numbering**: `luajit -v` prints `LuaJIT 2.1.1795877850`. The patch
  number is the commit's Unix timestamp (the rolling-release scheme), and
  Homebrew ships exactly this commit. **There are no per-release tags on v2.1**,
  so "pin" means pin a commit hash.
- Build = Makefile with host tools. `minilua` (host) runs DynASM over
  `vm_<arch>.dasc` and produces `buildvm_arch.h`. `buildvm` (host) generates
  `lj_vm.S`/`.o` (the hand-written interpreter), `lj_bcdef.h`, `lj_ffdef.h`,
  `lj_libdef.h`, `lj_recdef.h`, `vmdef.lua` and `lj_folddef.h`. Then the
  library builds. `BUILDMODE=mixed` by default; `amalg` builds a single
  `ljamalg.c`.
- Measured: `make -j8 CC=/opt/homebrew/opt/llvm/bin/clang
  MACOSX_DEPLOYMENT_TARGET=14.0` takes **2.6 s wall** on this machine and
  produces `libluajit.a` (888 KB) and `luajit` (642 KB).
- Knobs (`src/Makefile:89-147`): `LUAJIT_DISABLE_FFI`,
  `LUAJIT_ENABLE_LUA52COMPAT`, `LUAJIT_DISABLE_JIT`, `LUAJIT_NUMMODE`,
  `LUAJIT_DISABLE_GC64`, `LUAJIT_USE_SYSMALLOC`, `LUAJIT_USE_VALGRIND`,
  `LUAJIT_USE_GDBJIT`, `LUA_USE_APICHECK`, `LUA_USE_ASSERT`. Also
  `LUAJIT_SECURITY_MCODE` (default 1: W^X for mcode, `lj_arch.h:763-765`) and
  `LUAJIT_ENABLE_OSX_HRT`.
- **GC64** is on by default for every 64-bit target, arm64 and x86_64 alike
  (`lj_arch.h:216, 596-600`; `ffi.abi("gc64") == true` on Homebrew's build).
  Bytecode from `string.dump` differs between GC64 and non-GC64 builds (§6).
- **MAP_JIT** is used **only if `LUAJIT_ENABLE_OSX_HRT` is defined**
  (`lj_mcode.c:116-122`), and then it toggles with
  `pthread_jit_write_protect_np`. Otherwise LuaJIT `mmap`s mcode RW and
  `mprotect`s it RX (W^X). lesh is ad-hoc linker-signed (`codesign -dv`:
  `flags=0x20002(adhoc,linker-signed)`) with **no hardened runtime**, so the
  default path works. If lesh is ever notarised with the hardened runtime, it
  needs `LUAJIT_ENABLE_OSX_HRT` plus the `com.apple.security.cs.allow-jit`
  entitlement, or `LUAJIT_DISABLE_JIT`. With `jit.off()` at runtime no mcode is
  ever allocated.

### 5.3 Size (arm64 macOS, `-O2 -Wl,-dead_strip`, a test program calling
`luaL_openlibs` and friends)

| Build | Program size |
|---|---|
| empty C program | 16.8 KB |
| LuaJIT, JIT enabled | 670.7 KB (≈ +654 KB) |
| LuaJIT, `-DLUAJIT_DISABLE_JIT` | 421.0 KB (≈ +404 KB) |

lesh release is 1.3 MB today, so LuaJIT adds about 50% (JIT on) or 30% (JIT
compiled out). FFI stays available with the JIT compiled out (ADR-0006's
premise).

### 5.4 Sanitizers (measured; see `web-facts.md` for the literature)

With LuaJIT built by Homebrew clang and a stress script (200k strings, FFI
`strlen`, coroutines, 1000 pcall/error, GC, `string.dump`/`loadstring`), JIT on
and off:
- **`-fsanitize=address,undefined`: UBSan fires immediately** in LuaJIT's C
  code: left shifts of negative or too-large values (`lj_buf.c:298`,
  `lj_bcread.c:144`, `lj_asm_arm64.h:741`), "misaligned" GCobj access at
  0x1/0x3 (tagged pointers, `lj_parse.c:1164`...), and a function-type mismatch
  through a pointer (`lj_gc.c:424`). Under lesh's `-fno-sanitize-recover=
  undefined` the first of these would abort. **LuaJIT must not get lesh's UBSan
  flags.** Building it outside `lesh_options` does this for free.
- **`-fsanitize=address` alone: clean** (exit 0, no reports, LSan on), both with
  `LUAJIT_USE_SYSMALLOC` and with LuaJIT's own allocator. With SYSMALLOC, Lua
  heap objects go through malloc, so ASan can see overflows or use-after-free
  on them. With LuaJIT's built-in allocator they live in big mmap'd arenas that
  ASan cannot see into. Add `LUA_USE_APICHECK` and `LUA_USE_ASSERT` in debug
  for API misuse.
- An uninstrumented LuaJIT linked into an ASan binary also works (ASan
  interposes malloc regardless). What is lost is detection inside LuaJIT's own
  C code.
- LeakSanitizer + ADR-0007: `lua_close` frees everything (the stress run
  reported no leaks). Any anchor left in a parked fiber's frame would show up,
  which is correct behaviour.

### 5.5 Build options for CMake

| Option | How | Pro | Con |
|---|---|---|---|
| A. `ExternalProject_Add` / `add_custom_command` running LuaJIT's `make` | Pass `CC`, `MACOSX_DEPLOYMENT_TARGET`, `XCFLAGS`, `BUILDMODE=static`; import `libluajit.a` as an IMPORTED target | Upstream build untouched (minilua/buildvm/DynASM just work); 2.6 s | Make inside CMake; per-config flag plumbing (debug: ASan+SYSMALLOC+APICHECK; release: plain) is by hand; IDE/compile_commands blind to it |
| B. Native CMake port (own `cmake/luajit.cmake`: build `minilua` and `buildvm` as host executables, `add_custom_command` for the generated headers and `lj_vm.S`, then `add_library(luajit STATIC ...)`) | As Tarantool and neovim's deps do, or third-party ports (zhaozg/luajit-cmake, WohlSoft) | One build graph; per-target flags via generator expressions; consistent with how minicoro is handled | ~150-250 lines of CMake to own, and to re-check whenever the pinned commit moves; must replicate Makefile logic (`LUAJIT_UNWIND_EXTERNAL`, `-fno-stack-protector`, arch detection, `TARGET_XCFLAGS`) |
| C. Prebuilt per-platform archives | | Fast | Violates "built from source by us" (ADR-0005) |

Vendoring the bytes, in lesh's convention: **copy `src/` (and `COPYRIGHT`)
from a pinned v2.1 commit into `third_party/luajit/`**, with a `README.lesh.md`
recording commit and tarball SHA-256, plus a note that updates are a
re-vendor. A submodule would be the second submodule in the repo and the first
for shipped code. The rolling branch means "update" = choose a newer commit.
GitHub's archive URL for a commit
(`https://github.com/LuaJIT/LuaJIT/archive/<sha>.tar.gz`) is what neovim pins
(see `web-facts.md`).

Linux: the same Makefile builds with apt.llvm.org clang. The host tools are C
only, so libc++ is irrelevant to LuaJIT. Linking needs `-ldl` / `-lm` on older
glibc, and `-Wl,-E` only if `ffi.C` must see lesh's symbols (§1.1).

---

## 6. Caching precedent

- **lesh has no cache directory today.** What exists:
  - data: `${XDG_DATA_HOME:-~/.local/share}/lesh/` for `history.data`,
    `history.new.log` and `directories.log` (`ui/history/store.cpp:326-332`,
    `directories.h:161`). It requires `XDG_DATA_HOME` to be absolute and returns
    nullopt without `$HOME`.
  - state: `${XDG_STATE_HOME:-~/.local/state}/lesh/log` (`substrate/log.cpp:
    171-181`). It accepts any non-empty `XDG_STATE_HOME`, which is inconsistent
    with the data dir's absolute-path rule.
  - config: none (`~/.leshrc` only).
  The obvious cache home is `${XDG_CACHE_HOME:-~/.cache}/lesh/`, and the
  obvious config home `${XDG_CONFIG_HOME:-~/.config}/lesh/init.lua` (the
  spec's stated lookup, §0). macOS tools commonly use XDG paths in a terminal
  context, as neovim does; `~/Library/Caches` is the native alternative.
- What bytecode caching buys, measured in-process (Homebrew LuaJIT 2.1, arm64,
  a 200-entry / 14.8 KB generated init.lua): parse from source **174 µs**,
  load stripped bytecode **20 µs**, load+run bytecode **41 µs**. Stripped
  bytecode was 14.5 KB, the same size as the source, so the win is parse time,
  not I/O.
- Neovim's `vim.loader`, other embedders, and LuaJIT bytecode portability are
  in `web-facts.md` §6.

---

## 7. Startup budget (measured)

Non-interactive (`python3` loop, 200 runs after 10 warm-ups, median):

| Command | Median | p10-p90 |
|---|---|---|
| `/usr/bin/true` (process floor) | 2.21 ms | 1.98-2.40 |
| `./build/release/lesh -c true` | **3.35 ms** | 3.10-3.67 |
| `/bin/zsh -f -c true` | 3.77 ms | 3.61-4.13 |
| `/bin/sh -c true` | 4.38 ms | 4.07-4.69 |
| `luajit -e ''` (Homebrew, dynamically linked to libluajit) | 2.82 ms | 2.66-2.99 |

Interactive, over a pty (`pty.fork`, `lesh -i`), time from fork to the first
output chunk, which already contains the full prompt paint and `ESC[?2004h`
(bracketed paste on = the read has begun). 30 runs, median:

| Setup | Median | min-max |
|---|---|---|
| empty `$HOME` (no rc, fresh history dir) | **6.55 ms** | 6.11-13.31 |
| the owner's real `$HOME` (`~/.leshrc` with one `$(id -u)` fork, the git prompt module, a real history file) | **11.51 ms** | 9.89-44.75 |

In-process LuaJIT costs (C harness, static Homebrew `libluajit-5.1.a`, 2000
iterations each):

| Step | Cost |
|---|---|
| `luaL_newstate` + `lua_close` | 8.3 µs |
| + `luaL_openlibs` (all libs incl. ffi, jit) | 24.2 µs total |
| + `luaJIT_setmode(... MODE_OFF)` | ~24.5 µs |
| load 200-line init.lua from source | 174 µs |
| load from stripped bytecode | 20 µs |
| bytecode load + run | 41 µs |

So a whole Lua runtime plus a cached init.lua is about **65 µs**, about 1% of
the 6.5 ms empty-home interactive start. The real costs will be the bindings'
construction (ADR-0006's point; not measured, because the bindings do not exist
yet), `ffi.cdef` parsing of the ABI headers (~100 declarations), and
whatever the user's config *does* (a fork in an rc costs more than all of Lua).
Static linking avoids the dynamic loader cost that `luajit -e ''` above
includes.

---

## 8. Comparable shells and editors (API shapes)

See `web-facts.md` §8 for sources. Summary of the shapes: Neovim (`vim.opt`,
`vim.g`, `vim.keymap.set`, `nvim_create_autocmd`, `require` from
`stdpath('config')/lua`); wezterm (the config file *returns a table*,
`wezterm.config_builder()`, `wezterm.on(event, fn)`, automatic reload on
change); xonsh (`~/.xonshrc` is Python, `$VAR` env-style settings,
`@events.on_*` decorators); elvish (`rc.elv`, `set edit:prompt = { ... }`,
`set edit:insert:binding[Ctrl-L] = { ... }`, modules via `use`).

---

## 9. Web facts, condensed (full notes with URLs: `web-facts.md`)

- **Release model.** Rolling releases since 2023-08-21 (LuaJIT issue #665).
  The version is `2.1.<commit timestamp>`, and there are no tarballs. v2.0 gets
  compatibility fixes only. v2.1 is the production branch. No v3 plan is
  announced. Embedders pin a v2.1 commit. Neovim pins the commit tarball plus a
  SHA256 in `cmake.deps/deps.txt` (currently the same `b82d612`) and builds it
  with `ExternalProject_Add` running upstream `make` with `-fPIC
  -DLUA_USE_APICHECK -funwind-tables` (and `-fno-stack-check` on Apple),
  passing `MACOSX_DEPLOYMENT_TARGET`. CMake ports: zhaozg/luajit-cmake (builds
  against an upstream checkout); WohlSoft/LuaJIT (a fork).
- **MAP_JIT** is used only with `-DLUAJIT_ENABLE_OSX_HRT` (commit 4f2bb19,
  2025-03, issue #1334). The default is `mprotect` W^X. The hardened runtime
  needs that flag plus the `allow-jit` entitlement. On arm64 mcode must be
  within ±128 MB; on macOS it is placed at a randomised address.
- **GC64** is unconditional on arm64; disabling it on macOS is a compile error.
  The 47-bit payload means light userdata is segmented, and an out-of-range
  pointer raises "bad light userdata pointer". GC64 and non-GC64 bytecode are
  mutually unloadable.
- **Sanitizers.** Upstream has no ASan mode. Tarantool's fork has
  `LUAJIT_USE_ASAN` (with SYSMALLOC). The norm, which Neovim follows, is to
  build LuaJIT uninstrumented (APICHECK only) and sanitize only the host binary.
  Tarantool sees LSan false positives because it never calls `lua_close`;
  ADR-0007's "close everything" avoids that.
- **Errors and stacks.** External unwinding "requires unwind tables for *all*
  functions on the C stack between the pcall/catch and the error/throw"
  (`lj_err.c`). An *uncaught* error is treated as a corrupt C stack: panic,
  then exit. On a minicoro fiber the unwinder would walk into minicoro's asm
  entry frame. **So every fiber entry into Lua must be a `lua_pcall`**, and no
  Lua error or C++ exception may cross a fiber boundary. Tarantool's stack
  history went 64 → 256 → 512 KB, with a 512 KB minimum now. OpenResty runs Lua
  on nginx's own stack and uses Lua coroutines for async.
- **Bytecode.** `luajit -b`: `-s` strip (the default), `-g` keep debug info,
  `-W`/`-X` force 32-bit or GC64 bytecode, `-d` deterministic output.
  `string.dump(f, true)` strips. Bytecode is portable only when the bytecode
  version and the GC64 flag match, so a **cache key must include the LuaJIT
  build identity** (version/commit, GC64, strip flag) as well as the source
  identity.
- **Neovim `vim.loader`** (0.9, PR #22668, still opt-in and "experimental",
  `vim.loader.enable()`): caches to `stdpath('cache')/luac/<url-encoded
  path>c`. Each entry is a header `VERSION(4),size,mtime.sec,mtime.nsec\0` plus
  an **unstripped** `string.dump` (stack traces keep line numbers). It
  invalidates on size or mtime(sec, nsec) mismatch, with no content hash. It
  also caches module-path resolution, which was a large part of the win. The PR
  quotes no numbers; one user reports 197 → ~145 ms startup.
- **Startup literature.** The only published LuaJIT figure is Pall's from 2009:
  85/60 µs for newstate+openlibs (first/second run) on a 3 GHz Core2. Today on
  M-series it is 24 µs (§7).
- **Comparable configs.** Neovim's init.lua is imperative (`vim.opt.x = ...`,
  `vim.g`, `vim.keymap.set(mode, lhs, rhs, opts)`,
  `vim.api.nvim_create_autocmd(event, {callback=...})`, `require` from
  `<config>/lua/`). WezTerm's config file *returns a table*
  (`local c = wezterm.config_builder(); ...; return c`) and registers events
  with `wezterm.on(name, fn)`; it auto-reloads on change, clears handlers on
  reload, and falls back to defaults on a parse error. xonsh has
  `~/.xonshrc` / `rc.xsh` + `rc.d/`, settings as `$XONSH_*` variables,
  `@aliases.register`, and `@events.on_chdir/on_precommand/on_postcommand/
  on_transform_command`. Elvish's `rc.elv` runs only when interactive, with
  `set edit:prompt = { ... }`, `set edit:insert:binding[Ctrl-L] = { ... }`,
  and hook lists such as `edit:after-command`.
