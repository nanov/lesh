#pragma once

// The `lesh` global (#258, ADR-0012, ADR-0013): a table whose submodules are
// built the first time a script touches them, behind `__index` (ADR-0006's
// "attack environment construction"). An init.lua that only calls `lesh.cmd`
// never loads the rest.
//
//   lesh.cmd(source)  runs shell code in the session's environment, as `eval`
//                     would, and returns its exit status. Counts against the
//                     same 500-deep nesting limit as `eval` and `.`.
//   lesh.api          one lua_CFunction per shell-state verb (api.h, #276).
//   lesh.opt, lesh.var, lesh.env, lesh.alias
//                     the config layer, written in Lua over lesh.api
//                     (prelude.lua, #276): single and table forms, warnings
//                     for unknown option names, provenance. The five load
//                     together, on the first touch of any of them.
//   lesh.version      { lesh = "...", luajit = "LuaJIT 2.1.N", api = 2 }.
//
// A programmer mistake (a wrong type, a bad name, a readonly variable) raises
// a Lua error, which the runtime's protected call reports.

#include <string_view>

struct lua_State;

namespace lesh::lua {

class runtime;

// The names of the `lesh` table, which is lazy and so cannot be walked: those
// built in C, and those the prelude defines. The types' drift test reads both
// (#287).
inline constexpr std::string_view kNativeNames[] = {
	"cmd", "source", "reload", "in_subshell", "plugins", "abbr", "term", "sound", "version",
};
inline constexpr std::string_view kPreludeNames[] = {
	"api", "opt", "var", "env", "alias", "keys", "actions", "keymaps", "keymap", "action", "theme",
	"run", "on", "builtin", "prompt", "styles", "timer", "sleep", "async", "job", "reactor", "jit",
	"now", "complete", "banner", "panels", "terminal", "hooks", "lazy", "color", "ui",
};

// Installs the `lesh` global on a fresh state. `owner` must outlive the state.
void install_lesh_global(lua_State* L, runtime& owner);

// A RELOAD'S UNDO FOR THE PRELUDE'S OWN TABLES (#277, prelude.lua's
// `remember`). `begin` gives `lesh.api` a fresh `reload_undo` list, now or when
// the prelude first loads during the reload; `end` writes the list back,
// newest first, when `rollback`, and drops it either way.
void prelude_undo_begin(lua_State* L);
void prelude_undo_end(lua_State* L, bool rollback);

} // namespace lesh::lua
