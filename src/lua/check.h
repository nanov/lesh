#pragma once

// `leshper lua check` (#277, ADR-0013): what a dry run of a config counted.
//
// A CHECK RUNS THE CONFIG FOR REAL, AGAINST A SCRATCH WORLD. The host builds a
// fresh shell state, editor registry and prompt engine - what a new shell would
// give init.lua - and runs the file against them with a `check_counts`
// attached, so every setter goes through the same verbs and is checked the same
// way, and lands in tables that are thrown away after. What reaches outside the
// process is stubbed rather than scratched: with `check_counts` attached,
// `lesh.cmd` and `lesh.run` are counted and not run, a timer is counted and not
// armed, and `lesh.job` is counted and answers `nil, "not started (check)"`.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <string>

namespace lesh::lua {

struct check_counts {
	std::size_t options = 0;
	std::size_t variables = 0;
	std::size_t env = 0;
	std::size_t theme = 0;      // `LESH_COLOR_*`, which `lesh.theme.set` writes
	std::size_t aliases = 0;
	std::size_t keymaps = 0;
	std::size_t keys = 0;
	std::size_t actions = 0;
	std::size_t hooks = 0;
	std::size_t builtins = 0;
	std::size_t modules = 0;    // prompt modules
	std::size_t prompts = 0;
	std::size_t timers = 0;
	std::size_t jobs = 0;
	std::size_t reactors = 0;
	std::size_t lazy = 0;
	std::size_t commands = 0;   // `lesh.cmd`, not run
	std::size_t programs = 0;   // `lesh.run`, not run
	// Every warning, as `lesh.api.report` was handed it (no `lesh: ` prefix).
	// STILL `std::string` elements (#350 stage 6c-2): `ui/lua_check.cpp` walks
	// them as `const std::string&`, which any other element type turns into a
	// temporary per warning (-Wrange-loop-construct, an error in release), and
	// `src/ui` is stage 6c-1's. When that loop changes, they are small_strings.
	tl::vector<std::string> warnings;

	// "4 options, 2 env, 1 lesh.cmd (not run)": the non-zero counts, in this
	// struct's order, or "nothing" when every count is zero.
	[[nodiscard]] tl::small_string summary() const;
};

} // namespace lesh::lua
