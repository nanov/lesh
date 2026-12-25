// The loop's half of a suspended Lua key binding (#259): the programs
// `lesh.run` asked for, run while the loop goes on reading keys, and the
// `lua_resume` that hands each binding its answer. See `event_loop::attach_lua`.

#include "ui/loop.h"
#include "ui/clipboard.h"

#include "lua/callbacks.h"
#include "lua/key_bindings.h"
#include "lua/run.h"
#include "lua/runtime.h"
#include "runtime/abi.h"
#include "runtime/shell_state.h"
#include "leshtl/decimal.h"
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
		if (spec.command_is_file)
			outcome.started = _lua->source_file(*spec.command, outcome.error);
		else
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

// --- lesh.term (#410) ----------------------------------------------------------

void event_loop::hook_subscribed(std::uint32_t event, std::size_t seq) noexcept {
	// ALREADY ANSWERED: a late `term_caps` handler is not left waiting for an
	// answer that has come and gone. It gets it at the end of this turn, or of
	// the first one at the prompt - it alone, as `lesh.lazy`'s late handlers do.
	if (event == LESH_HOOK_TERM_CAPS && _caps.answered)
		_term_caps_late = std::min(_term_caps_late, seq);
	// The first `color_scheme` handler turns 2031 on now, not at the next
	// prompt; written at once only while the editor owns the terminal.
	if (event == LESH_HOOK_COLOR_SCHEME && _options.manage_terminal)
		(void)_terminal.set_mode(terminal_mode::color_scheme_reports, true);
	if (event == LESH_HOOK_FOCUS && _options.manage_terminal
	    && _caps.focus_reporting != capability::no)
		(void)_terminal.set_mode(terminal_mode::focus_reporting, true);
}

void event_loop::deliver_terminal_events() {
	const bool answered = std::exchange(_term_caps_owed, false);
	const std::size_t late = std::exchange(_term_caps_late, kNoLateHandler);
	const bool scheme = std::exchange(_color_scheme_owed, false);
	const bool focus = std::exchange(_focus_owed, false);
	if (_shell == nullptr)
		return;
	if (answered) {
		_shell->terminal_event(LESH_HOOK_TERM_CAPS, 0);
	} else if (late != kNoLateHandler && _lua != nullptr && _lua->shell_callbacks() != nullptr) {
		lesh_hook_event ev{};
		ev.event = LESH_HOOK_TERM_CAPS;
		const int kept = _lua->shell().last_status();
		_lua->shell_callbacks()->deliver_since(late, ev);
		_lua->shell().set_last_status(kept);
	}
	if (scheme && _caps.color_scheme != 0)
		_shell->terminal_event(LESH_HOOK_COLOR_SCHEME, _caps.color_scheme);
	if (focus && _focus != 0)
		_shell->terminal_event(LESH_HOOK_FOCUS, _focus);
	// What a handler changed - a theme, a setting - is drawn by this turn's
	// render.
	_needs_render = true;
}

bool event_loop::write_osc(std::uint32_t n, std::string_view text) {
	if (_fds.output < 0 || _exiting)
		return false;
	// AT THE PROMPT the frame is on the screen and its bytes are the loop's:
	// the sequence rides the next frame's write, inside its synchronized
	// update, so it can never land between two halves of a frame.
	const bool framed = _phase == phase::editing;
	tl::small_string now;
	tl::small_string& into = framed ? _osc_owed : now;
	into.append(std::string_view{"\x1b]"});
	into.append(tl::decimal{static_cast<unsigned long long>(n)}.view());
	into.push_back(';');
	into.append(text);
	into.append(std::string_view{"\x1b\\"});
	if (framed) {
		_needs_render = true;
		return true;
	}
	// A COMMAND, A HOOK OR THE BOUNDARY has the screen: no frame to keep
	// whole, so the bytes go now.
	return write_all(_fds.output, now);
}

lua::clipboard_outcome event_loop::write_clipboard(std::string_view text) {
	using outcome = lua::clipboard_outcome;
	if (_fds.output < 0 || _exiting)
		return outcome::no_terminal;
	if (text.size() > kClipboardLimit)
		return outcome::too_large;
	if (!_options.terminal.protocols)
		return outcome::turned_off;
	if (clipboard_refused(_caps))
		return outcome::not_supported;
	// Where an osc goes (`write_osc`): with the next frame at the prompt, at
	// once otherwise. Encoded straight into that one buffer.
	const bool framed = _phase == phase::editing;
	tl::small_string now;
	tl::small_string& into = framed ? _osc_owed : now;
	const std::size_t at = into.size();
	into.resize(at + osc52_size(text.size()));
	encode_osc52(text, into.data() + at);
	if (framed) {
		_needs_render = true;
		return outcome::written;
	}
	return write_all(_fds.output, now) ? outcome::written : outcome::no_terminal;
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
