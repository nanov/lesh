#pragma once

#include "leshtl/arena.h"
#include "leshtl/string.h"

#include "runtime/shell_state.h"

#include <cstdint>
#include <string_view>

// History expansion, `!!`, `!$` and `^a^b^`, of a line typed at the prompt:
// zsh's hist.c, histsubchar and what it calls (#347). Under banghist only, and
// only for a line that holds a `!` or starts with a `^`, or with what $histchars
// has in their place.
namespace lesh::runtime {

class command_runner;

enum class history_answer : std::uint8_t {
	unchanged,  // `run` is untouched: the line as it was typed
	expanded,   // `run` is the line to run, `shown` the one to show and to record
	quiet,      // the same, and there is nothing to show: only a `\!` lost its backslash
	print_only, // `:p`: `shown` is recorded, and nothing runs
	failed,     // reported, and nothing runs
};

// Whether the `!` of a `$!` is the parameter's, by what is `behind` it (#513): no
// event is meant by `$!)` or `$!|`, where zsh looks for one. `$!!`, `$!foo` and
// `$!$` are events, as there, and `$!-` before a digit.
[[nodiscard]] constexpr bool ends_parameter(std::string_view behind, char bang) noexcept {
	if (behind.empty())
		return true;
	const auto digit = [behind](size_t at) { return behind.size() > at && behind[at] >= '0' && behind[at] <= '9'; };
	const char next = behind[0];
	const char lower = static_cast<char>(next | 0x20);
	if (next == '-')
		return !digit(1);
	return !(lower >= 'a' && lower <= 'z') && !digit(0) && static_cast<unsigned char>(next) < 0x80 &&
	       next != bang && std::string_view{"$?#{*^:%_"}.find(next) == std::string_view::npos;
}
// Whether one `!` of the line may be an event: false when each is that of a `$!`.
[[nodiscard]] bool holds_history_mark(std::string_view line, char bang) noexcept;

// Whether the line can hold an expansion at all: the one test a line without
// one pays.
[[nodiscard]] inline bool may_expand_history(
	std::string_view line, shell_state::history_characters marks) noexcept {
	if (marks.bang == '\0') [[unlikely]]
		return false;
	return holds_history_mark(line, marks.bang) ||
	       (marks.hat != '\0' && (line.starts_with(marks.hat) ||
	                              (line.starts_with(' ') && line.find(marks.hat) != std::string_view::npos)));
}

// The same with the shell's options: banghist, and what $histchars says.
[[nodiscard]] inline bool expands_history(const shell_state& state, std::string_view line) noexcept {
	constexpr auto banghist = static_cast<size_t>(zsh_opt::row("banghist"));
	return state.zsh_option_on(banghist) && may_expand_history(line, state.history_marks());
}
// And for a line of the editor's, where the bash preset has no expansion.
[[nodiscard]] inline bool editor_expands_history(const shell_state& state,
                                                 std::string_view line) noexcept {
	return state.current_emulation().shell != emulation::bash && expands_history(state, line);
}

// A `trial` reports nothing and leaves nothing for the next line: what `:&` and
// `!%` go by stays as it was.
[[nodiscard]] history_answer expand_history(shell_state& state, command_runner& runner,
                                            tl::buffer_pool& pool, std::string_view line,
                                            tl::string& run, tl::string& shown,
                                            bool trial = false);

} // namespace lesh::runtime
