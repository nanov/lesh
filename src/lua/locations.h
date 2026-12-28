#pragma once

// Where lesh's own files live (#258, ADR-0012): the config directory the env
// file, init.lua and `require`'s modules are read from, and the cache directory compiled chunks are
// written to.
//
// XDG, with the same rule the history's data directory keeps
// (`ui/history/store.cpp`): an `$XDG_*_HOME` counts only when it is ABSOLUTE,
// which is what the XDG spec says to do with a relative one, and otherwise the
// `$HOME` default. No `$HOME` and no absolute XDG value means no directory, and
// an empty string is how that reads back - no init.lua, no cache.

#include "leshtl/small_string.h"


namespace lesh::lua {

struct locations {
	// `${XDG_CONFIG_HOME:-~/.config}/lesh`. init.lua is `config/init.lua`, and
	// `require` searches `config/lua/?.lua` and `config/lua/?/init.lua`.
	tl::small_string config;
	// `${XDG_CACHE_HOME:-~/.cache}/lesh/luac`. Created on the first write; an
	// empty string, or a directory that cannot be written, runs uncached.
	tl::small_string cache;

	// Not inlined: ThinLTO would take it into main.cpp, and to do so gives its
	// strings names, which the linker then no longer folds into those of
	// start_strings.cpp. They lay across two pages that every start read.
	[[nodiscard]] [[gnu::noinline]] static locations from_environment();

	[[nodiscard]] tl::small_string init_file() const {
		return config.empty() ? tl::small_string{} : config + "/init.lua";
	}
	// The env file (#355): in shell syntax, the one file here every lesh reads.
	[[nodiscard]] tl::small_string env_file() const {
		return config.empty() ? tl::small_string{} : config + "/env";
	}
	[[nodiscard]] tl::small_string module_root() const {
		return config.empty() ? tl::small_string{} : config + "/lua";
	}
};

} // namespace lesh::lua
