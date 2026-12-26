#pragma once

#include "leshtl/arena.h"
#include "leshtl/string.h"

#include <cstdint>
#include <string_view>

// History expansion, `!!`, `!$` and `^a^b^`, of a line typed at the prompt:
// zsh's hist.c, histsubchar and what it calls (#347). Under banghist only, and
// only for a line that holds a `!` or starts with a `^`.
namespace lesh::runtime {

class shell_state;
class command_runner;

enum class history_answer : std::uint8_t {
	unchanged,  // `run` is untouched: the line as it was typed
	expanded,   // `run` is the line to run, `shown` the one to show and to record
	quiet,      // the same, and there is nothing to show: only a `\!` lost its backslash
	print_only, // `:p`: `shown` is recorded, and nothing runs
	failed,     // reported, and nothing runs
};

// Whether the line can hold an expansion at all: the one test a line without
// one pays.
[[nodiscard]] inline bool may_expand_history(std::string_view line) noexcept {
	return line.find('!') != std::string_view::npos || line.starts_with('^') ||
	       (line.starts_with(' ') && line.find('^') != std::string_view::npos);
}

[[nodiscard]] history_answer expand_history(shell_state& state, command_runner& runner,
                                            tl::buffer_pool& pool, std::string_view line,
                                            tl::string& run, tl::string& shown);

} // namespace lesh::runtime
