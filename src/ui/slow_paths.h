#pragma once

// WHAT THE PROMPT ASKS ABOUT FILES THAT MAY NOT ANSWER (#474).
//
// The highlighter and the completer look at files between two keys, on the one
// thread the prompt has. What `local_paths` lets through is asked there. The rest
// is asked by a child process with a time limit, or not at all, so that a server
// that is gone costs a colour or a candidate and never the prompt.
//
// WHILE TYPING nothing waits: `is_command` answers what is known, and a word about
// which nothing is known stays plain until the child has said.
//
// A KEY MAY ASK A SLOW DISK. The completer reads such a directory itself, as ever,
// but only after a child has read it just now; until then the completion waits as
// it does for git (#475), with the keys and Ctrl-C at work. What is left is a
// server that goes between the two.
//
// A MOUNT THAT DID NOT ANSWER RESTS: nobody asks about it again for a while,
// unless a key names a path on it. There is one child at a time.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "leshper/effect.h"
#include "leshtl/clock.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/local_paths.h"
#include "ui/shell_knowledge.h"

namespace lesh::lua {
struct run_spec;
struct run_outcome;
}

namespace lesh::ui {

// Whether `path` is a file `exec` would run. Waits for whatever disk it is on.
[[nodiscard]] bool runs(const char* path) noexcept;

class slow_paths {
public:
	// `shell` says where a relative path begins; borrowed.
	explicit slow_paths(const shell_knowledge* shell) noexcept : _shell(shell) {}

	using clock = tl::steady_clock;
	// How long a child's reading of a directory lets the prompt read it too. A
	// disk that sleeps does so after minutes; a server goes when it goes.
	static constexpr std::chrono::seconds k_good_network{2};
	static constexpr std::chrono::seconds k_good_disk{30};
	static constexpr double k_seconds = 2;  // then the child is stopped
	static constexpr std::chrono::seconds k_rest{30};
	static constexpr std::size_t k_most = 64;  // questions kept at once

	// Whether looking `path` up asks the prompt's thread to wait for nothing.
	[[nodiscard]] bool local(std::string_view path) {
		return _table.reaches(path.empty() ? "." : path, directory());
	}

	// For a line being typed, and for its last frame: whether `exec` would run
	// `path`, NUL-terminated. No value is "nobody knows"; then a child is asked
	// (with `asks`), and `on_answer` is called.
	[[nodiscard]] std::optional<bool> is_command(const char* path, bool asks = true);

	// A completion begins, for a key or for a pause in the typing. With `asks`
	// false nobody is asked: its list is on the screen already.
	using patience = leshper::want_completion::patience;
	void begin(bool by_key, bool asks, patience waits) noexcept;
	// Whether it may read `path` on this thread; when not, a child may be asked.
	// `named` is a path the word itself names, which a key asks about even where
	// the mount rests. A pause never reads from a network (#453).
	// `regular`, when given, is whether it is a regular file, if that is known.
	[[nodiscard]] bool may_read(std::string_view path, bool named = false,
	                            bool* regular = nullptr);
	// Something was not read that is worth waiting for: a child looks at it.
	[[nodiscard]] bool pending() const noexcept { return _pending; }

	// Any file may have changed, and any mount.
	void command_boundary() noexcept;

	// Runs a program and gives its output to `done`, later and never inside the
	// call. False when it did not start.
	using done_fn = void (*)(void* userdata, const lua::run_outcome& outcome);
	using run_fn = bool (*)(void* runner, const lua::run_spec& spec, done_fn done, void* userdata);
	void set_runner(run_fn run, void* runner) noexcept {
		_run = run;
		_runner = runner;
	}
	// Called when there is work for `step`.
	void on_work(void (*owe)(void*) noexcept, void* userdata) noexcept {
		_owe = owe;
		_owe_userdata = userdata;
	}
	// Called when a child has said something new, or will not; `completion` when a
	// completion asked.
	void on_answer(void (*answer)(void*, bool completion) noexcept, void* userdata) noexcept {
		_answer = answer;
		_answer_userdata = userdata;
	}
	// Starts the child, if there is anything to ask. False when there was not.
	bool step();

	[[nodiscard]] local_paths& table() noexcept { return _table; }
	void set_clock(clock::time_point (*now)()) noexcept {
		_now = now;
		_table.set_clock(now);
	}

private:
	struct question {
		tl::small_string path;
		tl::small_string mount;
		bool completion = false;
	};
	struct mount_state {
		std::optional<clock::time_point> answered;
		clock::time_point rests_until{};
	};
	[[nodiscard]] std::string_view directory() const;
	[[nodiscard]] bool rests(std::string_view mount);
	void ask(std::string_view path, std::string_view mount, bool completion);
	void take(const lua::run_outcome* outcome);

	local_paths _table;
	const shell_knowledge* _shell;
	tl::name_table<bool> _commands;  // what the child said since the last command
	tl::name_table<mount_state> _mounts;
	tl::vector<question> _queue;
	tl::vector<question> _asked;  // the child's
	bool _outdated = false;       // a command ran since it was started
	bool _by_key = false;
	bool _asks = false;
	patience _waits = patience::none;
	bool _pending = false;
	run_fn _run = nullptr;
	void* _runner = nullptr;
	void (*_owe)(void*) noexcept = nullptr;
	void* _owe_userdata = nullptr;
	void (*_answer)(void*, bool) noexcept = nullptr;
	void* _answer_userdata = nullptr;
	clock::time_point (*_now)() = &clock::now;
};

} // namespace lesh::ui
