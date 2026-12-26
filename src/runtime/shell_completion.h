#pragma once

// WHAT TAB ASKS THE SHELL'S OWN COMPLETIONS (#487): what a completion file
// registered, bash's `complete` today. The editor finds the command and the
// cursor, this runs the shell code and says what may stand there.
//
// ONE DOOR FOR EVERY SUCH SYSTEM. zsh's `compdef` functions, when lesh has the
// builtins they call, are a second table behind these two calls: what they are
// told differs, the question and the answer do not.
//
// NOTHING IS PAID WITHOUT ONE: `completion_registered` is a load and a test while
// no table exists. builtin_complete.cpp has the rest.

#include "runtime/bash_tables.h"
#include "runtime/shell_state.h"
#include "substrate/completion_reply.h"

namespace lesh::runtime {

[[nodiscard]] bool finds_completion(const shell_state& state, const completion_question& asked) noexcept;

// Whether shell code has something to say about it. Runs nothing.
[[nodiscard]] inline bool completion_registered(const shell_state& state,
                                                const completion_question& asked) noexcept {
	return state.bash_tables_or_null() != nullptr && finds_completion(state, asked);
}

// Runs it, as a command of the shell: what it assigns stays.
void run_completion(shell_state& state, const completion_question& asked, completion_reply& into);

} // namespace lesh::runtime
