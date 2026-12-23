#pragma once

// THE TERMINAL INTEGRATION'S SETTINGS (#405): what `lesh.terminal{}` writes
// and the line editor's host reads at every prompt. Plain data, owned by the
// host (`ui::loop_options::terminal`) and attached to the Lua runtime by the
// session; a runtime with none attached - a script, `lesh --check` - checks
// what it is given and applies nothing.
//
// THE DEFAULTS. `marks` and `cwd` are on: they are invisible on a terminal
// that does not read them and are what makes a terminal that does work
// (prompt jumps, output selection, new splits in the same directory).
// `title` is on: a terminal's tab otherwise says the last thing anything set,
// usually a program that has exited, and Ghostty's own integration sets it by
// default. `cursor` is off: a shape is a preference the terminal's own
// configuration already states, and overriding it is only worth it to a vi
// user, who turns it on.
//
// #409's signals. `status` (Rex's OSC 7501 program status) and `resume` (OSC
// 7577 program resume) are on: each is written only where the terminal said
// it reads it - `status` to Rex alone, `resume` only with a valid
// `OSC7577_TOKEN` - so elsewhere they cost a flag test. `progress` (OSC 9;4,
// a busy bar while a command runs) is off: it draws on the tab for every
// command, `ls` included, which is a taste the user opts into.

#include <cstdint>
#include <string_view>

namespace lesh::lua {

struct terminal_settings {
	bool marks = true;    // OSC 133 A/P/B at the prompt, C and D round a command
	bool cwd = true;      // OSC 7 at every prompt and on `cd`
	bool title = true;    // OSC 2: the directory at the prompt, the command while it runs
	bool cursor = false;  // DECSCUSR: a bar to type, a block in vi command mode
	bool steady = false;  // with `cursor`: the steady shapes rather than blinking ones
	bool status = true;     // OSC 7501 (Rex): idle at the prompt, working, error
	bool resume = true;     // OSC 7577: how a restored pane starts this lesh again
	bool progress = false;  // OSC 9;4: busy while a command runs, cleared at the prompt

	friend constexpr bool operator==(const terminal_settings&, const terminal_settings&) noexcept =
		default;
};

// The field a setting's name names, or null for no such setting.
[[nodiscard]] inline bool* terminal_setting(terminal_settings& settings,
                                            std::string_view name) noexcept {
	if (name == "marks")
		return &settings.marks;
	if (name == "cwd")
		return &settings.cwd;
	if (name == "title")
		return &settings.title;
	if (name == "cursor")
		return &settings.cursor;
	if (name == "steady")
		return &settings.steady;
	if (name == "status")
		return &settings.status;
	if (name == "resume")
		return &settings.resume;
	if (name == "progress")
		return &settings.progress;
	return nullptr;
}

} // namespace lesh::lua
