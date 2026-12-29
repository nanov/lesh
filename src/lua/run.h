#pragma once

// `lesh.run` (#259): ONE PROGRAM from an argv list - no shell between - with
// its output captured. The shape is Rex's `rex.exec`: a result table of
// `code`, `signal`, `stdout`, `stderr`, `timed_out`, `truncated` and `ok`, or
// `nil, err` only when the program could not start.
//
// WHO WAITS. From a key binding's coroutine the host waits: the binding yields,
// the loop polls this child's descriptors beside the terminal's and keeps
// reading keys and painting, and the binding resumes with the result
// (`key_bindings`, `ui::event_loop`). Anywhere else - init.lua, config time -
// `run_blocking` waits here, which is what config time may do.
//
// `child_run` IS BOTH: the descriptors to poll, what to do when one is ready,
// the deadline, and the reap. The blocking path is a `poll` loop over it; the
// loop's is its own poll set.
//
// posix_spawn, never fork (the rule `git_head.cpp` states for the prompt): the
// host is mid-edit with the terminal in raw mode, and nothing runs between the
// spawn and the exec.

#include "leshtl/small_string.h"
#include "leshtl/clock.h"
#include "leshtl/vector.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <sys/types.h>
#include <utility>

namespace lesh::runtime {
class shell_state;
}

namespace lesh::lua {

// The default output cap: 16 MiB per stream. Enough for any `git log` a
// binding would read, and a bound on a program that prints forever.
inline constexpr std::size_t kDefaultMaxBytes = std::size_t{16} * 1024 * 1024;

// After a timeout's SIGTERM, how long before SIGKILL.
// And as long again for the kill to end it: a program waiting for a server that is
// gone may not even die. Then the run is over and the program is left behind.
inline constexpr std::chrono::milliseconds kKillGrace{2000};

struct run_spec {
	tl::vector<tl::small_string> argv;
	std::optional<tl::small_string> cwd;
	// Applied in order over the starting environment; nullopt removes.
	tl::vector<std::pair<tl::small_string, std::optional<tl::small_string>>> env;
	bool clear_env = false;
	std::optional<tl::small_string> stdin_data;
	// `lesh.job`'s `stdin = true` (#261): the pipe stays open for `write`
	// until `close_stdin`.
	bool stdin_open = false;
	bool capture_stdout = true;
	bool capture_stderr = true;
	// A process group of its own whatever the shell does with SIGINT, so that the
	// timeout reaches everything the program started.
	bool own_group = false;
	// BEHIND THE PROMPT (#518), for a run of lesh's own that a key must not notice.
	// Its priority on macOS is the one below the shell's: `git status` in a large
	// repository takes every core with its threads, and the shell then waited up to
	// 12 ms for one; git takes as long either way. And stdin is a pipe that has ended,
	// for to open /dev/null costs a third of the spawn. Only for a program that does not
	// ask what its stdin is (`rg` does).
	bool behind = false;
	// Seconds; zero or less is no timeout.
	double timeout = 0;
	std::size_t max_bytes = kDefaultMaxBytes;
	bool tty = false;
	// `lesh.cmd` from a task (#316): shell code, not a program - run by the
	// shell itself once the host has handed the terminal over, as `tty = true`
	// is. `argv` is empty then.
	std::optional<tl::small_string> command;
	// `lesh.source` from a task: `command` is a file's path.
	bool command_is_file = false;

	void clear() {
		argv.clear();
		cwd.reset();
		env.clear();
		clear_env = false;
		stdin_data.reset();
		stdin_open = false;
		capture_stdout = capture_stderr = true;
		own_group = false;
		behind = false;
		timeout = 0;
		max_bytes = kDefaultMaxBytes;
		tty = false;
		command.reset();
		command_is_file = false;
	}
};

struct run_outcome {
	// False when the program could not start; `error` says why.
	bool started = false;
	tl::small_string error;
	int code = -1;
	int signal = 0;
	tl::small_string out;
	tl::small_string err;
	bool timed_out = false;
	bool truncated = false;
	// Set when the wait was cancelled (Ctrl-C at the prompt).
	bool interrupted = false;

