#pragma once

// WHAT THE PROMPT ASKS ABOUT FILES THAT MAY NOT ANSWER (#474, #477).
//
// The highlighter and the completer look at files between two keys, on the one
// thread the prompt has. What `local_paths` lets through is asked there. The rest
// is asked by a child process with a time limit, or not at all, so that a server
// that is gone costs a colour or a candidate and never the prompt.
//
// WHILE TYPING nothing waits: `is_command` answers what is known, and a word about
// which nothing is known stays plain until the child has said.
//
// A KEY MAY ASK A SLOW DISK. The completion then waits as it does for git (#475),
// with the keys and Ctrl-C at work. A DIRECTORY IS LISTED BY THE CHILD, names and
// kinds, and nobody else opens it: a server that goes at any moment ends a list
// and no prompt.
//
// WHAT IS IN A FILE the prompt still reads itself (a repository's refs, a fish
// file, the history's log), at the moment a child has read the same file or its
// directory. For a completion that is the run which the child's answer started,
// for `settled` the call from inside the answer. The next one asks again.
//
// AN EXTERNAL DISK sleeps and does not go away, so one answer lets the prompt read
// it for half a minute.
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
#include "leshtl/heap.h"
#include "leshtl/name_table.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "ui/directory_cache.h"
#include "ui/local_paths.h"
#include "ui/shell_knowledge.h"

namespace lesh::lua {
struct run_spec;
struct run_outcome;
}

namespace lesh::runtime {
class shell_state;
}

namespace lesh::ui {

// Whether `path` is a file `exec` would run. Waits for whatever disk it is on.
[[nodiscard]] bool runs(const char* path) noexcept;

class slow_paths {
public:
	// `shell` says where a relative path begins; borrowed.
	explicit slow_paths(const shell_knowledge* shell) noexcept : _shell(shell) {}

	using clock = tl::steady_clock;
	// How long a child's words about a directory or a link stand for another key.
	static constexpr std::chrono::seconds k_good{2};
	// How long an external disk that answered is read by the prompt itself.
	static constexpr std::chrono::seconds k_good_disk{30};
	static constexpr double k_seconds = 2;  // then the child is stopped
	static constexpr std::chrono::seconds k_rest{30};
	static constexpr std::size_t k_most = 512;  // questions kept at once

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
	// The next four answer for the completion that began last. What they cannot say
	// yet a child may be asked, and then `pending` is true. A pause never asks a
	// network (#453).
	//
	// What is in the directory `path`; null when that is not known, or it is none.
	// `here` is set when this thread may read it as well, and then nobody was asked.
	// `named` is a path the word itself names, which a key asks about even where the
	// mount rests. Good until the next `begin`.
	[[nodiscard]] const directory_listing* entries(std::string_view path, bool named, bool& here);
	// What stands behind the link `path`: its `entry_kind` bits. `regular` is
	// whether `path` is a regular file and no link, if that is known.
	[[nodiscard]] std::optional<std::uint8_t> kind(std::string_view path, bool& here, bool& regular);
	// Whether this thread may read the file `path`, now.
	[[nodiscard]] bool may_read(std::string_view path, bool named = false) {
		return readable(path, named, false);
	}
	// The same for a file of lesh's or fish's own, which was always read without a
	// look at where it is: on local disks this makes no system call. A pause asks
	// for it as well.
	[[nodiscard]] bool may_read_own(std::string_view path) {
		return _table.spelled_on(path) == nullptr || readable(path, false, true);
	}
	// Whether the file asked about last is where a server or a sleeping disk is.
	[[nodiscard]] bool was_slow() const noexcept { return _was_slow; }
	// Something was not read that is worth waiting for: a child looks at it.
	[[nodiscard]] bool pending() const noexcept { return _pending; }

	// FILES THAT NO COMPLETION ASKS ABOUT (#477): the history's. Whether `path` may
	// be used now; if not, a child reads it, and once it has, `on_settled` is called.
	// Inside that call this is true, and not after it.
	[[nodiscard]] bool settled(std::string_view path);
	void on_settled(void (*settled)(void*), void* userdata) noexcept {
		_settled = settled;
		_settled_userdata = userdata;
	}
	// For the last time, with nobody at the keys: waits for the child, two seconds
	// and what it takes to end it. `settled` is true until the next question.
	[[nodiscard]] bool wait_for(std::string_view path, runtime::shell_state& state);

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
	enum class about : std::uint8_t {
		file,     // is it a command, or what is behind a link
		inside,   // the same, after its bytes were read, or its directory's names
		listing,  // what is in it
	};
	struct question {
		tl::small_string path;
		tl::small_string mount;
		about what = about::file;
		bool completion = false;
		bool own = false;  // `settled`'s
	};
	struct mount_state {
		std::optional<clock::time_point> answered;
		std::uint32_t wait = 0;  // the completion it answered in
		clock::time_point rests_until{};
	};
	// The child's words, or that it had none.
	struct told {
		clock::time_point at{};
		std::uint32_t wait = 0;
		bool known = false;
		std::uint8_t kind = 0;
	};
	struct told_directory {
		tl::small_string path;
		told said;
		directory_listing names;
	};
	[[nodiscard]] std::string_view directory() const;
	[[nodiscard]] tl::small_string absolute(std::string_view path) const;
	[[nodiscard]] bool rests(std::string_view mount);
	[[nodiscard]] bool stands(const told& said) const;
	[[nodiscard]] bool answered(const local_paths::mount& on) const;
	[[nodiscard]] bool readable(std::string_view path, bool named, bool own);
	void want(const tl::small_string& path, const local_paths::mount& on, about what, bool named,
	          bool own);
	void ask(std::string_view path, std::string_view mount, about what, bool completion, bool own);
	void put(lua::run_spec& run) const;
	void take(const lua::run_outcome* outcome);

	local_paths _table;
	const shell_knowledge* _shell;
	tl::name_table<bool> _commands;  // what the child said since the last command
	tl::name_table<told> _links;
	tl::vector<tl::unique<told_directory>> _directories;
	tl::name_table<mount_state> _mounts;
	tl::vector<question> _queue;
	tl::vector<question> _asked;  // the child's
	tl::small_string _settling;   // the mount `settled` is true for
	bool _outdated = false;       // a command ran since it was started
	bool _by_key = false;
	bool _asks = false;
	std::uint32_t _wait = 1;  // one for a completion and its repetitions
	patience _waits = patience::none;
	bool _pending = false;
	bool _was_slow = false;
	run_fn _run = nullptr;
	void* _runner = nullptr;
	void (*_owe)(void*) noexcept = nullptr;
	void* _owe_userdata = nullptr;
	void (*_answer)(void*, bool) noexcept = nullptr;
	void* _answer_userdata = nullptr;
	void (*_settled)(void*) = nullptr;
	void* _settled_userdata = nullptr;
	clock::time_point (*_now)() = &clock::now;
};

} // namespace lesh::ui
