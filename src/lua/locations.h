#pragma once

#include "leshtl/small_string.h"

#include <string>

// Where Lua's files live (#258, ADR-0012): the config directory init.lua and
// `require`'s modules are read from, and the cache directory compiled chunks are
// written to.
//
// XDG, with the same rule the history's data directory keeps
// (`ui/history/store.cpp`): an `$XDG_*_HOME` counts only when it is ABSOLUTE,
// which is what the XDG spec says to do with a relative one, and otherwise the
// `$HOME` default. No `$HOME` and no absolute XDG value means no directory, and
// an empty string is how that reads back - no init.lua, no cache.


namespace lesh::lua {

struct locations {
	// `${XDG_CONFIG_HOME:-~/.config}/lesh`. init.lua is `config/init.lua`, and
	// `require` searches `config/lua/?.lua` and `config/lua/?/init.lua`.
	tl::small_string config;
	// `${XDG_CACHE_HOME:-~/.cache}/lesh/luac`. Created on the first write; an
	// empty string, or a directory that cannot be written, runs uncached.
	tl::small_string cache;

	[[nodiscard]] static locations from_environment();

	// STILL `std::string` (#350 stage 6c-2): `ui/lua_check.cpp` picks between
	// this and a `std::string` in a conditional expression, which a
	// `tl::small_string` would make ambiguous, and `src/ui` is stage 6c-1's.
	// When that line changes, these return `tl::small_string`.
	[[nodiscard]] std::string init_file() const {
		return config.empty() ? std::string{} : std::string{config.view()} + "/init.lua";
	}
	[[nodiscard]] std::string module_root() const {
		return config.empty() ? std::string{} : std::string{config.view()} + "/lua";
	}
};

} // namespace lesh::lua
