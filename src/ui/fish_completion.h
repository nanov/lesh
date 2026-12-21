#pragma once

// FISH'S COMPLETION FILES, READ AT RUNTIME (#308 phase 1).
//
// Every CLI that ships a `<command>.fish` - into fish's vendor directories, by
// a package manager - describes its options there, with descriptions, in
// fish's `complete` grammar. lesh reads those files itself, the first time a
// command's argument is completed, and keeps a compact spec per command for
// the rest of the session. NOTHING IS SHIPPED (fish's files are GPL) and
// NOTHING FORKS: fish is never run, and nothing in a file is evaluated.
//
// WHAT IS UNDERSTOOD. `complete -c CMD` lines with `-s`/`-l`/`-o` (an option,
// with `-d` its description), `-a` (a static argument list, `\t` separating
// an item's own description), `-r` (the option takes a value), `-f`/`-x` (no
// files) and `-F` (files). WHAT IS NOT, and is counted instead: a line with a
// `-n` condition, which needs fish to run it; an `-a` holding a command
// substitution or a variable, which does too; a line for another command.
// A later phase may evaluate a safe subset of the conditions.
//
// LAZY AND CACHED. The directories are probed for `<command>.fish` once per
// command per session - a hit is parsed once, a miss is remembered - and a
// file watch on the directories forgets everything at the next command
// boundary after one of them changes, as the directory cache does.

#include "ui/completion_provider.h"
#include "substrate/file_watch.h"
#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::ui {

// A run of a spec's text arena.
struct fish_text {
	std::uint32_t at = 0;
	std::uint32_t length = 0;
};

// One command's completions, as much of them as needs no fish to evaluate.
struct fish_spec {
	struct option {
		fish_text short_name;   // `x` of `-x`
		fish_text long_name;    // `color` of `--color`
		fish_text old_name;     // `name` of `-name`
		fish_text description;
		bool takes_value = false;  // -r or -x
		bool no_files = false;     // -f or -x: its value is not a file
	};
	struct argument {
		fish_text label;
		fish_text description;
		// The option whose VALUE this is, or -1 for an operand.
		std::int32_t option = -1;
	};

	tl::small_string text;
	tl::vector<option> options;
	tl::vector<argument> arguments;
	// An unconditional `-f` / `-x` without an option: operands are not files.
	bool no_files = false;
	// Lines read, and lines skipped because they need fish (a condition, a
	// command substitution) or name another command.
	std::uint32_t lines = 0;
	std::uint32_t unsupported = 0;

	[[nodiscard]] std::string_view view(fish_text t) const noexcept {
		return std::string_view{text.data() + t.at, t.length};
	}
	// True when nothing usable was read: the provider then passes.
	[[nodiscard]] bool empty() const noexcept { return options.empty() && arguments.empty(); }
	void clear() noexcept {
		text.clear();
		options.clear();
		arguments.clear();
		no_files = false;
		lines = 0;
		unsupported = 0;
	}
};

// Parses `source` - a whole `.fish` file - keeping the lines for `command`.
void parse_fish_completions(std::string_view command, std::string_view source, fish_spec& into);

// Offers what `spec` says for `request`: an option's value, the options, or
// the operands (and the files, unless the spec rules them out). False when the
// spec is empty, so the request goes on to the next tier.
bool complete_from_fish(const fish_spec& spec, const provider_request& request,
                        provider_sink& sink);

class fish_completions {
public:
	// fish's own search path, resolved on first use: the user's, the
	// vendors', then fish's data directory (`$__fish_data_dir`).
	fish_completions() noexcept = default;
	// Exactly these directories, in this order - for the tests.
	explicit fish_completions(tl::vector<tl::small_string> directories);
	~fish_completions() = default;
	LESH_TL_CLASS_HEAP

	fish_completions(const fish_completions&) = delete;
	fish_completions& operator=(const fish_completions&) = delete;

	// `command`'s spec, read and parsed on its first question; null when no
	// directory has a file for it. `knowledge` answers `$HOME` and
	// `$__fish_data_dir` when the search path is first resolved.
	[[nodiscard]] const fish_spec* spec(std::string_view command, const shell_knowledge* knowledge);

	// Drains the watch; a change forgets every spec.
	void command_boundary() noexcept;

	// What has been parsed this session, for the tests and the bench.
	[[nodiscard]] std::size_t parses() const noexcept { return _parses; }
	[[nodiscard]] const tl::vector<tl::small_string>& directories() const noexcept {
		return _directories;
	}

private:
	struct slot {
		bool found = false;
		fish_spec spec;
	};

	void resolve(const shell_knowledge* knowledge);
	void watch_directories() noexcept;

	tl::vector<tl::small_string> _directories;
	bool _resolved = false;
	tl::name_table<slot> _specs;
	file_watch _watch;
	tl::small_string _path;
	tl::small_string _source;
	std::size_t _parses = 0;
};

} // namespace lesh::ui
