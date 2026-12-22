#pragma once

// FISH'S COMPLETION FILES, READ AT RUNTIME (#308), COMPILED INTO THE COMMAND
// SPEC MODEL (#407 phase 3, ADR-0026).
//
// Every CLI that ships a `<command>.fish` - into fish's vendor directories, by
// a package manager - describes its options there, with descriptions, in
// fish's `complete` grammar. lesh reads those files itself, the first time a
// command's argument is completed, compiles the file into a `spec::
// command_spec` and keeps it for the rest of the session. NOTHING IS SHIPPED
// (fish's files are GPL) and NOTHING FORKS: fish is never run, and nothing in
// a file is evaluated.
//
// WHAT IS UNDERSTOOD. `complete -c CMD` lines with `-s`/`-l`/`-o` (an option,
// with `-d` its description), `-a` (a static list, `\t` separating an item's
// own description), `-r` (the option takes a value), `-f`/`-x` (no files) and
// `-F` (files). And the `-n` CONDITIONS that say which subcommand a line is
// for, mapped onto the spec's subcommand nodes:
//
//   __fish_use_subcommand, __fish_<x>_needs_command, __fish_<x>_needs_
//   subcommand, __fish_<x>_no_subcommand, __fish_is_first_arg,
//   __fish_is_first_token        before any subcommand (of the command)
//   __fish_<x>_using_subcommand A B, __fish_<x>_using_command A B
//                                the subcommand is A or B
//   __fish_seen_subcommand_from A B
//                                one level further down: A or B
//   not __fish_seen_subcommand_from ...
//                                before any subcommand (at that level)
//
// joined by `; and`, `and`, `&&` or several `-n`. A `$NAME` - in a condition,
// an `-a` list or `-c` - is the words of a top-level `set NAME word...` of the
// same file, when they are all literal (`set -l commands "a b c"` is three). A line BEFORE a subcommand
// is the node's own: its `-a` words are the node's subcommands, its options
// the node's alone. A line FOR a subcommand holds below it too, as fish's
// condition stays true there: its options are persistent, its `-a` words the
// operands of the node and every node under it. A word a condition names that
// no line declares is a HIDDEN node: a word naming it descends, nothing offers
// it.
//
// WHAT IS NOT, kept as #308 phase 1 kept it - the line dropped and counted: a
// condition outside that list, an `-a` holding a command substitution or any
// other variable (an option line keeps its option, without the values), a
// line for another command. `fish_coverage` counts each.
//
// LAZY AND CACHED. The directories are probed for `<command>.fish` once per
// command per session - a hit is compiled once, a miss is remembered - and a
// file watch on the directories forgets everything at the next command
// boundary after one of them changes, as the directory cache does.
//
// AND KEPT ACROSS SESSIONS (#407 phase 4). A compiled file is stored in the
// spec cache (`ui/spec_cache.h`) as `<command>.fish`, keyed by the file's
// path, mtime, size and inode and by `kFishCompilerVersion`; the next session
// reads that image in place of the file, and recompiles only when the file
// changed - or this compiler did. Writing an entry costs a few hundred
// microseconds of file system, so a session DEFERS it (`defer_stores`): the
// Tab that compiled the file answers first, and the entry is written as idle
// work, after the frame that shows the answer.

#include "spec/command_spec.h"
#include "ui/completion_provider.h"
#include "ui/spec_cache.h"
#include "substrate/file_watch.h"
#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

// What `compile_fish_completions` makes of a file. BUMP IT whenever the same
// file would compile to a different spec: it is part of every cached entry's
// key, so the entries the old compiler wrote are recompiled.
inline constexpr std::uint32_t kFishCompilerVersion = 1;

