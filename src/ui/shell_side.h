#pragma once

#include "leshtl/heap.h"
#include "leshtl/string.h"
// A-5: what the editing session needs from the shell, and nothing more
// (ADR-0009, #134, #136).
//
// THIS WAS THE BOTTOM HALF OF `shell_actor.h` UNTIL #201, and it is what
// survived that file: the actor, its three latest-wins slots, its condition
// variable and the `shell` topic they answered on are gone, because there is no
// second thread to reach across. `event_loop` calls the two methods below
// DIRECTLY, on the one thread the interactive shell has, and this interface is
// unchanged - the same two methods, the same contract, the same twelve-line
// fake in every test.
//
// WHY IT IS STILL AN INTERFACE now that both sides are in `lesh_ui` and the
// call is a call. Not a link rule - `lesh_ui` links `lesh_runtime` - but the
// reason it was written for: THE LOOP MUST BE DRIVABLE WITH NO SHELL BEHIND IT,
// which is what every test in `ui_loop_tests.cpp` does. A direct call into
// `shell_state` would make a shell a prerequisite for editing at all.
//
// TWO METHODS, and their narrowness is the decision. Everything else the shell
// knows stays HOST-SIDE in `shell_knowledge` - stamped on the token for a
// reactor, read directly by the completer - and never crosses to the editor as
// itself; what crosses is `leshper::host`, the one door, and never a call. What
// is here is only what has to BE a call, and the rule that decides it is that
// both of these RUN CODE: they change the world, and the world is the shell's.
// #139 added a third for the completer's name list and #151 took it away again,
// once the owner's reading of ADR-0009 made the direct read legal - which is the
// rule holding rather than being bent.

#include <cstdint>
#include <string_view>

namespace lesh::ui {

// What `run_function` gets for a `zle -F` handler (#486), before its arguments.
// A command of `sched` (#347); its text follows.
inline constexpr std::string_view kScheduledCommand = "\x01lesh scheduled ";
inline constexpr std::string_view kDescriptorHandler = "\x01lesh descriptor ";
// A widget (#488): what runs is in the line console's `call`.
inline constexpr std::string_view kWidgetCall = "\x01lesh widget";
// The traps of the signals that came while the line was edited.
inline constexpr std::string_view kTraps = "\x01lesh traps";
// The completion function a Tab asked for (#487).
inline constexpr std::string_view kCompletion = "\x01lesh completion";

struct terminal_caps;

// Both run ON THE CALLING THREAD, synchronously, with nothing else of the
// shell's running - and since #201 the calling thread is the loop's, which is
// main. Neither may touch the terminal: the loop has restored the modes and
// given up the foreground group before `execute` is called, and an action's
// `port_call` runs with the EDITOR'S modes still in force - fish #7770, never
// re-enable ECHO around an action's shell code.
class shell_side {
public:
	virtual ~shell_side() = default;
	LESH_TL_CLASS_HEAP

	// Runs an accepted command line to completion. Answers its exit status.
	//
	// The fork happens inside here, on this thread, which is the main thread and
	// since #202 the only one - and it is legal because the loop has already
	// parked the emitters and given the terminal back before it made the call. The child claims the terminal
	// itself between fork and exec, so nothing here needs anybody's cooperation
	// on process groups.
	virtual std::int32_t execute(std::string_view line) = 0;

	// #92's port: runs an action's shell code. Answers its status.
	//
	// Lane discipline is the implementation's, not this interface's: builtins
	// and functions in-process, externals through spawn, fork-requiring forms
	// refused loudly. What this seam fixes is only that the call is synchronous
	// from the action's point of view, which is #92's contract - and since #201
	// it is synchronous by being a call rather than by a round trip that ends in
	// one.
	virtual std::int32_t port_call(std::string_view code) = 0;

	// `bind -x` (#186): run the shell function `name` with the terminal, the way
	// `execute` runs a line - same thread, same execution mode, same handoff -
	// but as an editor action rather than a command: nothing is recorded in the
	// history and `$?` is left as the last command set it. The loop has already
	// opened the editor console, so `$BUFFER` and friends mean something for the
	// length of the call.
	//
	// NOT PURE, and the default is the honest one for a shell side that has no
	// functions to run - every fake in the loop's tests is one.
	// A name that starts with `kDescriptorHandler` is `zle -F`'s: its arguments,
	// a newline and the function.
	virtual std::int32_t run_function(std::string_view name) {
		(void)name;
		return 127;
	}

	// THE PROBE ANSWERED (#410): the terminal named itself, or the batch
	// closed. The session hands the host and the colour depth to the builtin
	// context (#433). Called from the loop's turn, at most a few times a
	// session; the default ignores it, as every fake in the loop's tests does.
	// An `exec` comes next (`cooperation::on_exec`).
	virtual void before_exec() noexcept {}

	// `zle reset-prompt` (#488): the prompts made again, now.
	virtual void render_prompt() {}

	virtual void terminal_probed(const terminal_caps& caps) { (void)caps; }

	// THE TERMINAL'S EVENTS (#410): `LESH_HOOK_TERM_CAPS` once the probe has
	// answered, `LESH_HOOK_COLOR_SCHEME` (status 1 dark, 2 light) on a DSR 997,
	// `LESH_HOOK_FOCUS` (status 1 focused, 2 not) on a CSI I / CSI O.
	// `terminal_hooked` is the whole cost when nobody listens; `terminal_event`
	// runs the subscribers, at the prompt, between two turns' keys. Both
	// default to nobody, as every fake in the loop's tests has.
	[[nodiscard]] virtual bool terminal_hooked(std::uint32_t event) const {
		(void)event;
		return false;
	}
	virtual void terminal_event(std::uint32_t event, std::int32_t status) {
		(void)event;
		(void)status;
	}

	// The function that just ran gave the line up: a Ctrl-C ended it, or a trap.
	[[nodiscard]] virtual bool line_given_up() const noexcept { return false; }
	// Whether the line that is being cancelled ends with `^C`: no trap ended it.
	[[nodiscard]] virtual bool given_up_by_ctrl_c() const noexcept { return true; }
	// Nothing comes of it: the function was not the line's.
	virtual void keep_line() noexcept {}

	// A CHILD CHANGED STATE WHILE THE LINE IS EDITED (#275): what to say of the
	// shell's jobs, above the line, under `notify`. False when there is nothing.
	virtual bool job_news(tl::string& out) {
		(void)out;
		return false;
	}

	// HOW LONG THE LAST `execute` RAN (#409's notification after a long
	// command), in milliseconds: the time the session already measures for the
	// prompt's `duration` module and the history, read back - no clock of the
	// loop's own. 0 for a line that ran nothing. Read only while
	// `lesh.terminal.notify` is on; the default is the fakes' nothing.
	[[nodiscard]] virtual std::uint64_t last_duration_ms() const { return 0; }
};

} // namespace lesh::ui
