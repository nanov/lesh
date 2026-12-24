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
// AN ENTRY STAYS WHERE IT IS (#350 stage 4). The table is a tl::name_table, so
// the pathname `find` or `remember` hands back is good until that NAME is
// forgotten or reassigned, or the table is emptied - `hash -r`, or a `$PATH`
// change noticed by the next call that takes `path_value`. Remembering other
// names, however many, moves nothing. No caller holds one across a command:
// the executor reads it into the exec plan and execs before anything else
// runs, and the builtins print it at once.

#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <climits>
#include <cstdint>
#include <cstring>
#include <new>
#include <string_view>
#include <utility>

namespace lesh::runtime {

// Whether `path` names a file this process may execute: `access(X_OK)`, and -
// only once that succeeds, so a miss costs one syscall - not a directory,
// which `access` alone would allow.
[[nodiscard]] bool is_executable_file(const char* path) noexcept;

// Every executable `$PATH` match for `name`, in search order, as `dir/name`
// (an empty element is `.`), NUL-terminated. `fn(const char*)` answers false to
// stop. A candidate longer than PATH_MAX is skipped: `access` and `execve`
// would refuse it with ENAMETOOLONG.
template <typename Fn>
void for_each_on_path(std::string_view name, std::string_view path_value, Fn&& fn) {
	char candidate[PATH_MAX];
	std::size_t at = 0;
	while (at <= path_value.size()) {
		const std::size_t colon = path_value.find(':', at);
		std::string_view dir = path_value.substr(
			at, colon == std::string_view::npos ? std::string_view::npos : colon - at);
		if (dir.empty())
			dir = ".";
		if (dir.size() + 1 + name.size() < sizeof candidate) {
			std::memcpy(candidate, dir.data(), dir.size());
			candidate[dir.size()] = '/';
			std::memcpy(candidate + dir.size() + 1, name.data(), name.size());
			candidate[dir.size() + 1 + name.size()] = '\0';
			if (is_executable_file(candidate) && !fn(static_cast<const char*>(candidate)))
				return;
		}
		if (colon == std::string_view::npos)
			return;
		at = colon + 1;
	}
}

class command_hash {
public:
	// Bytes the table owns, NUL-terminated: a remembered pathname, and the
	// `$PATH` the table was filled under. An assignment reuses the block when
	// the new text fits.
	class owned_text {
	public:
		owned_text() noexcept = default;
		owned_text(const owned_text&) = delete;
		owned_text& operator=(const owned_text&) = delete;
		~owned_text() { tl::free(_data); }

		void assign(std::string_view text) {
			if (text.size() + 1 > _capacity) {
				char* const fresh = static_cast<char*>(tl::alloc(text.size() + 1));
				if (fresh == nullptr)
					tl::out_of_memory();
				tl::free(_data);
				_data = fresh;
				_capacity = static_cast<std::uint32_t>(text.size() + 1);
			}
			if (!text.empty())
				std::memcpy(_data, text.data(), text.size());
			_data[text.size()] = '\0';
			_size = static_cast<std::uint32_t>(text.size());
		}

		[[nodiscard]] const char* c_str() const noexcept { return _data == nullptr ? "" : _data; }
		[[nodiscard]] std::string_view view() const noexcept { return {c_str(), _size}; }

	private:
		char* _data = nullptr;
		std::uint32_t _size = 0;
		std::uint32_t _capacity = 0;
	};

	struct entry {
		owned_text path;
		std::uint32_t hits = 0;
		bool given = false;  // by `hash`, not found on `$PATH`
	};

	// The pathname remembered for `name` under `path_value`, or null. Const and
	// allocation-free: the forked child asks this one.
	[[nodiscard]] const char* find(std::string_view name,
	                               std::string_view path_value) const noexcept;

	// The pathname `hash` was given for `name`, or null.
	[[nodiscard]] const char* find_given(std::string_view name,
	                                     std::string_view path_value) const noexcept;

	// Looks `name` up, searching `$PATH` on a miss and remembering what it
	// finds. `hit` counts a use, which is what `hash`'s listing reports; `hash
	// NAME` remembers without one, as bash does. Null when there is nothing to
	// remember - not on `$PATH`, or found through a relative element.
	const entry* remember(std::string_view name, std::string_view path_value, bool hit);

	// `hash -p PATH NAME`: remembered as given, searched for nothing.
	void assign(std::string_view name, std::string_view path, std::string_view path_value);

	// zsh's `hash -f`: every file of `$PATH`'s absolute directories, where the
	// table has no entry of the name yet.
	void fill(std::string_view path_value);

	// `hash -d NAME`. False when it was not there.
	bool forget(std::string_view name, std::string_view path_value);

	// `hash -r`. Every entry's pathname is freed with it.
	void clear() noexcept {
		_entries.clear();
		++_generation;
	}

	// Counts `clear()`s: a second table kept beside this one empties itself when it moves.
	[[nodiscard]] std::uint64_t generation() const noexcept { return _generation; }

	// `visit(name, entry)` for every entry, in the order they were remembered:
	// a listing sorts. Rebinds first, so a stale table visits nothing.
	template <typename Visit>
	void for_each(std::string_view path_value, Visit&& visit) {
		rebind(path_value);
		_entries.for_each(std::forward<Visit>(visit));
	}

	// The same for a reader: nothing when the table is another `$PATH`'s.
	template <typename Visit>
	void for_each_now(std::string_view path_value, Visit&& visit) const {
		if (!empty(path_value))
			_entries.for_each(std::forward<Visit>(visit));
	}

	[[nodiscard]] bool empty(std::string_view path_value) const noexcept {
		return _entries.empty() || path_value != _path.view();
	}

	// THE TABLE PUT ASIDE AND PUT BACK by a subshell that runs in this process
	// (#331 phase 2): `hash -p`, `hash -d` and `hash -r` there, or a PATH it
	// changed, must leave the parent's table as a forked child leaves it. Taken
	// lazily, by the layer that first writes, so a layer that never does copies
	// nothing. The entries keep their order and their hit counts.
	struct saved {
		tl::string path;
		tl::string names;
		tl::vector<std::uint32_t> name_ends;
		tl::string paths;
		tl::vector<std::uint32_t> path_ends;
		tl::vector<std::uint32_t> hits;  // twice, and one more for a given entry
	};
	void save(saved& out) const;
	void restore(const saved& from);

private:
	// Empties the table when `path_value` is not the `$PATH` it was filled under.
	void rebind(std::string_view path_value);

	owned_text _path;
	tl::name_table<entry> _entries;
	std::uint64_t _generation = 0;
};

} // namespace lesh::runtime
