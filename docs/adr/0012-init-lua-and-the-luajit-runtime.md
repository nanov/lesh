# ADR-0012: init.lua and the LuaJIT runtime

**Status:** Accepted
**Date:** 2026-12-17
**Amended by:** [ADR-0013](0013-lua-api-guide.md) (the Lua API guide: an unknown option name warns and loading continues)

Implements [ADR-0006](0006-luajit-as-the-extension-runtime.md) for the first
time, and amends one of its consequences. Recorded by #258, the first ticket of
the LuaJIT epic #263. The facts this rests on, with file and line references,
are in
[2026-12-16 LuaJIT integration facts](../superpowers/research/2026-12-16-luajit-integration-facts.md).

## Context

ADR-0006 chose LuaJIT and three rules for it: `jit.off()` by default, cache
bytecode rather than source, and build the environment lazily. It also said
`.leshrc` stays shell. The owner then asked for "full LuaJIT integration with
caching, init.lua for settings" (2026-12-16), and spec §8 had already named the
lookup: `~/.config/lesh/init.lua`, Neovim's model.

The startup budget is the constraint. An interactive start with an empty
`$HOME` measured 6.5 ms. A whole LuaJIT state plus a cached 200-line init.lua
measured about 65 µs in a C harness, so Lua fits if it is paid only by people
who use it.

## Decision

**Vendoring.** LuaJIT v2.1 at `b82d612` (the commit Neovim and Homebrew pin),
plain files in `third_party/luajit/`, unmodified, recorded in its
`README.lesh.md`. CMake copies the tree into the build directory and runs
upstream's `make` for a static `libluajit.a`, with the preset's clang and
`MACOSX_DEPLOYMENT_TARGET` set. The JIT is compiled in. LuaJIT gets none of
lesh's sanitizer or warning flags, because UBSan fires inside the VM by design.
Debug builds add `LUAJIT_USE_SYSMALLOC` (so ASan sees the Lua heap),
`LUA_USE_APICHECK` and `LUA_USE_ASSERT`, except that aarch64 Linux gets no
SYSMALLOC. ASan's heap there starts near `0xfc00'0000'0000`, above the 47 bits
GC64 can address, so a malloc'd Lua heap makes `luaL_newstate` return NULL.
LuaJIT's own allocator maps low memory itself, which leaves ASan blind to the
Lua heap on that one platform. (Since #350's allocator decision, ADR-0019,
lesh creates its state with its own `lua_Alloc` over malloc in every build,
so Debug no longer sets SYSMALLOC; aarch64 Linux still keeps lj_alloc.)

**Layering.** A new target, `lesh_lua` (`src/lua/`), links `lesh_runtime` and,
privately, LuaJIT. `lesh_ui` links it. No header under `src/lua/` includes a Lua
header, so nothing above the target compiles against LuaJIT. `lesh_leshper`
still links only the substrate.

**One `lua_State` per interactive process, created lazily.** The session owns a
`lua::runtime`. Without an init.lua it costs one `stat` and creates no state.
When it does create one: the standard libraries (LuaJIT's, with lesh's own
`os`, `io` and `package` since #362; docs/lua/reference.md), `jit.off()` (a script may call
`jit.on()`), the `require` searcher replaced, and the `lesh` global. The
destructor calls `lua_close` (ADR-0007), before the executor that `lesh.cmd`
re-enters is destroyed.

**Every entry is a protected call.** An error prints one line,
`lesh: <file>:<line>: <msg>`, and the shell carries on. Chunk names are relative
to the config directory (`init.lua`, `lua/mod.lua`).

**Config lookup.** `${XDG_CONFIG_HOME:-~/.config}/lesh/init.lua`, read by
interactive shells only (`main.cpp` computes it beside the rc). An
`$XDG_*_HOME` counts only when absolute, the rule the history's data directory
already follows. **If init.lua and the shell rc (`$ENV` or `~/.leshrc`) both
exist, both run: init.lua first, then the rc**, so a half-migrated `.leshrc`
keeps the last word. (Amended by [ADR-0027](0027-env-file.md): the rc first, then
init.lua.) Both run on the host stack, after the terminal is taken and
before the signal hub's first take and the loop.