	void clear() {
		started = false;
		error.clear();
		code = -1;
		signal = 0;
		out.clear();
		err.clear();
		timed_out = truncated = interrupted = false;
	}
};

// SIGKILL to what `child_run::drop` left. One `kill` takes 0.04 to 0.07 ms on macOS,
// signal 0 as long as any other, so the host says when (#520).
void kill_dropped() noexcept;
// Reaps those of them that have ended. No wait: a start does it, and the turn that a
// SIGCHLD makes at the prompt.
void collect_left_behind() noexcept;
// Kills them all, waits for one and reaps it; false when none is left. One at a time,
// so that a caller can take the SIGCHLD of each. A second at most, for a child that
// even SIGKILL does not end.
bool collect_one_dropped() noexcept;

class child_run {
public:
	using clock = tl::steady_clock;

	child_run() = default;
	~child_run();
	child_run(const child_run&) = delete;
	child_run& operator=(const child_run&) = delete;

	// Spawns `spec` against `shell`'s exported environment and `$PATH`. False,
	// with `into.error` set, when it could not start. `into` is where output
	// lands, read straight into the strings the result hands back.
	bool start(const run_spec& spec, ::lesh::runtime::shell_state& shell, run_outcome& into);

	// Up to three descriptors to poll for reading or writing: stdout, stderr
	// and stdin's pipe. -1 for none.
	[[nodiscard]] int out_fd() const noexcept { return _out; }
	[[nodiscard]] int err_fd() const noexcept { return _err; }
	[[nodiscard]] int in_fd() const noexcept { return _in; }

	// One step: read what is readable, write what fits, enforce the deadline,
	// reap. Never blocks. True once the run is over and `into` is final.
	bool service(run_outcome& into);

	// The next instant `service` must run even if nothing is readable, or nullopt.
	[[nodiscard]] std::optional<clock::time_point> deadline() const noexcept;

	// Ctrl-C: SIGINT to the child's process group, SIGKILL after the grace.
	void interrupt(run_outcome& into);
	// A job whose owner ended (#261): SIGTERM to the group, SIGKILL after the
	// grace.
	void terminate();
	// Nobody wants the answer any more (#515): the run is over. The child is killed,
	// with its group, by `kill_dropped`, `collect_one_dropped` or the next start.
	void drop() noexcept;
	// `job:kill(sig)`: `signo` to the group. False once the child is reaped.
	bool signal(int signo) noexcept;

	// A kept-open stdin (#261): bytes queued for the next `service`, and the
	// close once they are written. `write` is false when stdin is closed.
	bool write(std::string_view bytes);
	void close_stdin();
	// Whether the stdin pipe has bytes waiting: the only time it is polled.
	[[nodiscard]] bool stdin_pending() const noexcept {
		return _in >= 0 && _stdin_at < _stdin_buf.size();
	}

	[[nodiscard]] bool active() const noexcept { return _pid > 0; }
	[[nodiscard]] pid_t pid() const noexcept { return _pid; }
	// Whether the child leads a group of its own, which the terminal's Ctrl-C
	// does not reach: see `start`.
	[[nodiscard]] bool own_group() const noexcept { return _own_group; }

private:
	void close_all() noexcept;
	// Closes the stdin write end, first taking it out of the shell's table of
	// descriptors a forked subshell closes (#316).
	void close_in() noexcept;
	void signal_group(int signo) noexcept;
	bool read_into(int& fd, tl::small_string& into, run_outcome& outcome);

	pid_t _pid = -1;
	bool _own_group = false;
	int _out = -1, _err = -1, _in = -1;
	::lesh::runtime::shell_state* _shell = nullptr;
	tl::small_string _stdin_buf;
	std::size_t _stdin_at = 0;
	bool _stdin_keep_open = false;
	std::size_t _max_bytes = kDefaultMaxBytes;
	std::optional<clock::time_point> _term_at;
	std::optional<clock::time_point> _kill_at;
	std::optional<clock::time_point> _leave_at;
	bool _reaped = false;
	int _status = 0;
};

// SIGKILL to `pid`, a child, or to the group it leads, and it is waited for: at
// once, or when it cannot die yet, once a later one starts. Never blocks for long.
void end_child(pid_t pid, bool group) noexcept;

// Runs `spec` to completion on this stack. For config time and every caller
// that may wait.
void run_blocking(const run_spec& spec, ::lesh::runtime::shell_state& shell, run_outcome& into);

// "SIGTERM" for 15; "SIG" plus the number for one this table lacks.
[[nodiscard]] tl::small_string signal_name(int signo);

} // namespace lesh::lua
