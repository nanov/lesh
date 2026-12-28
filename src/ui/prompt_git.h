#pragma once

// THE PROMPT'S QUESTION TO GIT (#515): is something uncommitted, and how far is the
// upstream. The modules are in ui/prompt/module_git.h; this holds what git said
// last and what it is asked next, and the session runs it.
//
// THE PROMPT NEVER WAITS. It is drawn with what is known, git is asked behind that
// frame, and the prompt is drawn again when the answer changes it. A prompt
// without such a module asks nothing (`prompt::engine::needs`), and so does one in
// a folder that is in no repository.
//
// UNTIL GIT HAS ANSWERED the last answer of the same repository stands, for most
// commands change nothing and a mark that went and came back at every Enter would
// flicker. In another repository there is nothing until the first answer. "The same"
// is the nearest folder upwards that has a `.git`, as the branch module walks.
//
// ONE QUESTION AT A TIME. An accepted line ends it, whatever it said is void, and
// the prompt after the line asks anew. A question that takes longer than
// `k_seconds` is stopped, and the repository is left alone for `k_rest`.
//
// A REPOSITORY CANNOT RUN ANYTHING HERE. `git status` starts programs that the
// repository's own configuration names: a file system monitor, and the filters of
// changed files. Its files may be somebody else's while their owner is the user (an
// unpacked archive), so git's `safe.directory` does not help. Therefore TWO RUNS.
// The first asks git which filters are configured, and where; the second is the
// status with the monitor off and every filter off that the repository itself
// brought. Those of the user and of the system, git-lfs for one, still run. Nothing
// is fetched, by no protocol, for a promised object. Needs git 2.26; an older one
// gives no marks.

#include "leshtl/clock.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/prompt/module.h"

#include <chrono>
#include <cstdint>
#include <string_view>

namespace lesh::lua {
struct run_spec;
struct run_outcome;
}

namespace lesh::ui {

class local_paths;

class prompt_git {
public:
	using clock = tl::steady_clock;
	static constexpr double k_seconds = 5;
	static constexpr std::chrono::seconds k_rest{60};
	// A repository with more filters of its own than this is not asked about.
	static constexpr std::size_t k_most_filters = 32;

	// A prompt is drawn in `directory`, with modules that need `needs`. `anew`: a
	// command has run, so git is to be asked again. True when the program that runs
	// for the question before is to be stopped.
	bool at_prompt(std::string_view directory, std::uint8_t needs, bool anew, local_paths& paths);
	// What the modules may show now.
	[[nodiscard]] const prompt::git_facts& facts() const noexcept { return _facts; }

	// A run is owed. `put` describes it, with the `git` of `path`; false when there is
	// none, and then the question is over.
	[[nodiscard]] bool owed() const noexcept {
		return _stage == stage::owed || _stage == stage::filtered;
	}
	bool put(std::string_view path, local_paths& paths, lua::run_spec& run);
	// It ended, or (null) did not start. The next run may be `owed`.
	void answered(const lua::run_outcome* outcome);
	// The line is accepted: no question any more, and the facts stay.
	void drop() noexcept { _stage = stage::none; }
	// A question is owed or on its way.
	[[nodiscard]] bool asking() const noexcept { return _stage != stage::none; }
	// The dropped one from the start.
	bool again() noexcept {
		_stage = _top.empty() ? stage::none : stage::owed;
		return owed();
	}

	using clock_fn = clock::time_point (*)();
	void set_clock(clock_fn now) noexcept { _now = now; }

private:
	enum class stage : std::uint8_t { none, owed, filters, filtered, status };

	void find_top(std::string_view directory, local_paths& paths);
	bool find_program(std::string_view path, local_paths& paths);
	bool read_filters(std::string_view output);
	void read_status(std::string_view output);

	stage _stage = stage::none;
	std::uint8_t _needs = 0;
	prompt::git_facts _facts;
	tl::small_string _top;       // the repository; empty outside one
	tl::small_string _scratch;
	tl::vector<tl::small_string> _filters;  // the repository's own, by name
	tl::small_string _path;      // the $PATH `_program` was found in
	tl::small_string _program;
	tl::small_string _slow;      // the repository that took too long
	clock::time_point _rests_until{};
	clock_fn _now = &clock::now;
};

} // namespace lesh::ui
