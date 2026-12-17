#pragma once

// THE COMMAND HASH TABLE (#254, #274): where `$PATH` found each external
// command this shell has run, so the next run of it execs ONE pathname instead
// of trying every `$PATH` directory in turn.
//
// WHAT IT REPLACES. The forked child searched `$PATH` itself, one `execve` per
// directory until one took - `git` on a 35-element PATH whose match is the
// 30th directory is 29 failed `execve`s in every child, every time. Now the
// SHELL searches once, before the fork, with `access` - the child inherits the
// table and execs the remembered pathname directly. dash, bash, zsh and ksh all
// keep one; POSIX names it under `hash` and `set -h`.
//
// INVALIDATED BY VALUE, NOT BY SIGNAL. The table remembers the `$PATH` it was
// filled under and compares it on every use (one `memcmp`); a different value -
// an `export PATH=...`, a function's restored `local` - empties it. ON TOP of
// that, shell_state::set clears it on EVERY assignment to PATH, even one that
// keeps the value: POSIX and bash make `PATH="$PATH"` the way to see a command
// installed earlier in the search (yash simple-p.tst:249). The value compare
// stays for the writers that do not go through set().
//
// A REMEMBERED PATHNAME THAT HAS GONE IS NOT AN ERROR. The child tries it first
// and falls back to the full search on ENOENT, so an uninstalled tool that
// moved directories is found where it went - bash's `checkhash`, always on. What
// the table CAN get wrong is shadowing: a command installed EARLIER in `$PATH`
// after this one was remembered is not seen until `hash -r` or a `$PATH`
// change. That is every hashing shell's answer, and `hash -r` is its cure.
//
// A RELATIVE `$PATH` ELEMENT IS NEVER REMEMBERED (`.`, an empty element,
// `bin`). Its meaning moves with the working directory, so a pathname found
// through one is right only until the next `cd`; the child searches as it
// always did. bash remembers them and gets `cd` wrong.
//
// ADR-0007: standard containers only.

#include "substrate/traits.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lesh::runtime {

// Whether `path` names a file this process may execute: `access(X_OK)`, and -
// only once that succeeds, so a miss costs one syscall - not a directory,
// which `access` alone would allow.
[[nodiscard]] bool is_executable_file(const char* path) noexcept;

// Every executable `$PATH` match for `name`, in search order, as `dir/name`
// (an empty element is `.`). `fn` answers false to stop.
void for_each_on_path(std::string_view name, std::string_view path_value,
                      const std::function<bool(const std::string&)>& fn);

// The first one, or false.
[[nodiscard]] bool find_on_path(std::string_view name, std::string_view path_value,
                                std::string& out);

class command_hash {
public:
	struct entry {
		std::string path;
		std::uint32_t hits = 0;
	};

	// The pathname remembered for `name` under `path_value`, or null. Const and
	// allocation-free: the forked child asks this one.
	[[nodiscard]] const std::string* find(std::string_view name,
	                                      std::string_view path_value) const noexcept;

	// Looks `name` up, searching `$PATH` on a miss and remembering what it
	// finds. `hit` counts a use, which is what `hash`'s listing reports; `hash
	// NAME` remembers without one, as bash does. Null when there is nothing to
	// remember - not on `$PATH`, or found through a relative element.
	const entry* remember(std::string_view name, std::string_view path_value, bool hit);

	// `hash -p PATH NAME`: remembered as given, searched for nothing.
	void assign(std::string_view name, std::string_view path, std::string_view path_value);

	// `hash -d NAME`. False when it was not there.
	bool forget(std::string_view name, std::string_view path_value);

	// `hash -r`.
	void clear() noexcept { _entries.clear(); }

	// Every entry, sorted by name, for the listings. Rebinds first, so a stale
	// table lists as empty.
	void sorted(std::string_view path_value,
	            std::vector<std::pair<std::string_view, const entry*>>& out);

	[[nodiscard]] bool empty(std::string_view path_value) const noexcept {
		return _entries.empty() || path_value != _path;
	}

private:
	// Empties the table when `path_value` is not the `$PATH` it was filled under.
	void rebind(std::string_view path_value);

	std::string _path;
	std::unordered_map<std::string, entry, lesh::transparent_string_hash, std::equal_to<>>
		_entries;
};

} // namespace lesh::runtime