// What became of a file's `complete` lines.
struct fish_coverage {
	std::uint32_t lines = 0;          // `complete` invocations read
	std::uint32_t mapped = 0;         // compiled whole into the spec
	std::uint32_t with_condition = 0; // of `mapped`, those whose `-n` was mapped
	std::uint32_t partial = 0;        // an option kept; its `-a` needs fish
	std::uint32_t condition = 0;      // dropped: a condition outside the mapped set
	std::uint32_t expansion = 0;      // dropped: an operand list that needs fish
	std::uint32_t other = 0;          // for another command, `-e`, `-p`
	std::uint32_t nodes = 0;          // subcommand nodes made, hidden ones included
};

// Compiles `source` - a whole `.fish` file - keeping the lines for `command`.
// Null when nothing usable was read: the provider then passes. With
// `extended` false every line with a `-n` or a `$NAME` is dropped, as #308
// phase 1 did (for the equivalence tests).
[[nodiscard]] tl::unique<spec::command_spec> compile_fish_completions(
	std::string_view command, std::string_view source, fish_coverage* coverage = nullptr,
	bool extended = true);

class fish_completions {
public:
	// fish's own search path, resolved on first use: the user's, the
	// vendors', then fish's data directory (`$__fish_data_dir`); and the
	// spec cache in `${XDG_CACHE_HOME:-~/.cache}/lesh/specs`.
	fish_completions() noexcept = default;
	// Exactly these directories, in this order, and the spec cache in
	// `cache_directory` - none when it is empty - for the tests.
	explicit fish_completions(tl::vector<tl::small_string> directories,
	                          tl::small_string cache_directory = {});
	~fish_completions() = default;
	LESH_TL_CLASS_HEAP

	fish_completions(const fish_completions&) = delete;
	fish_completions& operator=(const fish_completions&) = delete;

	// `command`'s spec, read and compiled on its first question; null when no
	// directory has a file for it, or the file says nothing usable.
	// `knowledge` answers `$HOME` and `$__fish_data_dir` when the search path
	// is first resolved.
	[[nodiscard]] const spec::command_spec* spec(std::string_view command,
	                                             const shell_knowledge* knowledge);
	// What became of the lines of `command`'s file, once read; null before.
	[[nodiscard]] const fish_coverage* coverage(std::string_view command) const noexcept;

	// Drains the watch; a change forgets every spec.
	void command_boundary() noexcept;

	// From now on a compiled spec's cache entry is not written in `spec` but
	// owed: `owe` is called, and `store_step` writes it later. Without this a
	// spec is stored as soon as it is compiled.
	using owe_fn = void (*)(void* userdata) noexcept;
	void defer_stores(owe_fn owe, void* userdata) noexcept {
		_owe = owe;
		_owe_userdata = userdata;
	}
	[[nodiscard]] bool stores_owed() const noexcept { return !_owed.empty(); }
	// Writes one owed entry; false when none was owed.
	bool store_step();

	// What has been parsed this session, for the tests and the bench.
	[[nodiscard]] std::size_t parses() const noexcept { return _parses; }
	[[nodiscard]] const spec_cache& cache() const noexcept { return _cache; }
	[[nodiscard]] const tl::vector<tl::small_string>& directories() const noexcept {
		return _directories;
	}

private:
	struct slot {
		bool found = false;
		tl::unique<spec::command_spec> spec;
		fish_coverage coverage;
		// What an owed store writes: the file the spec was compiled from.
		tl::small_string path;
		source_stamp stamp;
	};

	void store(std::string_view command, const slot& from);

	void resolve(const shell_knowledge* knowledge);
	void watch_directories() noexcept;

	tl::vector<tl::small_string> _directories;
	bool _resolved = false;
	tl::name_table<slot> _specs;
	file_watch _watch;
	spec_cache _cache;
	owe_fn _owe = nullptr;
	void* _owe_userdata = nullptr;
	tl::vector<tl::small_string> _owed;  // commands whose entry is owed
	tl::small_string _path;
	tl::small_string _source;
	std::size_t _parses = 0;
};

} // namespace lesh::ui
