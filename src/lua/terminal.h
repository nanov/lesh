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

#include <cstdint>
#include <string_view>

namespace lesh::lua {

struct terminal_settings {
	bool marks = true;    // OSC 133 A/P/B at the prompt, C and D round a command
	bool cwd = true;      // OSC 7 at every prompt and on `cd`
	bool title = true;    // OSC 2: the directory at the prompt, the command while it runs
	bool cursor = false;  // DECSCUSR: a bar to type, a block in vi command mode
	bool steady = false;  // with `cursor`: the steady shapes rather than blinking ones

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
	return nullptr;
}

} // namespace lesh::lua
