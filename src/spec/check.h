#pragma once

// A COMMAND LINE CHECKED AGAINST ITS SPEC (#422): what a Lua builtin's
// validation, its `--help` and the highlighter's marks all read.
//
// `check` walks a command's words from the first argument through the spec
// the way the command would parse them - options and their values (separate,
// `--name=value`, `-xVALUE`, short clusters), `--`, subcommands, operands -
// and stops at the first word the spec refuses:
//
//   unknown_option   an option word no node on the way declares
//   missing_value    an option that takes a value, with no word left
//   bad_choice       a value outside a closed list of choices
//   unknown_command  an operand where only a subcommand may stand
//   excluded         an option used with one it excludes
//   help             `--help`, where the spec does not declare it itself
//
// Every other word is accepted: an operand the spec says nothing about is the
// command's business, as a completion source passes it down a tier.
//
// A `visitor` is told what each accepted word was, in order, so the caller can
// build the parsed view `run` gets; null for a check alone. NOTHING ALLOCATES:
// the walk reads the flat spec and the words in place. Only `describe` - the
// failure's message, with its did-you-mean - and `write_help` build text.

#include "spec/command_spec.h"
#include "leshtl/small_string.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::spec {

// The words, read in place: `at(data, i)` is word `i`, 0 the command name.
struct word_list {
	const void* data = nullptr;
	std::size_t count = 0;
	std::string_view (*at)(const void* data, std::size_t i) = nullptr;

	[[nodiscard]] std::string_view operator[](std::size_t i) const noexcept { return at(data, i); }
};

// A NULL-terminated argv, as a builtin is called with.
[[nodiscard]] word_list argv_words(const char* const* argv) noexcept;

class check_visitor {
public:
	// The words descended into `node`.
	virtual void subcommand(index node) = 0;
	// Option `o`, with `value` (empty and `has_value` false for a flag).
	virtual void option(index o, std::string_view value, bool has_value) = 0;
	// An operand, the `n`th (0-based) of `node`.
	virtual void operand(std::string_view word, index node, std::uint32_t n) = 0;

protected:
	~check_visitor() = default;
};

struct check_result {
	enum class problem : std::uint8_t {
		none,
		unknown_option,
		missing_value,
		bad_choice,
		unknown_command,
		excluded,
		help,
		// The walk reached a `node_deferred` node: the owner builds it and
		// checks again (`node` is the one to build).
		deferred,
	};
	problem what = problem::none;
	// The word it is about (0 for none), and where in it the value starts:
	// 8 in `--color=x`, 0 when the value is a word of its own.
	std::size_t word = 0;
	std::size_t value_at = 0;
	// The deepest node the words named.
	index node = 0;
	// The option concerned, and for `excluded` the one it excludes.
	index option = kNone;
	index other = kNone;

	[[nodiscard]] bool ok() const noexcept { return what == problem::none; }
};

// Flags for `check`.
enum : std::uint32_t {
	// `--help` is an ordinary word: the owner opted out of generated help.
	check_no_help = 1u << 0,
};

[[nodiscard]] check_result check(const command_spec& spec, const word_list& words,
                                 check_visitor* visitor = nullptr, std::uint32_t flags = 0) noexcept;

// `name: unknown option '--x' (did you mean '--y'?)` and the rest, for a failed
// `check`, with no newline. `name` is the command and the subcommands named.
void describe(const command_spec& spec, const word_list& words, const check_result& result,
              tl::small_string& out);

// THE GENERATED HELP for `node` (#422): a man-like page -
//
//   Usage: music [OPTIONS] COMMAND        (or `usage` when it is given)
//
//   Play songs from ~/.config/lesh/sound
//
//   Commands:
//     play    play a song
//
//   Options:
//     -v, --volume LEVEL   volume
//
// `usage` replaces the generated usage line of the command itself, not a
// subcommand's.
void write_help(const command_spec& spec, index node, std::string_view usage, tl::small_string& out);

// The spelling an option is keyed by in a parsed view: its first long name
// without the dashes (`verbose` for `-v, --verbose`), else its first name's.
[[nodiscard]] std::string_view option_key(const command_spec& spec, index o) noexcept;

} // namespace lesh::spec
