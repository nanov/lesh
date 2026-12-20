#pragma once

// The standard libraries lesh's Lua state has (#362).
//
// From LuaJIT, opened one by one: base (with coroutine), table, string, math,
// debug, bit and jit. NOT `luaL_openlibs`: its io, os and package objects bring
// libSystem imports lesh has no other use for (popen, system, mktime, dlopen,
// ...), and every import costs every launch ~48k instructions, whether Lua runs
// or not.
//
// lesh's own `os`, `io` and `package` take their place, over calls the shell
// already imports. What they keep, what they drop and what raises instead
// (ADR-0013's blocking primitives) is docs/lua/reference.md's "Standard
// libraries". `require` is lesh's too: `package.preload`, then the config
// directory through the bytecode cache (`runtime::find_module`), in the order
// `package.loaders` gives.

struct lua_State;

namespace lesh::lua {

class runtime;

// Opens every library above into `L`. `path` is what `package.path` reads.
void open_libraries(lua_State* L, runtime& self, const char* path);

// THE STDIO CONTRACT (#316): `print`, `io.write` and `io.stdout:write` are C
// stdio's, buffered, and flushed when Lua returns to the shell - at the end of
// every entry (`entered`): a hook, a builtin, a prompt module, a task's slice,
// a config load. Output written at a prompt therefore reaches the terminal at
// once, not at the next command that happens to flush. Nothing written,
// nothing done.
void flush_lua_stdout() noexcept;

} // namespace lesh::lua