**`require`** searches `<config>/lua/?.lua` and then `<config>/lua/?/init.lua`,
and nothing else, after `package.preload`. `package.path` says exactly that,
and since #362 there is no `package.cpath` or `package.loadlib`.
There is no `./?.lua`, so the directory a shell starts in cannot supply a module,
and no C modules, which a static binary exporting no Lua API could not load
anyway.

**Bytecode cache.** `${XDG_CACHE_HOME:-~/.cache}/lesh/luac/<percent-encoded key>`,
which is Neovim's `vim.loader` model. Each entry is a text header and then
bytecode **with its debug info** (`lua_dump`, not stripped), as Neovim keeps it.
The header holds a format line, the LuaJIT build id
(`LUAJIT_VERSION`, GC64 or not, debug info kept), the source's size and mtime
(seconds and nanoseconds, from the `fstat` of the bytes that were parsed), and
the source path. Any mismatch is a miss: one parse and one rewrite. Writes go to
a `mkstemp` file in the same directory followed by `rename`. If the cache
directory is missing and cannot be created, or cannot be written, the chunk
loads from source and nothing is said. A syntax error is never cached. A key
too long for one file name runs uncached rather than truncated.

**`require` is cached with its resolution.** A module's entry is keyed by the
module name and records which file the name resolved to, so a hit is one cache
read and one `stat` with no search. Precedence is kept: an entry that resolved
to `name/init.lua` is a miss once `name.lua` exists.

**Lazy bindings.** `lesh` is an empty table whose `__index` builds a submodule
on first touch and stores it, so the second touch is a plain table read.

**The first API slice:**

| Binding | Meaning |
|---|---|
| `lesh.cmd(src)` | Runs shell code in the session's environment, as `eval` would, and returns its status (also `$?`). It counts against the same 500-deep limit as `eval` and `.`, because a foreign entry into the shell is a nesting like any other. |
| `lesh.var.NAME` | A **shell variable**. Read: the value or nil. Write: `NAME=value`; the export flag is left as it was. Nil unsets. |
| `lesh.env.NAME` | The **environment**. Read: the value only if NAME is exported, nil otherwise. Write: `export NAME=value`. Nil unsets. |
| `lesh.opt.NAME` | A `set -o` option by its long name, as a boolean, through the same table `set` uses. |
| `lesh.version` | `{ lesh = "<version>", luajit = "LuaJIT 2.1.N", api = 1 }`. `api` is bumped when the `lesh` table's shape changes. |

Refused writes (a readonly variable, an unknown option, a value of the wrong
type, an invalid name) raise Lua errors, which the protected call reports with
the caller's line. (Amended by ADR-0013, from #276: an unknown option name warns in one line,
the statement is skipped and loading continues. The other three still raise.)

## Consequences

- **ADR-0006's ".leshrc stays shell" becomes ".leshrc stays, init.lua joins".**
  Nothing about the shell rc changes, and a user who never writes init.lua never
  pays for Lua.
- **Cached bytecode keeps its line numbers** (#258 decision 2, which reversed
  the ticket's first call, "stripped"). Stripped bytecode has no line info, so
  a runtime error from a cached init.lua would have read `init.lua:0: msg` on
  every start after the first. Keeping it costs a larger entry and no
  measurable start time (see #258 for the numbers). The switch is `kStrip` in
  `src/lua/cache.cpp`, and the build id carries it, so flipping it
  invalidates every entry.
- **No content hash.** As in Neovim, a source rewritten within the same
  nanosecond at the same size would be served stale. Neovim has shipped that
  rule without complaint.
- **Lua runs on the host stack only, for now.** init.lua and `lesh.cmd` run
  where the rc runs. Nothing parks a fiber inside a `lua_pcall` yet. The
  fiber rules in the research report (§4.2: one Lua thread per fiber, nothing
  crosses a fiber boundary, `jit.off` on any path that can park) apply the day a
  Lua reactor, action or builtin lands.
- **The binary grows** by LuaJIT with the JIT compiled in. It is
  ADR-0005-clean: a static archive, no runtime shared library, and no toolchain
  beyond the compiler and `make` the build already had.
- **Main has no version number.** `lesh.version.lesh` is `LESH_VERSION` when the
  build defines it and `"dev"` otherwise.
