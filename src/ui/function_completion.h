#pragma once

// TAB AND THE COMPLETIONS THE USER'S FILES REGISTERED (#487): bash's `complete`,
// and through the same door zsh's `compdef` once there is one
// (runtime/shell_completion.h).
//
// A SHELL FUNCTION IS NOT RUN WHERE THE COMPLETER ASKS. The completer is called
// from an action, in the middle of an editor's step, and the function runs as
// every other shell code of the editor's does: from the loop, with the reactors
// parked (`event_loop::run_in_place`). So the first question of a Tab finds that
// there is a function and waits, the loop runs it, and the action that asked is
// run again and finds the answer here. That is #475's way for a program that has
// not answered, without the clock: the function ends or Ctrl-C ends it.
//
// ONLY A KEY ASKS. A pause in the typing leaves such a word alone, and so does
// a letter typed into the open list that the answer does not cover.

#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "substrate/completion_reply.h"
#include "ui/line_context.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lesh::runtime {
class shell_state;
class tree_walking_executor;
}

namespace lesh::ui {

struct completion_query;

class function_completions {
public:
	function_completions(runtime::shell_state& state, runtime::tree_walking_executor& executor) noexcept;
	~function_completions();
	LESH_TL_CLASS_HEAP

	function_completions(const function_completions&) = delete;
	function_completions& operator=(const function_completions&) = delete;

	enum class says : std::uint8_t {
		nothing,      // no function for this word: the other sources answer
		left_to_key,  // there is one, and this question may not run it
		run_first,    // `run` has to be called, and the question asked again
		answered,     // `answer` is about this word
	};
	[[nodiscard]] says ask(const completion_query& query, const line_context::place& at);

	// For a question that got `run_first`: false when Ctrl-C ended it.
	bool run();

	// The last answer, for the line it was asked on. `begin` is where its command
	// begins there, `cursor` where the word ended that it was asked about.
	[[nodiscard]] const completion_reply& answer() const noexcept { return _reply; }
	[[nodiscard]] std::size_t begin() const noexcept { return _begin; }
	[[nodiscard]] std::size_t cursor() const noexcept { return _cursor; }

private:
	[[nodiscard]] completion_question question() const noexcept;
	// Whether the line is the answered one with a longer word, and the answer has
	// something for that word.
	[[nodiscard]] bool covers(std::string_view line, std::size_t cursor) const noexcept;

	runtime::shell_state& _state;
	runtime::tree_walking_executor& _executor;
	completion_reply _reply;
	tl::small_string _line;  // the whole of it
	std::size_t _cursor = 0;
	std::size_t _begin = 0, _end = 0;  // the command
	std::uint8_t _place = 0;
	bool _answered = false;
};

} // namespace lesh::ui
