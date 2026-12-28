#pragma once

// The bytecode cache (#258, ADR-0006, ADR-0012): Neovim's `vim.loader` model.
//
// A chunk's source is parsed once; its bytecode, WITH its debug info (line
// numbers for error messages), is written to
// `<cache>/<encoded key>` behind a header, and every later load whose header
// still matches skips the parser entirely. The header is:
//
//   lesh-luac 1\n
//   <LuaJIT build id>\n          version + GC64 + debug info; bytecode from another
//                                build is unloadable, so it is a miss
//   <size> <mtime sec> <mtime nsec>\n   of the source, as `fstat` saw it when
//                                       it was read
//   <source path>\n              the file the bytecode came from
//   <bytecode>
//
// ANY MISMATCH IS A MISS and costs one parse plus one rewrite - no content hash,
// as in Neovim. Writes are a temp file in the same directory and a `rename`, so
// a reader sees the old entry or the new one and never half of either. A cache
// directory that cannot be created or written is not an error: the chunk loads
// from source and nothing is said (#258).
//
// `require` is cached as well, keyed by the MODULE NAME rather than the path:
// the entry's header records which file `name` resolved to, so a hit costs one
// cache read and one `stat` of that file, with no search. Precedence is kept:
// an entry that resolved to `name/init.lua` is a miss once `name.lua` exists.
//
// No Lua header here: `lua_State` is forward-declared, so nothing above
// `lesh_lua` compiles against LuaJIT.

#include "leshtl/small_string.h"

#include <cstdint>
#include <string_view>

struct lua_State;

namespace lesh::lua::cache {

// Process-wide counters, for the tests and for measuring that a hit skips the
// parser (#258's acceptance). `parses` counts every chunk that went through
// LuaJIT's parser; `hits` every chunk loaded from bytecode; `writes` every entry
// that reached its final name.
struct counters {
	uint64_t hits = 0;
	uint64_t parses = 0;
	uint64_t writes = 0;
};
[[nodiscard]] counters& stats() noexcept;

// What the build id line of an entry says for THIS binary.
[[nodiscard]] std::string_view build_id() noexcept;

// The entry a key is cached under: the key percent-encoded into one file name.
// Empty when `cache_dir` is empty or the name would be too long for a directory
// entry, which reads as "uncached".
[[nodiscard]] tl::small_string entry_path(std::string_view cache_dir, std::string_view key);

// Loads the file at `path` as a chunk and pushes it. Returns 0, or LuaJIT's
// load status with the message pushed instead (a syntax error, an unreadable
// file). `chunkname` is what diagnostics call it, without the leading `@`.
[[nodiscard]] int load_file(lua_State* L, const tl::small_string& path,
                            std::string_view cache_dir, std::string_view chunkname);

// What `load_module` works in: the two paths a name may have, the entry's, the
// chunk's name and the entry's bytes. The runtime keeps one for the loads after
// startup (`lesh.lazy`, #282), so a `require` that hits allocates nothing here.
// Not mmap: a 44 KB entry takes 17 us to read into the kept buffer and 24 mapped.
struct module_buffers {
	tl::small_string first;
	tl::small_string second;
	tl::small_string entry;
	tl::small_string name;
	tl::small_string bytes;
	bool in_use = false;
};

// `require`'s half. Searches `<config_dir>/lua/<name>.lua`, then
// `<config_dir>/lua/<name>/init.lua` (dots in `name` are directory separators),
// through the cache. Returns 0 with the chunk pushed; -1 with nothing pushed
// when no file matched, `in.first` and `in.second` the paths tried; or a load
// status with a message pushed.
[[nodiscard]] int load_module(lua_State* L, std::string_view config_dir, std::string_view name,
                              std::string_view cache_dir, module_buffers& in);

// The whole of a regular file. False when it cannot be read.
[[nodiscard]] bool read_file(const tl::small_string& path, tl::small_string& out);

// Writes `head` then `body` to `path` through a temp file beside it and a
// `rename`, making the directories it needs. False, `errno` set and no temp
// file left, when any step failed.
[[nodiscard]] bool replace_file(const tl::small_string& path, std::string_view head,
                                std::string_view body);

} // namespace lesh::lua::cache
