#pragma once

// THE PERSISTENT SPEC CACHE (#407 phase 4): a source parsed once - a fish
// file today; zsh `_arguments`, carapace YAML, `--help` output later - is
// written as a compiled spec image (`spec/spec_image.h`) under
// `${XDG_CACHE_HOME:-~/.cache}/lesh/specs/`, and the next session reads that
// instead of parsing the source again.
//
// ONE FILE PER ENTRY, `<name>.<kind>` (`git.fish`), named by the command and
// not by the source: a command has one entry per kind, overwritten when its
// source changes, so the directory holds at most one file per command ever
// completed and needs no cleanup. A hit is open + fstat + read + the image's
// checks; the measurements that chose this over one mmapped database are in
// ADR-0026's phase 4 note.
//
// THE KEY is the source's path, mtime (to the nanosecond), size, inode and
// device, the producer's version (the compiler that made the spec: bump it
// and every entry it wrote is stale) and the image format. Any difference is
// a miss, and the caller compiles and stores again: stale entries are
// replaced lazily, on the command's next first Tab.
//
// SAFE TO SHARE. An entry is written to a temp file beside it and renamed
// over it, so a reader sees a whole old entry or a whole new one, and two
// shells storing the same entry at once leave one of the two, whole. A
// truncated, corrupt or foreign file fails the image's checks and is a miss.
// Nothing here ever reports an error: a cache directory that cannot be made
// or written leaves every load a miss and every store a no-op.
//
// LAZY. Nothing is read at startup; the directory is not even made until the
// first store.

#include "spec/command_spec.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::ui {

// A source file as stat(2) saw it.
struct source_stamp {
	std::int64_t mtime_sec = 0;
	std::int64_t mtime_nsec = 0;
	std::uint64_t size = 0;
	std::uint64_t inode = 0;
	std::uint64_t device = 0;
};

// `path`'s stamp; false when it is not a regular file.
[[nodiscard]] bool stamp_file(const char* path, source_stamp& out) noexcept;

// Makes every directory down to `dir`, 0700, where missing.
bool make_directories(tl::small_string& dir);

class spec_cache {
public:
	// No directory: every load misses, every store does nothing.
	spec_cache() noexcept = default;
	// Entries under `directory`, made on the first store.
	explicit spec_cache(tl::small_string directory) noexcept : _directory(std::move(directory)) {}
	LESH_TL_CLASS_HEAP

	// `${XDG_CACHE_HOME:-$HOME/.cache}/lesh/specs`. An XDG value counts only
	// when it is absolute, as everywhere else in lesh; empty with no usable
	// value of either.
	[[nodiscard]] static tl::small_string directory_for(std::string_view xdg_cache_home,
	                                                    std::string_view home);

	[[nodiscard]] const tl::small_string& directory() const noexcept { return _directory; }
	[[nodiscard]] bool enabled() const noexcept { return !_directory.empty(); }

	// The entry `name`.`kind`, when it was compiled by `producer` from
	// `source` as `stamp` says it is now; null otherwise. `extra` is filled
	// with the bytes stored beside it, which must be exactly its size.
	[[nodiscard]] tl::unique<spec::command_spec> load(std::string_view kind, std::string_view name,
	                                                  std::uint32_t producer, std::string_view source,
	                                                  const source_stamp& stamp,
	                                                  std::span<std::byte> extra);
	// Writes the entry; silent whatever happens.
	void store(std::string_view kind, std::string_view name, std::uint32_t producer,
	           std::string_view source, const source_stamp& stamp, const spec::command_spec& spec,
	           std::span<const std::byte> extra);

	// The entry's path, for the tests; empty when the name cannot be one.
	[[nodiscard]] tl::small_string entry_path(std::string_view kind, std::string_view name) const;

	struct counters {
		std::size_t hits = 0;
		std::size_t misses = 0;
		std::size_t writes = 0;
	};
	[[nodiscard]] const counters& stats() const noexcept { return _stats; }

private:
	void key(std::string_view kind, std::uint32_t producer, std::string_view source,
	         const source_stamp& stamp);

	tl::small_string _directory;
	tl::small_string _key;
	counters _stats;
};

} // namespace lesh::ui
