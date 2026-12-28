#pragma once

// WHAT CHANGED IN THE USER'S REPOSITORY, FOR `git add` AND ITS KIND (#475).
//
// `git status` says it, asked aside like git's options (git_completion.h) and
// never waited for on a key: `ask` answers with the files there are, with "not
// yet", or with "offer the ordinary files".
//
// HOW LONG AN ANSWER IS GOOD. Until a command has run, the directory is another
// one, or `k_good` has passed: a program beside the shell may write a file at any
// time. Then the next question asks git again. A list that is open keeps the
// answer it was made from, however old.
//
// TWO RUNS MAKE ONE ANSWER. `git status -z` names every path from the top of the
// working tree, so `git rev-parse` first says where in it the shell stands, and
// where the repository is. It also says when there is no working tree here.
//
// WHAT GIT MAY DO. No index is written and no lock taken, nothing is fetched, and no
// submodule is looked into. Nothing that the repository's configuration names starts:
// `status` reads a copy without it (git_stand_in.h), which is a third run when the
// repository is new or its configuration has changed.

#include "leshper/state.h"
#include "leshtl/clock.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/completion_provider.h"
#include "ui/git_stand_in.h"

#include <chrono>
#include <cstdint>
#include <span>
#include <string_view>

namespace lesh::lua {
struct run_spec;
struct run_outcome;
}

namespace lesh::ui {

// What a `git status` of lesh's own has in common (#475, #515): no pager, no monitor
// program of the repository's, no lock taken, no question asked, nothing fetched,
// no trace written, and a process group and a time of its own.
void quiet_git(std::string_view program, std::string_view directory, double seconds,
               lua::run_spec& run);

class git_changes {
public:
	using clock = tl::steady_clock;
	static constexpr std::chrono::seconds k_good{2};
	// A run that takes longer is stopped, and git is not asked again in this
	// directory for `k_rest`.
	static constexpr double k_seconds = 5;
	static constexpr std::chrono::seconds k_rest{60};
	// About 160 bytes a file, so some 13,000 of them. A longer answer is none.
	static constexpr std::size_t k_most_output = std::size_t{2} * 1024 * 1024;

	// One path. The letters are git's: `M`, `A`, `D`, `T` (another type), `.` for
	// no change, `?` for a file git does not know, `U` in a conflict.
	struct change {
		std::uint32_t at = 0;
		std::uint32_t length = 0;
		char index = '.';
		char tree = '.';
		leshper::pager_kind kind = leshper::pager_kind::file;
		bool submodule = false;
	};

	// Where to ask: the shell's directory, and the `-C` values of the line.
	struct place {
		std::string_view directory;
		std::span<const std::string_view> inside;
	};
	enum class verdict : std::uint8_t { files, waiting, known };
	verdict ask(const place& where, source_patience waits, bool open);
	// A question nobody waits for yet.
	void ask_ahead(const place& where);

	[[nodiscard]] std::span<const change> changes() const noexcept {
		return {_changes.data(), _changes.size()};
	}
	// There is no commit yet: nothing to restore from.
	[[nodiscard]] bool unborn() const noexcept { return _unborn; }
	// From the directory asked about, with no `/` at its end: `a`, `../a`. Empty
	// for that directory itself, which is new as a whole.
	[[nodiscard]] std::string_view path(const change& one) const noexcept {
		return std::string_view{_text}.substr(one.at, one.length);
	}

	// A run is owed. `put` describes it, for `program`.
	[[nodiscard]] bool owed() const noexcept {
		return _stage == stage::owed || _stage == stage::placed || _stage == stage::copied;
	}
	void put(std::string_view program, lua::run_spec& run);
	// It ended, or (null) did not start. True when the question is answered.
	bool answered(const lua::run_outcome* outcome);

	void command_boundary() noexcept;
	// Without one there is no answer.
	void set_stand_ins(git_stand_ins* stand_ins) noexcept { _stand_ins = stand_ins; }

	using clock_fn = clock::time_point (*)();
	void set_clock(clock_fn now) noexcept { _now = now; }

private:
	enum class stage : std::uint8_t {
		none,
		owed,
		placing,  // `rev-parse` runs
		placed,   // the settings are owed
		copying,  // `config` runs
		copied,
		looking,  // `status` runs
		known,
		failed,
	};
	void begin(const place& where);
	[[nodiscard]] bool holds(const place& where) const noexcept;
	[[nodiscard]] bool running() const noexcept {
		return _stage == stage::placing || _stage == stage::copying || _stage == stage::looking;
	}
	[[nodiscard]] bool resting(clock::time_point now) const noexcept;
	bool read(std::string_view output);
	void add(std::string_view path, change one);

	stage _stage = stage::none;
	bool _outdated = false;   // the run in flight is for a question given up
	bool _fell_back = false;  // the open list was made without the answer
	tl::small_string _directory;
	tl::vector<tl::small_string> _inside;
	bool _unborn = false;
	git_stand_ins* _stand_ins = nullptr;
	git_place _place;
	tl::small_string _stand_in;
	tl::small_string _prefix;  // `src/ui/`, or empty at the top
	tl::vector<change> _changes;
	tl::small_string _text;
	clock::time_point _at{};
	tl::small_string _slow;  // the directory that took too long
	clock::time_point _rests_until{};
	clock_fn _now = &clock::now;
};

} // namespace lesh::ui
