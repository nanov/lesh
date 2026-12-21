// The loop's half of a suspended Lua key binding (#259): the programs
// `lesh.run` asked for, run while the loop goes on reading keys, and the
// `lua_resume` that hands each binding its answer. See `event_loop::attach_lua`.

#include "ui/loop.h"

#include "lua/key_bindings.h"
#include "lua/run.h"
#include "lua/runtime.h"
#include "runtime/shell_state.h"
#include "substrate/log.h"

#include <csignal>

namespace lesh::ui {

lua::key_bindings* event_loop::lua_bindings() const noexcept {
	return _lua != nullptr ? _lua->bindings() : nullptr;
}

lua::jobs* event_loop::lua_jobs() const noexcept {
	return _lua != nullptr ? _lua->shell_jobs() : nullptr;
}

// ONE CHILD-PROCESS PATH (#316): a `lesh.run` without `tty` is a job its task
// waits on (`key_bindings::run_as_job`), read, reaped and polled with the
// other jobs and resumed by `wake` like a `job:wait`. Only `tty = true` is the
// loop's own, because only the loop can hand the terminal over.
void event_loop::start_lua_runs() {
	_lua_requested = false;
	lua::key_bindings* const bindings = lua_bindings();
	if (bindings == nullptr)
		return;
	std::uint32_t slot = 0;
	const lua::run_spec* spec = nullptr;
	// The generation the binding's first half left - `buf:changed()` on
	// resume compares with it.
	while (bindings->take_request(slot, spec, _state.gen.value())) {
		if (spec->tty) {
			run_lua_on_tty(slot, *spec);
			continue;
		}
		// Never started: the answer is `nil, err`, owed at once.
		if (!bindings->run_as_job(slot, *spec))
			++_lua_resumes_owed;
	}
}

void event_loop::run_lua_on_tty(std::uint32_t slot, const lua::run_spec& spec) {
	lua::key_bindings* const bindings = lua_bindings();
	// A BOUND FUNCTION'S ORDER (`run_bound_function`): the frame goes, the
	// emitters park and the terminal is handed back, the child runs in the
	// shell's own process group - the foreground one - and the editor comes
	// back with a full repaint.
	erase_frame();
	quiesce();
	assert_quiesced();
	lua::run_outcome& outcome = bindings->outcome_of(slot);
	if (spec.command.has_value()) {
		// `lesh.cmd` (#316): the shell runs it, with the terminal it now has.
		outcome.clear();
		outcome.started = true;
		outcome.code = _lua->run_command(*spec.command);
	} else
		lua::run_blocking(spec, bindings->shell(), outcome);
	// THE CHILD SHARED THE SHELL'S GROUP, so a Ctrl-C typed at it reached the
	// shell's handler too. It was the child's to answer, and it did.
	bindings->shell().signals().discard_pending(SIGINT);
	const bool ending = _stopping || _exiting;
	resume_after_execution();
	if (ending) {
		_exiting = true;
		return;
	}
	bindings->complete(slot, outcome);
	++_lua_resumes_owed;
	// The keys typed after the bound key were typed for the line the binding
	// is about to change: behind its answer, as a bound function's are.
	owe_lua_resumes();
	take_walk_tail(_events);
}

void event_loop::owe_lua_resumes() {
	// ONLY AT THE PROMPT. A command or a pick has the terminal, and the resume
	// is an edit to a line that is not on screen; it waits for the editor.
	if (_lua_resumes_owed == 0 || _registry == nullptr || _phase != phase::editing || _picking)
		return;
	if (_lua_resume_action == 0)
		_lua_resume_action = leshper::intern_timer_action(*_registry, lua::kResumeAction);
	for (; _lua_resumes_owed > 0; --_lua_resumes_owed)
		_events.push_back(leshper::timer_fired{0, _lua_resume_action});
}

bool event_loop::interrupt_lua_runs() {
	lua::jobs* const jobs = lua_jobs();
	if (jobs == nullptr || !jobs->interrupt_runs())
		return false;
	lua::key_bindings* const bindings = lua_bindings();
	// ANSWERED HERE: the shell's handler saw the same Ctrl-C, and a flag left
	// pending would abandon the next command the user runs.
	bindings->shell().signals().discard_pending(SIGINT);
	return true;
}

} // namespace lesh::ui
