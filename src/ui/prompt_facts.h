#pragma once

// THE FACTS A PROMPT IS A FUNCTION OF, as the shell hands them over: the session's
// at every prompt, and `leshper prompt NAME`'s for the one it shows (#514).

#include "leshtl/small_string.h"
#include "ui/prompt/prompt.h"

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string_view>
#include <unistd.h>

namespace lesh::ui {

// `prompt::state` is a bundle of VIEWS, and the tick path re-reads it
// milliseconds or minutes after the shell side filled it in - so the bytes
// behind those views cannot be a temporary, a `shell_state` lookup's return, or
// anything else with a lifetime shorter than the session. This struct is where
// they live. It is a member of the session's, filled at the boundary, inside the
// window where the shell owns its state, and read from a turn between prompts.
struct prompt_facts {
	tl::small_string pwd;
	tl::small_string home;
	tl::small_string host;
	ui::prompt::git_facts git;
	bool* no_repository = nullptr;

	int status = 0;
	std::size_t jobs = 0;
	std::uint64_t duration_ms = 0;
	std::uint64_t tick = 0;
	std::uint8_t hours = 0;
	std::uint8_t minutes = 0;
	std::uint8_t seconds = 0;

	// The variable door, filled with the shell's at the boundary and NULLED on the
	// tick path - see `session::prompt_tick`, which is where the reasoning is.
	bool (*getvar)(const void*, std::string_view, std::string_view&) = nullptr;
	const void* getvar_ctx = nullptr;

	[[nodiscard]] ui::prompt::state view() const noexcept {
		ui::prompt::state facts;
		facts.pwd = pwd;
		facts.home = home;
		facts.host = host;
		facts.git = git;
		facts.no_repository = no_repository;
		// EMPTY, and deliberately: the vi-mode indicator's context tweak is v2's
		// (§6.10, recorded on #156). A `mode` module placed today renders nothing
		// rather than rendering a guess.
		facts.mode = std::string_view{};
		facts.status = status;
		facts.jobs = jobs;
		facts.duration_ms = duration_ms;
		facts.tick = tick;
		facts.hours = hours;
		facts.minutes = minutes;
		facts.seconds = seconds;
		// A REAL PROMPT MAY TOUCH THE FILESYSTEM. §6.10's floor is kept by the
		// budget inside the module, not by refusing it here: `fs_allowed` false is
		// for the `constexpr` default table, whose whole evaluation has to be a
		// constant expression. This is a running shell.
		facts.fs_allowed = true;
		facts.getvar = getvar;
		facts.getvar_ctx = getvar_ctx;
		return facts;
	}
};

// The wall clock, which is what the `time` module shows. `localtime_r`
// rather than `localtime`: the tick path calls this too, and the non-`_r` form
// hands back a pointer into storage the next caller would reuse.
//
// ONLY WHEN SOMETHING SHOWS IT (#356). The first `localtime_r` in a process
// loads the time zone, ~0.23 ms of the first prompt, and `time` is the one
// module that reads these three fields - so a prompt without it never asks, and
// the zone loads the first time a prompt with a clock is drawn.
inline void fill_wall_clock(prompt_facts& into, std::uint8_t needs) noexcept {
	if ((needs & ui::prompt::need_clock) == 0)
		return;
	const std::time_t now = std::time(nullptr);
	std::tm parts{};
	if (::localtime_r(&now, &parts) == nullptr)
		return;
	into.hours = static_cast<std::uint8_t>(parts.tm_hour);
	into.minutes = static_cast<std::uint8_t>(parts.tm_min);
	into.seconds = static_cast<std::uint8_t>(parts.tm_sec);
}

// `gethostname` up to the first dot, asked once and only for a prompt that shows it.
inline void fill_host(prompt_facts& into, std::uint8_t needs) {
	if ((needs & ui::prompt::need_host) == 0 || !into.host.empty())
		return;
	char name[256] = {};
	if (::gethostname(name, sizeof name - 1) == 0)
		into.host.assign(std::string_view{name}.substr(0, std::string_view{name}.find('.')));
}

} // namespace lesh::ui
