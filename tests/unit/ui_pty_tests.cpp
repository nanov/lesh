#include "runtime/executor.h"
#include "ui/history/store.h"
#include "ui/clipboard.h"
#include "ui/terminal_signals.h"
#include "ui/tty.h"

#include "interactive_signal_guard.h"
#include "session_run.h"
#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <termios.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <libproc.h>
#include <util.h>
#include <sys/proc.h>
#else
#include <pty.h>
#include <utmp.h> // login_tty: glibc declares it here, macOS in <util.h>
#endif

// SWITCH-ON, END TO END (#134): a real pty, the real binary, a real session.
//
// IT EXECS `lesh` RATHER THAN RUNNING A SESSION IN-PROCESS, and that is not
// squeamishness about threads. `loop.cpp` captures the process's pid at static
// initialization, because fish's rule is that a handler must tell a forked child
// from the shell by `getpid()` and never by an atfork flag - so a session forked
// out of an already-running gtest binary sees every signal as delivered to a
// child, resets the disposition and re-raises it. Ctrl-C would kill the session
// instead of cancelling the line, which is not the shell's behaviour but the
// harness's. Exec'ing is also the more honest test: main.cpp's floor check, its
// rc lookup and its logging setup are all on the path this drives.
//
// `$HOME` IS THE TEMP DIRECTORY, always - and `$XDG_DATA_HOME` is UNSET, which
// since #193 is the other half of the same rule. The shell reads `~/.leshrc` and
// writes `$XDG_DATA_HOME/lesh/`, defaulting to `~/.local/share/lesh/`; a test
// that read the developer's own rc would pass differently on every machine, and
// one that inherited their `$XDG_DATA_HOME` would append to the history they
// use even with `$HOME` redirected.
//
// WHAT #151 ADDED: the highlighter, through the real seam. A unit test can only
// assert that a token WITH an adapter answers correctly; the defect #151 fixed
// was that the real session's token never got one, so the only test that could
// have caught it is one that reads colours off a real pty. The words chosen are
// the discriminating ones - `exit` and `bind` have no binary anywhere on the
// machine, so nothing but the shell's own builtin table can make them green.
//
// F-41 IS WHAT THIS IS FOR: every exit path restores the terminal. Three are
// exercised - Ctrl-D at an empty prompt, `exit`, and death by SIGABRT, which is
// LESH_ASSERT's route and #98 decision 5's "assert-and-die path". A fourth,
// SIGKILL, is deliberately NOT asserted on: nothing can restore a terminal after
// a signal nothing can catch, and a test that claimed otherwise would be lying.

namespace {

// `$LESH_SPAWN` for the next shell a test starts, through `spawn_scope` (#417).
const char* g_spawn = nullptr;

struct spawn_scope {
	explicit spawn_scope(const char* value) noexcept { g_spawn = value; }
	~spawn_scope() { g_spawn = nullptr; }
	spawn_scope(const spawn_scope&) = delete;
	spawn_scope& operator=(const spawn_scope&) = delete;
};

// THE TERMINAL'S IDENTITY for the next shell a test starts (#409): pairs of
// name and value set in the child after everything else, set through
// `terminal_env_scope`. Rex's `REX_SERVER` and the resume token are unset
// in every child unless a test sets them: a developer running the suite
// inside Rex must not turn on OSC 7501 in every case.
std::vector<std::pair<std::string, std::string>> g_terminal_env;

struct terminal_env_scope {
	explicit terminal_env_scope(std::vector<std::pair<std::string, std::string>> env) {
		g_terminal_env = std::move(env);
	}
	~terminal_env_scope() { g_terminal_env.clear(); }
	terminal_env_scope(const terminal_env_scope&) = delete;
	terminal_env_scope& operator=(const terminal_env_scope&) = delete;
};

// TIME THE MACHINE WAS AWAKE. macOS's steady_clock goes on while it sleeps, so a
// closed lid ran every budget out at once (#443); Linux's does not.
struct awake_clock {
	using duration = std::chrono::nanoseconds;
	using rep = duration::rep;
	using period = duration::period;
	using time_point = std::chrono::time_point<awake_clock>;
	[[nodiscard]] static time_point now() noexcept {
		struct timespec at{};
#if defined(__APPLE__)
		::clock_gettime(CLOCK_UPTIME_RAW, &at);
#else
		::clock_gettime(CLOCK_MONOTONIC, &at);
#endif
		return time_point{std::chrono::seconds{at.tv_sec} + std::chrono::nanoseconds{at.tv_nsec}};
	}
};

using lesh::testing::session_members;

// Whether the kernel holds `pid` stopped.
[[nodiscard]] bool is_stopped(pid_t pid) {
#if defined(__APPLE__)
	struct proc_bsdinfo info {};
	return ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) == sizeof info &&
	       info.pbi_status == SSTOP;
#else
	std::ifstream in{"/proc/" + std::to_string(pid) + "/stat"};
	std::string line;
	std::getline(in, line);
	const std::size_t name_ends = line.rfind(')');
	return name_ends != std::string::npos && line.compare(name_ends, 3, ") T") == 0;
#endif
}

// Whether `pid` runs the shell's own binary, and not a command's.
[[nodiscard]] bool runs_lesh(pid_t pid) {
#if defined(__APPLE__)
	char path[PROC_PIDPATHINFO_MAXSIZE] = {};
	const std::string_view found{path, static_cast<std::size_t>(std::max(::proc_pidpath(pid, path, sizeof path), 0))};
	return found.ends_with("/lesh");
#else
	std::error_code ignored;
	return std::filesystem::read_symlink("/proc/" + std::to_string(pid) + "/exe", ignored).filename() == "lesh";
#endif
}

// The program `pid` runs, by its short name.
[[nodiscard]] std::string program_of(pid_t pid) {
#if defined(__APPLE__)
	char name[2 * MAXCOMLEN + 1] = {};
	return {name, static_cast<std::size_t>(std::max(::proc_name(pid, name, sizeof name), 0))};
#else
	std::ifstream in{"/proc/" + std::to_string(pid) + "/comm"};
	std::string name;
	std::getline(in, name);
	return name;
#endif
}

// WHEN THE TEST THAT IS RUNNING IS OVER, WHATEVER IT WAITS FOR (#443). Every
// wait has a budget, but a test with many of them, each running out, still
// took minutes. Past this no wait waits: the harness fails the test with the
// bytes seen so far, and what is left of it runs through at once.
class test_deadline {
public:
	static constexpr std::chrono::seconds limit{180};

	[[nodiscard]] static awake_clock::time_point at() {
		const testing::TestInfo* const running =
			testing::UnitTest::GetInstance()->current_test_info();
		const testing::TimeInMillis started =
			running == nullptr ? 0 : running->result()->start_timestamp();
		if (running != g_running || started != g_started) {
			g_running = running;
			g_started = started;
			g_at = awake_clock::now() + limit;
		}
		return g_at;
	}
	// For the test of the deadline itself: this test's is now.
	static void expire_now() {
		(void)at();
		g_at = awake_clock::now();
	}

private:
	static inline const testing::TestInfo* g_running = nullptr;
	static inline testing::TimeInMillis g_started = -1;
	static inline awake_clock::time_point g_at;
};

// THE COMMAND SAYS WHEN IT IS RUNNING (#443). A test that types a control key
// at a running command used to give it 300 ms to start, and under load the key
// arrived first. `announced("sleep 5")` prints `up-2` from the job itself, on
// stderr, so a pipe or a `$( )` around it changes nothing; `kSayUp` in front of
// a builtin or a loop does the same for the shell itself. The mark is computed,
// so the echo of the typed line is not one. See `wait_until_up`.
constexpr std::string_view kSayUp = "echo up-$((1 + 1)) >&2; ";

[[nodiscard]] std::string announced(std::string_view command) {
	return "/bin/sh -c '" + std::string{kSayUp} + "exec " + std::string{command} + "'";
}

// The same for a command a test STOPS, whose `sh` stays: macOS now and then loses
// a SIGTSTP that lands while the process is in exec - measured, 4 in 60 under
// lesh and 2 in 40 under bash - and the time right after the mark is that time.
//
// Not on Linux, where that signal stops the process. There it is the `sh` that a
// stop may miss: dash starts a command with vfork, and a child stopped before its
// exec leaves dash waiting where it cannot stop - 2 in 300. A `( )` is a fork.
[[nodiscard]] std::string announced_to_stop(std::string_view command) {
#if defined(__APPLE__)
	return "/bin/sh -c '" + std::string{kSayUp} + std::string{command} + "; :'";
#else
	return "/bin/sh -c '(" + std::string{kSayUp} + "exec " + std::string{command} + "); :'";
#endif
}

// The prompt the rc file sets, distinctive enough that nothing else in this file
// could produce it by accident - and with NO trailing space, because the blitter
// erases to end of line rather than emitting one, so a trailing space never
// reaches the wire.
constexpr std::string_view kPrompt = "lesh-test>";
// The suggestion's default colour (`theme.h`): palette slot 8.
constexpr std::string_view kSuggestion = "38;5;8";

// A `$HOME` of its own, with an rc file in it.
class scratch_home {
public:
	explicit scratch_home(std::string_view rc_body) {
		std::ofstream rc{_dir.file(".leshrc")};
		rc << rc_body;
	}

	[[nodiscard]] const std::string& path() const { return _dir.dir(); }
	// Its shells' `$TMPDIR`.
	[[nodiscard]] const std::string& temporary() const { return _temporary.dir(); }

	// A file under `~/.config/lesh/` (#258): `init.lua`, or `lua/<module>.lua`.
	// The child unsets `$XDG_CONFIG_HOME` and `$XDG_CACHE_HOME`, so this is the
	// config directory the shell reads and `~/.cache/lesh/luac` the cache.
	void write_config(std::string_view relative, std::string_view body) const {
		const std::filesystem::path file{_dir.file(".config/lesh/" + std::string{relative})};
		std::filesystem::create_directories(file.parent_path());
		std::ofstream out{file};
		out << body;
	}
	// Where #193's two-tier history lands under this `$HOME`, given that the
	// child unsets `$XDG_DATA_HOME`.
	[[nodiscard]] std::string history_dir() const { return _dir.file(".local/share/lesh"); }

private:
	lesh::testing::temp_path _dir;
	lesh::testing::temp_path _temporary;
};

// One real shell on one pty.
class shell_on_a_pty {
public:
	// `execution` is `$LESH_EXECUTION` for the child, or null for "leave it
	// unset", which is the default and therefore the execution fiber (#208). The
	// pty tests exec the real binary, so this environment variable is the only
	// door they have onto the host's execution mode - and it is the same door a
	// user would reach for if a fiber stack ever turned out to be the wrong place
	// to fork from.
	//
	// `parent` (#243) puts ANOTHER shell on the pty instead, `parent -i` with
	// `$LESH` naming the binary, so a test can start lesh the way a user does
	// from inside a shell - as a foreground job, as a background one - in a
	// process group that is not orphaned, which is the only kind the terminal
	// driver will stop.
	explicit shell_on_a_pty(const scratch_home& home, const char* term = "xterm-256color",
	                        const char* execution = nullptr, unsigned short columns = 500,
	                        unsigned short rows = 24, const char* parent = nullptr) {
		// WIDE BY DEFAULT (#462): a line that grows onto a second row repaints the
		// prompt, and tests count prompts to know that a command is over.
		//
		// A SIZE, EXPLICITLY. `openpty` with no winsize leaves the pty at 0x0 and
		// the shell falls back to tty.h's 80x24 - which was fine while every
		// expectation here was a ten-byte `lesh-test>`, and is not fine now that
		// one of them is a full filesystem path (#157's native prompt). A prompt
		// that wrapped would reach the wire with a line break through the middle of
		// it and no exact match could find it. 24 rows, which is what the fallback
		// gave, so nothing else in this file sees a different screen - except the
		// test that ASKS for one: #231 is about the screen's last row, and the
		// only way to put a prompt there deterministically is a screen small
		// enough to fill.
		struct winsize size{};
		size.ws_col = columns;
		size.ws_row = rows;
		if (::openpty(&_master, &_slave, nullptr, nullptr, &size) != 0)
			return;
		// NO CHILD HOLDS THE MASTER, or the close in the destructor frees nobody
		// (#443): a command killed with output queued waits, dying, for its slave
		// to drain, and its own inherited copy of the master kept the pty open.
		::fcntl(_master, F_SETFD, FD_CLOEXEC);
		const std::string home_path = home.path();
		const std::string& temporary = home.temporary();
		_child = ::fork();
		if (_child == 0) {
			// `login_tty` and not setsid-plus-ioctl by hand: it makes this process
			// a session leader, makes the pty its CONTROLLING terminal and dups it
			// onto the three standard descriptors, in the one order that works.
			// Without the controlling terminal the driver has no foreground
			// process group to send SIGINT to, and Ctrl-C would silently do
			// nothing - which is exactly the case this file is here to test.
			if (::login_tty(_slave) != 0)
				::_exit(120);
			::setenv("HOME", home_path.c_str(), 1);
			// Most of these shells end by SIGKILL and leave their folders for git.
			::setenv("TMPDIR", temporary.c_str(), 1);
			// A null `term` leaves TERM UNSET in the child (#393).
			if (term != nullptr)
				::setenv("TERM", term, 1);
			else
				::unsetenv("TERM");
			// SET, NOT INHERITED. The default theme is indexed now (#215) and an
			// indexed pen is never rewritten by `$COLORTERM` either way, but a
			// theme a user configures (stage 2) may still author truecolor, and
			// this harness should not depend on the developer's own terminal to
			// decide whether such a pen would be quantized. Nothing here asserts
			// on the quantized form; that is blit's own test.
			::setenv("COLORTERM", "truecolor", 1);
			::unsetenv("ENV");
			// The redirected `$HOME` only reaches the history if nothing names a
			// data directory outright (#193, ADR-0010 §Placement).
			::unsetenv("XDG_DATA_HOME");
			// And init.lua's config and cache homes (#258), for the same reason:
			// the developer's own init.lua must not run in a test's shell.
			::unsetenv("XDG_CONFIG_HOME");
			::unsetenv("XDG_CACHE_HOME");
			::unsetenv("LESH_LOG");
			::unsetenv("LESH_LOG_FILE");
			// EXPLICITLY EITHER WAY, never inherited: a developer with
			// `LESH_EXECUTION` set in their own shell must not silently flip every
			// default-mode case in this file.
			if (execution != nullptr)
				::setenv("LESH_EXECUTION", execution, 1);
			else
				::unsetenv("LESH_EXECUTION");
			if (g_spawn != nullptr)
				::setenv("LESH_SPAWN", g_spawn, 1);
			else
				::unsetenv("LESH_SPAWN");
			// AND `$PWD`, so the shell's LOGICAL working directory is its physical
			// one. `shell_state::logical_working_directory` prefers an inherited
			// `$PWD` whenever it still names the current directory, and whatever
			// ctest put there may name it by a different spelling than `getcwd`
			// does. #157's prompt test computes its expectation with `getcwd`; this
			// is what makes the shell answer the same question the same way.
			::unsetenv("PWD");
			::unsetenv("REX_SERVER");
			::unsetenv("OSC7577_TOKEN");
			// A test that names the terminal names all of it.
			if (!g_terminal_env.empty()) {
				::unsetenv("TERM_PROGRAM");
				::unsetenv("KITTY_WINDOW_ID");
			}
			for (const auto& [name, value] : g_terminal_env)
				::setenv(name.c_str(), value.c_str(), 1);
			// SIGPIPE AT THE DEFAULT, as a terminal emulator starts a shell. An
			// ignore inherited from whatever ran this binary (a Python runner, a
			// CI wrapper) would be the shell's ignore-on-entry, which #37 says its
			// commands keep - and the SIGPIPE cases below would measure the runner.
			(void)::signal(SIGPIPE, SIG_DFL);
			if (parent != nullptr) {
				::setenv("LESH", LESH_BINARY, 1);
				::setenv("PS1", "parent$ ", 1);
				::setenv("BASH_SILENCE_DEPRECATION_WARNING", "1", 1);
				::execl(parent, parent, "-i", static_cast<char*>(nullptr));
				::_exit(121);
			}
			::execl(LESH_BINARY, "lesh", static_cast<char*>(nullptr));
			::_exit(121);
		}
		_session = _child;
		lesh::testing::session_watcher::note(_session, true);
		::close(_slave);
		_slave = -1;
		::fcntl(_master, F_SETFL, O_NONBLOCK);
	}

	~shell_on_a_pty() {
		// NOTHING THE SHELL STARTED OUTLIVES IT (#443). A job a test stopped keeps
		// its state when the shell is killed, and ignores everything but SIGKILL
		// and SIGCONT: left alone it is there until the machine restarts.
		kill_session();
		// THE MASTER CLOSES BEFORE THE WAIT (#197). A child that dies with output
		// still queued on its slave side blocks, inside exit, in the slave's close
		// until that output drains - and only this end could drain it. Waiting
		// first was a deadlock SIGKILL cannot break (the child is already dying):
		// observed as a child in state `E` for twenty minutes under
		// `waitpid`, which then exited 200 ms after the master closed.
		if (_master >= 0)
			::close(_master);
		// WITH A LIMIT: a process the kernel cannot finish off used to hold the
		// whole run here. The shell is reaped last, so its pid, which names the
		// session, is nobody else's meanwhile.
		const auto limit = awake_clock::now() + std::chrono::seconds{20};
		std::size_t left = 0;
		while (_session > 0 && (left = kill_session()) != 0 && awake_clock::now() < limit)
			std::this_thread::sleep_for(std::chrono::milliseconds{1});
		EXPECT_EQ(left, 0u) << "processes of session " << _session
		                    << " are still there 20 s after their SIGKILL; saw: " << _seen;
		int ignored = 0;
		while (_child > 0 && ::waitpid(_child, &ignored, WNOHANG) == 0) {
			if (awake_clock::now() >= limit) {
				ADD_FAILURE() << "pid " << _child
				              << " is still exiting 20 s after its SIGKILL; saw: " << _seen;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds{1});
		}
		if (_session > 0)
			lesh::testing::session_watcher::note(_session, false);
	}

	shell_on_a_pty(const shell_on_a_pty&) = delete;
	shell_on_a_pty& operator=(const shell_on_a_pty&) = delete;

	[[nodiscard]] bool alive() const noexcept { return _master >= 0 && _child > 0; }
	[[nodiscard]] pid_t child() const noexcept { return _child; }

	// EVERY BYTE, AS A TERMINAL SENDS IT. A raw terminal's queue holds about a
	// kilobyte; past that this master, which does not block, takes a part or
	// answers EAGAIN, and a shell slow to read would get a line with a hole in it.
	// What the shell paints is read meanwhile, or it could wait for us in turn.
	// `pause` is how long a full queue is left alone.
	void type(std::string_view bytes, std::chrono::milliseconds pause = std::chrono::milliseconds{5}) {
		// Since it last took one: two hundred lines run while they are typed.
		auto deadline = awake_clock::now() + std::chrono::seconds{30};
		while (!bytes.empty()) {
			const ssize_t wrote = ::write(_master, bytes.data(), bytes.size());
			if (wrote > 0) {
				bytes.remove_prefix(static_cast<std::size_t>(wrote));
				deadline = awake_clock::now() + std::chrono::seconds{30};
				continue;
			}
			if (wrote < 0 && errno == EINTR)
				continue;
			// The shell is gone; the test's next wait says so.
			if (wrote == 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
				return;
			if (awake_clock::now() >= deadline || past_the_tests_deadline()) {
				ADD_FAILURE() << "the terminal had no room for the last " << bytes.size() << " bytes typed";
				return;
			}
			drain_for(pause);
		}
	}

	// A window-size change, which is what dragging the window edge is (#185).
	//
	// THE IOCTL AND THE SIGNAL, both. Setting the master's winsize is what makes
	// the shell's own `TIOCGWINSZ` answer the new size, and the driver raises
	// SIGWINCH on the foreground group for it; the explicit `kill` after it is
	// belt and braces, because a duplicate SIGWINCH costs one no-op resize event
	// and a lost one would make this test hang on a budget instead of failing.
	void resize(unsigned short columns, unsigned short rows = 24) const {
		struct winsize size{};
		size.ws_col = columns;
		size.ws_row = rows;
		::ioctl(_master, TIOCSWINSZ, &size);
		if (_child > 0)
			::kill(_child, SIGWINCH);
	}

	// Reads until `needle` has shown up `times` times or the budget runs out. A
	// budget rather than a blocking read, because a test that hangs is worse than
	// a test that fails and there is a whole shell on the other end of this
	// descriptor. A COUNT rather than a search, because everything the session
	// ever wrote is still in `_seen` - the second prompt has to be told from the
	// first, or every wait after the first would answer instantly.
	[[nodiscard]] bool wait_for(std::string_view needle, std::size_t times = 1,
	                            std::chrono::milliseconds budget = std::chrono::seconds{10}) {
		return read_until([&] { return count_of(needle) >= times; }, budget);
	}

	// Types `line` and waits for the notification of it: `before`, the seconds the
	// command took and `after`. They are at least one and no more than passed here,
	// rounded up. Empty when it does not come or says something else.
	[[nodiscard]] std::string notified(std::string_view line, const std::string& before,
	                                   const std::string& after) {
		const auto start = std::chrono::steady_clock::now();
		type(line);
		std::size_t from = 0;
		std::size_t end = std::string::npos;
		const bool came = read_until(
			[&] {
				from = seen().find(before);
				end = from == std::string::npos ? from : seen().find(after, from + before.size());
				return end != std::string::npos;
			},
			std::chrono::seconds{10});
		const auto passed = std::chrono::ceil<std::chrono::seconds>(std::chrono::steady_clock::now() - start);
		if (!came)
			return {};
		const std::string number = seen().substr(from + before.size(), end - from - before.size());
		const long said = std::strtol(number.c_str(), nullptr, 10);
		if (std::to_string(said) != number || said < 1 || said > passed.count()) {
			ADD_FAILURE() << "said " << number << " s, at most " << passed.count() << " passed";
			return {};
		}
		return seen().substr(from, end + after.size() - from);
	}

	// The editor has the terminal: what is typed now is typed at a prompt. No echo:
	// a command may run without ICANON as well (#500).
	[[nodiscard]] bool wait_until_editing() {
		struct termios now {};
		return read_until([&] { return modes(now) && (now.c_lflag & (ICANON | ECHO)) == 0; },
		                  std::chrono::seconds{10});
	}

	// A process of the session has stopped: `kill -STOP $$` was run, and not only
	// what stands before it.
	[[nodiscard]] bool wait_until_one_stopped() {
		return read_until([&] { return std::ranges::any_of(session_members(_session), is_stopped); },
		                  std::chrono::seconds{10});
	}

	// After `fg`: its notice comes before the SIGCONT, which takes back a SIGTSTP
	// that came before it, in zsh as well.
	[[nodiscard]] bool wait_until_none_stopped() {
		return read_until([&] { return std::ranges::none_of(session_members(_session), is_stopped); },
		                  std::chrono::seconds{10});
	}

	[[nodiscard]] bool wait_until_stopped(std::ptrdiff_t count) {
		return read_until([&] { return std::ranges::count_if(session_members(_session), is_stopped) == count; },
		                  std::chrono::seconds{10});
	}

	// `times` processes of the session run `program`: they are through exec, where
	// macOS loses a SIGTSTP (see `announced_to_stop`).
	[[nodiscard]] bool wait_until_running(std::string_view program, std::ptrdiff_t times = 1) {
		return read_until(
			[&] {
				return std::ranges::count_if(session_members(_session),
				                             [&](pid_t pid) { return program_of(pid) == program; }) >= times;
			},
			std::chrono::seconds{10});
	}

	// SIGINT to every process of the session but the shell, those that run `program` first
	// or last, with time between the two.
	[[nodiscard]] bool interrupt_one_by_one(std::string_view program, bool program_first) {
		std::vector<pid_t> all = session_members(_session);
		std::erase(all, _child);
		const auto later = std::ranges::stable_partition(
			all, [&](pid_t pid) { return (program_of(pid) == program) == program_first; });
		if (later.begin() == all.begin() || later.empty())
			return false;
		for (auto one = all.begin(); one != all.end(); ++one) {
			if (one == later.begin())
				std::this_thread::sleep_for(std::chrono::milliseconds{100});
			if (::getsid(*one) == _session)
				(void)::kill(*one, SIGINT);
		}
		return true;
	}

	// Something is stopped, and it is the shell's own code.
	[[nodiscard]] bool a_builtin_is_stopped() const {
		std::vector<pid_t> all = session_members(_session);
		std::erase_if(all, [](pid_t pid) { return !is_stopped(pid); });
		return !all.empty() && std::ranges::all_of(all, runs_lesh);
	}

	// Until `fg` is done with its job: that has the terminal and runs again. A
	// Ctrl-Z between the two is one the SIGCONT takes back.
	[[nodiscard]] bool wait_until_continued() {
		return read_until(
			[&] { return foreground() != _child && std::ranges::none_of(session_members(_session), is_stopped); },
			std::chrono::seconds{20});
	}

	// TYPED AHEAD OF A SHELL THAT IS NOT RUNNING (#483): it is stopped while the
	// keys arrive, one write each, and finds them all together. The slowest
	// machine there is, and no clock in it.
	[[nodiscard]] bool type_while_held(std::initializer_list<std::string_view> keys) {
		int status = 0;
		if (!wait_until_editing() || ::kill(_child, SIGSTOP) != 0 ||
		    ::waitpid(_child, &status, WUNTRACED) != _child || !WIFSTOPPED(status))
			return false;
		for (const std::string_view key : keys)
			type(key);
		return ::kill(_child, SIGCONT) == 0;
	}

	// `times` commands spelled with `announced` or `kSayUp` are running.
	[[nodiscard]] bool wait_until_up(std::size_t times = 1) { return wait_for("up-2", times); }

	// The same wait, ON THE TEXT WITH THE ESCAPE SEQUENCES TAKEN OUT (#201).
	//
	// WHY IT IS NEEDED NOW. A keystroke's highlight used to land a turn after the
	// keystroke, so the first paint of what was typed was UNCOLOURED and the typed
	// bytes appeared contiguously on the wire; the highlighter runs in place now,
	// so the first paint of a word already carries its spans and `echo $((6*`
	// reaches the terminal as `ESC[38;5;...m` `echo` `ESC[39m` ` ` `ESC[...m`
	// `$((6*`. The SCREEN is identical - one paint instead of two - and a test
	// that waits for the echo of what it typed has to say so without depending on
	// which spans the highlighter emitted.
	[[nodiscard]] bool wait_for_uncoloured(std::string_view needle, std::size_t times = 1,
	                                       std::chrono::milliseconds budget =
	                                           std::chrono::seconds{10}) {
		return read_until([&] { return count_of_uncoloured(needle) >= times; }, budget);
	}

	// The pieces of `rows`, a `|` between two, one behind the other.
	[[nodiscard]] bool wait_for_in_order(std::string_view rows) {
		return read_until([&] {
			const std::string seen = uncoloured();
			std::size_t at = 0;
			for (std::size_t from = 0; from < rows.size();) {
				const std::size_t end = std::min(rows.find('|', from), rows.size());
				if ((at = seen.find(rows.substr(from, end - from), at)) == std::string::npos)
					return false;
				at += end - from;
				from = end + 1;
			}
			return true;
		}, std::chrono::seconds{10});
	}

	// `_seen` with the escape sequences dropped: ESC[ ... final, ESC] ... BEL,
	// and any other two-byte ESC pair. Enough for what a frame of ours contains -
	// SGR runs, ESC[K, cursor moves and the bracketed-paste toggles - and
	// deliberately not a terminal emulator: nothing here replays the moves, so
	// this is the BYTES a user would have seen typed, not the screen.
	[[nodiscard]] std::string uncoloured() const {
		std::string out;
		out.reserve(_seen.size());
		for (std::size_t at = 0; at < _seen.size(); ++at) {
			if (_seen[at] != '\x1b') {
				out.push_back(_seen[at]);
				continue;
			}
			if (at + 1 >= _seen.size())
				break;
			const char kind = _seen[at + 1];
			if (kind == '[') {
				at += 2;
				while (at < _seen.size()
				       && !(_seen[at] >= '@' && _seen[at] <= '~'))
					++at;
			} else if (kind == ']') {
				// To BEL or to ST (`ESC \`, OSC 8's and #409's terminator).
				at += 2;
				while (at < _seen.size() && _seen[at] != '\a'
				       && !(_seen[at] == '\x1b' && at + 1 < _seen.size() && _seen[at + 1] == '\\'))
					++at;
				if (at < _seen.size() && _seen[at] == '\x1b')
					++at;
			} else {
				++at;
			}
		}
		return out;
	}

	// Reads for the whole `budget`, keeping whatever arrives (#231). No needle:
	// the caller is about to REPLAY the wire on a model screen and wants the
	// bytes, not a match in them - it polls its own predicate between drains.
	void drain_for(std::chrono::milliseconds budget) {
		(void)read_until([] { return false; }, budget);
	}

	[[nodiscard]] std::size_t count_of_uncoloured(std::string_view needle) const {
		const std::string plain = uncoloured();
		std::size_t found = 0;
		for (std::size_t at = plain.find(needle); at != std::string::npos;
		     at = plain.find(needle, at + needle.size()))
			++found;
		return found;
	}

	[[nodiscard]] std::size_t count_of(std::string_view needle) const {
		std::size_t found = 0;
		for (std::size_t at = _seen.find(needle); at != std::string::npos;
		     at = _seen.find(needle, at + needle.size()))
			++found;
		return found;
	}

	// Waits for the child to leave and answers its wait status, or nothing when
	// it outstayed the budget.
	[[nodiscard]] std::optional<int> reap(
		std::chrono::milliseconds budget = std::chrono::seconds{10}) {
		const auto deadline = awake_clock::now() + budget;
		while (awake_clock::now() < deadline && !past_the_tests_deadline()) {
			int status = 0;
			const pid_t done = ::waitpid(_child, &status, WNOHANG);
			// Keep draining, or a child writing into a full pty buffer never
			// reaches its own exit - and KEEP what was drained, because the last
			// thing a shell writes on the way out is usually the reason it went.
			// That includes a drain AFTER the reap: whatever the child wrote
			// between the previous drain and its exit is still on the master, and
			// on Linux it routinely is the final `\r\n` (#246).
			char chunk[512];
			for (ssize_t n = ::read(_master, chunk, sizeof(chunk)); n > 0;
			     n = ::read(_master, chunk, sizeof(chunk)))
				_seen.append(chunk, static_cast<std::size_t>(n));
			if (done == _child) {
				_child = -1;
				return status;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
		}
		return std::nullopt;
	}

	[[nodiscard]] const std::string& seen() const noexcept { return _seen; }

	// The terminal goes away: the master closes.
	void hang_up() {
		::close(_master);
		_master = -1;
	}

	// The terminal's foreground group, as the master sees it.
	[[nodiscard]] pid_t foreground() const noexcept { return ::tcgetpgrp(_master); }

	// The slave's line discipline, which is what "the terminal was restored"
	// means. A pty master and its slave share one termios, so the parent can ask
	// this without holding the slave open.
	[[nodiscard]] bool modes(struct termios& out) const {
		return ::tcgetattr(_master, &out) == 0;
	}

	// A wait of ten seconds that got nothing under load says too little by the
	// screen alone: what the terminal's processes were doing, once.
	void tell_what_runs() {
		if (std::exchange(_told_what_runs, true))
			return;
		double load[3] = {};
		(void)::getloadavg(load, 3);
		std::cerr << "a wait on the pty ran out; load " << load[0] << ' ' << load[1] << ' ' << load[2] << '\n';
		const char* const terminal = ::ptsname(_master);
		if (terminal == nullptr)
			return;
		const std::string ask = "/bin/ps -o pid,ppid,pgid,tpgid,stat,time,etime,command -t " +
		                        std::string{terminal}.substr(std::string_view{"/dev/"}.size());
		if (std::FILE* const from = ::popen(ask.c_str(), "r"); from != nullptr) {
			char line[512];
			while (std::fgets(line, sizeof line, from) != nullptr)
				std::cerr << line;
			(void)::pclose(from);
		}
	}

private:
	// The one read loop: until `done`, the end of the budget or of the test's
	// time, or the slave side is gone. Answers `done`.
	template <typename Done>
	bool read_until(Done done, std::chrono::milliseconds budget) {
		const auto deadline = awake_clock::now() + budget;
		while (!done() && awake_clock::now() < deadline
		       && !past_the_tests_deadline()) {
			char chunk[512];
			const ssize_t n = ::read(_master, chunk, sizeof(chunk));
			if (n > 0) {
				_seen.append(chunk, static_cast<std::size_t>(n));
				continue;
			}
			// The slave side is gone.
			if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
				if (_seen.empty())
					tell_how_it_ended(n == 0 ? 0 : errno);
				break;
			}
			std::this_thread::sleep_for(std::min(budget, std::chrono::milliseconds{5}));
		}
		const bool answered = done();
		if (!answered && budget >= std::chrono::seconds{10} && awake_clock::now() >= deadline)
			tell_what_runs();
		return answered;
	}

	// A shell that is gone without a byte: the failure that follows says only
	// that no prompt came, so this says what became of it. It stays unreaped.
	void tell_how_it_ended(int error) const {
		siginfo_t info{};
		const auto limit = awake_clock::now() + std::chrono::seconds{1};
		while (::waitid(P_PID, static_cast<id_t>(_child), &info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
		       info.si_pid == 0 && awake_clock::now() < limit)
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
		std::cerr << "the pty closed (errno " << error << ") before the shell wrote anything; the shell "
		          << (info.si_pid == 0 ? "still runs" : info.si_code == CLD_EXITED ? "exited with " : "died of signal ")
		          << (info.si_pid == 0 ? std::string{} : std::to_string(info.si_status)) << '\n';
	}

	// Fails the test the first time it is so. See `test_deadline`.
	[[nodiscard]] bool past_the_tests_deadline() {
		if (awake_clock::now() < test_deadline::at())
			return false;
		if (!_reported_deadline)
			ADD_FAILURE() << "the test ran past its deadline of " << test_deadline::limit.count()
			              << " s; saw: " << _seen;
		_reported_deadline = true;
		return true;
	}

	// SIGKILL to every process of the shell's session, and how many there were
	// besides the shell, which is the caller's to reap.
	std::size_t kill_session() const {
		if (_session <= 0)
			return 0;
		std::size_t others = 0;
		for (const pid_t pid : session_members(_session)) {
			::kill(pid, SIGKILL);
			others += pid != _child ? 1 : 0;
		}
		return others;
	}

	bool _reported_deadline = false;
	bool _told_what_runs = false;
	int _master = -1;
	int _slave = -1;
	pid_t _child = -1;
	pid_t _session = -1;  // the shell's pid, kept once it is reaped
	std::string _seen;
};

[[nodiscard]] bool is_cooked(const struct termios& modes) noexcept {
	// What a foreground command expects to find, and what the editor turns off:
	// canonical input and echo. fish's `term_donate` forces exactly these back.
	return (modes.c_lflag & ICANON) != 0 && (modes.c_lflag & ECHO) != 0;
}

// The driver's extended input processing (#140 decision 1). While the editor
// holds the terminal this is OFF, so VDSUSP, VDISCARD, VLNEXT, VWERASE and
// VREPRINT are inert and their keys reach the decoder as bytes.
[[nodiscard]] bool extended_input(const struct termios& modes) noexcept {
	return (modes.c_lflag & IEXTEN) != 0;
}

// #152: what the parent shell inherits when lesh is gone. The question is
// whether a newline followed the last thing the prompt painted - NOT whether
// the wire's last byte is one, because the armed exit restore writes
// `\x1b[?2004l` after everything else and a terminal draws nothing for it and
// moves no cursor for it. fish and zsh both leave column 0 here; a shell that
// does not is what zsh's inverse `%` marker is reporting.
// What a foreground command stopped by Ctrl-Z is reported as (#275).
constexpr std::string_view kStopReport = "lesh: suspended";

// Every pid `jobs -l` listed as suspended, in order, read off the wire: one
// line per process of a pipeline.
[[nodiscard]] std::vector<pid_t> suspended_pids(std::string_view wire) {
	constexpr std::string_view marker = " suspended";
	std::vector<pid_t> pids;
	for (std::size_t at = wire.find(marker); at != std::string_view::npos;
	     at = wire.find(marker, at + marker.size())) {
		std::size_t first = at;
		while (first > 0 && wire[first - 1] >= '0' && wire[first - 1] <= '9')
			--first;
		if (first != at)
			pids.push_back(static_cast<pid_t>(std::stoi(std::string{wire.substr(first, at - first)})));
	}
	return pids;
}

// How many prompts the wire carries AFTER the last erase-to-end-of-screen (#185).
//
// THE BYTE STREAM IS ALL THIS HARNESS HAS - there is no terminal emulator on the
// far side of the master, so "what is on screen" is not a question it can ask.
// The erase is the next best thing and is exactly the claim being made: from
// ESC[J onwards the shell has erased everything below the frame's top row and
// repainted, so what follows is the whole of what a terminal would be showing.
// More than one prompt in there is the defect - N resizes leaving N+1 copies.
[[nodiscard]] std::string_view after_the_last_erase(std::string_view wire) {
	constexpr std::string_view erase = "\x1b[J";
	const std::size_t last = wire.rfind(erase);
	return last == std::string_view::npos ? wire : wire.substr(last + erase.size());
}

[[nodiscard]] std::size_t occurrences(std::string_view haystack, std::string_view needle) {
	std::size_t found = 0;
	for (std::size_t at = haystack.find(needle); at != std::string_view::npos;
	     at = haystack.find(needle, at + needle.size()))
		++found;
	return found;
}

[[nodiscard]] std::size_t prompts_after_the_last_erase(std::string_view wire,
                                                       std::string_view prompt) {
	return occurrences(after_the_last_erase(wire), prompt);
}

// The longest PREFIX of the prompt that shows up in the tail more often than the
// whole prompt does - which is to say the longest clipped copy of it (#189).
//
// A fragment is what a shrink used to leave behind: each row of the frame was a
// hard line to the terminal, so it clipped every one of them at the new width
// and `lesh-test>aaa...` became `lesh-tes` somewhere above the live prompt.
// Counting prefixes rather than searching for one particular truncation is what
// makes this indifferent to WHERE the clip fell.
[[nodiscard]] std::size_t longest_clipped_prompt_after_the_last_erase(
	std::string_view wire, std::string_view prompt) {
	const std::string_view tail = after_the_last_erase(wire);
	const std::size_t whole = occurrences(tail, prompt);
	// Four bytes is short enough to catch a clip anywhere in a ten-byte prompt
	// and long enough that `lesh` on its own - a word a session might print for
	// any number of reasons - is not mistaken for one.
	for (std::size_t length = prompt.size(); length >= 4; --length)
		if (occurrences(tail, prompt.substr(0, length)) > whole)
			return length;
	return 0;
}

[[nodiscard]] bool a_newline_follows_the_last_prompt(std::string_view wire,
                                                     std::string_view prompt) {
	const std::size_t last = wire.rfind(prompt);
	if (last == std::string_view::npos)
		return false;
	return wire.find('\n', last) != std::string_view::npos;
}

// Every test starts the same way, and the rc file proves #101's ordering as a
// side effect: the prompt only says `lesh-test>` because `~/.leshrc` ran before
// the first read.
constexpr std::string_view kRc = "PS1='lesh-test>'\n";

// The theme's two verdicts about a command name, as the wire sees them (#124's
// vocabulary, theme.h's slots). #215 moved the default theme to indexed pens,
// so this is `38;5;<slot>` now rather than a truecolor triple - an indexed
// colour is never rewritten by the blitter regardless of `COLORTERM=truecolor`
// above, because rewriting it would replace the user's own palette slot with
// our guess (`blit.cpp`'s `add_color`).
//
// ALL FOUR RUNNABLE KINDS SHARE ONE GREEN - external, builtin, function, alias -
// and #141's pty smoke test could not tell them apart because it used
// `echo`, which is all four's colour AND has a binary. So the discrimination
// here is not in the colour: it is in the WORD. `exit` and `bind` are green only
// if the shell's builtin table was consulted, because there is nothing else on
// the machine they could be.
constexpr std::string_view kRunnable = "38;5;2";
constexpr std::string_view kUnknown = "38;5;1";

// What the shipped prompt (#157) looks like ON THE WIRE in a given directory:
// `path_t`'s `$HOME` contraction, then the arrow - and NOT the space after it,
// for `kPrompt`'s reason one screen up. The default table's literal is `"> "`,
// but the blitter erases to end of line rather than emitting a trailing space,
// so the space never reaches the terminal.
//
// RESTATED HERE RATHER THAN REACHED FOR, on purpose. This file execs the real
// binary and shares no code with it; an expectation computed by calling the
// engine would be the shell agreeing with itself, and the whole point of a pty
// test is that it does not get to do that.
[[nodiscard]] std::string contracted_path(std::string_view pwd, std::string_view home) {
	// BY COMPONENT: a sibling whose name merely starts with `$HOME`'s is not
	// inside it, which is the rule `path_t` follows and prompt.h asserts.
	if (!home.empty() && pwd.size() >= home.size() && pwd.substr(0, home.size()) == home
	    && (pwd.size() == home.size() || pwd[home.size()] == '/'))
		return "~" + std::string{pwd.substr(home.size())};
	return std::string{pwd};
}

[[nodiscard]] std::string native_prompt_in(std::string_view pwd, std::string_view home) {
	return contracted_path(pwd, home) + ">";
}

// The rc that gives a session an alias with nothing behind it.
constexpr std::string_view kAliasRc =
	"PS1='lesh-test>'\nalias zzalias='echo aliased'\n";

// A command that answers ONE question from inside whatever job it is part of: is
// my own process group the terminal's foreground group? That is the whole of
// #158 decision 1 as a job can observe it, and #160's scope decision is four
// answers to it - yes for a foreground pipeline and a foreground `( )`, no for
// `&` and for `$( )`.
//
// `ps` AND `$$` RATHER THAN A PYTHON ONE-LINER. `tools/tty_handoff_probe.py`
// asks `os.tcgetpgrp(0) == os.getpgid(0)` because it is already Python; a test
// in the sanitized gate should not acquire an interpreter dependency for two
// integers. `TPGID` is the foreground group of the process's CONTROLLING
// terminal, so it is still readable in a `&` job whose fd 0 is /dev/null, and
// `$$` inside `sh -c` is the pid of the `sh` that IS the job - a pipeline stage
// execs in place, so no fork stands between this and the group being asserted.
//
// `-n "$1"` FIRST, and it is not defensive noise: without it a `ps` that printed
// nothing would leave both words empty, `[ "" = "" ]` would be TRUE, and every
// positive assertion below would pass on a machine where the probe did not run.
// The guard makes a broken probe report `lost`, which fails the positive tests
// and passes the negative ones - the direction that cannot fake a green.
//
// THE MARKER IS COMPUTED, the same discipline as `$((1 + 1))-ran-anyway` above:
// the editor paints the line as it is keyed, so `pipe$((1 + 1))=owns` is on the
// terminal before anything runs and only execution can turn it into `pipe2=owns`.
[[nodiscard]] std::string owns_terminal_probe(std::string_view tag) {
	return std::string{R"(sh -c 'set -- $(ps -o tpgid=,pgid= -p $$); )"
	                   R"([ -n "$1" ] && [ "$1" = "$2" ] && echo )"} +
	       std::string{tag} + R"($((1 + 1))=owns || echo )" + std::string{tag} +
	       R"($((1 + 1))=lost')";
}

} // namespace

TEST(UiPty, APromptAppearsAndACommandRuns) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());

	// `$PS1`, painted by the loop's first render - before the first poll, because
	// a prompt that appeared only once you had typed is a prompt that arrived too
	// late to be one. That it says `lesh-test>` at all is #101's ordering: the rc
	// ran before the first read.
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();

	// `\r` is Enter, which is what a terminal sends: U+000D.
	shell.type("echo switched-$((1 + 1))\r");
	EXPECT_TRUE(shell.wait_for("switched-2")) << "saw: " << shell.seen();
	// And the prompt comes back, which is what makes it a session and not a
	// one-shot.
	EXPECT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
}

// #347: every key is parsed with the `$( )` in the line, by the painter, by
// completion and by the test for a complete line.
TEST(UiPty, ASubstitutionIsTypedWithASuffixAliasAndAWordSwitchedOff) {
	const scratch_home home{std::string{kRc} + "alias -s txt=print\ndisable -r time\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
	for (const char c : std::string_view{"print in-$(print $((40 + 2)))-$(a.txt)-`b.txt`"})
		shell.type(std::string(1, c));
	shell.type("\r");
	EXPECT_TRUE(shell.wait_for("in-42-a.txt-b.txt")) << "saw: " << shell.seen();
	shell.type("time() { print timed-$(( $1 + 1 )) }\r");
	shell.type("print $(time 6)\r");
	EXPECT_TRUE(shell.wait_for("timed-7")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.alive());
}

// #347: what an rc sets with the module builtins, used from a typed line.
TEST(UiPty, ModulesAndStylesFromTheRcWorkOnATypedLine) {
	const scratch_home home{std::string{kRc} +
	                        "zmodload zsh/datetime zsh/mathfunc zsh/system; zmodload -F zsh/stat b:zstat\n"
	                        "zstyle ':t:*' color blue; zstyle -e ':e:*' n 'reply=($((6 * 7)))'\n"
	                        "f() { local -a v; private p=$1; zparseopts -D -E v=v; g; print f-$#v-$p }; g() { print g-${p-none} }\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
	for (const char c : std::string_view{"zstyle -s :t:x color c; zstyle -s :e:x n n; print st-$c-$n-$(zstyle -s :t:y color d; print $d)"})
		shell.type(std::string(1, c));
	shell.type("\r");
	EXPECT_TRUE(shell.wait_for("st-blue-42-blue")) << "saw: " << shell.seen();
	shell.type("print $(f x -v) $((int(sqrt(49)))) $((EPOCHSECONDS > 9)) $(syswrite -- sw)\r");
	EXPECT_TRUE(shell.wait_for("g-none f-1-x 7 1 sw")) << "saw: " << shell.seen();
	shell.type("zstat -A z +size /dev/null; private q=1; print z-$z-$q-$sysparams[pid]-$$-\r");
	EXPECT_TRUE(shell.wait_for("z-0-1-")) << "saw: " << shell.seen();
	shell.type("function () { case $1; in <->) print num-$1-$(case x in <->) ;; *) print no; esac) ;; esac } 5\r");
	EXPECT_TRUE(shell.wait_for("num-5-no")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.alive());
}

// The same line with `$[...]`, and bash's `local -` and `wait -n` (#469), typed.
TEST(UiPty, OlderArithmeticAndBashLocalOptionsAreTyped) {
	const scratch_home home{std::string{kRc} + "alias -s txt=print\ndisable -r time\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
	for (const char c : std::string_view{"print in-$[ 40 + 2 ]-$(a.txt $[2*3])-\"${@:-$(b.txt)}\""})
		shell.type(std::string(1, c));
	shell.type("\r");
	EXPECT_TRUE(shell.wait_for("in-42-a.txt 6-b.txt")) << "saw: " << shell.seen();
	shell.type("emulate bash\r");
	shell.type("f() { local -; set -f; echo \"in-${-//[!f]}\" $( (echo $BASH_SUBSHELL) ); }\r");
	shell.type("f; echo \"out-${-//[!f]}.\"\r");
	EXPECT_TRUE(shell.wait_for("in-f 2")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for("out-.")) << "saw: " << shell.seen();
	shell.type("(exit 7) & wait -n; echo \"st-$?\"\r");
	EXPECT_TRUE(shell.wait_for("st-7")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.alive());
}

// #302: a command the rc runs inherits what a command typed at the prompt does,
// and no more. The rc's stream used to stay open while it ran, so everything it
// started got the `.leshrc` as an extra descriptor. Compared against the typed
// line rather than against `0 1 2`: whatever this test process hands the child
// without close-on-exec reaches both alike.
TEST(UiPty, AnRcCommandInheritsWhatATypedCommandDoes) {
	const scratch_home home{
		std::string{kRc} +
		"l='n=0; while [ $n -lt 256 ]; do [ -e /dev/fd/$n ] && printf \"%s \" $n; n=$((n+1)); done; echo'\n"
		"/bin/sh -c \"$l\" >~/rc.fds\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
	shell.type("/bin/sh -c \"$l\" >~/line.fds; echo fds-$((300 + 2))\r");
	ASSERT_TRUE(shell.wait_for("fds-302")) << "saw: " << shell.seen();

	const auto slurp = [&](const char* name) {
		std::ifstream in{home.path() + "/" + name};
		return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	};
	const std::string line = slurp("line.fds");
	ASSERT_EQ(line.rfind("0 1 2 ", 0), 0u) << line;
	EXPECT_EQ(slurp("rc.fds"), line);
}

TEST(UiPty, AShellThatSetsNoPS1PaintsTheNativePrompt) {
	// #157'S FLIP, END TO END, AND FROM THE FIRST PAINT. The owner's ruling is
	// that §6.10's supersession has arrived: a user who never set `$PS1` expressed
	// no preference - the POSIX `$ ` every `shell_state` is born holding is not a
	// choice - so what the session shows is the engine's own default table. The rc
	// file here is EMPTY, which is the case `source_rc` returns early on and the
	// reason the session constructor has to do the first refresh itself.
	//
	// The other half of this rule is every other test in this file: their rc sets
	// `PS1='lesh-test>'`, and that they still see it is what says the opt-out
	// survived.
	const scratch_home home{""};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());

	// The child inherited THIS process's working directory, and its `$HOME` is the
	// scratch directory - which the build tree is not inside - so the contraction
	// finds nothing to contract and the expectation is the whole path.
	const std::string expected =
		native_prompt_in(std::filesystem::current_path().string(), home.path());
	ASSERT_TRUE(shell.wait_for(expected))
		<< "no native prompt; expected " << expected << "; saw: " << shell.seen();
	// AND NOT THE STUB, not even once. `$ ` is what `$PS1` holds and what
	// `options_for` seeded the loop with, so a single `$` anywhere on this wire
	// would mean the stub got painted first and the native prompt only arrived
	// later - which is exactly what happens if the session constructor does not
	// refresh before `run`. The `$` alone, without its space, because the blitter
	// would erase to end of line rather than emit the space.
	// The only `$`s that are not a prompt are the probe's DECRQMs (#411, #410).
	EXPECT_EQ(shell.count_of("$"), shell.count_of("$p"))
		<< "the POSIX stub was painted; saw: " << shell.seen();

	// A prompt and not a banner: a command runs and it comes back.
	shell.type("echo native-$((1 + 1))\r");
	EXPECT_TRUE(shell.wait_for("native-2")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for(expected, 2)) << "saw: " << shell.seen();
}

TEST(UiPty, AnRcTemplateSetsThePromptAndBarePromptPrintsItBack) {
	// THE TEMPLATE LANGUAGE END TO END (#157): an rc line, through the shell's own
	// quoting, through the `prompt` builtin, through the console, into the parser,
	// and out as painted bytes. Every layer is the real one - this file execs the
	// binary - so nothing here can pass by the shell agreeing with itself.
	const scratch_home home{"prompt '[{path}]> '\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());

	// The literal runs on either side of the placement, with `path`'s contraction
	// between them - and no trailing space, for the reason `kPrompt` gives: the
	// blitter erases to end of line rather than emitting one.
	const std::string expected =
		"[" + contracted_path(std::filesystem::current_path().string(), home.path()) + "]>";
	ASSERT_TRUE(shell.wait_for(expected))
		<< "no templated prompt; expected " << expected << "; saw: " << shell.seen();

	// And bare `prompt` prints the SOURCE back - the round trip that makes
	// `prompt > f` and re-reading `f` a configuration. It arrives through
	// `printf`, not the blitter, so the trailing space is on the wire this time.
	shell.type("prompt\r");
	EXPECT_TRUE(shell.wait_for("[{path}]> "))
		<< "the template did not come back; saw: " << shell.seen();
}

TEST(UiPty, AZshPromptAndRightPromptFromTheRcArePainted) {
	// #370 END TO END: a .zshrc-style `PROMPT` and `RPROMPT` in the startup
	// file, through the real binary's prompt expansion and layout. The colour
	// escapes are the blitter's to re-encode, so the wait is on the text.
	const scratch_home home{"PROMPT='%F{cyan}zp%(?..[%?])%#%f '\nRPROMPT='<%j>'\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for_uncoloured("zp%")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("<0>")) << "saw: " << shell.seen();

	// The status reaches the next prompt through the ternary.
	shell.type("false\r");
	EXPECT_TRUE(shell.wait_for_uncoloured("zp[1]%")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("<0>", 2)) << "saw: " << shell.seen();
	// PROMPT is a variable like any other: setting it at the prompt is the
	// next prompt.
	shell.type("PROMPT=\"again$((1 + 1))%% \"\r");
	EXPECT_TRUE(shell.wait_for_uncoloured("again2%")) << "saw: " << shell.seen();
}

TEST(UiPty, AnExplicitLeshPromptOutranksAZshPrompt) {
	// ADR-0021's rule: init.lua's `lesh.prompt` is an explicit choice of the
	// native engine, and a `PROMPT` the rc also sets is the fallback it beats.
	const scratch_home home{"PROMPT='zsh-lost%# '\n"};
	home.write_config("init.lua", "lesh.prompt.set('engine-won> ')\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for_uncoloured("engine-won>")) << "saw: " << shell.seen();
	shell.type("echo ran-$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("ran-2")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("engine-won>", 2)) << "saw: " << shell.seen();
	EXPECT_EQ(shell.uncoloured().find("zsh-lost"), std::string::npos) << shell.seen();
}

// #514: a theme by name, each at the first prompt of a real shell, in a repository.
class UiPtyPromptTheme : public ::testing::TestWithParam<std::pair<const char*, const char*>> {};

TEST_P(UiPtyPromptTheme, TheFirstPromptIsTheThemes) {
	const auto& [name, rows] = GetParam();
	const lesh::testing::working_directory_guard back;
	const scratch_home home{""};
	home.write_config("init.lua", "lesh.prompt.preset('" + std::string{name} + "')\n");
	std::filesystem::create_directories(home.path() + "/work/site/.git");
	std::ofstream{home.path() + "/work/site/.git/HEAD"} << "ref: refs/heads/topic\n";
	std::filesystem::current_path(home.path() + "/work/site");
	const terminal_env_scope user{{{"USER", "ann"}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for_in_order(rows)) << name << "; saw: " << shell.seen();
	EXPECT_EQ(shell.seen().find("init.lua:"), std::string::npos) << shell.seen();
	// And a line runs under it, and `leshper prompt` knows it.
	shell.type("leshper prompt | grep '^[*]' | tr a-z A-Z\r");
	std::string marked = "* " + std::string{name};
	std::ranges::transform(marked, marked.begin(), [](unsigned char c) { return std::toupper(c); });
	EXPECT_TRUE(shell.wait_for(marked)) << "saw: " << shell.seen();
}

INSTANTIATE_TEST_SUITE_P(
	Shipped, UiPtyPromptTheme,
	::testing::Values(std::pair{"lesh", "~/work/site>"}, std::pair{"robbyrussell", "➜  site git:(topic)"},
                      std::pair{"ys", "# ann @ | in ~/work/site on git:topic [|:|]|$"},
                      std::pair{"bira", "╭─ann@|~/work/site ‹topic›|╰─$"},
                      std::pair{"avit", "~/work/site topic|▶"},
                      std::pair{"candy", "ann@|[|:|] [~/work/site] [topic]|-> %"}),
	[](const auto& one) { return std::string{one.param.first}; });

// #515: the prompt's marks, in a real repository and with a git whose `status`
// waits for the test. `MARK` stands for uncommitted changes, `CLEAN` for none.
constexpr const char* kGitMarkModes[] = {nullptr, "inline"};

struct marked_repository {
	explicit marked_repository(std::string_view rc = "") : home{rc} {
		std::filesystem::create_directories(home.path() + "/bin");
		std::filesystem::create_directories(home.path() + "/none");
		std::ofstream{home.path() + "/.gitconfig"} << "[user]\n\tname = a\n\temail = a@a\n[init]\n\tdefaultBranch = main\n";
		EXPECT_EQ(::mkfifo((home.path() + "/gate").c_str(), 0600), 0);
		gate = ::open((home.path() + "/gate").c_str(), O_RDWR | O_CLOEXEC);
		std::string real;
		std::istringstream parts{::getenv("PATH")};
		for (std::string one; real.empty() && std::getline(parts, one, ':');)
			if (!one.empty() && one.front() == '/' && ::access((one + "/git").c_str(), X_OK) == 0)
				real = one + "/git";
		const std::string git = home.path() + "/bin/git";
		std::ofstream{git} << "#!/bin/sh\ncase \"$*\" in *' status '*) echo $$ >>'" << home.path()
		                   << "/asked'; read go <'" << home.path() << "/gate';; esac\nexec '" << real << "' \"$@\"\n";
		std::filesystem::permissions(git, std::filesystem::perms::owner_all);
		EXPECT_EQ(std::system(("env -i PATH=/usr/bin:/bin HOME='" + home.path() + "' GIT_CONFIG_NOSYSTEM=1 GIT='"
		                       + real + "' /bin/sh -c 'mkdir \"$HOME/repo\" && cd \"$HOME/repo\" && \"$GIT\" init -q && "
		                         "echo one >file && echo one >aa1 && echo one >aa2 && \"$GIT\" add . && "
		                         "\"$GIT\" commit -qm one'").c_str()), 0);
		home.write_config("init.lua", "lesh.prompt.set('{git_dirty::MARK}{git_clean::CLEAN}> ', 'more> ')\n");
		env.emplace(std::vector<std::pair<std::string, std::string>>{
			{"PATH", home.path() + "/bin:/usr/bin:/bin"}, {"GIT_CONFIG_NOSYSTEM", "1"}});
	}
	~marked_repository() { ::close(gate); }
	// One `git status` goes on.
	void open_the_gate() const { EXPECT_EQ(::write(gate, "go\n", 3), 3); }
	// It has gone through. One that the next line kills in front of the open gate would
	// leave it open for the question after.
	void wait_until_through() const {
		int left = 1;
		for (int i = 0; i < 2000 && ::ioctl(gate, FIONREAD, &left) == 0 && left > 0; ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
		EXPECT_EQ(left, 0);
	}
	[[nodiscard]] std::size_t asked() const {
		std::ifstream in{home.path() + "/asked"};
		return static_cast<std::size_t>(std::count(std::istreambuf_iterator<char>{in}, {}, '\n'));
	}
	// Until `times` of them wait at the gate or have been stopped there.
	[[nodiscard]] bool wait_until_asked(shell_on_a_pty& shell, std::size_t times) const {
		for (int i = 0; i < 1000 && asked() < times; ++i)
			shell.drain_for(std::chrono::milliseconds{10});
		return asked() == times;
	}
	scratch_home home;
	std::optional<terminal_env_scope> env;
	int gate = -1;
};

// What the terminal shows on its last line is hard to tell from the bytes of small
// repaints, so the text a prompt is drawn with is looked for behind `from`.
[[nodiscard]] bool wait_behind(shell_on_a_pty& shell, std::size_t from, std::string_view text) {
	for (int i = 0; i < 1000; ++i) {
		if (shell.uncoloured().find(text, from) != std::string::npos)
			return true;
		shell.drain_for(std::chrono::milliseconds{10});
	}
	return false;
}

TEST(UiPtyGitMarks, TheMarkComesWhileTypingAndGoesAfterACommit) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 1)) << shell.seen();
		in.open_the_gate();
		ASSERT_TRUE(shell.wait_for_uncoloured("CLEAN>")) << shell.seen();

		// The last answer stands until the next one, and that comes under a text.
		std::size_t from = shell.uncoloured().size();
		shell.type("echo two >file\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 2)) << shell.seen();
		EXPECT_TRUE(wait_behind(shell, from, "CLEAN>")) << shell.seen();
		shell.type("echo typ''ed");
		in.open_the_gate();
		EXPECT_TRUE(wait_behind(shell, from, "MARK> echo typ''ed")) << shell.seen();

		// Over a text of several lines, with the cursor on the last.
		shell.type("\r");
		ASSERT_TRUE(shell.wait_for("typed")) << shell.seen();
		ASSERT_TRUE(in.wait_until_asked(shell, 3)) << shell.seen();
		shell.type("for i in 1 2\rdo echo v$i\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("more>")) << shell.seen();
		in.open_the_gate();
		in.wait_until_through();
		shell.type("done\r");
		ASSERT_TRUE(shell.wait_for("v2")) << shell.seen();
		ASSERT_TRUE(in.wait_until_asked(shell, 4)) << shell.seen();

		// And with a list open.
		in.open_the_gate();
		in.wait_until_through();
		shell.drain_for(std::chrono::milliseconds{50});
		shell.type("git commit -qam two\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 5)) << shell.seen();
		shell.type("cat aa\t");
		ASSERT_TRUE(shell.wait_for_uncoloured("aa2")) << shell.seen();
		from = shell.uncoloured().size();
		in.open_the_gate();
		EXPECT_TRUE(wait_behind(shell, from, "CLEAN>")) << shell.seen();
		EXPECT_EQ(in.asked(), 5u);
	}
}

TEST(UiPtyGitMarks, ASlowGitDelaysNothingAndNothingOfItRemains) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 1)) << shell.seen();
		// Nobody opens the gate: git says nothing, and each line runs at once. Under a
		// question of `prompt_git::k_seconds` each, waiting for them would take 15 s.
		const auto began = awake_clock::now();
		for (int i = 0; i < 20; ++i)
			shell.type("\r");
		for (std::size_t i = 0; i < 3; ++i) {
			const std::size_t before = in.asked();
			shell.type("echo ran-$((" + std::to_string(i) + " + 40))\r");
			ASSERT_TRUE(shell.wait_for("ran-4" + std::to_string(i))) << shell.seen();
			for (int turns = 0; turns < 1000 && in.asked() == before; ++turns)
				shell.drain_for(std::chrono::milliseconds{5});
		}
		EXPECT_LT(awake_clock::now() - began, std::chrono::seconds{10});
		// One question at a time, and Ctrl-C still gives the line up.
		const auto programs = [&] {
			return std::ranges::count_if(session_members(shell.child()),
			                             [&](pid_t pid) { return pid != shell.child(); });
		};
		EXPECT_LE(programs(), 1);
		shell.type("echo not''-run\x03");
		shell.type("echo after-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("after-2")) << shell.seen();
		EXPECT_EQ(shell.count_of("not-run"), 0u);
		// Out of the repository there is no question, and the last is gone.
		shell.type("cd ~/none; echo out-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("out-2")) << shell.seen();
		const std::size_t asked = in.asked();
		for (int i = 0; i < 1000 && programs() != 0; ++i)
			shell.drain_for(std::chrono::milliseconds{5});
		EXPECT_EQ(programs(), 0);
		shell.type("cd ~/repo\r");
		ASSERT_TRUE(in.wait_until_asked(shell, asked + 1)) << shell.seen();
		const pid_t session = shell.child();
		shell.type("exit 3\r");
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value()) << shell.seen();
		EXPECT_EQ(WEXITSTATUS(*status), 3);
		for (int i = 0; i < 1000 && !session_members(session).empty(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds{5});
		EXPECT_TRUE(session_members(session).empty()) << "git outlived the shell";
	}
}

// An Enter alone ran nothing, so git goes on with the question it has (#518).
TEST(UiPtyGitMarks, AnEmptyLineLetsTheQuestionGoOn) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 1)) << shell.seen();
		for (int i = 0; i < 5; ++i)
			shell.type("\r");
		// Behind the Enters, which are lines of their own by the time this is drawn.
		shell.type("echo typ''ed");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo typ''ed")) << shell.seen();
		in.open_the_gate();
		ASSERT_TRUE(shell.wait_for_uncoloured("CLEAN> echo typ''ed")) << shell.seen();
		EXPECT_EQ(in.asked(), 1u);
	}
}

TEST(UiPtyGitMarks, JobsWaitAndAChldTrapSeeNothingOfIt) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in{"trap 'echo tra''pped' CHLD; trap 'echo us''r1' USR1\n"};
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 1)) << shell.seen();
		in.open_the_gate();
		ASSERT_TRUE(shell.wait_for_uncoloured("CLEAN>")) << shell.seen();
		// One that has ended, one that is stopped by the line, one that still runs.
		shell.type("jobs; echo last-$! -no; (exit 7)\r");
		ASSERT_TRUE(shell.wait_for("last-0 -no")) << shell.seen();
		ASSERT_TRUE(in.wait_until_asked(shell, 2)) << shell.seen();
		shell.type("echo st-$?; wait; echo waited-$?\r");
		ASSERT_TRUE(shell.wait_for("st-7")) << shell.seen();
		ASSERT_TRUE(shell.wait_for("waited-0")) << shell.seen();
		EXPECT_EQ(shell.count_of("trapped"), 0u) << shell.seen();
		ASSERT_TRUE(in.wait_until_asked(shell, 3)) << shell.seen();
		in.open_the_gate();
		shell.drain_for(std::chrono::milliseconds{200});
		shell.type(":\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 4)) << shell.seen();
		shell.type("echo end-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("end-2")) << shell.seen();
		EXPECT_EQ(shell.count_of("trapped"), 0u) << shell.seen();
		// Nor when another trap runs at the prompt while git is asked.
		ASSERT_TRUE(in.wait_until_asked(shell, 5)) << shell.seen();
		ASSERT_EQ(::kill(shell.child(), SIGUSR1), 0);
		ASSERT_TRUE(shell.wait_for("usr1")) << shell.seen();
		shell.drain_for(std::chrono::milliseconds{100});
		EXPECT_EQ(shell.count_of("trapped"), 0u) << shell.seen();
		// The trap is there for what is the user's.
		shell.type("/usr/bin/true & wait; echo one-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("one-2")) << shell.seen();
		EXPECT_EQ(shell.count_of("trapped"), 1u) << shell.seen();
		shell.type("sleep 0.2 &\r");
		ASSERT_TRUE(shell.wait_for("trapped", 2)) << shell.seen();
	}
}

TEST(UiPtyGitMarks, ATrapSetByTheLineThatEndsTheQuestionDoesNotHearOfIt) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		for (std::size_t i = 1; i <= 5; ++i) {
			ASSERT_TRUE(in.wait_until_asked(shell, 2 * i - 1)) << shell.seen();
			shell.type("trap 'echo tra''pped' CHLD; for ((i = 0; i < 20000; ++i)); do :; done; trap - CHLD; echo set-$((" + std::to_string(i) + " + 10))\r");
			ASSERT_TRUE(shell.wait_for("set-1" + std::to_string(i))) << shell.seen();
			ASSERT_TRUE(in.wait_until_asked(shell, 2 * i)) << shell.seen();
			shell.type(":\r");
		}
		EXPECT_EQ(shell.count_of("trapped"), 0u) << shell.seen();
	}
}

TEST(UiPtyGitMarks, OutsideARepositoryThereIsNoMarkAndNoHarm) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/none\r");
		for (int i = 1; i <= 3; ++i) {
			shell.type("echo a''t-" + std::to_string(i) + "\r");
			ASSERT_TRUE(shell.wait_for("at-" + std::to_string(i))) << shell.seen();
		}
		EXPECT_EQ(in.asked(), 0u);
	}
}

// The folders of git_stand_in.h.
TEST(UiPtyGitMarks, AnExecLeavesNoFolderAndAFailedOneKeepsTheMark) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		std::ofstream{in.home.path() + "/forbidden"} << "x";
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		const auto folders = [&] { return std::distance(std::filesystem::directory_iterator{in.home.temporary()}, {}); };
		ASSERT_TRUE(shell.wait_until_editing());
		std::size_t from = shell.uncoloured().size();
		shell.type("cd ~/repo\r");
		std::size_t asked = 0;
		bool changed = false;
		for (const char* line : {"exec nosuchcommand\r", "exec ~/forbidden\r", "( exec /usr/bin/true )\r"}) {
			ASSERT_TRUE(in.wait_until_asked(shell, ++asked)) << line << shell.seen();
			in.open_the_gate();
			ASSERT_TRUE(wait_behind(shell, from, changed ? "MARK>" : "CLEAN>")) << line << shell.seen();
			EXPECT_EQ(folders(), 1) << line;
			changed = !changed;
			std::ofstream{in.home.path() + "/repo/file"} << (changed ? "two\n" : "one\n");
			from = shell.uncoloured().size();
			shell.type(line);
		}
		// With the question still open.
		ASSERT_TRUE(in.wait_until_asked(shell, ++asked)) << shell.seen();
		shell.type("exec /bin/sh -c 'echo ot''her; read x'\r");
		ASSERT_TRUE(shell.wait_for("other")) << shell.seen();
		EXPECT_EQ(folders(), 0);
	}
}

// The program would have a child it knows nothing of (#520).
TEST(UiPtyGitMarks, AnExecLeavesNoChild) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 1)) << shell.seen();
		shell.type("exec /bin/sh -c 'echo dead-$(ps -A -o ppid= -o stat= | grep \"^ *$$ \" | grep -c Z)-ch''ildren; read x'\r");
		ASSERT_TRUE(shell.wait_for("-children")) << shell.seen();
		EXPECT_NE(shell.seen().find("dead-0-children"), std::string::npos) << shell.seen();
	}
}

// Git ends with the line that ended its question, whatever that line does (#520).
TEST(UiPtyGitMarks, GitIsGoneWhileTheLineStillRuns) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		std::size_t asked = 0;
		for (const char* line : {"/bin/sleep 60", "( read x </dev/tty )", "read x", ": *; read x",
		                         "x=$(/bin/sleep 60)", "/bin/sleep 60 | cat", "/bin/sleep 60 & wait"}) {
			SCOPED_TRACE(line);
			ASSERT_TRUE(in.wait_until_asked(shell, ++asked)) << shell.seen();
			std::ifstream file{in.home.path() + "/asked"};
			pid_t git = 0;
			for (pid_t one = 0; file >> one;)
				git = one;
			ASSERT_GT(git, 0);
			const auto runs = [&] { return std::ranges::contains(session_members(shell.child()), git); };
			ASSERT_TRUE(runs());
			shell.type(line);
			shell.type("\r");
			for (int i = 0; i < 1000 && runs(); ++i)
				shell.drain_for(std::chrono::milliseconds{5});
			EXPECT_FALSE(runs()) << shell.seen();
			shell.type("\x03");
		}
	}
}

// Killed behind the frame, it is reaped at the prompt, though git takes its time with
// the next question (#520).
TEST(UiPtyGitMarks, NoZombieStaysAtThePrompt) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		std::size_t asked = 0;
		for (const char* line : {":", "jobs", "/usr/bin/true", "echo *", ":"}) {
			SCOPED_TRACE(line);
			ASSERT_TRUE(in.wait_until_asked(shell, ++asked)) << shell.seen();
			pid_t git = 0;
			std::ifstream file{in.home.path() + "/asked"};
			for (pid_t one = 0; file >> one;)
				git = one;
			ASSERT_GT(git, 0);
			ASSERT_EQ(::kill(git, 0), 0);
			shell.type(line);
			shell.type("\r");
			// Nobody opens the gate, so the next git has not ended meanwhile. A zombie
			// still has its number.
			ASSERT_TRUE(in.wait_until_asked(shell, asked + 1)) << shell.seen();
			for (int i = 0; i < 400 && ::kill(git, 0) == 0; ++i)
				shell.drain_for(std::chrono::milliseconds{5});
			EXPECT_EQ(::kill(git, 0), -1) << "a zombie, or still running";
			EXPECT_EQ(in.asked(), asked + 1);
		}
	}
}

// #520: the marks are the last answer's until git has looked again, but the branch is
// looked for in the frame itself.
TEST(UiPtyGitMarks, NoMarkWhereTheBranchFoundNoRepository) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in;
		in.home.write_config("init.lua", "lesh.prompt.preset('robbyrussell')\n");
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo; echo two >file\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 1)) << shell.seen();
		in.open_the_gate();
		ASSERT_TRUE(shell.wait_for_uncoloured("git:(main) ✗")) << shell.seen();
		shell.type("mv .git ../g; echo mo''ved\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("moved")) << shell.seen();
		std::size_t from = shell.uncoloured().rfind("moved");
		ASSERT_TRUE(wait_behind(shell, from, "➜  repo")) << shell.seen();
		shell.type("echo th''ere\r");
		ASSERT_TRUE(wait_behind(shell, from, "there")) << shell.seen();
		EXPECT_EQ(shell.uncoloured().find("git:(", from), std::string::npos) << shell.uncoloured().substr(from);
		EXPECT_EQ(shell.uncoloured().find("✗", from), std::string::npos) << shell.uncoloured().substr(from);
		// Back again, and git is asked.
		shell.type("mv ../g .git; echo ba''ck\r");
		ASSERT_TRUE(wait_behind(shell, from, "back")) << shell.seen();
		from = shell.uncoloured().rfind("back");
		ASSERT_TRUE(in.wait_until_asked(shell, 2)) << shell.seen();
		in.open_the_gate();
		EXPECT_TRUE(wait_behind(shell, from, "git:(main) ✗")) << shell.seen();
	}
}

TEST(UiPtyGitMarks, AWidgetThatRunsAProgramIsAskedAfter) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(execution == nullptr ? "fiber" : execution);
		const marked_repository in{"change() { /usr/bin/touch new; }; zle -N change; bindkey '^X^X' change\n"
		                           "nothing() { :; }; zle -N nothing; bindkey '^X^N' nothing\n"};
		shell_on_a_pty shell{in.home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 1)) << shell.seen();
		in.open_the_gate();
		ASSERT_TRUE(shell.wait_for_uncoloured("CLEAN>")) << shell.seen();
		shell.type("abc\x18\x0e");
		shell.drain_for(std::chrono::milliseconds{200});
		EXPECT_EQ(in.asked(), 1u) << "a widget that ran no program";
		shell.type("\x18\x18");
		ASSERT_TRUE(in.wait_until_asked(shell, 2)) << shell.seen();
		in.open_the_gate();
		EXPECT_TRUE(shell.wait_for_uncoloured("MARK> abc")) << shell.seen();
	}
}

TEST(UiPty, AThemeOfTheUsersIsFoundUnderXdgConfigHomeAndSetWinsOverIt) {
	const scratch_home home{""};
	home.write_config("prompts/mine.lua", "return 'home-lost> '");
	home.write_config("moved/lesh/prompts/mine.lua", "return 'xdg-won> '");
	home.write_config("moved/lesh/init.lua", "lesh.prompt.preset('mine')\n");
	const terminal_env_scope moved{{{"XDG_CONFIG_HOME", home.path() + "/.config/lesh/moved"}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for_uncoloured("xdg-won>")) << "saw: " << shell.seen();
	EXPECT_EQ(shell.uncoloured().find("home-lost"), std::string::npos) << shell.seen();
	shell.type("PROMPT='zsh-lost> '\r");
	ASSERT_TRUE(shell.wait_for_uncoloured("xdg-won>", 2)) << "ADR-0021; saw: " << shell.seen();
	shell.type("prompt 'then-set> '\r");
	ASSERT_TRUE(shell.wait_for_uncoloured("then-set>", 2)) << "saw: " << shell.seen();
	shell.type("leshper prompt | grep -c '^[*]' | tr 0 N\r");
	EXPECT_TRUE(shell.wait_for_uncoloured("\nN")) << "no theme is on; saw: " << shell.seen();
}

TEST(UiPty, AnIncompleteLineGetsTheContinuationPromptRatherThanRunning) {
	// F-35, end to end: Enter asks the syntax layer, and an unterminated quote is
	// a continuation and not a syntax error.
	const scratch_home home{"PS1='lesh-test>'\nPS2='more>'\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("echo \"one\r");
	ASSERT_TRUE(shell.wait_for("more>")) << "no continuation; saw: " << shell.seen();
	shell.type("two\"\r");
	// `\r\n`, because ONLCR is on: the shell writes `\n` and the driver expands it.
	EXPECT_TRUE(shell.wait_for("one\r\ntwo")) << "saw: " << shell.seen();
}

TEST(UiPty, AHereDocumentIsAskedForAndIsOneHistoryEntry) {
	// #451: Enter after `cat <<E` ran the line without its here-document. zsh,
	// bash and dash all show PS2 until the delimiter.
	const scratch_home home{"PS1='lesh-test>'\nPS2='more>'\n"};
	{
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt));

		shell.type("cat <<E\r");
		ASSERT_TRUE(shell.wait_for("more>")) << "no continuation; saw: " << shell.seen();
		shell.type("n=$((20 + 2))\rE\r");
		EXPECT_TRUE(shell.wait_for("n=22")) << "saw: " << shell.seen();
		shell.type("echo after-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("after-2")) << "saw: " << shell.seen();

		// Ctrl-C at the continuation prompt abandons the whole of it.
		const std::size_t continued = shell.count_of("more>");
		shell.type("cat <<Q\r");
		ASSERT_TRUE(shell.wait_for("more>", continued + 1)) << "saw: " << shell.seen();
		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for("^C")) << "saw: " << shell.seen();
		shell.type("echo status=$?\r");
		EXPECT_TRUE(shell.wait_for("status=130")) << "saw: " << shell.seen();

		// A complete one pasted in one go is one line: Enter runs it.
		shell.type("\x1b[200~cat <<P\nm=$((30 + 3))\nP\x1b[201~\r");
		EXPECT_TRUE(shell.wait_for("m=33")) << "saw: " << shell.seen();
		shell.type("exit\r");
		ASSERT_TRUE(shell.reap().has_value());
	}
	lesh::ui::history::store storage;
	(void)storage.open(home.history_dir());
	std::vector<std::string> entries;
	storage.for_each_merged_newest_first([&](const lesh::ui::history::merged_entry& one) {
		entries.emplace_back(reinterpret_cast<const char*>(one.what.cmd.data()),
		                     one.what.cmd.size());
		return true;
	});
	const std::vector<std::string> expected{"exit", "cat <<P\nm=$((30 + 3))\nP",
	                                        "echo status=$?", "echo after-$((1 + 1))",
	                                        "cat <<E\nn=$((20 + 2))\nE"};
	EXPECT_EQ(entries, expected);
}

TEST(UiPty, AnAcceptedLineIsRecordedInTheHistory) {
	const scratch_home home{kRc};
	{
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt));
		shell.type("echo remembered\r");
		ASSERT_TRUE(shell.wait_for("remembered"));
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		// A command that FAILS, because the exit status is the thing #193's split
		// between `add` and `resolve_pending` exists to capture.
		shell.type("false\r");
		// Ctrl-D at an empty prompt: `end_of_file`, which exits only when there is
		// nothing typed.
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		shell.type("\x04");
		EXPECT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";
	}

	// THE WIRING, END TO END (#193). A second store opened over the same data
	// directory is a RESTART: it reads `history.new.log` the way the next shell
	// would, so what this asserts on is what the user's next session will see.
	lesh::ui::history::store storage;
	const lesh::ui::history::open_report report = storage.open(home.history_dir());
	ASSERT_FALSE(report.directory_unusable);
	// EITHER TIER WILL DO, and it has to be said this way since #194: the
	// countdown starts at a random value in `[0, 25)`, so the shell that just
	// exited had one chance in twenty-five of vacuuming these two commands out
	// of the log and into `history.data` on its way through. The walk below is
	// the assertion that matters and is indifferent to which tier answered.
	ASSERT_TRUE(report.log_frames > 0u || report.tier1_mapped)
		<< "nothing was written to either history tier";

	std::vector<std::string> entries;
	std::vector<std::int32_t> statuses;
	storage.for_each_merged_newest_first([&](const lesh::ui::history::merged_entry& one) {
		entries.emplace_back(reinterpret_cast<const char*>(one.what.cmd.data()),
		                     one.what.cmd.size());
		statuses.push_back(one.what.exit_code);
		return true;
	});
	ASSERT_FALSE(entries.empty());
	// Newest first, and the exit status came back through `resolve_pending` -
	// which is the half of the recording that only exists because `session::execute`
	// splits the add from the resolve around the wait.
	EXPECT_EQ(entries.front(), "false");
	EXPECT_EQ(statuses.front(), 1);
	ASSERT_GE(entries.size(), 2u);
	EXPECT_EQ(entries[1], "echo remembered");
	EXPECT_EQ(statuses[1], 0);
}

TEST(UiPty, ALeadingSpaceKeepsACommandOutOfTheHistoryFile) {
	// fish's privacy rule, through the real binary (#193, ADR-0010 §In memory).
	// The unit tests prove the store never writes an ephemeral item; this proves
	// the shell hands it to the store as one.
	const scratch_home home{kRc};
	{
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt));
		shell.type(" echo secret\r");
		ASSERT_TRUE(shell.wait_for("secret"));
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		shell.type("echo ordinary\r");
		ASSERT_TRUE(shell.wait_for("ordinary"));
		ASSERT_TRUE(shell.wait_for(kPrompt, 3));
		shell.type("\x04");
		EXPECT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";
	}

	lesh::ui::history::store storage;
	ASSERT_FALSE(storage.open(home.history_dir()).directory_unusable);
	std::vector<std::string> entries;
	storage.for_each_newest_first([&](std::string_view entry) {
		entries.emplace_back(entry);
		return true;
	});
	EXPECT_EQ(entries, (std::vector<std::string>{"echo ordinary"}));
}

TEST(UiPty, UpTypedBeforeThePromptFindsTheHistoryTheIdleOpenReads) {
	// #356: the history's first open is idle work after the first prompt. Its
	// step runs before the loop reads a key, so an Up typed before the shell has
	// even started - read in the loop's first turn - already walks the history
	// a previous session left.
	const scratch_home home{kRc};
	{
		lesh::ui::history::store storage;
		storage.set_automatic_vacuum(false);
		ASSERT_FALSE(storage.open(home.history_dir()).directory_unusable);
		(void)storage.add("echo from-before-$((3+4))", "/", false);
		ASSERT_TRUE(storage.save());
	}
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	shell.type("\x1b[A\r");
	EXPECT_TRUE(shell.wait_for("from-before-7")) << shell.uncoloured();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	shell.type("\x04");
	EXPECT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";
}

TEST(UiPty, TheHistoryIsRewrittenWhileThePromptWaits) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	// A period of commands, so one rewrite is owed by the last of them at the latest.
	for (int at = 0; at < lesh::ui::history::k_vacuum_frequency; ++at)
		shell.type("true\r");
	const std::string file = home.history_dir() + "/history.data";
	const auto written = [&] {
		std::error_code none;
		return std::filesystem::file_size(file, none) > 0 && !none;
	};
	// Reading what the shell draws meanwhile, or it would block on its terminal.
	for (int turn = 0; turn < 500 && !written(); ++turn)
		(void)shell.wait_for("never drawn", 1, std::chrono::milliseconds{20});
	EXPECT_TRUE(written());
	shell.type("\x04");
	EXPECT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";
}

// `fc` over the session's history (#274), end to end: the listing numbers the
// walk Up reads, `-s` substitutes and re-runs, `-e` runs an editor and then
// what it left, and the history keeps the commands that RAN rather than the
// `fc` lines that ran them - bash's and zsh's answer. The outputs are computed
// (`$((1+1))`) so that a typed line echoed back can never satisfy a wait.
TEST(UiPty, FcListsReRunsAndRecordsWhatRan) {
	const scratch_home home{kRc};
	{
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt));
		shell.type("echo first-$((1+1))\r");
		ASSERT_TRUE(shell.wait_for("first-2"));
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		shell.type("echo second-$((2+2))\r");
		ASSERT_TRUE(shell.wait_for("second-4"));
		ASSERT_TRUE(shell.wait_for(kPrompt, 3));

		shell.type("fc -l\r");
		EXPECT_TRUE(shell.wait_for_uncoloured("    1  echo first-$((1+1))\r\n"
		                                      "    2  echo second-$((2+2))\r\n"))
			<< shell.uncoloured();
		ASSERT_TRUE(shell.wait_for(kPrompt, 4));

		shell.type("fc -s first=again 1\r");
		EXPECT_TRUE(shell.wait_for("again-2")) << shell.uncoloured();
		ASSERT_TRUE(shell.wait_for(kPrompt, 5));

		// The previous command is now the one `fc -s` RAN, not `fc -s` itself.
		shell.type("fc -e true\r");
		EXPECT_TRUE(shell.wait_for("again-2", 2)) << shell.uncoloured();
		ASSERT_TRUE(shell.wait_for(kPrompt, 6));
		shell.type("\x04");
		EXPECT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";
	}

	lesh::ui::history::store storage;
	ASSERT_FALSE(storage.open(home.history_dir()).directory_unusable);
	std::vector<std::string> entries;
	storage.for_each_newest_first([&](std::string_view entry) {
		entries.emplace_back(entry);
		return true;
	});
	EXPECT_EQ(entries, (std::vector<std::string>{"echo again-$((1+1))", "fc -l",
	                                             "echo second-$((2+2))",
	                                             "echo first-$((1+1))"}));
}

// zsh's `history`, `r`, `print -s` and $history at a prompt (#347): the running
// line has $HISTCMD's number and is not listed, and a line `print -s` adds comes
// after the one that added it.
TEST(UiPty, HistoryListsRunsAgainAndTakesLines) {
	const scratch_home home{kRc};
	{
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt));
		shell.type("echo first-$((1+1))\r");
		ASSERT_TRUE(shell.wait_for("first-2"));
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		shell.type("print -s 'echo pushed-$((2+2))'\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 3));
		shell.type("history\r");
		EXPECT_TRUE(shell.wait_for_uncoloured("    1  echo first-$((1+1))\r\n"
		                                      "    2  print -s 'echo pushed-$((2+2))'\r\n"
		                                      "    3  echo pushed-$((2+2))\r\n"))
			<< shell.uncoloured();
		ASSERT_TRUE(shell.wait_for(kPrompt, 4));
		shell.type("print now-$HISTCMD-$#history \"$history[1]\" ${${history[$HISTCMD]}[1,5]}.\r");
		EXPECT_TRUE(shell.wait_for("now-5-4 echo first-$((1+1)) print.")) << shell.uncoloured();
		ASSERT_TRUE(shell.wait_for(kPrompt, 5));
		shell.type("r pushed=again 3\r");
		EXPECT_TRUE(shell.wait_for("again-4")) << shell.uncoloured();
		ASSERT_TRUE(shell.wait_for(kPrompt, 6));
		shell.type("\x04");
		EXPECT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";
	}

	lesh::ui::history::store storage;
	ASSERT_FALSE(storage.open(home.history_dir()).directory_unusable);
	std::vector<std::string> entries;
	storage.for_each_newest_first([&](std::string_view entry) {
		entries.emplace_back(entry);
		return true;
	});
	ASSERT_EQ(entries.size(), 6u);
	EXPECT_EQ(entries.front(), "echo again-$((2+2))");
	EXPECT_EQ(entries[3], "echo pushed-$((2+2))");
}

// `print -z` (#347): what the next prompt starts with, cursor at its end.
TEST(UiPty, PrintZFillsTheNextLine) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("print -z 'echo set-$((1+1))'\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	shell.type("-aside\r");
	EXPECT_TRUE(shell.wait_for("set-2-aside")) << shell.uncoloured();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3));
	shell.type("print -z one; print -z two; read -z x; print got-$x-$#x; read -z\r");
	EXPECT_TRUE(shell.wait_for("got-two-3")) << shell.uncoloured();
	ASSERT_TRUE(shell.wait_for(kPrompt, 4));
	shell.type("\x04");
	EXPECT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";
}

TEST(UiPty, ControlCCancelsTheLineAndLeavesTheStatusAt130) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("echo never-run");
	ASSERT_TRUE(shell.wait_for("never-run"));
	// ISIG is on by design (tty.h's first rule), so this byte becomes SIGINT in
	// the driver and never reaches a keymap. The loop dispatches `cancel_line`
	// off the signal event; the shell sets `$?` and fires the INT trap.
	shell.type("\x03");
	ASSERT_TRUE(shell.wait_for("^C")) << "no cancel indicator; saw: " << shell.seen();

	shell.type("echo status=$?\r");
	EXPECT_TRUE(shell.wait_for("status=130")) << "saw: " << shell.seen();
}

TEST(UiPty, TheIntTrapFiresAtThePromptTheZshWay) {
	// #98 decision 3, the owner's override of the recommendation: Ctrl-C while
	// editing runs `cancel-line` AND fires the user's INT trap. It is also the
	// end-to-end proof of the signal CHAIN - `g_pending` is set by a handler the
	// hub replaced, and only chaining keeps it being set.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("trap 'echo caught-$((1 + 1))' INT\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	shell.type("\x03");
	EXPECT_TRUE(shell.wait_for("caught-2")) << "saw: " << shell.seen();
}

TEST(UiPty, AnIgnoredIntLeavesTheLineAloneAtThePrompt) {
	// #142 rule 3, end to end: the newest ignore stands. `trap '' INT` means in
	// lesh what it means in bash - Ctrl-C inert at the prompt - because the hub's
	// reassert now asks the kernel first and declines to take a SIG_IGN back.
	// Before this, reassert stomped the ignore and the line was cancelled anyway.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("trap '' INT\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));

	shell.type("echo survives-$((1 + 1))");
	ASSERT_TRUE(shell.wait_for("survives"));
	shell.type("\x03");

	// Nothing to wait FOR when the assertion is that nothing happens, so the
	// proof is positive: the line is still there and still runs, which a
	// cancelled line could not.
	shell.type("\r");
	EXPECT_TRUE(shell.wait_for("survives-2")) << "the ignored SIGINT cancelled the line anyway";
	EXPECT_EQ(shell.count_of("^C"), 0u) << "an ignored SIGINT still printed a cancel indicator";
}

// Takes the terminal for its own group once somebody writes `go`, with the
// modes cooked if asked, says so in `taken`, and - `stay` - lives until `end`.
constexpr std::string_view kThief = R"(use POSIX;
$SIG{TTOU} = "IGNORE";
my ($cooked, $stay) = @ARGV;
open(my $go, "<", "$ENV{HOME}/go"); <$go>;
open(my $tty, "+<", "/dev/tty") or die;
setpgid(0, 0);
POSIX::tcsetpgrp(fileno($tty), getpgrp());
if ($cooked) {
	my $t = POSIX::Termios->new; $t->getattr(fileno($tty));
	$t->setlflag($t->getlflag | POSIX::ICANON() | POSIX::ECHO());
	$t->setattr(fileno($tty), POSIX::TCSANOW());
}
open(my $taken, ">", "$ENV{HOME}/taken"); print $taken "x\n"; close($taken);
if ($stay) { open(my $end, "<", "$ENV{HOME}/end"); <$end>; }
)";

void steal_and_answer(bool cooked, bool stay, bool hang_up = false) {
	const scratch_home home{kRc};
	std::ofstream{home.path() + "/thief.pl"} << kThief;
	for (const char* fifo : {"/go", "/taken", "/end"})
		ASSERT_EQ(::mkfifo((home.path() + fifo).c_str(), 0600), 0);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	std::size_t prompts = 1;
	if (hang_up) {
		// Only the failing read may end it: the signal is ignored.
		shell.type("trap '' HUP\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << shell.seen();
	}
	// From a subshell that is gone, as the orphan of a Ctrl-C is (#454).
	shell.type(std::string{"(perl ~/thief.pl "} + (cooked ? "1 " : "0 ") + (stay ? "1" : "0")
	           + " &)\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << shell.seen();
	{
		std::ofstream{home.path() + "/go"} << "x\n";
		// UP TO THE LINE'S END, never to the fifo's: macOS can lose the end when the
		// writer closes at once, and a stream reads until its buffer is full.
		const int taken = ::open((home.path() + "/taken").c_str(), O_RDONLY | O_CLOEXEC);
		ASSERT_GE(taken, 0);
		char byte = 0;
		while (byte != '\n' && (::read(taken, &byte, 1) == 1 || errno == EINTR)) {
		}
		::close(taken);
		ASSERT_EQ(byte, '\n');
	}
	ASSERT_NE(shell.foreground(), shell.child());
	if (hang_up) {
		shell.hang_up();
		EXPECT_TRUE(shell.reap().has_value());
		return;
	}

	shell.type("echo ok-$((6*7))\r");
	EXPECT_TRUE(shell.wait_for("ok-42")) << shell.seen();
	// The prompt after the output: taking the terminal back drew one more.
	const std::string seen = shell.seen();
	const bool there = seen.find(kPrompt, seen.rfind("ok-42")) != std::string::npos;
	EXPECT_TRUE(there || shell.wait_for(kPrompt, shell.count_of(kPrompt) + 1)) << shell.seen();
	EXPECT_EQ(shell.foreground(), shell.child());
	struct termios now {};
	ASSERT_TRUE(shell.modes(now));
	EXPECT_EQ(now.c_lflag & (ICANON | ECHO | IEXTEN), 0u) << "the editor's modes are back";
	if (stay)
		std::ofstream{home.path() + "/end"} << "x\n";
	// And it still edits: a second line, typed and run.
	shell.type("echo again-$((40+3))\r");
	EXPECT_TRUE(shell.wait_for("again-43")) << shell.seen();
}

TEST(UiPty, ATerminalTakenAtThePromptIsTakenBack) {
	// #454: the next read is EIO, which was read as a hangup and ended the shell.
	for (const bool cooked : {false, true})
		for (const bool stay : {false, true}) {
			SCOPED_TRACE(std::string{cooked ? "cooked" : "raw"} + (stay ? ", alive" : ""));
			steal_and_answer(cooked, stay);
		}
}

TEST(UiPty, ALineWithASyntaxErrorReportsItAndRunsNothing) {
	// #459: `echo x >` printed x and `cat <<` read the terminal.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	std::size_t round = 0;
	for (const char* line : {"echo ran-$((1+1)) >", "echo ran-$((1+1)); cat <<", "echo ran-$((1+1)) )",
	                         "echo ran-$((1+1)) && || echo b", "echo ran-$((1+1)) ;; echo b",
	                         "echo ran-$((1+1)); done"}) {
		SCOPED_TRACE(line);
		++round;
		shell.type(std::string{line} + "\r");
		ASSERT_TRUE(shell.wait_for("parse error near", round)) << shell.seen();
		shell.type("echo \"st=$?/$((" + std::to_string(round) + "+10))\"\r");
		ASSERT_TRUE(shell.wait_for("st=1/" + std::to_string(round + 10))) << shell.seen();
	}
	EXPECT_EQ(shell.count_of("ran-2"), 0u) << shell.seen();
	// One that more input can complete still asks for it.
	shell.type("if true\r");
	shell.type("then echo done-$((1+1)); fi\r");
	EXPECT_TRUE(shell.wait_for("done-2")) << shell.seen();
}

TEST(UiPty, ACtrlCRightBehindTheCommandsStartEndsIt) {
	// #458: between the Enter and the job's own group having the terminal the
	// Ctrl-C reached the shell alone, and the command ran on. One round in four
	// met that window, so twenty rounds miss it about once in three hundred.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	std::size_t starts = shell.count_of("\x1b]133;C");
	for (const char* command : {"sleep 60; echo no-$((1+1))", "(sleep 60; sleep 60); echo no-$((1+1))",
	                            "x=$(sleep 60); echo no-$((1+1))", "x=$(:; sleep 60); echo no-$((1+1))",
	                            "sleep 60 | cat; echo no-$((1+1))"})
		for (int round = 0; round < 20; ++round) {
			SCOPED_TRACE(std::string{command} + " round " + std::to_string(round));
			const std::size_t prompts = shell.count_of(kPrompt);
			shell.type(std::string{command} + "\r");
			ASSERT_TRUE(shell.wait_for("\x1b]133;C", ++starts)) << shell.seen();
			shell.type("\x03");
			ASSERT_TRUE(shell.wait_for(kPrompt, prompts + 1)) << shell.seen();
		}
	EXPECT_EQ(shell.count_of("no-2"), 0u) << "the rest of the line ran";
}

TEST(UiPty, AHangupEndsAShellThatIgnoresTheSignal) {
	// #454's other side: a terminal that is gone is not a stolen one. With
	// SIGHUP ignored only the failing read can say so.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("trap '' HUP\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	shell.hang_up();
	EXPECT_TRUE(shell.reap().has_value());
	steal_and_answer(false, true, /*hang_up=*/true);
}

TEST(UiPty, AShellPutInTheBackgroundLeavesTheTerminalToItsParent) {
	// #454: stopped and continued with `bg`, it has lost the terminal to its
	// owner, not to a thief. It stops, as at startup, and `fg` brings it back.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 120, 24, "/bin/sh"};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for("parent$ "));
	shell.type("\"$LESH\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("echo $$ >~/pid; kill -STOP $$\r");
	ASSERT_TRUE(shell.wait_for("parent$ ", 2)) << shell.seen();
	pid_t lesh = 0;
	std::ifstream{home.path() + "/pid"} >> lesh;
	ASSERT_GT(lesh, 0);
	shell.type("bg; echo bg-$((40+1))\r");
	ASSERT_TRUE(shell.wait_for("bg-41")) << shell.seen();
	for (int i = 4; i < 7; ++i) {
		shell.type("echo mine-$((40+" + std::to_string(i) + "))\r");
		EXPECT_TRUE(shell.wait_for("mine-4" + std::to_string(i))) << shell.seen();
		EXPECT_NE(shell.foreground(), lesh);
	}
	shell.type("fg\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	shell.type("echo back-$((40+8))\r");
	EXPECT_TRUE(shell.wait_for("back-48")) << shell.seen();
	EXPECT_EQ(shell.foreground(), lesh);
}

TEST(UiPty, ACommandWhoseSubshellIsDeadDoesNotTakeTheTerminal) {
	// #454's cause, in the order a Ctrl-C can force: the subshell of `( a; b )`
	// is dead and reaped before the child it forked for `a` reaches its handoff.
	int master = -1, slave = -1;
	ASSERT_EQ(::openpty(&master, &slave, nullptr, nullptr, nullptr), 0);
	const pid_t shell = ::fork();
	if (shell == 0) {
		::login_tty(slave);
		(void)::signal(SIGTTOU, SIG_IGN);
		int born[2], go[2], over[2];
		if (::pipe(born) != 0 || ::pipe(go) != 0 || ::pipe(over) != 0)
			::_exit(2);
		const pid_t subshell = ::fork();
		if (subshell == 0) {
			const pid_t me = ::getpid();
			const pid_t child = ::fork();
			if (child == 0) {
				char c = 0;
				(void)::setpgid(0, 0);
				(void)::write(born[1], "x", 1);
				(void)::read(go[0], &c, 1);
				lesh::runtime::tree_walking_executor::take_terminal_in_child(STDIN_FILENO, me);
				(void)::write(over[1], "started", 7);
				::_exit(0);
			}
			::pause();
			::_exit(3);
		}
		char text[8] = {};
		(void)::read(born[0], text, 1);
		(void)::kill(subshell, SIGINT);
		(void)::waitpid(subshell, nullptr, 0);
		::close(over[1]);
		(void)::write(go[1], "x", 1);
		const bool started = ::read(over[0], text, 7) != 0;  // EOF: it exited
		::_exit(started ? 4 : ::tcgetpgrp(STDIN_FILENO) == ::getpgrp() ? 0 : 5);
	}
	::close(slave);
	int status = 0;
	ASSERT_EQ(::waitpid(shell, &status, 0), shell);
	::close(master);
	EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << status;
}

TEST(UiPty, ADefaultHangupEndsTheShell) {
	// #142 rule 5: `kill -HUP $$` on a shell with no HUP trap was once simply
	// eaten. The shell leaves by its own door since #460, with zsh's status;
	// bash's and dash's presets die of the signal, as those shells do.
	for (const char* preset : {"", "emulate bash; ", "emulate sh; "}) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt));
		shell.type(std::string{preset} + "trap - HUP\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));

		ASSERT_EQ(::kill(shell.child(), SIGHUP), 0);
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value()) << "the shell swallowed a SIGHUP; saw: " << shell.seen();
		if (*preset == '\0')
			EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == 1) << *status;
		else
			EXPECT_TRUE(WIFSIGNALED(*status) && WTERMSIG(*status) == SIGHUP) << preset << *status;
	}
}

// --- leaving with background jobs (#460) ---------------------------------------

// A background job that says what ended it: SIGHUP, or the test's SIGUSR1 once
// the shell is gone. SIGHUP is the lower number, so one sent before that wins.
// Short sleeps and no `wait`: macOS's /bin/sh loses the signal, 4 times in 600,
// when the same hang-up kills the child it waits for.
class told_job {
public:
	explicit told_job(const scratch_home& home) : _said{home.path() + "/said"} {}

	// `around` is what stands before it, `end` what ends its command.
	[[nodiscard]] std::string start(std::string_view around = "", std::string_view end = "&") const {
		return std::string{around} + "/bin/sh -c 'trap \"echo hup >" + _said +
		       "; exit\" HUP; trap \"echo kept >" + _said +
		       "; exit\" USR1; echo up-$((1 + 1)) >/dev/tty; i=0; " +
		       "while [ $i -lt 1200 ]; do sleep 0.05; i=$((i + 1)); done' >/dev/null 2>&1 " +
		       std::string{end} + " echo job-$!-\r";
	}
	// "hup" or "kept". The shell has been reaped.
	[[nodiscard]] std::string fate(const std::string& seen) const {
		pid_t pid = 0;
		for (std::size_t at = 0; (at = seen.find("job-", at)) != std::string::npos; at += 4)
			if (seen[at + 4] >= '0' && seen[at + 4] <= '9')
				pid = static_cast<pid_t>(std::strtol(seen.c_str() + at + 4, nullptr, 10));
		if (pid <= 1)
			return "no job";
		(void)::kill(pid, SIGUSR1);
		const auto limit = awake_clock::now() + std::chrono::seconds{20};
		std::string word;
		while (awake_clock::now() < limit) {
			std::ifstream file{_said};
			if (file >> word)
				return word;
			std::this_thread::sleep_for(std::chrono::milliseconds{2});
		}
		return "nothing";
	}

private:
	std::string _said;
};

constexpr std::string_view kRunningJobs = "you have running jobs.";

TEST(UiPty, LeavingWithAJobWarnsOnceAndHangsItUp) {
	// zsh 5.9, each over a pty: `exit` and Ctrl-D alike, in any order; the rest
	// of the warned line is dropped; an empty line and a syntax error in between
	// leave the warning standing.
	struct {
		const char* first;
		const char* between;
		const char* second;
		int status;
	} const cases[] = {{"exit\r", "", "exit\r", 0},
	                   {"\x04", "", "\x04", 0},
	                   {"exit 3; echo not-$((1 + 1))\r", "", "\x04", 0},
	                   {"\x04", "\r", "exit 4\r", 4},
	                   {"exit\r", "echo )\r", "exit\r", 1}};
	for (const auto& one : cases) {
		SCOPED_TRACE(one.first + std::string{one.between} + one.second);
		const scratch_home home{kRc};
		const told_job job{home};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.wait_for(kPrompt));
		shell.type(job.start());
		ASSERT_TRUE(shell.wait_until_up() && shell.wait_for(kPrompt, 2)) << shell.seen();
		shell.type(one.first);
		ASSERT_TRUE(shell.wait_for(kRunningJobs) && shell.wait_for(kPrompt, 3)) << shell.seen();
		if (*one.between != '\0') {
			shell.type(one.between);
			ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << shell.seen();
		}
		shell.type(one.second);
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value()) << shell.seen();
		EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == one.status) << *status;
		EXPECT_EQ(shell.seen().find("not-2"), std::string::npos) << shell.seen();
		EXPECT_EQ(job.fate(shell.seen()), "hup");
	}
}

TEST(UiPty, ACommandBetweenTwoExitsWarnsAgain) {
	const scratch_home home{kRc};
	const told_job job{home};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type(job.start());
	ASSERT_TRUE(shell.wait_until_up() && shell.wait_for(kPrompt, 2)) << shell.seen();
	shell.type("exit\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	shell.type("echo status-$?\r");
	ASSERT_TRUE(shell.wait_for("status-0") && shell.wait_for(kPrompt, 4)) << shell.seen();
	shell.type("\x04");
	EXPECT_TRUE(shell.wait_for(kRunningJobs, 2) && shell.wait_for(kPrompt, 5)) << shell.seen();
}

TEST(UiPty, WhichJobsTheShellTakesWithIt) {
	enum class way { exit, close, hangup };
	struct {
		const char* before;  // a line of its own
		const char* around;
		const char* end;
		const char* after;
		way leaves;
		bool warns;
		const char* fate;
	} const cases[] = {
		{"", "", "&", "", way::close, false, "hup"},
		{"", "", "&", "", way::hangup, false, "hup"},
		{"", ": | ", "&", "", way::exit, true, "hup"},
		{"", "", "&!", "", way::exit, false, "kept"},
		{"", "", "&!", "", way::close, false, "kept"},
		{"", "", "&", "disown", way::exit, false, "kept"},
		{"", ": | ", "&", "disown", way::close, false, "kept"},
		{"", "", "&", "disown $!", way::hangup, false, "kept"},
		{"", "nohup ", "&", "", way::exit, true, "kept"},
		{"", "nohup ", "&", "", way::close, false, "kept"},
		{"setopt no_hup", "", "&", "", way::exit, true, "kept"},
		{"setopt no_hup", "", "&", "", way::close, false, "kept"},
		{"setopt no_check_jobs", "", "&", "", way::exit, false, "hup"},
		{"setopt no_check_running_jobs", "", "&", "", way::exit, false, "hup"},
		// bash: no warning, and its jobs go only when it is hung up itself.
		{"emulate bash", "", "&", "", way::exit, false, "kept"},
		{"emulate bash", "", "&", "", way::close, false, "hup"},
		{"emulate bash", "", "&", "disown", way::hangup, false, "kept"},
		// dash: never.
		{"emulate sh", "", "&", "", way::exit, false, "kept"},
		{"emulate sh", "", "&", "", way::hangup, false, "kept"},
	};
	for (const auto& one : cases) {
		SCOPED_TRACE(std::string{one.before} + " | " + one.around + "job " + one.end + " | " +
		             one.after + " | " + std::to_string(static_cast<int>(one.leaves)));
		const scratch_home home{kRc};
		const told_job job{home};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.wait_for(kPrompt));
		std::size_t prompts = 1;
		const auto run = [&](const std::string& line) {
			shell.type(line);
			return shell.wait_for(kPrompt, ++prompts);
		};
		if (*one.before != '\0')
			ASSERT_TRUE(run(std::string{one.before} + "\r")) << shell.seen();
		ASSERT_TRUE(run(job.start(one.around, one.end)) && shell.wait_until_up()) << shell.seen();
		if (*one.after != '\0')
			ASSERT_TRUE(run(std::string{one.after} + "\r")) << shell.seen();
		if (one.leaves == way::exit) {
			if (one.warns)
				ASSERT_TRUE(run("exit\r")) << shell.seen();
			shell.type("exit\r");
		} else if (one.leaves == way::hangup) {
			ASSERT_EQ(::kill(shell.child(), SIGHUP), 0);
		} else {
			shell.hang_up();
		}
		ASSERT_TRUE(shell.reap().has_value()) << shell.seen();
		EXPECT_EQ(shell.seen().find(kRunningJobs) != std::string::npos, one.warns) << shell.seen();
		EXPECT_EQ(job.fate(shell.seen()), one.fate);
	}
}

TEST(UiPty, AHangupTrapRunsWhenTheTerminalCloses) {
	const scratch_home home{kRc};
	const std::string file = home.path() + "/heard";
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("trap 'echo heard >" + file + "' HUP\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	shell.hang_up();
	ASSERT_TRUE(shell.reap().has_value());
	std::ifstream in{file};
	std::string word;
	EXPECT_TRUE(in >> word && word == "heard");
}

TEST(UiPty, DisownNamesTheLastJobOrAPid) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("disown; echo none-$?\r");
	EXPECT_TRUE(shell.wait_for("no current job") && shell.wait_for("none-1")) << shell.seen();
	shell.type("disown 1; echo other-$?\r");
	EXPECT_TRUE(shell.wait_for("job not found: 1") && shell.wait_for("other-127")) << shell.seen();
	// A subshell has no jobs of its own, and the shell keeps its.
	shell.type("sleep 60 & (disown); echo sub-$?; disown $!; echo mine-$?\r");
	EXPECT_TRUE(shell.wait_for("sub-1") && shell.wait_for("mine-0")) << shell.seen();
}

TEST(UiPty, AChildTrapFiresAfterACommand) {
	// #142 rule 4a, end to end, and the defect that motivated the whole ticket.
	// `trap 'cmd' CHLD` installs `record_signal`; the old save-once hub stomped
	// it at the next reassert and went on chaining to the disposition from before
	// the trap existed, so `g_pending[CHLD]` was never set and the body never ran.
	// In the background: zsh's trap hears of no foreground command (#531).
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("trap 'echo caught-$((1 + 1))' CHLD\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));

	shell.type("/bin/echo ran &\r");
	EXPECT_TRUE(shell.wait_for("caught-2")) << "the CHLD trap never fired; saw: " << shell.seen();
}

TEST(UiPty, ATestPastItsDeadlineFailsWithWhatWasSeen) {
	// #443: the harness gives up for the whole test, not for one wait.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	test_deadline::expire_now();
	const auto started = awake_clock::now();
	EXPECT_NONFATAL_FAILURE((void)shell.wait_for("never"), kPrompt.data());
	EXPECT_FALSE(shell.wait_for("never"));
	EXPECT_FALSE(shell.reap().has_value());
	EXPECT_LT(awake_clock::now() - started, std::chrono::seconds{5});
}

TEST(UiPty, TheHarnessLeavesNoProcessOfTheShellsSessionBehind) {
	// #443: hundreds of stopped `sleep`s were left by repeats of the Ctrl-Z cases.
	// Once with the shell killed, once after it exited on its own.
	for (const bool exits : {false, true}) {
		pid_t session = 0;
		{
			const scratch_home home{kRc};
			shell_on_a_pty shell{home};
			ASSERT_TRUE(shell.alive());
			session = shell.child();
			ASSERT_TRUE(shell.wait_for(kPrompt));
			shell.type(announced("sleep 30") + " &\r");
			ASSERT_TRUE(shell.wait_until_up()) << "saw: " << shell.seen();
			shell.type(announced_to_stop("sleep 30") + "\r");
			ASSERT_TRUE(shell.wait_until_up(2)) << "saw: " << shell.seen();
			shell.type("\x1a");
			ASSERT_TRUE(shell.wait_for(kStopReport)) << "saw: " << shell.seen();
			EXPECT_GE(session_members(session).size(), 3u);
			if (exits) {
				// The job is told of first (#460).
				shell.type("exit\r");
				ASSERT_TRUE(shell.wait_for("you have running jobs.")) << "saw: " << shell.seen();
				shell.type("exit\r");
				ASSERT_TRUE(shell.reap().has_value()) << "saw: " << shell.seen();
			}
		}
		EXPECT_TRUE(session_members(session).empty()) << (exits ? "exited" : "killed");
	}
}

TEST(UiPty, ControlCDuringAForegroundCommandStillYields130AndFiresTheTrap) {
	// #142's second amendment: delivery is pinned to the shell thread now - the
	// loop thread and every helper block the caught set at spawn - so a Ctrl-C
	// during EXECUTION reaches the one thread that owns `g_pending` every time
	// rather than whichever thread the kernel happened to pick. The behaviour
	// asserted is #134's and unchanged; what is new is that it is deterministic.
	//
	// It is also where the accepted consequence shows: SIGINT carries no
	// SA_RESTART, so it now reliably interrupts the shell thread's syscalls
	// mid-command. Anything that surfaces here is a real latent bug on the
	// executor's EINTR path rather than a flake.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("trap 'echo caught-$((1 + 1))' INT\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));

	shell.type(announced("sleep 5") + "\r");
	ASSERT_TRUE(shell.wait_until_up()) << "saw: " << shell.seen();
	shell.type("\x03");

	EXPECT_TRUE(shell.wait_for("caught-2")) << "the INT trap did not fire; saw: " << shell.seen();
	shell.type("echo status=$?\r");
	EXPECT_TRUE(shell.wait_for("status=130")) << "saw: " << shell.seen();
}

TEST(UiPty, ControlCDuringAForegroundCommandAbandonsTheRestOfTheLine) {
	// THE OTHER HALF of the case above, and the half nothing was watching. With no
	// trap set, #52's interactive default is what answers SIGINT: the shell stops
	// running the line rather than merely surviving it. `sleep 5; echo after` must
	// print nothing after the Ctrl-C - dash, zsh and bash all agree, and lesh
	// agreed too before #159 handed the terminal to the child.
	//
	// That handoff is exactly what put this at risk: the child's group becomes the
	// terminal's foreground group, so the keyboard interrupt no longer reaches the
	// shell at all, and BOTH of the dispositions' answers - the trap body above,
	// and this unwind - stop happening unless the reap synthesizes the delivery.
	// The first version of #159's synthesis covered only the trap, `echo after`
	// ran, and no test in this file noticed. This is that test.
	//
	// THE MARKER IS COMPUTED, not typed. The editor renders the line as it is
	// keyed, so any literal in the command text is already on the terminal before
	// anything runs; `$((1 + 1))` is on screen as five characters and can only
	// become `2` by being executed.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type(announced("sleep 5") + "; echo $((1 + 1))-ran-anyway\r");
	// The command is the foreground job and the editor parked, which is what makes
	// this the during-a-command path and not the at-the-prompt one the cancel-line
	// tests cover.
	ASSERT_TRUE(shell.wait_until_up()) << "saw: " << shell.seen();
	shell.type("\x03");

	// A second prompt is the line being over, however it ended. Waiting on it
	// rather than on a timeout is what keeps the absence assertion below honest:
	// `echo` would have run long before the shell asked for input again.
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "no prompt after the interrupt; saw: " << shell.seen();
	EXPECT_EQ(shell.count_of("2-ran-anyway"), 0u)
		<< "the interrupt did not abandon the rest of the line; saw: " << shell.seen();

	shell.type("echo status=$?\r");
	EXPECT_TRUE(shell.wait_for("status=130")) << "saw: " << shell.seen();
}

TEST(UiPty, ControlZStopsTheForegroundCommandAndReturnsThePrompt) {
	// #161, and the whole of it: #159 reset SIGTSTP to default in the child and
	// gave it the terminal, so the suspend character now genuinely stops a
	// foreground external - and every foreground `waitpid(pid, &st, 0)` in the
	// executor blocked forever on a child that was never going to exit. WITHOUT
	// THE FIX THIS TEST HANGS, which is why every assertion below is a budgeted
	// `wait_for` and not a sleep: the harness turns the hang into a failed
	// expectation with the transcript attached, rather than leaving it for ctest's
	// global timeout to notice.
	//
	// `\x1a` IS THE TTY DRIVER'S VSUSP, not a key the editor binds. It only means
	// SIGTSTP while the terminal is cooked and ISIG is on, which is exactly the
	// state the loop restores before running a command - so this reaches the
	// foreground process group the same way the Ctrl-C tests above reach it, and
	// tests the during-a-command path rather than the at-the-prompt one.
	//
	// `sleep 30` and not `sleep 5`: the assertions below must run against a
	// process that is still there, and a 5-second command could exit on its own
	// under a loaded machine and pass this test for the wrong reason.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type(announced_to_stop("sleep 30") + "\r");
	ASSERT_TRUE(shell.wait_until_up()) << "saw: " << shell.seen();
	shell.type("\x1a");

	ASSERT_TRUE(shell.wait_for(kStopReport))
		<< "no stopped report - the shell is still waiting on a stopped child; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2))
		<< "no prompt after the stop; saw: " << shell.seen();

	// 128 + WSTOPSIG, which for the suspend character is SIGTSTP. Computed rather
	// than typed: `status=` is on the wire the moment it is keyed, so only the
	// digits can distinguish a shell that ran the command from one that echoed it.
	shell.type("echo status=$?\r");
	EXPECT_TRUE(shell.wait_for("status=" + std::to_string(128 + SIGTSTP)))
		<< "$? is not 128+SIGTSTP after the stop; saw: " << shell.seen();

	// The process is there and stopped, neither reaped nor killed.
	shell.type("jobs -l; echo listed-$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("listed-2")) << shell.seen();
	const std::vector<pid_t> listed = suspended_pids(shell.seen());
	ASSERT_EQ(listed.size(), 1u) << shell.seen();
	const pid_t stopped = listed[0];
	ASSERT_GT(stopped, 0) << "no pid in the stopped report; saw: " << shell.seen();
	EXPECT_EQ(::kill(stopped, 0), 0)
		<< "the reported process is gone, so it was never stopped; saw: " << shell.seen();

	shell.type("kill -CONT " + std::to_string(stopped) + "; echo cont=$?-$((1 + 1))\r");
	EXPECT_TRUE(shell.wait_for("cont=0-2"))
		<< "`kill -CONT` of the stopped pid did not succeed from a usable prompt; saw: "
		<< shell.seen();

	// Cleanup, and the reason the command above is `sleep 30`: continued, it would
	// outlive this test by half a minute. Through the shell first, so the prompt is
	// asserted usable a second time, and then directly.
	shell.type("kill -KILL " + std::to_string(stopped) + "\r");
	EXPECT_TRUE(shell.wait_for(kPrompt, 5)) << "saw: " << shell.seen();
	::kill(stopped, SIGKILL);
}

TEST(UiPty, AForegroundPipelineHandsTheTerminalToTheWholeJob) {
	// #160, and the case the acceptance criteria call `ls | less`: a pipeline is ONE
	// foreground job, so the terminal goes to its process group and every stage is
	// in that group. Only a pager can show a human that it worked; what a test can
	// assert is the mechanism underneath it, which is that the LAST stage - the one
	// that never made a handoff call and only joined the leader's group - finds
	// itself the terminal's foreground group.
	//
	// THE LAST STAGE ON PURPOSE. The leader owning the terminal proves only that
	// `tcsetpgrp` was called; the last stage owning it proves the thing #160
	// actually decided, that one handoff to the group leader covers the job. A
	// per-stage handoff and a single one are indistinguishable from the leader.
	//
	// `sleep 1` FIRST so the leader is still alive while the probe runs. With
	// `echo x |` the leader would usually be a zombie by then and the test would be
	// asserting against a group whose leader had already gone - true here, but for
	// a reason that has nothing to do with what is being tested.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("sleep 1 | " + owns_terminal_probe("pipe") + "\r");
	EXPECT_TRUE(shell.wait_for("pipe2=owns"))
		<< "the last stage of a foreground pipeline is not the terminal's foreground group; saw: "
		<< shell.seen();
}

TEST(UiPty, AForegroundSubshellHandsTheTerminalToTheCommandInside) {
	// #160's other half, and the acceptance criterion `(nvim .)` takes the screen.
	//
	// WHAT MAKES THIS DIFFERENT FROM THE PIPELINE is why `enter_subshell` needed a
	// role at all. A subshell does not exec: the command inside it forks AGAIN,
	// into a process group of its own, so no handoff the subshell could make would
	// reach it. Only the saved tty fd SURVIVING into the subshell lets that inner
	// fork hand the terminal over, and this assertion is what says it survived -
	// against a shell that cleared it, the probe reports `lost` and nvim would be
	// running blind in a background group, which is the whole #158 defect.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("(" + owns_terminal_probe("sub") + ")\r");
	EXPECT_TRUE(shell.wait_for("sub2=owns"))
		<< "the command inside a foreground ( ) is not the terminal's foreground group; saw: "
		<< shell.seen();
}

TEST(UiPty, ABackgroundJobNeverBecomesTheTerminalsForegroundGroup) {
	// THE NEGATIVE SPACE, ASSERTED RATHER THAN ASSUMED (#158 decision 3, #160).
	// This is the half a widening change can silently break: `&` reaches the very
	// same `run_simple_command` a foreground command does, one fork further down,
	// and the only thing standing between it and the terminal is `enter_subshell`
	// clearing the saved fd. #160 turned that clearing into a decision with two
	// answers, so "the default is still clear" needs a test rather than a comment.
	//
	// A background job's fd 0 is /dev/null by POSIX, which is why the probe reads
	// TPGID from the CONTROLLING terminal instead of from a descriptor - the
	// question is whether the group was made foreground, not what it can read.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type(owns_terminal_probe("bg") + " &\r");
	ASSERT_TRUE(shell.wait_for("bg2="))
		<< "the background probe never reported at all; saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for("bg2=lost"))
		<< "a background job took the terminal; saw: " << shell.seen();
	EXPECT_EQ(shell.count_of("bg2=owns"), 0u)
		<< "a background job took the terminal; saw: " << shell.seen();
}

namespace {

// Whether the process running it is in the process group whose id is `$1` AND
// that group is the terminal's foreground group - the two `ps` columns zsh and
// bash both answer with the interactive shell's own pgid from inside `$( )`.
// `$1` is the shell's `$$`, which is its pgid: the pty harness makes lesh a
// session leader.
[[nodiscard]] std::string in_shell_group_probe(std::string_view tag) {
	return std::string{R"(sh -c 'set -- $(ps -o pgid=,tpgid= -p $$) "$0"; )"
	                   R"([ "$1" = "$3" ] && [ "$2" = "$3" ] && echo )"} +
	       std::string{tag} + R"($((1 + 1))=shell || echo )" + std::string{tag} +
	       R"($((1 + 1))=other' $$)";
}

} // namespace

TEST(UiPty, ACommandSubstitutionStaysInTheShellsForegroundGroup) {
	// #237, reversing #160's "a command substitution that reads the tty fails
	// cleanly": zsh's rule, everywhere. Measured over a pty with `ps -o
	// pgid,tpgid` from inside each shape, zsh and bash both put a `$( )` child,
	// a pipeline stage inside one and a subshell inside one in the INTERACTIVE
	// SHELL's own group, which is the terminal's foreground group. That is what
	// lets `$(atuin search -i)` and `$(... | fzf)` read the terminal.
	//
	// The probe's output is CAPTURED by the substitution and echoed back out,
	// which also proves each substitution ran at all.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("echo captured-$(" + in_shell_group_probe("cs") + ")\r");
	EXPECT_TRUE(shell.wait_for("captured-cs2=shell"))
		<< "a command substitution left the shell's group; saw: " << shell.seen();

	shell.type("echo captured-$(" + in_shell_group_probe("pipe") + " | cat)\r");
	EXPECT_TRUE(shell.wait_for("captured-pipe2=shell"))
		<< "a pipeline inside `$( )` formed a group; saw: " << shell.seen();

	shell.type("echo captured-$( (" + in_shell_group_probe("sub") + ") )\r");
	EXPECT_TRUE(shell.wait_for("captured-sub2=shell"))
		<< "a subshell inside `$( )` formed a group; saw: " << shell.seen();

	EXPECT_EQ(shell.count_of("2=other"), 0u) << shell.seen();
}

TEST(UiPty, ControlZStopsEveryStageOfAForegroundPipeline) {
	// THE REVIEW DEFECT IN #160's FIRST CUT, as a test. The terminal handoff is one
	// per process GROUP - the pipeline's leader makes it for the whole job - but
	// #158 decision 4's signal reset is one per PROCESS THAT EXECS, and while both
	// lived in one function only the leader got either. So stages 2..N exec'd with
	// SIGTTOU, SIGTTIN and SIGTSTP still SIG_IGN, inherited from the editing loop:
	// `ls | less` handed `less` a SIGTSTP it could not act on, and this case stopped
	// the first `sleep` while the second ignored the stop and the shell blocked in
	// its wait for the remaining thirty seconds.
	//
	// WITHOUT THE FIX THIS TEST FAILS BY BLOCKING into the harness budget rather
	// than by asserting something false, which is why every step is a budgeted
	// `wait_for`: the second stage never stops, so the second report never comes and
	// no prompt does either.
	//
	// TWO SUSPENDED PROCESSES IS THE ASSERTION, not one.
	//
	// `sleep 30` twice, for #161's reason: the assertions below run against
	// processes that must still be there, and a short command could exit on its own
	// under load and pass this for the wrong reason.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type(announced_to_stop("sleep 30") + " | " + announced_to_stop("sleep 30") + "\r");
	ASSERT_TRUE(shell.wait_until_up(2)) << "saw: " << shell.seen();
	shell.type("\x1a");

	// One job and one report, once every stage has stopped.
	ASSERT_TRUE(shell.wait_for(kStopReport))
		<< "only one stage of the pipeline stopped - the others exec'd with the shell's "
		   "ignored SIGTSTP and the shell is still waiting on them; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2))
		<< "no prompt after the stop; saw: " << shell.seen();

	// 128 + WSTOPSIG for the suspend character, composed from the members the same
	// way any pipeline status is - here every member stopped, so the last one decides
	// and it decides the same as the rest.
	shell.type("echo status=$?\r");
	EXPECT_TRUE(shell.wait_for("status=" + std::to_string(128 + SIGTSTP)))
		<< "$? is not 128+SIGTSTP after the pipeline stopped; saw: " << shell.seen();

	// Both processes are there and both are stopped.
	shell.type("jobs -l; echo listed-$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("listed-2")) << shell.seen();
	const std::vector<pid_t> stopped = suspended_pids(shell.seen());
	ASSERT_GE(stopped.size(), 2u)
		<< "fewer than two pids in the stopped reports; saw: " << shell.seen();
	EXPECT_NE(stopped[0], stopped[1]) << "the same pid was reported twice";
	for (const pid_t pid : stopped) {
		EXPECT_GT(pid, 0);
		EXPECT_EQ(::kill(pid, 0), 0)
			<< "reported pid " << pid << " is gone, so it was never stopped; saw: "
			<< shell.seen();
	}

	// Cleanup, and the reason the commands are `sleep 30`: continued, they would
	// outlive this test by half a minute. `kill -CONT` first, so the prompt is
	// asserted usable afterwards and the documented way out is exercised on a
	// pipeline as well as on a simple command; then SIGKILL.
	//
	// ONE LINE, one `wait_for`, exactly as the simple-command case next door does
	// it - `kill` takes every pid at once. Typing a second line before the prompt
	// for the first has come back is what this file's budgeted waits exist to
	// avoid, and staying prompt-synchronized is this file's convention.
	std::string cleanup = "kill -CONT";
	for (const pid_t pid : stopped)
		cleanup += " " + std::to_string(pid);
	shell.type(cleanup + "; echo cont=$?-$((1 + 1))\r");
	EXPECT_TRUE(shell.wait_for("cont=0-2"))
		<< "`kill -CONT` of the stopped pids did not succeed from a usable prompt; saw: "
		<< shell.seen();
	for (const pid_t pid : stopped)
		::kill(pid, SIGKILL);
}

TEST(UiPty, ControlCDuringAForegroundPipelineYields130AndAbandonsTheLine) {
	// `sleep 5 | cat` STILL DIES TO A SINGLE CTRL-C, which is an acceptance
	// criterion precisely because #160 is what puts it at risk. Handing the
	// pipeline's group the terminal excludes the shell from the keyboard interrupt,
	// so the reap has to synthesize the delivery the way #159's does for a simple
	// command - and if it does not, the shell reports 130 and then calmly runs the
	// rest of the line, which dash, zsh and bash all refuse to do (measured on this
	// machine) and which lesh refused to do before the pipeline had a handoff.
	//
	// THE STATUS AND THE ABANDON ARE ONE CONTRACT, not two assertions that happen
	// to sit together: the member whose status became the pipeline's is the member
	// the interrupt note asks about, so `$?` being 130 from a kill is exactly what
	// abandons the line. Asserting only one of them would let the pair drift.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type(announced("sleep 5") + " | " + announced("cat") +
	           "; echo $((1 + 1))-pipe-ran-anyway\r");
	ASSERT_TRUE(shell.wait_until_up(2)) << "saw: " << shell.seen();
	shell.type("\x03");

	// A second prompt is the line being over, however it ended, and waiting on it
	// rather than on a timeout is what keeps the absence assertion honest.
	ASSERT_TRUE(shell.wait_for(kPrompt, 2))
		<< "no prompt after the interrupt - the shell is still waiting on the pipeline; saw: "
		<< shell.seen();
	EXPECT_EQ(shell.count_of("2-pipe-ran-anyway"), 0u)
		<< "the interrupt did not abandon the rest of the line; saw: " << shell.seen();

	shell.type("echo status=$?\r");
	EXPECT_TRUE(shell.wait_for("status=130")) << "saw: " << shell.seen();
}

TEST(UiPty, ControlCDuringAForegroundPipelineFiresTheIntTrap) {
	// The sibling of the case above and of #159's own trap test, for the job shape
	// #160 adds. Measured on this machine with `trap 'echo T' INT; sleep 5 | cat`
	// and Ctrl-C on a pty: dash fires the trap, zsh fires it, bash does not. That
	// is the same three-shell split #159 resolved for the simple command, so it
	// gets the same answer - ADR-0001 makes dash the POSIX floor and #98 decision 3
	// is the owner's override adopting zsh's INT-trap visibility, and bash's
	// silence is the divergence that decision declined by name.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("trap 'echo caught-$((1 + 1))' INT\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));

	shell.type(announced("sleep 5") + " | " + announced("cat") + "\r");
	ASSERT_TRUE(shell.wait_until_up(2)) << "saw: " << shell.seen();
	shell.type("\x03");

	EXPECT_TRUE(shell.wait_for("caught-2"))
		<< "the INT trap did not fire for a foreground pipeline; saw: " << shell.seen();
}

TEST(UiPty, ControlCDuringAForegroundSubshellYields130AndAbandonsTheLine) {
	// The same contract for the same reason one construct over - and the one that
	// needed more than a call to `note_interrupt_after_handoff` to keep.
	//
	// A `( )` puts TWO processes between the keyboard and the shell. The interrupt
	// reaches the command inside the subshell, which dies of it; the SUBSHELL is
	// excluded too, and it has no interactive default left - `enter_subshell` drops
	// #52's, because a subshell is not the process that reads commands - so the
	// pending flag it records for itself would be dropped on the floor, the
	// subshell would exit 130 of its own accord, and the parent's note keys on
	// WIFSIGNALED and would see an ordinary exit. `echo after` would run.
	//
	// So the subshell takes SIGINT's REAL DEFAULT ACTION and dies of it, which is
	// what the kernel would have done had the terminal not moved, and the only
	// thing the waiting parent can tell apart from `exit 130`. dash, zsh and bash
	// all abandon the line here (measured on this machine), and so did lesh before
	// the subshell had a handoff to be excluded by.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("(" + announced("sleep 5") + "); echo $((1 + 1))-sub-ran-anyway\r");
	ASSERT_TRUE(shell.wait_until_up()) << "saw: " << shell.seen();
	shell.type("\x03");

	ASSERT_TRUE(shell.wait_for(kPrompt, 2))
		<< "no prompt after the interrupt - the shell is still waiting on the subshell; saw: "
		<< shell.seen();
	EXPECT_EQ(shell.count_of("2-sub-ran-anyway"), 0u)
		<< "the interrupt did not abandon the rest of the line; saw: " << shell.seen();

	shell.type("echo status=$?\r");
	EXPECT_TRUE(shell.wait_for("status=130")) << "saw: " << shell.seen();
}

TEST(UiPty, ControlDAtAnEmptyPromptExitsAndRestoresTheTerminal) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	// While it is editing, the terminal is the editor's.
	struct termios editing{};
	ASSERT_TRUE(shell.modes(editing));
	EXPECT_FALSE(is_cooked(editing)) << "the editor never took the terminal";

	shell.type("\x04");
	const std::optional<int> status = shell.reap();
	ASSERT_TRUE(status.has_value()) << "Ctrl-D did not end the session";
	EXPECT_TRUE(WIFEXITED(*status)) << "saw: " << shell.seen();

	struct termios after{};
	ASSERT_TRUE(shell.modes(after));
	EXPECT_TRUE(is_cooked(after)) << "a normal exit left the terminal raw";
}

TEST(UiPty, TheExitBuiltinEndsTheSessionWithItsStatus) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("exit 3\r");
	const std::optional<int> status = shell.reap();
	ASSERT_TRUE(status.has_value()) << "`exit` did not end the session; saw: " << shell.seen();
	ASSERT_TRUE(WIFEXITED(*status));
	EXPECT_EQ(WEXITSTATUS(*status), 3);

	struct termios after{};
	ASSERT_TRUE(shell.modes(after));
	EXPECT_TRUE(is_cooked(after)) << "`exit` left the terminal raw";
}

TEST(UiPty, AnAcceptedExitPaintsNoSecondPromptAndLeavesAFreshLine) {
	// #152, both halves at once. `exit` is honoured by the SHELL thread, which
	// answers the `execute` slot and only then says the session is over - so the
	// loop used to unpark, repaint a prompt for a line that will never be typed,
	// and exit out from under it, leaving the parent's cursor parked after
	// `lesh-test>`. ONE prompt for the whole session is the assertion: the
	// blitter diffs, so typing `exit` re-emits no prompt, and a second
	// occurrence can only be a repaint that should not have happened.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("exit\r");
	const std::optional<int> status = shell.reap();
	ASSERT_TRUE(status.has_value()) << "`exit` did not end the session; saw: " << shell.seen();
	ASSERT_TRUE(WIFEXITED(*status));
	EXPECT_EQ(WEXITSTATUS(*status), 0);

	EXPECT_EQ(shell.count_of(kPrompt), 1u)
		<< "a prompt was painted after the accepted `exit`; saw: " << shell.seen();
	EXPECT_TRUE(a_newline_follows_the_last_prompt(shell.seen(), kPrompt))
		<< "`exit` left the cursor mid-line; saw: " << shell.seen();
}

TEST(UiPty, AnExitWithAStatusAlsoLeavesAFreshLine) {
	// The same path with a status on it: `exit N` is still an accepted line, and
	// the status is the shell's answer, not a different exit sequence.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("exit 3\r");
	const std::optional<int> status = shell.reap();
	ASSERT_TRUE(status.has_value()) << "`exit 3` did not end the session; saw: " << shell.seen();
	ASSERT_TRUE(WIFEXITED(*status));
	EXPECT_EQ(WEXITSTATUS(*status), 3);

	EXPECT_EQ(shell.count_of(kPrompt), 1u)
		<< "a prompt was painted after the accepted `exit 3`; saw: " << shell.seen();
	EXPECT_TRUE(a_newline_follows_the_last_prompt(shell.seen(), kPrompt))
		<< "`exit 3` left the cursor mid-line; saw: " << shell.seen();
}

TEST(UiPty, ControlDAtAnEmptyPromptLeavesAFreshLine) {
	// The EOF half. Nothing is accepted here and nothing runs, so no `\r\n` was
	// ever written: the cursor is sitting just after `lesh-test>` when the loop
	// tears down, and the teardown is the only side that can move it.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("\x04");
	const std::optional<int> status = shell.reap();
	ASSERT_TRUE(status.has_value()) << "Ctrl-D did not end the session; saw: " << shell.seen();
	ASSERT_TRUE(WIFEXITED(*status));

	EXPECT_EQ(shell.count_of(kPrompt), 1u)
		<< "a prompt was painted after the EOF; saw: " << shell.seen();
	EXPECT_TRUE(a_newline_follows_the_last_prompt(shell.seen(), kPrompt))
		<< "Ctrl-D left the cursor mid-line; saw: " << shell.seen();
}

TEST(UiPty, DyingOnTheAssertPathStillRestoresTheTerminal) {
	// #98 decision 5, and the one that is easiest to get wrong: `LESH_ASSERT`
	// dies through `std::abort()`, so SIGABRT is the assert-and-die path. The
	// registered restore is async-signal-safe - one `tcgetpgrp`, one `tcsetattr`,
	// one `write` - and it re-raises afterwards, so the crash still produces its
	// core and its sanitizer report.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	struct termios editing{};
	ASSERT_TRUE(shell.modes(editing));
	ASSERT_FALSE(is_cooked(editing));

	ASSERT_EQ(::kill(shell.child(), SIGABRT), 0);
	const std::optional<int> status = shell.reap();
	ASSERT_TRUE(status.has_value()) << "the child outlived SIGABRT";

	struct termios after{};
	ASSERT_TRUE(shell.modes(after));
	EXPECT_TRUE(is_cooked(after)) << "the fatal-signal path left the terminal raw";
}

TEST(UiPty, ATerminalBelowTheFloorIsRefusedInOneLine) {
	// #97 decision 3: below the floor, leshper never starts. Exit 2, one line -
	// and NOT a degraded renderer, which is the half of the decision that is
	// invisible in the code and would be easy to add later by accident.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home, "dumb"};
	ASSERT_TRUE(shell.alive());

	const std::optional<int> status = shell.reap();
	ASSERT_TRUE(status.has_value()) << "a below-floor terminal did not end the session";
	ASSERT_TRUE(WIFEXITED(*status));
	EXPECT_EQ(WEXITSTATUS(*status), 2);
	EXPECT_NE(shell.seen().find("below the terminal floor"), std::string::npos)
		<< "saw: " << shell.seen();
	EXPECT_EQ(shell.count_of(kPrompt), 0u) << "it started anyway";
}

TEST(UiPty, AnUnsetTermIsAssumedXterm256ColorAndStaysUnset) {
	// #393: lesh never exports a TERM it invented. With none, the editor still
	// paints in colour (its own capabilities assume xterm-256color) and the
	// environment a command sees has no TERM.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home, nullptr};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();

	shell.type("exit");
	EXPECT_TRUE(shell.wait_for(kRunnable))
		<< "no colour with an unset TERM; saw: " << shell.seen();
	shell.type("\x03");
	ASSERT_TRUE(shell.wait_for("^C"));
	shell.type("print -r -- unset$((1 + 1))=[${TERM-none}]\r");
	EXPECT_TRUE(shell.wait_for("unset2=[none]")) << "saw: " << shell.seen();
}

namespace {
// What `lesh -c` prints for `body` with `$TERM` set to `term`, or unset when
// null. popen, no pty: scripts and `-c` are not interactive (#393).
std::string run_c_with_term(const char* term, const char* body) {
	std::string command = term != nullptr ? std::string{"TERM='"} + term + "' " : "env -u TERM ";
	command += std::string{"'"} + LESH_BINARY + "' -c '" + body + "' 2>&1 </dev/null";
	std::string out;
	std::FILE* pipe = ::popen(command.c_str(), "r");
	if (pipe == nullptr)
		return out;
	char chunk[512];
	std::size_t got = 0;
	while ((got = std::fread(chunk, 1, sizeof chunk, pipe)) > 0)
		out.append(chunk, got);
	::pclose(pipe);
	return out;
}
} // namespace

TEST(UiPty, ADashCNeverInventsATerm) {
	// #393: lesh used to `setenv("TERM", "xterm-256color")` unconditionally.
	const char* const body = "print -r -- \"[$TERM]\"; env | grep ^TERM= || echo no-term-in-env";
	EXPECT_EQ(run_c_with_term("tmux-256color", body), "[tmux-256color]\nTERM=tmux-256color\n");
	EXPECT_EQ(run_c_with_term(nullptr, body), "[]\nno-term-in-env\n");
}

TEST(UiPty, ASetTermReachesTheShellAsItIs) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home, "tmux-256color"};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("print -r -- set$((1 + 1))=[$TERM]\r");
	EXPECT_TRUE(shell.wait_for("set2=[tmux-256color]")) << "saw: " << shell.seen();
}

TEST(UiPty, ABoundKeyAcceptsTheSuggestionTheLoopApplied) {
	// F-25 ON A REAL TERMINAL (#144): the autosuggester proposes off the session's
	// own history, the loop applies the batch, and a key the rc BOUND runs an
	// action that reads the proposal back through `lesh_proposal_read` and stages
	// it. Every seam in that sentence is a different ticket's, and this is the
	// only test that has all of them at once.
	//
	// NO DEFAULT BINDING IS ASSERTED, and none exists: #140 decides which key
	// accepts, and fish's answer overloads a MOTION at end of buffer, which is not
	// a decision to make from here. The rc binds `<C-y>`, which is what a user
	// does today.
	//
	// THE ARITHMETIC IS THE ASSERTION. `42` is nowhere in what is typed and
	// nowhere in what is painted - not in the suggestion's virtual text either -
	// so a second `42` on the wire can only be a second RUN of the remembered
	// line. Had the accept read nothing, `echo $((6*` would have gone to the
	// continuation prompt instead, which is what this test saw while #144 was
	// open.
	//
	// `<C-g>` AND NOT `<C-y>`, which is what fish's accept-ish keys are near:
	// `enter_raw` clears ICANON and ECHO and nothing else, so IEXTEN is still on
	// and the BSD driver eats Ctrl-Y as VDSUSP before any byte reaches the shell.
	// Ctrl-G is no `c_cc` entry on either platform. Whether the editor should
	// clear IEXTEN is #98's question and not this test's.
	const scratch_home home{"PS1='lesh-test>'\nbind '<C-g>' accept_autosuggestion\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("echo $((6*7))\r");
	ASSERT_TRUE(shell.wait_for("42")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();

	// A prefix of the remembered line, then the bound key, then Enter.
	shell.type("echo $((6*");
	// Not before the suggestion shows (#462): the key takes what is there.
	ASSERT_TRUE(shell.wait_for(kSuggestion)) << "saw: " << shell.seen();
	shell.type("\x07\r");

	EXPECT_TRUE(shell.wait_for("42", 2)) << "the accept never reached the buffer; saw: "
	                                     << shell.seen();
}

TEST(UiPty, RawModeClearsIEXTENAndTheExitPutsItBack) {
	// #140 decision 1, and #98's raw mode made complete. On macOS and the BSDs
	// IEXTEN is what makes the driver's extended `c_cc` entries live: Ctrl-Y is
	// VDSUSP, Ctrl-O is VDISCARD, Ctrl-V is VLNEXT, Ctrl-W is VWERASE and Ctrl-R
	// is VREPRINT, and every one of those bytes is eaten before the decoder sees
	// it. fish and zle both clear the bit; so does `enter_raw` now, and which
	// keys a user can bind stops being a fact about the platform.
	//
	// IT RIDES THE ORDINARY RESTORE. There is no second save and no second
	// restore path: `_original` is the whole termios from before the first
	// `enter_raw`, and `leave_raw` and the armed exit restore write it back
	// wholesale - which is why the "after" half of this test is an assertion
	// about a bit nobody wrote code for.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());

	struct termios before{};
	ASSERT_TRUE(shell.modes(before));
	ASSERT_TRUE(extended_input(before)) << "the pty did not start with IEXTEN on";

	ASSERT_TRUE(shell.wait_for(kPrompt));
	struct termios editing{};
	ASSERT_TRUE(shell.modes(editing));
	EXPECT_FALSE(extended_input(editing)) << "the editor left IEXTEN on";
	// And nothing else moved: ISIG is still the driver's job (tty.h's first rule).
	EXPECT_NE(editing.c_lflag & ISIG, 0u);

	shell.type("\x04");
	ASSERT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";

	struct termios after{};
	ASSERT_TRUE(shell.modes(after));
	EXPECT_TRUE(extended_input(after)) << "the exit path did not restore IEXTEN";
	EXPECT_TRUE(is_cooked(after));
}

TEST(UiPty, AControlVByteReachesTheShellNowThatIEXTENIsOff) {
	// The bit above, spent. `<C-v>` is VLNEXT on this platform, so before #147
	// the driver swallowed the 0x16 and quoted the byte after it - and the `\r`
	// that follows here would have been inserted as a literal carriage return,
	// sending `echo $((6*` to the continuation prompt instead of running
	// anything. Ctrl-V is the sharpest of the five to test with because its
	// failure mode is not "nothing happened" but "the next key was stolen too".
	//
	// THE ARITHMETIC IS THE ASSERTION, the same way #144's is: `42` is nowhere in
	// what is typed and nowhere in what is painted, so a second `42` on the wire
	// can only be a second RUN of the remembered line - which means the byte
	// reached the keymap, dispatched the action the rc bound, and the action read
	// the proposal back.
	const scratch_home home{"PS1='lesh-test>'\nbind '<C-v>' accept_autosuggestion\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("echo $((6*7))\r");
	ASSERT_TRUE(shell.wait_for("42")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();

	shell.type("echo $((6*");
	// Not before the suggestion shows (#462): the key takes what is there.
	ASSERT_TRUE(shell.wait_for(kSuggestion)) << "saw: " << shell.seen();
	shell.type("\x16\r");

	EXPECT_TRUE(shell.wait_for("42", 2))
		<< "the Ctrl-V byte never reached the shell; saw: " << shell.seen();
}

TEST(UiPty, TheDefaultRightArrowAcceptsTheSuggestionAndTheLineRuns) {
	// #140's table on a real terminal, with NOTHING bound by the rc: `<Right>`
	// is `accept_suggestion_or_forward_char` out of the box, the cursor is at
	// the end of the buffer and a suggestion is showing, so the key accepts and
	// Enter runs what it accepted. This is the switch-on test for the whole
	// ticket - the keymap default, the wrapper, the composed accept and the
	// loop's own apply, all at once.
	//
	// `\x1b[C` is what a terminal sends for the right arrow, and it is written as
	// the bytes rather than as a name because that is what arrives on the wire.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("echo $((6*7))\r");
	ASSERT_TRUE(shell.wait_for("42")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();

	shell.type("echo $((6*");
	// Not before the suggestion shows (#462): the key takes what is there.
	ASSERT_TRUE(shell.wait_for(kSuggestion)) << "saw: " << shell.seen();
	shell.type("\x1b[C\r");

	EXPECT_TRUE(shell.wait_for("42", 2))
		<< "the default Right did not accept; saw: " << shell.seen();
}

// ===========================================================================
// What the shell knows, painted (#151, F-21)
// ===========================================================================

TEST(UiPty, ABuiltinWithNoBinaryBehindItPaintsAsRunnable) {
	// THE DEFECT #151 FIXED, and the only shape of test that could see it. The
	// highlighter runs where shell state is owned (ADR-0009) and its token was
	// built by `shell_actor`, on the far side of a thread; that build copied every
	// field of the snapshot except
	// `knowledge`, so the verb fell back to `environment_knowledge` - empty
	// tables, `getenv("PATH")` - and every name that is ONLY a builtin resolved
	// unknown. `cd` hid it on macOS, which ships `/usr/bin/cd`. `exit` and `bind`
	// have no binary anywhere, so green here means the builtin table was read.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("exit");
	ASSERT_TRUE(shell.wait_for(kRunnable))
		<< "`exit` did not paint as runnable; saw: " << shell.seen();

	// A second word, on a fresh line, so that one lucky repaint is not the whole
	// evidence. Ctrl-C rather than Enter, because Enter would run `exit`.
	shell.type("\x03");
	ASSERT_TRUE(shell.wait_for("^C"));
	const std::size_t runnable = shell.count_of(kRunnable);
	shell.type("bind");
	EXPECT_TRUE(shell.wait_for(kRunnable, runnable + 1))
		<< "`bind` did not paint as runnable; saw: " << shell.seen();
}

TEST(UiPty, AnAliasFromTheRcPaintsAsRunnable) {
	// The alias table, reached the same way - and the rc is what puts it there,
	// so this is #101's ordering and #135's door in one line. `zzalias` is not a
	// builtin, not a function and not on anybody's `$PATH`.
	const scratch_home home{kAliasRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("zzalias");
	EXPECT_TRUE(shell.wait_for(kRunnable))
		<< "the rc's alias did not paint as runnable; saw: " << shell.seen();
}

TEST(UiPty, TheShellsOwnPathDecidesWhetherAnExternalIsKnown) {
	// #124's case, end to end: it is the SHELL's `PATH` variable that classifies,
	// not the process environment `getenv` would answer with. The assignment is
	// RUN, not merely typed, because a typed prefix assignment has not happened
	// yet - which is the distinction the highlighter is required to respect.
	//
	// `sort` AND NOT `ls`, since #165. This case needs a name that is an EXTERNAL
	// COMMAND AND NOTHING ELSE, and `ls` stopped being one interactively the day
	// leshnici's extension builtins arrived: `set -o leshnici` defaults on when
	// the shell is interactive, and a builtin is runnable whatever `PATH` says -
	// which is the correct answer and a useless subject for this test. `sort` is
	// on PATH and in no builtin table; it was `grep` here until #436.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("sort");
	ASSERT_TRUE(shell.wait_for(kRunnable))
		<< "`sort` was not found on the inherited PATH; saw: " << shell.seen();

	shell.type("\x03");
	ASSERT_TRUE(shell.wait_for("^C"));
	const std::size_t runnable = shell.count_of(kRunnable);
	const std::size_t unknown = shell.count_of(kUnknown);

	shell.type("PATH=/nonexistent\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 3));

	shell.type("sort");
	EXPECT_TRUE(shell.wait_for(kUnknown, unknown + 1))
		<< "`sort` did not go unknown under an empty PATH; saw: " << shell.seen();
	EXPECT_EQ(shell.count_of(kRunnable), runnable)
		<< "nothing on this line can be runnable any more; saw: " << shell.seen();
}

TEST(UiPty, AKeyTypedBeforeThePathWarmFinishesIsHighlightedRight) {
	// #356: the `$PATH` warm runs after the prompt is drawn, as idle work. The
	// keys here are written before the shell has even started, so they are
	// decoded with the warm still owed - forty directories of it, read one per
	// turn - and the highlighter must answer from a cold cache: `grep` (last on
	// the PATH) runnable, a name on no PATH unknown.
	const std::string rc{kRc};
	const scratch_home home{""};
	std::string path;
	for (int i = 0; i < 40; ++i) {
		const std::string one = home.path() + "/bin" + std::to_string(i);
		std::filesystem::create_directories(one);
		for (int j = 0; j < 50; ++j)
			std::ofstream{one + "/tool" + std::to_string(j)} << "#!/bin/sh\n";
		path += one + ":";
	}
	{
		std::ofstream rc_file{home.path() + "/.leshrc"};
		rc_file << rc << "PATH='" << path << "'\"$PATH\"\n";
	}
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	shell.type("grep");
	ASSERT_TRUE(shell.wait_for(kRunnable))
		<< "`grep` typed before the warm was not runnable; saw: " << shell.seen();
	shell.type("\x03");
	ASSERT_TRUE(shell.wait_for("^C"));
	const std::size_t unknown = shell.count_of(kUnknown);
	shell.type("zzznotacommand");
	EXPECT_TRUE(shell.wait_for(kUnknown, unknown + 1))
		<< "a name on no PATH was not unknown; saw: " << shell.seen();
}

TEST(UiPty, AnExtensionBuiltinIsRunnableInAnInteractiveShellWithNoPath) {
	// THE OTHER HALF OF THE CASE ABOVE, and #165's default asserted where it is
	// actually decided: `src/main.cpp` turns `leshnici` on iff the shell is
	// interactive, so a shell reached over a pty has `ls` in its command search
	// and a `lesh -c` does not. `PATH=/nonexistent` is what makes this an
	// assertion about the builtin table rather than about what is in /bin.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("PATH=/nonexistent\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));

	shell.type("ls");
	EXPECT_TRUE(shell.wait_for(kRunnable))
		<< "`ls` did not paint as a builtin with the option on by default; saw: "
		<< shell.seen();
}

// #415: an interactive lesh-preset shell starts with the four directory
// options on, and `setopt` lists them; the same binary as `-c` has them off.
// `$((1+1))` keeps the echo of the typed line from matching.
TEST(UiPty, TheDirectoryOptionsAreOnInAnInteractiveShellAndOffInAScript) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("echo on-$((1+1))-$(setopt | grep -cx -e autocd -e autopushd -e pushdignoredups "
	           "-e pushdminus)\r");
	EXPECT_TRUE(shell.wait_for("on-2-4")) << "saw: " << shell.seen();
	shell.type(std::string{"echo off-$((1+1))-$('"} + LESH_BINARY +
	           "' -c setopt | grep -cx -e autocd -e autopushd -e pushdignoredups -e pushdminus)\r");
	EXPECT_TRUE(shell.wait_for("off-2-0")) << "saw: " << shell.seen();
}

// The rc runs after the defaults are applied, so what it says wins.
TEST(UiPty, AnRcThatTurnsADirectoryOptionOffWins) {
	const scratch_home home{std::string{kRc} + "unsetopt auto_cd PUSHD_MINUS\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("echo rc-$((1+1))-$(setopt | grep -cx -e autocd -e autopushd -e pushdignoredups "
	           "-e pushdminus)\r");
	EXPECT_TRUE(shell.wait_for("rc-2-2")) << "saw: " << shell.seen();
}

// #216, the palette unification's second stage, end to end. The unit tests drive
// the overlay over a fake knowledge; only a real shell on a real pty can say that
// a variable assigned in `~/.leshrc` reaches the pen the terminal is sent - which
// is `shell_state`'s table, `shell_state_knowledge::variable`, the loop's derived
// name, `style_grammar`, `style_table::bind`, the layout and the blitter, in that
// order and with nothing faked anywhere along it.
//
// THE WORD IS AN UNKNOWN COMMAND rather than a keyword or a string, and
// deliberately: `command.unknown` is the one span whose DEFAULT this file already
// asserts elsewhere (`kUnknown`), so the before and after are two named constants
// rather than a colour introduced for the occasion.

// An rc that recolours the one verdict this file already has a constant for. No
// `export`: what the theme reads is the SHELL's variable, and that distinction is
// the documented one.
constexpr std::string_view kIndexedThemeRc =
	"PS1='lesh-test>'\nLESH_COLOR_COMMAND_UNKNOWN=magenta\n";
constexpr std::string_view kTruecolorThemeRc =
	"PS1='lesh-test>'\nLESH_COLOR_COMMAND_UNKNOWN='#89dceb'\n";

// A word with nothing behind it anywhere: not a builtin, not a function, not an
// alias, and on nobody's `$PATH`.
constexpr std::string_view kNoSuchCommand = "zzznotacommand";

TEST(UiPty, AnRcVariableRecoloursTheThemeEndToEnd) {
	const scratch_home home{kIndexedThemeRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	const std::size_t unknown = shell.count_of(kUnknown);
	shell.type(kNoSuchCommand);
	// Slot 5, which is what `magenta` is in every ANSI palette and what
	// `style_grammar` parses it to.
	EXPECT_TRUE(shell.wait_for("38;5;5"))
		<< "the rc's LESH_COLOR_COMMAND_UNKNOWN did not reach the wire; saw: "
		<< shell.seen();
	EXPECT_EQ(shell.count_of(kUnknown), unknown)
		<< "the default red painted anyway; saw: " << shell.seen();
}

TEST(UiPty, AnRcVariableMayAuthorTruecolorAndItSurvivesToTheWire) {
	// #97's other half and #215's note in one case: the DEFAULT theme names
	// palette slots, because naming a slot inherits the user's own configured
	// colour - but a theme the user CONFIGURES may author an exact colour, which
	// is a different act, and nothing between the grammar and the blitter
	// quantizes it. The harness sets `COLORTERM=truecolor` (see the constructor),
	// which is what makes the terminal on the far side one that can be sent a
	// triple.
	const scratch_home home{kTruecolorThemeRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type(kNoSuchCommand);
	EXPECT_TRUE(shell.wait_for("38;2;137;220;235"))
		<< "the rc's truecolor spec did not survive to the wire; saw: " << shell.seen();
}

// The completion menu wears the file palette (#229), end to end: the SHELL's
// `LS_COLORS` - no `export` needed here either, though a real dircolors setup
// exports it - through `shell_knowledge` into #228's resolver and onto the
// wire around exactly the file-shaped candidates' names.
//
// `pal0.log` sorts FIRST and is therefore the selection bar, which never wears
// a file colour; `pala.txt` is the unselected ORDINARY FILE its `*.txt` entry
// lands on, and `palb-dir` the unselected directory `di` lands on.
constexpr std::string_view kFilePaletteRc =
	"PS1='lesh-test>'\n"
	"LS_COLORS='di=38;5;123:*.txt=38;5;124'\n"
	"cd \"$HOME\"\n";

TEST(UiPty, ACompletedDirectoryAndFileWearTheShellsLsColors) {
	const scratch_home home{kFilePaletteRc};
	// The fixture is made HERE rather than by the rc: an external `mkdir` at rc
	// time runs before the session owns the terminal and gets itself stopped.
	std::filesystem::create_directories(home.path() + "/pal/palb-dir");
	{ std::ofstream file{home.path() + "/pal/pal0.log"}; }
	{ std::ofstream file{home.path() + "/pal/pala.txt"}; }
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	// `pal` is the whole common prefix, so the second Tab's question is already
	// ambiguous and the menu opens at once.
	shell.type("ls pal/pal\t");
	EXPECT_TRUE(shell.wait_for("38;5;123mpalb-dir"))
		<< "the directory candidate did not wear the crafted `di`; saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for("38;5;124mpala.txt"))
		<< "the ordinary file did not wear its `*.txt` entry; saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("pal0.log"))
		<< "the selected candidate never reached the menu; saw: " << shell.seen();
	EXPECT_EQ(shell.count_of("38;5;123mpala.txt"), 0u)
		<< "a plain file wore the directory's colour; saw: " << shell.seen();
	EXPECT_EQ(shell.count_of("38;5;124mpal0.log"), 0u)
		<< "an extensionless file matched an entry it should not; saw: " << shell.seen();
}

// #189: growing the window after shrinking it. The wire is the only thing this
// harness has, so what these two assert is the pair of shapes the defect made -
// a second whole prompt (the frame appended rather than replaced, #185) and a
// clipped one (each row painted as a hard line, so the terminal truncated them
// separately on the way down and never rejoined them on the way up).

TEST(UiPty, GrowingAfterShrinkingLeavesOneCopyOfThePrompt) {
	// THE CASE #185's PTY TEST DID NOT END ON. It resized down and then part of
	// the way back up, and stopped there; the screenshots on #189 are of the
	// last leg - back to the width the line was typed at, where the previous
	// frame's top row stayed behind because the terminal had never joined it to
	// the row below it.
	scratch_home home{kRc};
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 120};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type(std::string(130, 'a'));
	ASSERT_TRUE(shell.wait_for("aaaaaaaaaa"));

	const std::size_t before = shell.count_of(kPrompt);
	shell.resize(60);
	ASSERT_TRUE(shell.wait_for(kPrompt, before + 1)) << shell.seen();
	shell.resize(120);
	ASSERT_TRUE(shell.wait_for(kPrompt, before + 2)) << shell.seen();

	EXPECT_EQ(prompts_after_the_last_erase(shell.seen(), kPrompt), 1u)
		<< "the grow left a second copy of the prompt on screen";
	EXPECT_EQ(longest_clipped_prompt_after_the_last_erase(shell.seen(), kPrompt), 0u)
		<< "a clipped fragment of the prompt survived the shrink";
	// AND THE SHAPE OF THE PAINT, which is the part of #189 a byte stream CAN
	// answer. A hundred and forty cells at a hundred and twenty columns is two
	// rows and the second is a soft wrap of the first, so a vertical move in the
	// repaint is a soft row painted as a hard line - the defect itself, before
	// the terminal has had a chance to show it.
	EXPECT_EQ(occurrences(after_the_last_erase(shell.seen()), "\x1b[1B"), 0u)
		<< "the repaint moved between two soft-wrapped rows";
}

TEST(UiPty, ADragOfTenSizesLeavesOneCopyOfThePrompt) {
	// A DRAG, which is what a user actually does: a burst of SIGWINCHes, most of
	// them landing while the repaint for the previous one is still going out.
	// Every intermediate width is a different wrap of the same line, so this is
	// the write-through and the walk-up being asked to agree fourteen times in a
	// row rather than once.
	scratch_home home{kRc};
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 120};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type(std::string(130, 'a'));
	ASSERT_TRUE(shell.wait_for("aaaaaaaaaa"));

	// Down and back up. The master is drained between steps - `wait_for` on a
	// needle that cannot occur reads for its whole budget and gives up - because
	// nothing else is reading it and a full pty buffer would stall the shell
	// mid-drag, which is a hang and not a failure.
	constexpr std::string_view never = "\x01\x02";
	for (const unsigned short columns :
	     {110, 100, 90, 80, 70, 60, 50, 60, 70, 80, 90, 100, 110}) {
		shell.resize(columns);
		(void)shell.wait_for(never, 1, std::chrono::milliseconds{20});
	}

	// And the last step on its own, so there is something to wait FOR: every
	// repaint re-emits the prompt, so the count going up is the drag having
	// been rendered rather than a sleep hoping it was.
	const std::size_t before = shell.count_of(kPrompt);
	shell.resize(120);
	ASSERT_TRUE(shell.wait_for(kPrompt, before + 1)) << shell.seen();

	EXPECT_EQ(prompts_after_the_last_erase(shell.seen(), kPrompt), 1u)
		<< "the drag left more than one copy of the prompt on screen";
	EXPECT_EQ(longest_clipped_prompt_after_the_last_erase(shell.seen(), kPrompt), 0u)
		<< "a clipped fragment of the prompt survived the drag";
	EXPECT_EQ(occurrences(after_the_last_erase(shell.seen()), "\x1b[1B"), 0u)
		<< "the repaint moved between two soft-wrapped rows";
}

TEST(UiPty, ResizingTwiceMidLineLeavesOneCopyOfThePromptAndNotThree) {
	// #185, END TO END. The bug was a copy of the prompt and the buffer left
	// behind by every resize: the repaint started from where the cursor was -
	// the end of the buffer - instead of from the top of the frame the terminal
	// was showing, and nothing erased the old rows. Two resizes made three
	// copies, which is what the screenshots on the ticket show.
	scratch_home home{kRc};
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 120};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	// LONGER THAN THE PTY IS WIDE (120), so the frame is more than one row and
	// the walk back up to its top is a real one rather than a no-op. Typed as
	// one write: the editor coalesces it into one edit and one repaint.
	shell.type(std::string(130, 'a'));
	ASSERT_TRUE(shell.wait_for("aaaaaaaaaa"));

	// NARROWER, THEN WIDER. Each repaint re-emits the prompt, so the count on
	// the wire going up by one is how this waits for the resize to have been
	// rendered rather than sleeping for it.
	const std::size_t before = shell.count_of(kPrompt);
	shell.resize(60);
	ASSERT_TRUE(shell.wait_for(kPrompt, before + 1)) << shell.seen();
	shell.resize(100);
	ASSERT_TRUE(shell.wait_for(kPrompt, before + 2)) << shell.seen();

	EXPECT_EQ(prompts_after_the_last_erase(shell.seen(), kPrompt), 1u)
		<< "the resize repaint appended a frame instead of replacing one";
}

// ===========================================================================
// EXECUTION MODES, ON THE REAL BINARY (#208)
// ===========================================================================
//
// Every case in this file above runs the DEFAULT mode, which is the execution
// fiber; these run each case both ways, because the owner's requirement on this
// ticket is that the inline path stays first-class and a path that is not
// exercised is a path that does not work.
//
// AND THIS IS WHERE FORKING FROM A FIBER STACK IS ON TRIAL. In the default mode
// `execute` runs on an 8 MB fiber stack, so every fork below - a subshell, a
// command substitution, both stages of a pipeline, an `&` child, a function
// calling an external - is taken from that stack, under ASan, in the real
// binary. #202 named this the first-contact risk of phase 2; the finding is that
// there is nothing to report beyond these tests passing.

namespace {

// The two modes, spelled as the child's `$LESH_EXECUTION` - null being "unset",
// which is the fiber.
constexpr const char* kExecutionModes[] = {nullptr, "inline"};

[[nodiscard]] const char* mode_name(const char* execution) {
	return execution == nullptr ? "on_a_fiber" : execution;
}

TEST(UiPtyExecution, AHangupLeavesNoCommandWaitedForInBothModes) {
	// The shell does not sit behind a command that ignores the signal, wherever
	// it waits: in the foreground, in a `$( )`, in the `cat` builtin, in
	// `wait`, in `read`. The EXIT trap runs, commands and all.
	for (const char* execution : kExecutionModes)
		for (const char* line : {"trap '' HUP; ", "x=$(", "cat <(", "wait", "read x"}) {
			SCOPED_TRACE(std::string{mode_name(execution)} + " " + line);
			const scratch_home home{kRc};
			const std::string left = home.path() + "/left";
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.wait_for(kPrompt));
			shell.type("trap '/bin/echo left >" + left + "' EXIT\r");
			ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
			const std::string deaf = "/bin/sh -c 'trap \"\" HUP; echo up-$((1 + 1)) >&2; exec sleep 60'";
			const std::string_view kind{line};
			if (kind.starts_with("trap"))
				shell.type(deaf + "\r");
			else if (kind.starts_with("x="))
				shell.type("x=$(" + deaf + "; echo)\r");
			else if (kind.starts_with("cat"))
				shell.type("cat <(" + deaf + ")\r");
			else if (kind == "wait")
				shell.type(deaf + " & wait\r");
			else
				shell.type("echo up-$((1 + 1)); read x\r");
			ASSERT_TRUE(shell.wait_until_up()) << shell.seen();
			ASSERT_EQ(::kill(shell.child(), SIGHUP), 0);
			const std::optional<int> status = shell.reap(std::chrono::seconds{20});
			ASSERT_TRUE(status.has_value()) << shell.seen();
			EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == 1) << *status;
			std::ifstream file{left};
			std::string word;
			EXPECT_TRUE(file >> word && word == "left");
		}
}

} // namespace

TEST(UiPtyExecution, EveryForkLaneRunsFromTheInteractiveShellInBothModes) {
	// Point 7's list, in one shell per mode. Each marker is COMPUTED rather than
	// typed - `$((1 + 1))` is five characters on the wire the moment it is keyed
	// and can only become `2` by being executed - so a shell that merely echoed
	// the line cannot pass any of them.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;

		const auto run = [&](const std::string& line, const std::string& expect) {
			shell.type(line + "\r");
			++prompts;
			EXPECT_TRUE(shell.wait_for(expect))
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for(kPrompt, prompts))
				<< mode_name(execution) << ": no prompt after `" << line << "`; saw: "
				<< shell.seen();
		};

		// A subshell: a fork that goes on running SHELL code, which is the lane
		// `enter_subshell` resets the cooperation for.
		run("( echo a$((1 + 1)); echo b$((1 + 1)) )", "b2");
		// A command substitution: the third fork that runs shell code without
		// exec'ing, and the one that stays in the shell's own process group (#237).
		run("x=$(echo hi); echo got-$x-$((1 + 1))", "got-hi-2");
		// A pipeline: two children, both foreground, both awaited with WUNTRACED.
		run("echo pipe-$((1 + 1)) | cat", "pipe-2");
		// An `&` child and then `wait` for it - the one wait with no WUNTRACED and
		// the one child the sweep must never reap on its own.
		run("sleep 0.1 & wait; echo after-$((1 + 1))", "after-2");
		// A child nobody waits for, asked after with WNOHANG once its line is over
		// (#466): the question held the prompt until the child ended, and this one
		// ends when the shell closes fd 7.
		run("exec 7> >(cat); echo open-$((1 + 1))", "open-2");
		run("exec 7>&-; echo closed-$((1 + 1))", "closed-2");
		// A function calling an external: shell code on the fiber stack forking to
		// exec.
		run("f() { /bin/echo fn-$((1 + 1)); }; f", "fn-2");
		// `exit` INSIDE a subshell, which ends the subshell and not the session -
		// and whose status the parent reads off the wait.
		run("( exit 3 ); echo st=$?-$((1 + 1))", "st=3-2");
		// And the session is still there afterwards.
		run("echo alive-$((1 + 1))", "alive-2");
	}
}

TEST(UiPtyExecution, APipeWithNothingAfterItAsksForMoreInBothModes) {
	// #272 B-7: `echo a |` and Enter ran `echo a` and came back with a fresh
	// prompt. bash, zsh and dash all answer it with PS2, because the pipeline is
	// not finished - and the line the user then types is its right-hand side.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{"PS1='lesh-test>'\nPS2='more>'\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("echo pipe-$((1 + 1)) |\r");
		ASSERT_TRUE(shell.wait_for("more>"))
			<< mode_name(execution) << ": no continuation; saw: " << shell.seen();
		shell.type("tr i I\r");
		EXPECT_TRUE(shell.wait_for("pIpe-2"))
			<< mode_name(execution) << ": the two lines are one pipeline; saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": no prompt after it; saw: " << shell.seen();

		// And `&&` the same way.
		shell.type("true &&\r");
		ASSERT_TRUE(shell.wait_for("more>", 2))
			<< mode_name(execution) << ": no continuation after &&; saw: " << shell.seen();
		shell.type("echo and-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("and-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ALineDeeperThanTheEditorsLimitTypesAndRunsInBothModes) {
	// #272 follow-up. The highlighter parses on a reactor fiber (512 KB, 1 MB
	// under ASan) and a line runs on the main stack or the execution fiber, so
	// the two parses have different depth limits. 200 levels of `case` - the
	// dearest production, ~6.2 KB a level under ASan - overflowed the reactor's
	// 1 MB before it had a limit of its own (150 still fit, so 150 proves
	// nothing on this build), and must not be refused by the shell for
	// the editor's sake: it types, and it runs when accepted. No forks.
	std::string line;
	for (int i = 0; i < 200; ++i)
		line += "case x in x) ";
	line += "echo deep-$((6 * 7));; ";
	for (int i = 0; i < 199; ++i)
		line += "esac;; ";
	line += "esac; : Z";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		// The Z is the line's last byte: once it is painted, the highlighter has
		// parsed all 200 levels. Enter before that could spare it the parse.
		shell.type(line);
		ASSERT_TRUE(shell.wait_for_uncoloured("Z", 1, std::chrono::seconds{30}))
			<< mode_name(execution) << ": the line was not painted; saw: " << shell.seen();
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("deep-42"))
			<< mode_name(execution) << ": the line did not run; saw: " << shell.seen();
		shell.type("echo still-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("still-2"))
			<< mode_name(execution) << ": the shell did not survive; saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, RemovingEverythingInADirectoryAsksFirstInBothModes) {
	// #347: zsh's question before `rm *` and `rm dir/*`. The `rm` here is a
	// script that says what it was given and removes nothing.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		std::filesystem::create_directories(home.path() + "/bin");
		std::filesystem::create_directories(home.path() + "/full");
		for (const char* name : {"/full/a", "/full/b", "/full/.c"})
			std::ofstream{home.path() + name} << "x";
		{
			std::ofstream script{home.path() + "/bin/rm"};
			script << "#!/bin/sh\necho \"given:$#\"\n";
		}
		std::filesystem::permissions(home.path() + "/bin/rm", std::filesystem::perms::owner_all);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;
		const auto run = [&](const std::string& line) {
			shell.type(line + "\r");
			ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << mode_name(execution) << shell.seen();
		};
		run("PATH=" + home.path() + "/bin:$PATH; D=" + home.path() + "/full");
		const std::string asked = "sure you want to delete all 2 files in " + home.path() + "/full [yn]? ";
		const auto answer = [&](const std::string& line, const char* key, std::size_t times) {
			shell.type(line + "\r");
			ASSERT_TRUE(shell.wait_for(asked, times)) << mode_name(execution) << line << shell.seen();
			shell.type(key);
			ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << mode_name(execution) << shell.seen();
		};
		answer("rm $D/*; echo after-$((1 + 1))", "n", 1);
		run("echo st$?.");
		EXPECT_NE(shell.seen().find("st1."), std::string::npos) << mode_name(execution) << shell.seen();
		EXPECT_EQ(shell.seen().find("given:"), std::string::npos) << mode_name(execution);
		EXPECT_EQ(shell.seen().find("after-2"), std::string::npos) << mode_name(execution);
		answer("rm -f $D/*", "xy", 2);
		EXPECT_NE(shell.seen().find("given:3"), std::string::npos) << mode_name(execution) << shell.seen();
		run("rm '*' $D/a*");
		EXPECT_NE(shell.seen().find("given:2"), std::string::npos) << mode_name(execution) << shell.seen();
		// Ctrl-C and a `y` from before the question: nothing is removed.
		answer("rm $D/* 3 4 5", "\x03", 3);
		run("echo st$?.");
		EXPECT_NE(shell.seen().find("st130."), std::string::npos) << mode_name(execution) << shell.seen();
		shell.type("rm $D/* 3 4 5\ry", std::chrono::milliseconds{0});
		ASSERT_TRUE(shell.wait_for(asked, 4)) << mode_name(execution) << shell.seen();
		shell.type("\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << mode_name(execution) << shell.seen();
		EXPECT_EQ(shell.seen().find("given:5"), std::string::npos) << mode_name(execution) << shell.seen();
		// In a function too, and not in a subshell or a sourced file.
		answer("f() { rm $D/* 3 4 5 6; }; f", "y", 5);
		EXPECT_NE(shell.seen().find("given:6"), std::string::npos) << mode_name(execution) << shell.seen();
		run("(rm $D/* 3 4 5 6 7)");
		EXPECT_NE(shell.seen().find("given:7"), std::string::npos) << mode_name(execution) << shell.seen();
		run("echo 'rm $D/* 3 4 5 6 7 8' > ${D}.rc; . ${D}.rc");
		EXPECT_NE(shell.seen().find("given:8"), std::string::npos) << mode_name(execution) << shell.seen();
		run("setopt rmstarsilent; rm $D/* x y");
		EXPECT_NE(shell.seen().find("given:4"), std::string::npos) << mode_name(execution) << shell.seen();
	}
}

TEST(UiPtyExecution, ATypedLineTakesFromTheHistoryInBothModes) {
	// #512: `!!`, `!$` and the rest at the lesh preset's prompt, as in zsh.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{std::string{kRc} + "preexec() { print -r - \"pre<$1>\"; }\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;
		const auto run = [&](const std::string& line) {
			shell.type(line + "\r");
			ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << mode_name(execution) << line << shell.seen();
		};
		const auto says = [&](std::string_view what) {
			EXPECT_NE(shell.seen().find(what), std::string::npos)
				<< mode_name(execution) << what << "; saw: " << shell.seen();
		};
		run("print -r - one two");
		run("print -r - x-!$ \"q-!$\" '!$' \\!");
		says("lprint -r - x-two \"q-two\" '!$' \\!\r\n");  // shown before it runs,
		says("pre<print -r - x-two \"q-two\" '!$' \\!>");   // what preexec gets,
		says("\nx-two q-two !$ !\r\n");
		run("fc -ln -1");
		says("\nprint -r - x-two \"q-two\" '!$' \\!\r\n");  // and what is kept
		run("false");
		run("print !nosuch");
		says("event not found: nosuch");
		run("print st-$?");
		says("\nst-1\r\n");
		run("print -r - \"hi!\"");
		says("\nhi!\r\n");
		run("eval 'print ev-!!'");
		says("ev-!!\r\n");
		run("setopt histverify");
		run("print v-!!:0");
		ASSERT_TRUE(shell.wait_for_uncoloured("print v-setopt")) << mode_name(execution) << shell.seen();
		run("-more");
		says("\nv-setopt-more\r\n");
		run("unsetopt histverify banghist");
		run("print off-!!");
		says("\noff-!!\r\n");
		run("setopt banghist");
		// A here-document's text is no part of the line. The continuation paints
		// the prompt again, so this one is last.
		shell.type("cat <<E\r[!!]\rE\r");
		EXPECT_TRUE(shell.wait_for("E>\r\n[!!]\r\n")) << mode_name(execution) << shell.seen();
	}
}

TEST(UiPty, TheBashPresetsEditorTakesNothingFromTheHistory) {
	const scratch_home home{std::string{kRc} + "emulate bash\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("echo one-!!\r");
	EXPECT_TRUE(shell.wait_for("lone-!!")) << shell.seen();
}

TEST(UiPtyExecution, ControlCAtThePromptYields130InBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("some words nobody will run");
		ASSERT_TRUE(shell.wait_for("nobody will run")) << mode_name(execution);
		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": no fresh prompt after Ctrl-C; saw: " << shell.seen();

		shell.type("echo status=$?\r");
		EXPECT_TRUE(shell.wait_for("status=130"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, TheDirectoryCacheFollowsCdPathAndChmodInBothModes) {
	// #249 end to end: Tab's listing and the highlighter's `$PATH` lookup are
	// served from the session's directory cache, and every way the shell changes
	// what they should answer - a `cd`, a `PATH=` assignment, a file created by a
	// command, a `chmod` - is seen at the next keystroke. Both modes, because the
	// command boundary that makes a `chmod` visible is the end of `execute`,
	// which the fiber and the inline path reach differently.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		std::filesystem::create_directories(home.path() + "/one");
		std::filesystem::create_directories(home.path() + "/two");
		std::filesystem::create_directories(home.path() + "/bin");
		{
			std::ofstream a{home.path() + "/one/only_one_x.txt"};
			std::ofstream b{home.path() + "/two/only_two_x.txt"};
		}
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;
		const auto run = [&](const std::string& line) {
			shell.type(line + "\r");
			++prompts;
			ASSERT_TRUE(shell.wait_for(kPrompt, prompts))
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
		};
		const auto cancel = [&] {
			shell.type("\x03");
			++prompts;
			ASSERT_TRUE(shell.wait_for(kPrompt, prompts)) << mode_name(execution);
		};

		run("cd \"$HOME/one\"");
		shell.type("cat only_\t");
		EXPECT_TRUE(shell.wait_for_uncoloured("only_one_x.txt"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		cancel();

		// `cd`: the working directory's listing is a different directory now.
		run("cd ../two");
		shell.type("cat only_\t");
		EXPECT_TRUE(shell.wait_for_uncoloured("only_two_x.txt"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		cancel();

		// A file a command created, in the directory already listed. A prefix only
		// the new file matches, so Tab inserts rather than opening a menu - and a
		// listing that missed the create would offer nothing at all.
		run(": > only_two_y.txt");
		shell.type("cat only_two_y\t");
		EXPECT_TRUE(shell.wait_for_uncoloured("only_two_y.txt"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		cancel();

		// A `PATH` assignment and a command that is not executable yet - typed,
		// so its kind is resolved and kept - then a `chmod +x`, which no
		// directory watch hears and the command boundary does.
		run("PATH=\"$HOME/bin:$PATH\"; printf '#!/bin/sh\\n' > \"$HOME/bin/zzcachecmd\"");
		const std::size_t unknown = shell.count_of(kUnknown);
		shell.type("zzcachecmd");
		EXPECT_TRUE(shell.wait_for(kUnknown, unknown + 1)) << mode_name(execution);
		EXPECT_TRUE(shell.wait_for_uncoloured("zzcachecmd")) << mode_name(execution);
		cancel();
		run("chmod +x \"$HOME/bin/zzcachecmd\"");
		const std::size_t runnable = shell.count_of(kRunnable);
		shell.type("zzcachecmd");
		EXPECT_TRUE(shell.wait_for(kRunnable, runnable + 1))
			<< mode_name(execution) << ": a chmod'ed command stayed unknown; saw: "
			<< shell.seen();
	}
}

TEST(UiPtyExecution, RunawayRecursionAbandonsTheLineAtFuncnestInBothModes) {
	// zsh 5.9 over a pty: `f() { f; f; }; f; echo same-line` prints `f: maximum
	// nested function level reached; increase FUNCNEST?`, runs nothing else on the
	// line, and `$?` is then 1 - not 130, which is an interrupt's. Failing only the
	// innermost call let the doubling recursion make 2^500 calls, so the prompt
	// never came back.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("f() { f; f; }; f; echo $((1 + 1))-same-line\r");
		ASSERT_TRUE(shell.wait_for("f: maximum nested function level reached; increase FUNCNEST?"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": no prompt after the limit; saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("2-same-line"), 0u)
			<< mode_name(execution) << ": the line was not abandoned; saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("increase FUNCNEST?"), 1u)
			<< mode_name(execution) << ": saw: " << shell.seen();

		shell.type("echo status=$?-$((2 + 3))\r");
		EXPECT_TRUE(shell.wait_for("status=1-5"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);
	}
}

TEST(UiPtyExecution, TheEndOfTheStackAbandonsTheLineInBothModes) {
	// #485: what no count stops ends as the count does, on the execution fiber's
	// own stack and, inline, on the main one - a user's 8176 KB, where ctest gives
	// what it starts 64 MB. Through a Lua builtin and a Lua binding as well. Each
	// calls itself twice, so a stop that ended less than the line would come back
	// to the end of the stack from every level, and the prompt never would.
	struct rlimit before{};
	ASSERT_EQ(::getrlimit(RLIMIT_STACK, &before), 0);
	for (const char* execution : kExecutionModes) {
		const scratch_home home{"PS1='lesh-test>'\nFUNCNEST=-1\n"
		                        "twice() { twice; twice; }\n"
		                        "words() { words ${1-a}; words ${1-$((1))}; }\n"
		                        "through() { { through; again; } 2>&1; }\n"};
		home.write_config("init.lua",
		                  "lesh.builtin('again', function() return lesh.cmd('through') end)\n"
		                  "lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
		                  "  buf:insert('st' .. lesh.cmd('twice'))\n"
		                  "end)\n");
		struct rlimit users = before;
		users.rlim_cur = 8176u * 1024u;
		ASSERT_EQ(::setrlimit(RLIMIT_STACK, &users), 0);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		(void)::setrlimit(RLIMIT_STACK, &before);
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;
		for (const std::string name : {"twice", "words", "through"}) {
			SCOPED_TRACE(std::string{mode_name(execution)} + " " + name);
			shell.type(name + "; echo $((1 + 1))-same-line\r");
			ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << shell.seen();
			EXPECT_EQ(shell.count_of("2-same-line"), 0u) << shell.seen();
			shell.type("echo " + name + "=$?-$((2 + 3))\r");
			EXPECT_TRUE(shell.wait_for(name + "=1-5")) << shell.seen();
			ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << shell.seen();
		}
		// A binding: the line that is being typed is still there after it.
		shell.type("echo x");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo x")) << shell.seen();
		shell.type("\x07");
		ASSERT_TRUE(shell.wait_for_uncoloured("xst1")) << shell.seen();
		shell.type("-$((3 + 4))\r");
		EXPECT_TRUE(shell.wait_for("xst1-7")) << mode_name(execution) << ": " << shell.seen();
	}
}

TEST(UiPtyExecution, ControlCMidCommandAbandonsTheLineInBothModes) {
	// The during-a-command path in both modes. On a fiber the SIGINT lands while
	// the host is blocked in a `poll` over the signal topic and the execution
	// fiber is parked in its wait; inline it lands while the host is blocked in
	// `waitpid`. Either way the child is the terminal's foreground group and gets
	// the interrupt, the reap synthesizes the delivery the shell was excluded
	// from, and #52's interactive default abandons the rest of the line.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type(announced("sleep 5") + "; echo $((1 + 1))-ran-anyway\r");
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x03");

		ASSERT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": no prompt after the interrupt; saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("2-ran-anyway"), 0u)
			<< mode_name(execution) << ": the interrupt did not abandon the line; saw: "
			<< shell.seen();

		shell.type("echo status=$?\r");
		EXPECT_TRUE(shell.wait_for("status=130"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #241: ONE `^C` AND ONE PROMPT, as zsh paints it. The shell's own SIGINT - the
// one a busy loop or a `$( )` child shares with it - is answered by the command
// it interrupted, so the prompt after it has nothing left to cancel. The `^C`
// on the wire is the terminal's echo of the key; a second one was the editor's
// `cancel_line` replaying a signal the command had already acted on.
TEST(UiPtyExecution, ControlCRightBehindEnterAlwaysBringsThePromptBackInBothModes) {
	// The driver throws queued input away on a Ctrl-C. When that fell between the
	// loop's poll and its read, the read waited for a key for good: no `^C`, no
	// prompt, and more Ctrl-Cs did not end it (#443; about one try in ten).
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		for (int i = 0; i < 40; ++i) {
			const std::size_t prompts = shell.count_of(kPrompt);
			shell.type("while :; do :; done");
			ASSERT_TRUE(shell.wait_for("done", shell.count_of("done") + 1));
			// Two writes: the Enter wakes the poll, the Ctrl-C comes before the read.
			shell.type("\r");
			shell.type("\x03");
			ASSERT_TRUE(shell.wait_for(kPrompt, prompts + 1))
				<< mode_name(execution) << ": no prompt, try " << i << "; saw: " << shell.seen();
		}
	}
}

TEST(UiPtyExecution, ControlCInAShellOwnCommandPaintsOneCaretCAndOnePromptInBothModes) {
	for (const char* execution : kExecutionModes) {
		// The last is a body in a layer whose `sleep` is spawned under #434's
		// signal window: the terminal's SIGINT is an outsider's, re-delivered.
		for (const std::string& line :
		     {std::string{kSayUp} + "while :; do :; done; echo $((1 + 1))-ran-anyway",
		      // No list in the body, so the loop itself has to look (#504).
		      std::string{kSayUp} + "repeat 1000000000 :; echo $((1 + 1))-ran-anyway",
		      std::string{kSayUp} + "for ((;;)) { }; echo $((1 + 1))-ran-anyway",
		      "x=$(" + announced("sleep 30") + "); echo $((1 + 1))-ran-anyway",
		      "x=$(:; " + announced("sleep 30") + "); echo $((1 + 1))-ran-anyway"}) {
			const scratch_home home{kRc};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

			shell.type(line + "\r");
			ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type("\x03");
			ASSERT_TRUE(shell.wait_for(kPrompt, 2))
				<< mode_name(execution) << ": `" << line << "`: no prompt; saw: " << shell.seen();
			// Long enough for a replayed signal to have painted its second frame.
			shell.drain_for(std::chrono::milliseconds{500});
			EXPECT_EQ(shell.count_of("^C"), 1u)
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
			EXPECT_EQ(shell.count_of(kPrompt), 2u)
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
			EXPECT_EQ(shell.count_of("2-ran-anyway"), 0u) << mode_name(execution);

			// And the interrupt is still the line's: abandoned, `$?` 130.
			shell.type("echo status=$?\r");
			EXPECT_TRUE(shell.wait_for("status=130"))
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
		}
	}
}

TEST(UiPtyExecution, ACommandInALayerSignallingTheShellIsTheSubshellsInBothModes) {
	// #434: a command spawned from a layered `$( )` has the interactive shell
	// as its parent. Its `kill $PPID` ends the body as it ended the subshell
	// whose interactive defaults were dropped - and nothing else: no abandoned
	// line, no exit. A TERM from anyone else is still ignored. INT, QUIT and
	// TERM start at their defaults: an earlier suite may have left this
	// process ignoring them, and an ignore the shell inherits stands (#37).
	const lesh::testing::interactive_disposition_guard defaults;
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;
		const auto run = [&](const std::string& line, const std::string& expect) {
			shell.type(line + "\r");
			++prompts;
			EXPECT_TRUE(shell.wait_for(expect, 1, std::chrono::seconds{5}))
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for(kPrompt, prompts))
				<< mode_name(execution) << ": no prompt after `" << line << "`; saw: " << shell.seen();
		};
		// autocd is shell code that a spawn cannot run: off, so the layer spawns.
		run("unsetopt autocd; echo off-$((1 + 1))", "off-2");
		// The command waits until the shell took its signal: on Darwin an exit
		// before that hides who sent it (#445).
		const std::pair<const char*, int> signals[] = {{"TERM", SIGTERM}, {"QUIT", SIGQUIT},
		                                               {"INT", SIGINT}};
		for (const auto& [name, signo] : signals)
			run(std::string{"x=$(:; /bin/sh -c 'kill -s "} + name +
			        " $PPID; while case $(ps -o state= -p $PPID) in R*|U*) ;; *) false;; esac;"
			        " do :; done'; echo no); echo got-$?-$x-$((1 + 1))",
			    "got-" + std::to_string(128 + signo) + "--2");
		run("( sleep 0.3; kill -s TERM $$ ) >/dev/null 2>&1 & x=$(:; sleep 1; echo yes); "
		    "echo out-$x-$((1 + 1))",
		    "out-yes-2");
		run("echo alive-$((2 + 3))", "alive-5");
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
	}
}

TEST(UiPtyExecution, ControlCInABusyLoopFiresTheIntTrapOnceAndNoCancelFollowsInBothModes) {
	// zsh: the trap runs, the loop it ended finishes the line, and the prompt that
	// follows is not cancelled - `$?` is the line's own, not 130.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("trap 'echo caught-$((1 + 1)); stop=1' INT\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("stop=; " + std::string{kSayUp} +
		           "while [ -z \"$stop\" ]; do :; done; echo loop-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for("loop-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);
		shell.drain_for(std::chrono::milliseconds{500});
		EXPECT_EQ(shell.count_of("caught-2"), 1u)
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("^C"), 1u)
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of(kPrompt), 3u)
			<< mode_name(execution) << ": saw: " << shell.seen();

		shell.type("echo status=$?\r");
		EXPECT_TRUE(shell.wait_for("status=0"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ControlZStopsTheForegroundCommandInBothModes) {
	// #161's case in both modes, which is what makes `WUNTRACED` on the awaited
	// wait load-bearing rather than inherited: `waitpid(pid, &st, WUNTRACED |
	// WNOHANG)` in the loop's sweep has to report a STOP exactly as the blocking
	// call did, or the fiber never wakes and the shell hangs on a process that is
	// never going to exit.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type(announced_to_stop("sleep 30") + "\r");
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x1a");

		ASSERT_TRUE(shell.wait_for(kStopReport))
			<< mode_name(execution)
			<< ": no stopped report - the shell is still waiting on a stopped child; saw: "
			<< shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": no prompt after the stop; saw: " << shell.seen();

		shell.type("echo status=$?\r");
		EXPECT_TRUE(shell.wait_for("status=" + std::to_string(128 + SIGTSTP)))
			<< mode_name(execution) << ": saw: " << shell.seen();

		// And the prompt is usable, which is the whole of what "returns the
		// prompt" has to mean.
		shell.type("echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();

		shell.type("jobs -l; echo listed-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("listed-2")) << shell.seen();
		const std::vector<pid_t> listed = suspended_pids(shell.seen());
		ASSERT_EQ(listed.size(), 1u) << shell.seen();
		const pid_t stopped = listed[0];
		ASSERT_GT(stopped, 0) << mode_name(execution) << ": saw: " << shell.seen();
		::kill(stopped, SIGCONT);
		::kill(stopped, SIGKILL);
	}
}

// --- job control (#275) --------------------------------------------------------
//
// Every wait below is on something the shell or the job says. What a job does
// between two keys it does because a line came to it, never because time passed.

// A shell at its prompt, one per execution mode.
class UiPtyJobs : public ::testing::TestWithParam<const char*> {
protected:
	scratch_home home{kRc};
	std::optional<shell_on_a_pty> shell;
	std::size_t prompts = 1;

	void SetUp() override { start(); }
	void start(const char* preset = "") {
		shell.emplace(home, "xterm-256color", GetParam());
		ASSERT_TRUE(shell->alive());
		ASSERT_TRUE(shell->wait_for(kPrompt)) << shell->seen();
		prompts = 1;
		if (*preset != '\0')
			ASSERT_TRUE(run(std::string{"emulate "} + preset + "; PS1='lesh-test>'"));
	}
	// A line, and the prompt after it.
	[[nodiscard]] bool run(const std::string& line) {
		shell->type(line + "\r");
		return prompt();
	}
	// `done` holds, looked at while the terminal is drained.
	template <typename Done>
	[[nodiscard]] bool until(Done done) {
		for (int rounds = 0; !done(); ++rounds) {
			if (rounds == 1000) {
				shell->tell_what_runs();
				return false;
			}
			shell->drain_for(std::chrono::milliseconds{10});
		}
		return true;
	}
	[[nodiscard]] bool prompt() {
		// A notice draws the prompt once more, so what is counted is a mark.
		++prompts;
		const std::string mark = std::to_string(1000 + prompts);
		shell->type("echo m-$((" + mark + " + 5000))\r");
		return shell->wait_for("m-" + std::to_string(6000 + prompts) + "\r\n");
	}
	// Runs `line`, whose command says `up-2`, and stops it with Ctrl-Z. A line that
	// execs `sleep` says how many: the mark comes before the exec.
	[[nodiscard]] bool stop(const std::string& line, std::ptrdiff_t sleeps = 0) {
		const std::size_t up = shell->count_of("up-2") + 1;
		const std::size_t reports = shell->count_of("suspended") + 1;
		shell->type(line + "\r");
		if (!shell->wait_until_up(up) || !shell->wait_until_running("sleep", sleeps))
			return false;
		shell->type("\x1a");
		return shell->wait_for("suspended", reports) && prompt();
	}
	[[nodiscard]] std::string seen() const { return shell->seen(); }
};

INSTANTIATE_TEST_SUITE_P(Execution, UiPtyJobs, ::testing::Values(nullptr, "inline"),
                         [](const auto& mode) { return mode.param == nullptr ? "Fiber" : "Inline"; });

// A command that stays until a line comes to it, and says what came.
constexpr std::string_view kReader = "/bin/sh -c 'echo up-$((1 + 1)); read x; echo got-$x-; read y; echo end-$y-'";

TEST_P(UiPtyJobs, AStoppedCommandIsAJobThatFgAndBgContinue) {
	ASSERT_TRUE(stop(std::string{kReader})) << seen();
	ASSERT_TRUE(run("jobs | sed s/^/row/")) << seen();
	EXPECT_TRUE(shell->wait_for("row[1]  + suspended  /bin/sh -c 'echo up-$((1 + 1)); read x")) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued  /bin/sh")) << seen();
	shell->type("one\r");
	ASSERT_TRUE(shell->wait_for("got-one-")) << seen();
	shell->type("\x1a");
	ASSERT_TRUE(shell->wait_for("lesh: suspended", 2) && prompt()) << seen();
	// In the background it reads the terminal, which stops it again and says so.
	shell->type("bg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued", 2)) << seen();
	ASSERT_TRUE(shell->wait_for("[1]  + suspended (tty input)")) << seen();
	ASSERT_TRUE(prompt()) << seen();
	shell->type("%1\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued", 3)) << seen();
	shell->type("two\r");
	ASSERT_TRUE(shell->wait_for("end-two-")) << seen();
	ASSERT_TRUE(run("jobs | grep -c . | sed s/^/left/")) << seen();
	EXPECT_TRUE(shell->wait_for("left0")) << seen();
	EXPECT_EQ(shell->count_of("up-2"), 1u) << seen();
}

// #531, zsh's rule: the end or the stop of one job that is not in the foreground.
TEST_P(UiPtyJobs, AChldTrapHearsOfBackgroundJobsOnly) {
	ASSERT_TRUE(run("trap 'echo heard-$((1 + 1))' CHLD")) << seen();
	const auto heard = [&] { return shell->count_of("heard-2"); };
	// WHEN a job has ended or stopped is the machine's: a sleep that is to outlast it
	// did not always, with a build beside the test. Once more than that is a failure.
	const auto hears = [&](std::size_t times) {
		return shell->wait_for("heard-2", times) && heard() == times;
	};
	ASSERT_TRUE(run("/usr/bin/true; x=$(/usr/bin/true); /bin/echo a | /bin/cat; ( : )")) << seen();
	EXPECT_EQ(heard(), 0u) << seen();
	ASSERT_TRUE(run("sleep 0.2 | sleep 0.1 &")) << seen();
	ASSERT_TRUE(shell->wait_for("heard-2")) << seen();
	ASSERT_TRUE(run("sleep 0.1 & sleep 0.1 & wait")) << seen();
	EXPECT_TRUE(hears(3)) << seen();
	ASSERT_TRUE(run("sleep 0.1 & sleep 0.1 & sleep 0.4")) << seen();
	EXPECT_TRUE(hears(5)) << seen();
	ASSERT_TRUE(run("sleep 0.1 & fg")) << seen();
	EXPECT_EQ(heard(), 5u) << seen();
	// Not in its exec, which takes up to 50 ms in a child of the ASan build. A SIGSTOP
	// that comes in it waits for its end: 41 ms on a quiet machine, and in 2 of 500 on
	// a hot one it had not stopped the program after 300 ms.
	ASSERT_TRUE(run("sleep 30 &") && shell->wait_until_running("sleep")) << seen();
	ASSERT_TRUE(run("kill -STOP %1; sleep 0.1; :")) << seen();
	EXPECT_TRUE(hears(6)) << seen();
	ASSERT_TRUE(run("kill -KILL %1; sleep 0.1; :")) << seen();
	EXPECT_TRUE(hears(7)) << seen();
}

// #533: the interrupted left side has failed, and `||` is not to go on from there.
TEST_P(UiPtyJobs, CtrlCEndsAListBeforeItsRightSide) {
	shell->type("/bin/sh -c 'echo up-$((1 + 1)); sleep 30' || echo wr$((1 + 1))ong\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo st:$?:")) << seen();
	EXPECT_TRUE(shell->wait_for("st:130:")) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
}

// #543: a program that SIGQUIT killed gives the line up in zsh, not in bash. A QUIT trap
// runs, and the line goes on.
TEST_P(UiPtyJobs, AProgramKilledByQuitEndsTheLine) {
	ASSERT_TRUE(run("q() { /bin/sh -c 'kill -QUIT $$'; }; f() { q; echo wr$((1 + 1))ong; }")) << seen();
	std::size_t turn = 0;
	for (const std::string line : {"f; echo wr$((1 + 1))ong", "q || echo wr$((1 + 1))ong",
	                               "for i in 1 2; do q; echo wr$((1 + 1))ong; done", "eval 'q; echo wr$((1 + 1))ong'"}) {
		ASSERT_TRUE(run(line)) << line << seen();
		EXPECT_TRUE(shell->wait_for("]133;D;131;", ++turn)) << line << seen();
	}
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	ASSERT_TRUE(run("trap 'echo trap-$((1 + 1))' QUIT; q; echo on-$((1 + 1)); trap - QUIT")) << seen();
	EXPECT_TRUE(shell->wait_for("trap-2") && shell->wait_for("on-2")) << seen();
	ASSERT_TRUE(run("emulate bash; q; echo bash-$((1 + 1))")) << seen();
	EXPECT_TRUE(shell->wait_for("bash-2")) << seen();
}

TEST_P(UiPtyJobs, AStoppedMiddleStageReturnsThePrompt) {
	// ADR-0011's hang: the stage that stopped stood behind one that never would.
	shell->type("/bin/sleep 1000 | /bin/sh -c 'echo up-$((1 + 1)) >&2; kill -STOP $$; echo woke-$((1 + 1))' | cat\r");
	ASSERT_TRUE(shell->wait_until_up() && shell->wait_until_one_stopped()) << seen();
	ASSERT_TRUE(shell->wait_until_running("sleep")) << seen();
	shell->type("\x1a");
	ASSERT_TRUE(shell->wait_for("suspended") && run("echo st-$?")) << seen();
	EXPECT_TRUE(shell->wait_for("st-" + std::to_string(128 + SIGTSTP))) << seen();
	ASSERT_TRUE(run("jobs -l | grep -c suspended | sed s/^/stages/")) << seen();
	EXPECT_TRUE(shell->wait_for("stages3")) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("woke-2")) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("jobs | grep -c . | sed s/^/left/")) << seen();
	EXPECT_TRUE(shell->wait_for("left0")) << seen();
}

TEST_P(UiPtyJobs, ABackgroundReaderStopsUntilItHasTheTerminal) {
	shell->type(std::string{kReader} + " &\r");
	ASSERT_TRUE(shell->wait_for("[1]  + suspended (tty input)")) << seen();
	ASSERT_TRUE(prompt()) << seen();
	shell->type("fg %1\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued")) << seen();
	shell->type("one\rtwo\r");
	ASSERT_TRUE(shell->wait_for("got-one-") && shell->wait_for("end-two-")) << seen();
	EXPECT_TRUE(prompt()) << seen();
}

// A TERMINAL AMONG SEVERAL INPUTS (#524). Under multios a process of its own reads
// one after the other for the command. Once the command is over it is gone: the
// prompt does not wait for it, and the next line is the prompt's.
TEST_P(UiPtyJobs, ATerminalAmongTheInputsIsNotReadForACommandThatIsOver) {
	std::size_t over = 0;
	for (const char* command :
	     {"/bin/echo a | /usr/bin/true </dev/tty", "/bin/echo a | /usr/bin/head -1 </dev/tty",
	      "/usr/bin/true <<<a </dev/tty", "/usr/bin/true </dev/tty <<<a", "read x <<<a </dev/tty",
	      "/bin/echo a | { read x; } </dev/tty", "{ /usr/bin/true; } <<<a </dev/tty",
	      "( /usr/bin/true; ) <<<a </dev/tty", "x=$(/usr/bin/true <<<a </dev/tty)",
	      "x=$(read y <<<a </dev/tty)", "/usr/bin/true <<<a </dev/tty | /bin/cat",
	      // What it leaves in the background may still read, but not the terminal.
	      "{ /bin/sleep 1000 <&3 & } <<<a </dev/tty 3<&0; kill $!"}) {
		shell->type(std::string{command} + "; echo over-$((1 + 1))\r");
		ASSERT_TRUE(shell->wait_for("over-2", ++over)) << command << ": " << seen();
		ASSERT_TRUE(prompt()) << command << ": " << seen();
	}
}

TEST_P(UiPtyJobs, ATerminalAmongTheInputsReachesTheCommand) {
	std::size_t round = 0;
	for (const char* command :
	     {"/usr/bin/sed s/^/got-/ <<<$((6 * 7)) </dev/tty",
	      "/bin/echo $((6 * 7)) | /usr/bin/sed s/^/got-/ </dev/tty",
	      "{ /usr/bin/sed s/^/got-/; } <<<$((6 * 7)) </dev/tty",
	      "( /usr/bin/sed s/^/got-/; ) <<<$((6 * 7)) </dev/tty",
	      "while read x; do /bin/echo got-$x; done <<<$((6 * 7)) </dev/tty"}) {
		++round;
		shell->type(std::string{command} + "; echo over-$((1 + 1))\r");
		ASSERT_TRUE(shell->wait_for("got-42", round)) << command << ": " << seen();
		shell->type("one\rtwo\r");
		ASSERT_TRUE(shell->wait_for("got-one", round) && shell->wait_for("got-two", round))
			<< command << ": " << seen();
		shell->type("\x04");
		ASSERT_TRUE(shell->wait_for("over-2", round) && prompt()) << command << ": " << seen();
	}
}

TEST_P(UiPtyJobs, ATerminalAmongTheInputsStopsAndGoesOnWithTheJob) {
	const std::string command = "/usr/bin/sed s/^/got-/ <<<$((6 * 7)) </dev/tty\r";
	shell->type(command);
	ASSERT_TRUE(shell->wait_for("got-42")) << seen();
	shell->type("\x1a");
	// The mark is a line typed while the job is stopped.
	ASSERT_TRUE(shell->wait_for("suspended") && prompt()) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued")) << seen();
	shell->type("one\r");
	ASSERT_TRUE(shell->wait_for("got-one")) << seen();
	shell->type("\x04");
	ASSERT_TRUE(shell->wait_until_editing() && prompt()) << seen();
	shell->type(command);
	ASSERT_TRUE(shell->wait_for("got-42", 2)) << seen();
	shell->type("\x03");
	ASSERT_TRUE(shell->wait_until_editing() && run("echo st-$?")) << seen();
	EXPECT_TRUE(shell->wait_for("st-130")) << seen();
}

TEST_P(UiPtyJobs, ABuiltinWithATerminalAmongItsInputsStops) {
	// Its fd 0 is a pipe, but it waits for the terminal all the same.
	ASSERT_TRUE(run("set -o leshnici")) << seen();
	std::size_t round = 0;
	for (const char* command : {"cat <<<$((6 * 7)) </dev/tty", "head -n 5 <<<$((6 * 7)) </dev/tty"}) {
		++round;
		shell->type(std::string{command} + "\r");
		ASSERT_TRUE(shell->wait_for("42\r\n", round)) << command << ": " << seen();
		shell->type("\x1a");
		ASSERT_TRUE(shell->wait_for("lesh: suspended", round) && prompt()) << command << ": " << seen();
		shell->type("fg\r");
		ASSERT_TRUE(shell->wait_for("[1]  + continued", round)) << command << ": " << seen();
		// Once as the terminal's echo and once from the command.
		const std::string word = "word-" + std::to_string(round);
		shell->type(word + "\r");
		ASSERT_TRUE(shell->wait_for(word + "\r\n", 2)) << command << ": " << seen();
		shell->type("\x04");
		ASSERT_TRUE(shell->wait_until_editing() && prompt()) << command << ": " << seen();
	}
}

// #525: `exec` changes descriptor 0 for the commands. The editor goes on reading
// the terminal it began with, as zsh's does, whatever the new input is.
TEST_P(UiPtyJobs, AnExecOfTheInputLeavesTheEditorItsTerminal) {
	ASSERT_TRUE(run("cd ~; print -l one two >lines")) << seen();
	for (const char* line : {"exec </dev/tty", "exec 0</dev/tty", "exec </dev/null", "exec <&-"}) {
		ASSERT_TRUE(run(line)) << line << seen();
		ASSERT_TRUE(run("true")) << line << seen();
	}
	// A command reads the file, the file ends, and the shell does not.
	ASSERT_TRUE(run("exec <lines")) << seen();
	ASSERT_TRUE(run("read a; echo first-$a-")) << seen();
	EXPECT_TRUE(shell->wait_for("first-one-")) << seen();
	ASSERT_TRUE(run("/bin/cat | sed s/^/rest-/")) << seen();
	EXPECT_TRUE(shell->wait_for("rest-two")) << seen();
	ASSERT_TRUE(run("read b || echo ended-$((1 + 1))")) << seen();
	EXPECT_TRUE(shell->wait_for("ended-2")) << seen();
	// Back on the terminal, a command reads what is typed, and stops.
	ASSERT_TRUE(run("exec </dev/tty")) << seen();
	ASSERT_TRUE(stop(std::string{kReader})) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("continued")) << seen();
	shell->type("typed\r");
	ASSERT_TRUE(shell->wait_for("got-typed-")) << seen();
	shell->type("more\r");
	ASSERT_TRUE(shell->wait_for("end-more-")) << seen();
	ASSERT_TRUE(prompt()) << seen();
}

// #528: macOS does not poll `/dev/tty`, which is this shell's whole input. And #537: a
// notice is told though the shell's terminal is open for reading only. The device by its
// name stays so; `/dev/tty` only until the editor has polled it.
TEST_P(UiPtyJobs, AShellStartedOnDevTtyReadsItsLines) {
	const std::string lesh = "'" + std::filesystem::absolute(LESH_BINARY).string() + "'";
	for (const std::string& line : {lesh + " </dev/tty", lesh + " </dev/tty >/dev/tty 2>&1",
	                                lesh + " <$(/usr/bin/tty)"}) {
		shell->type(line + "\r");
		ASSERT_TRUE(shell->wait_for(kPrompt, shell->count_of(kPrompt) + 1)) << seen();
		ASSERT_TRUE(run("echo level-$SHLVL")) << line << seen();
		const std::size_t got = shell->count_of("got-typed-") + 1;
		// Not ahead of the `read`: a new shell may take a line with the terminal's
		// first answers (settle_keyboard_query).
		shell->type("echo go-$((1 + 1)); read a; echo got-$a-\r");
		ASSERT_TRUE(shell->wait_for("go-2", got)) << line << seen();
		shell->type("typed\r");
		ASSERT_TRUE(shell->wait_for("got-typed-", got) && prompt()) << line << seen();
		ASSERT_TRUE(stop(std::string{kReader})) << line << seen();
		ASSERT_TRUE(run("kill %1; wait; true")) << line << seen();
		ASSERT_TRUE(run("exit")) << line << seen();
	}
}

#if defined(__APPLE__)
// #528: a `read` that waits on `/dev/tty` sleeps, though macOS does not poll it.
TEST_P(UiPtyJobs, AReadOfDevTtyWaitsWithoutTurning) {
	const auto spent = [&] {
		const std::string command = "ps -o time= -p " + std::to_string(shell->child());
		double minutes = 0, seconds = 0;
		if (FILE* const out = ::popen(command.c_str(), "r")) {
			EXPECT_EQ(std::fscanf(out, "%lf:%lf", &minutes, &seconds), 2);
			::pclose(out);
		}
		return minutes * 60 + seconds;
	};
	shell->type("echo go-$((1 + 1)); read a </dev/tty; echo got-$a-\r");
	ASSERT_TRUE(shell->wait_for("go-2")) << seen();
	const double before = spent();
	shell->drain_for(std::chrono::milliseconds{1000});
	EXPECT_LT(spent() - before, 0.3);
	shell->type("typed\r");
	EXPECT_TRUE(shell->wait_for("got-typed-")) << seen();
	ASSERT_TRUE(prompt()) << seen();
}
#endif

// #529: `lesh >out`, also with a terminal that is open for reading only.
TEST_P(UiPtyJobs, AShellWithItsOutputInAFileDrawsOnTheTerminal) {
	const std::string lesh = "'" + std::filesystem::absolute(LESH_BINARY).string() + "'";
	int number = 0;
	// Every prompt is counted, and waited for before a line for another shell is typed.
	std::size_t drawn = 1;
	const auto prompt_drawn = [&] { return shell->wait_for("\x1b]133;A", ++drawn); };
	for (const char* input : {"", " </dev/tty"}) {
		const std::string mark = "only-" + std::to_string(++number);
		ASSERT_TRUE(run("cd ~") && prompt_drawn() && prompt_drawn()) << input << seen();
		shell->type(lesh + " >~/out" + input + "\r");
		ASSERT_TRUE(prompt_drawn()) << input << seen();
		shell->type("cd /usr; pwd\r");
		ASSERT_TRUE(prompt_drawn()) << input << seen();
		shell->type("exit\r");
		ASSERT_TRUE(prompt_drawn()) << input << seen();
		ASSERT_TRUE(run("[[ \"$(<~/out)\" == /usr ]] && echo only-$((" + std::to_string(number) + "))")) << seen();
		EXPECT_TRUE(shell->wait_for(mark + "\r\n") && prompt_drawn() && prompt_drawn()) << input << seen();
	}
}

// #526: neither a report to the terminal nor the prompt goes where a command's
// output does.
TEST_P(UiPtyJobs, WhatIsWrittenForTheTerminalStaysOutOfRedirectedOutput) {
	ASSERT_TRUE(run("cd ~")) << seen();
	int number = 0;
	for (const char* line :
	     {"{ cd /usr; pwd; } >~/out", "f() { cd /usr; pwd; }; f >~/out", "cd /usr >~/out; pwd >>~/out",
	      "x=$(cd /usr; pwd); print -r -- $x >~/out", "{ cd /usr; pwd; } | /bin/cat >~/out",
	      "( cd /usr; pwd ) >~/out"}) {
		const std::string mark = "same-" + std::to_string(++number);
		ASSERT_TRUE(run(line)) << line << seen();
		ASSERT_TRUE(run("[[ \"$(<~/out)\" == /usr ]] && echo same-$((" + std::to_string(number) + "))")) << seen();
		EXPECT_TRUE(shell->wait_for(mark + "\r\n")) << line << seen();
		ASSERT_TRUE(run("cd ~")) << seen();
	}
	const std::size_t told = shell->count_of("\x1b]7;file://");
	// The marks of `prompt` go to the file as well, so the lines are waited for
	// by a command that writes on the terminal.
	shell->type("exec >~/log\r");
	shell->type("cd /usr; pwd\r");
	shell->type("echo back-$((1 + 1)) >/dev/tty\r");
	ASSERT_TRUE(shell->wait_for("back-2")) << seen();
	EXPECT_GT(shell->count_of("\x1b]7;file://"), told) << seen();
	shell->type("exec >/dev/tty\r");
	ASSERT_TRUE(prompt()) << seen();
	ASSERT_TRUE(run("[[ \"$(<~/log)\" == /usr ]] && echo log-$((1 + 1))")) << seen();
	EXPECT_TRUE(shell->wait_for("log-2")) << seen();
}

TEST_P(UiPtyJobs, ARawModeProgramGetsItsModesBack) {
	// What vim does: raw modes, stopped with them in force, and `fg`.
	shell->type("/bin/sh -c 'stty raw -echo; kill -STOP $$; stty -a | tr \" ;\" \"\\n\\n\" | "
	            "grep -x -e -icanon -e -echo | tr -d \"\\n\"; stty sane; echo back-$((1 + 1))'\r");
	ASSERT_TRUE(shell->wait_for("lesh: suspended (signal)")) << seen();
	// The next command has the terminal every command has.
	ASSERT_TRUE(run("stty -a | tr ' ;' '\\n\\n' | grep -x -e icanon -e echo | tr -d '\\n'")) << seen();
	EXPECT_TRUE(shell->wait_for("icanonecho") || shell->wait_for("echoicanon")) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("back-2")) << seen();
	EXPECT_GE(shell->count_of("-icanon-echo") + shell->count_of("-echo-icanon"), 1u) << seen();
	EXPECT_TRUE(prompt()) << seen();
}

TEST_P(UiPtyJobs, ControlCAfterFgEndsTheJobAndNotTheShell) {
	ASSERT_TRUE(stop(announced_to_stop("sleep 1000"))) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued")) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo st-$?")) << seen();
	EXPECT_TRUE(shell->wait_for("st-130")) << seen();
	ASSERT_TRUE(run("jobs | grep -c . | sed s/^/left/")) << seen();
	EXPECT_TRUE(shell->wait_for("left0")) << seen();
}

TEST_P(UiPtyJobs, TheCurrentAndThePreviousOfTwoStoppedJobs) {
	ASSERT_TRUE(stop("/bin/sh -c 'echo up-$((1 + 1)); read x; echo first-$x-'")) << seen();
	ASSERT_TRUE(stop("/bin/sh -c 'echo up-$((1 + 1)); read x; echo second-$x-'")) << seen();
	ASSERT_TRUE(run("jobs %- | sed s/^/row/; jobs %+ | sed s/^/row/")) << seen();
	EXPECT_TRUE(shell->wait_for("row[1]  - suspended") && shell->wait_for("row[2]  + suspended")) << seen();
	shell->type("fg %-\r");
	ASSERT_TRUE(shell->wait_for("] ", 1)) << seen();
	shell->type("a\r");
	ASSERT_TRUE(shell->wait_for("first-a-")) << seen();
	shell->type("fg\r");
	shell->type("b\r");
	ASSERT_TRUE(shell->wait_for("second-b-")) << seen();
	EXPECT_TRUE(prompt()) << seen();
}

TEST_P(UiPtyJobs, LeavingWithAStoppedJobSaysSoOnce) {
	ASSERT_TRUE(stop(announced_to_stop("sleep 1000"))) << seen();
	shell->type("exit\r");
	ASSERT_TRUE(shell->wait_for("you have suspended jobs.")) << seen();
	shell->type("exit\r");
	const std::optional<int> status = shell->reap();
	ASSERT_TRUE(status.has_value()) << seen();
	EXPECT_EQ(seen().find("SIGHUPed"), std::string::npos) << seen();
}

TEST_P(UiPtyJobs, JobsRightBeforeExitIsWarningEnough) {
	// zsh's rule and bash's: the jobs were on the screen a line ago.
	ASSERT_TRUE(stop(announced_to_stop("sleep 1000"))) << seen();
	shell->type("jobs\r");
	ASSERT_TRUE(shell->wait_for("[1]  + suspended")) << seen();
	shell->type("exit\r");
	ASSERT_TRUE(shell->reap().has_value()) << seen();
	EXPECT_EQ(seen().find("you have"), std::string::npos) << seen();
}

TEST_P(UiPtyJobs, AJobEndingWhileALineIsTypedLeavesTheLineIntact) {
	// The job ends when the test opens its gate, with half a line on the screen.
	const std::string gate = home.path() + "/gate";
	ASSERT_EQ(::mkfifo(gate.c_str(), 0600), 0);
	ASSERT_TRUE(run("PS1='j%j-lesh-test>'")) << seen();
	shell->type("read x <" + gate + " &\r");
	ASSERT_TRUE(shell->wait_for("j1-lesh-test>")) << seen();
	const std::size_t none = shell->count_of("j0-lesh-test>");
	shell->type("echo typed-$((1 +");
	ASSERT_TRUE(shell->wait_for_uncoloured("typed-$((1 +")) << seen();
	const std::size_t drawn = shell->count_of_uncoloured("typed-$((1 +");
	std::ofstream{gate} << "go\n";
	ASSERT_TRUE(shell->wait_for("[1]  + done       read x")) << seen();
	// The prompt with its new count and the line are drawn again below it.
	EXPECT_TRUE(shell->wait_for("j0-lesh-test>", none + 1)) << seen();
	EXPECT_TRUE(shell->wait_for_uncoloured("typed-$((1 +", drawn + 1)) << seen();
	shell->type(" 1))-once\r");
	EXPECT_TRUE(shell->wait_for("typed-2-once")) << seen();
}

TEST_P(UiPtyJobs, WhatFollowsAStopInsideAFunctionWaitsForFg) {
	// zsh's superjob: the rest of the function belongs to the job, the rest of
	// the line is dropped.
	ASSERT_TRUE(run("f() { /bin/sh -c 'echo up-$((1 + 1)); read x; echo got-$x-'; echo after-$((1 + 1)); }")) << seen();
	ASSERT_TRUE(stop("f; echo dropped-$((1 + 1))")) << seen();
	EXPECT_EQ(shell->count_of("after-2"), 0u) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued  f")) << seen();
	shell->type("one\r");
	ASSERT_TRUE(shell->wait_for("got-one-") && shell->wait_for("after-2")) << seen();
	EXPECT_TRUE(prompt()) << seen();
	EXPECT_EQ(shell->count_of("dropped-2"), 0u) << seen();
	// Killed instead of continued, nothing of it runs.
	ASSERT_TRUE(stop("f")) << seen();
	ASSERT_TRUE(run("kill -9 %1; wait %1; jobs | grep -c . | sed s/^/left/")) << seen();
	EXPECT_TRUE(shell->wait_for("left0")) << seen();
	EXPECT_EQ(shell->count_of("after-2"), 1u) << seen();
}

TEST_P(UiPtyJobs, ControlCAfterFgEndsTheRestTooHoweverLateItComesThere) {
	// The key held between two processes of the group (#542): it comes to the command and
	// not yet to the rest that waits for it, or to the rest first. A trap of the shell's
	// hears of it once.
	ASSERT_TRUE(run("n=0; trap '((n++))' INT; f() { echo up-$((1 + 1)); /bin/sleep 1000; echo after-$((1 + 1)); }"))
		<< seen();
	std::size_t turn = 0;
	for (const std::string line : {"f", "echo a | { read x; read x; f }", "/bin/sleep 1000 | f"}) {
		for (const bool command_first : {true, false}) {
			++turn;
			shell->type(line + "\r");
			ASSERT_TRUE(shell->wait_until_up(turn) &&
			            shell->wait_until_running("sleep", line.starts_with("/bin/sleep") ? 2 : 1)) << line << seen();
			shell->type("\x1a");
			ASSERT_TRUE(shell->wait_for("lesh: suspended", turn) && prompt()) << line << seen();
			shell->type("fg\r");
			ASSERT_TRUE(shell->wait_for("continued  ", turn) && shell->wait_until_none_stopped()) << line << seen();
			ASSERT_TRUE(shell->interrupt_one_by_one("sleep", command_first)) << line << seen();
			ASSERT_TRUE(run("echo \"st:$?:$n:\"")) << line << seen();
			EXPECT_TRUE(shell->wait_for("st:130:" + std::to_string(turn) + ":")) << line << seen();
		}
	}
	EXPECT_EQ(shell->count_of("after-2"), 0u) << seen();
}

TEST_P(UiPtyJobs, ASubshellIsOneJob) {
	ASSERT_TRUE(stop("(/bin/sh -c 'echo up-$((1 + 1)); read x; echo got-$x-'; echo after-$((1 + 1)))")) << seen();
	EXPECT_EQ(shell->count_of("after-2"), 0u) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued  ( /bin/sh")) << seen();
	shell->type("one\r");
	ASSERT_TRUE(shell->wait_for("got-one-") && shell->wait_for("after-2")) << seen();
	EXPECT_TRUE(prompt()) << seen();
}

// zsh's notices go to the terminal, wherever the `&` stands and whatever is
// redirected around it; `notify` off keeps the end for the next prompt, and `monitor`
// off keeps both to itself (#537).
TEST_P(UiPtyJobs, TheNoticesOfABackgroundJobGoToTheTerminal) {
	std::size_t starts = 0;
	std::size_t ends = 0;
	const auto told = [&](std::string_view line, std::size_t more) {
		ASSERT_TRUE(run(std::string{line})) << seen();
		starts += more;
		ends += more;
		EXPECT_TRUE(until([&] { return shell->count_of("done       /bin/sleep .01") >= ends; }))
			<< line << seen();
		EXPECT_EQ(shell->count_of("done       /bin/sleep .01"), ends) << line << seen();
		EXPECT_EQ(shell->count_of("\n[1] "), starts) << line << seen();
	};
	told("{ /bin/sleep .01 & wait } >~/out 2>&1", 1);
	told("f() { /bin/sleep .01 & wait }; f 2>>~/out", 1);
	ASSERT_TRUE(run("[[ -s ~/out ]] || echo empty-$((1 + 1))")) << seen();
	EXPECT_TRUE(shell->wait_for("empty-2")) << seen();
	told("unsetopt monitor; { /bin/sleep .01 & wait }; setopt monitor", 0);
	told("g() { setopt localoptions nomonitor; /bin/sleep .01 & wait }; g", 0);
	told("set +m; /bin/sleep .01 & wait; set -m", 0);
	ASSERT_TRUE(run("unsetopt notify")) << seen();
	shell->type("{ /bin/sleep .01 & wait }; echo before-$((1 + 1))\r");
	ASSERT_TRUE(prompt()) << seen();
	const std::string text = seen();
	EXPECT_LT(text.rfind("before-2"), text.rfind("done       /bin/sleep .01")) << text;
}

// bash's `[1] 4242` goes to standard error, with `set +m` as well, and is not said in
// a `.`, a trap and $PROMPT_COMMAND.
TEST_P(UiPtyJobs, WhereBashSaysThatAJobBegan) {
	ASSERT_TRUE(run("emulate bash; PS1='lesh-test>'; cd ~")) << seen();
	// `[1] 4242`, and neither `[1]+  Done` nor what a line typed holds.
	const auto told = [&] {
		const std::string text = seen();
		std::size_t count = 0;
		for (std::size_t at = 0; (at = text.find("[1] ", at)) != std::string::npos; at += 4)
			count += text[at + 4] >= '0' && text[at + 4] <= '9' ? 1 : 0;
		return count;
	};
	const auto starts = [&](std::string_view line, std::size_t more) {
		const std::size_t before = told();
		ASSERT_TRUE(run(std::string{line})) << seen();
		EXPECT_EQ(told() - before, more) << line << seen();
	};
	starts("{ /bin/sleep .01 & wait; } 2>out; grep -c '^.1. [0-9]' out | sed 's/^/told-/'", 0);
	EXPECT_TRUE(shell->wait_for("told-1")) << seen();
	starts("echo '/bin/sleep .01 &' >dot; . ./dot; wait", 0);
	starts("trap '/bin/sleep .01 &' USR1; kill -USR1 $$; wait", 0);
	starts("eval '/bin/sleep .01 &'; wait", 1);
	starts("set +m; /bin/sleep .01 & wait; set -m", 1);
	starts("PROMPT_COMMAND='/bin/sleep .01 &'", 0);
}

TEST_P(UiPtyJobs, TheBashAndShPresetsSayItTheirWay) {
	ASSERT_TRUE(run("emulate bash; PS1='lesh-test>'")) << seen();
	shell->type(announced_to_stop("sleep 1000") + "\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("\x1a");
	ASSERT_TRUE(shell->wait_for("[1]+  Stopped                    /bin/sh -c")) << seen();
	shell->type("exit\r");
	ASSERT_TRUE(shell->wait_for("There are stopped jobs.")) << seen();
	ASSERT_TRUE(run("emulate sh; PS1='lesh-test>'")) << seen();
	ASSERT_TRUE(run("jobs")) << seen();
	// The system's own words, as in dash: `Suspended: 18`, or Linux's `Stopped`.
	std::string stopped = ::strsignal(SIGTSTP);
	stopped.resize(27, ' ');
	EXPECT_TRUE(shell->wait_for("[1] + " + stopped + "/bin/sh -c")) << seen();
	shell->type("exit\r");
	ASSERT_TRUE(shell->wait_for("You have stopped jobs.")) << seen();
	shell->type("kill -9 %1\r");
	EXPECT_TRUE(shell->wait_for("[1] + " + std::string{::strsignal(SIGKILL)} + " ")) << seen();
}

// `cat` and `tail -f` are builtins, and jobs all the same. No PATH, so that no
// external can answer. Each writes before Ctrl-Z, so that it is known to run.
// THE TERMINAL IS COOKED AND NO JOB HAS IT: between the Enter and the job, or
// between the last job and the prompt. The shell is held there by a loop that
// ends with a file, so a key typed meanwhile cannot come at another time.
class UiPtyKeyBetween : public UiPtyJobs {
protected:
	std::size_t held = 0;

	[[nodiscard]] std::string gate() const { return home.path() + "/go" + std::to_string(held); }
	// Types `before` + the hold + `after`, and `key` while the shell is held.
	[[nodiscard]] bool key_while_held(const std::string& before, const std::string& after, char key) {
		++held;
		const std::string shown = std::string{"^"} + static_cast<char>(key + 0x40);
		const std::size_t up = shell->count_of("up-2") + 1;
		const std::size_t echoed = shell->count_of(shown) + 1;
		shell->type(before + "echo up-$((1 + 1)); while [[ ! -e " + gate() + " ]]; do :; done" + after + "\r");
		if (!shell->wait_until_up(up))
			return false;
		shell->type(std::string(1, key));
		// The driver shows it once it has sent the signal.
		if (!shell->wait_for(shown, echoed))
			return false;
		std::ofstream{gate()} << "go";
		return true;
	}
};

INSTANTIATE_TEST_SUITE_P(Execution, UiPtyKeyBetween, ::testing::Values(nullptr, "inline"),
                         [](const auto& mode) { return mode.param == nullptr ? "Fiber" : "Inline"; });

TEST_P(UiPtyKeyBetween, BeforeTheFirstJobIsTheJobs) {
	ASSERT_TRUE(key_while_held("", "; /bin/sleep 1000", '\x1a')) << seen();
	ASSERT_TRUE(shell->wait_for("lesh: suspended  /bin/sleep 1000") && prompt()) << seen();
	ASSERT_TRUE(run("kill -9 %1; wait %1")) << seen();
	ASSERT_TRUE(key_while_held("", "; /bin/sleep 1001 | cat", '\x1a')) << seen();
	ASSERT_TRUE(shell->wait_for("lesh: suspended  /bin/sleep 1001") && prompt()) << seen();
	ASSERT_TRUE(run("kill -9 %1; wait %1")) << seen();
	// A program that it killed ends the line, as in zsh (#543).
	ASSERT_TRUE(key_while_held("", "; /bin/sleep 1000; echo wr$((1 + 1))ong", '\x1c')) << seen();
	EXPECT_TRUE(shell->wait_for("lesh: quit       /bin/sleep 1000") && shell->wait_for("]133;D;131;") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	// The line's own: it is dropped, and no job of the next one hears of it.
	ASSERT_TRUE(key_while_held("", "; /bin/sh -c 'echo no-$((1 + 1))'", '\x03')) << seen();
	ASSERT_TRUE(run("/bin/sh -c \"echo yes-$((1 + 1))-$?\"")) << seen();
	EXPECT_TRUE(shell->wait_for("yes-2-130")) << seen();
	EXPECT_EQ(shell->count_of("no-2"), 0u) << seen();
}

TEST_P(UiPtyKeyBetween, ASigintAChildSendsAtOnceIsNoKey) {
	// Darwin names no sender for one that came while the shell held SIGINT over the
	// fork: at a prompt that is a key, which goes to the child and not to the trap. So
	// a child waits until the shell listens again.
	ASSERT_TRUE(run("trap 'n=$((n + 1))' INT; n=0 bad=0")) << seen();
	ASSERT_TRUE(run("for i in {1..10}; do (kill -INT $$; exit 3); [[ $? == 3 ]] || ((++bad)); "
	                "/bin/sh -c 'kill -INT $PPID; exit 3'; [[ $? == 3 ]] || ((++bad)); done; echo it:$n:$bad:")) << seen();
	EXPECT_TRUE(shell->wait_for("it:20:0:")) << seen();
}

TEST_P(UiPtyKeyBetween, BetweenTwoJobsIsTheSecondOnes) {
	ASSERT_TRUE(key_while_held("/bin/sleep 0; ", "; /bin/sleep 1000", '\x1a')) << seen();
	ASSERT_TRUE(shell->wait_for("lesh: suspended  /bin/sleep 1000") && prompt()) << seen();
	ASSERT_TRUE(key_while_held("/bin/sleep 0; ", "; /bin/sleep 1000", '\x1c')) << seen();
	EXPECT_TRUE(shell->wait_for("lesh: quit       /bin/sleep 1000") && shell->wait_for("]133;D;131;") && prompt()) << seen();
}

TEST_P(UiPtyKeyBetween, WithNoJobLeftIsForgotten) {
	// Not by a hook's job either.
	ASSERT_TRUE(run("precmd() { /bin/sh -c 'echo hook-$((1 + 1))'; }")) << seen();
	for (const char key : {'\x1a', '\x1c', '\x03'}) {
		SCOPED_TRACE(static_cast<int>(key));
		const std::size_t later = shell->count_of("later-9") + 1;
		const std::size_t hooks = shell->count_of("hook-2") + 1;
		ASSERT_TRUE(key_while_held("/bin/sleep 0; ", "", key)) << seen();
		EXPECT_TRUE(shell->wait_for("hook-2", hooks)) << seen();
		ASSERT_TRUE(run("/bin/sh -c 'echo later-$((3 * 3))'")) << seen();
		EXPECT_TRUE(shell->wait_for("later-9", later)) << seen();
	}
	EXPECT_EQ(shell->count_of("suspended"), 0u) << seen();
	EXPECT_EQ(shell->count_of("quit"), 0u) << seen();
}

TEST_P(UiPtyKeyBetween, OnlyTheForegroundJobTakesIt) {
	// Neither a `$( )`, spawned or forked, nor a job in the background.
	ASSERT_TRUE(key_while_held("", "; echo a-$(/bin/echo $((1 + 1)))-$(/bin/echo $((2 + 1)); :)-; "
	                               "/bin/sh -c 'echo bg-$((3 * 3))' & wait; /bin/sleep 1000", '\x1a')) << seen();
	ASSERT_TRUE(shell->wait_for("lesh: suspended  /bin/sleep 1000") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("a-2-3-"), 1u) << seen();
	EXPECT_EQ(shell->count_of("bg-9"), 1u) << seen();
	// And a `$( )`'s command cannot be stopped, as anywhere at a prompt.
	ASSERT_TRUE(run("echo k-$(/bin/sh -c 'kill -TSTP $$; echo $((3 + 3))')-"
	                "$(/bin/sh -c 'kill -TSTP $$; echo $((3 + 4))'; :)-")) << seen();
	EXPECT_EQ(shell->count_of("k-6-7-"), 1u) << seen();
}

TEST_P(UiPtyKeyBetween, ATrapOnTheLineStands) {
	ASSERT_TRUE(run("trap '' TSTP; (trap '' TSTP; /bin/sh -c 'kill -TSTP $$; echo ign-$((1 + 1))'; :)")) << seen();
	EXPECT_EQ(shell->count_of("ign-2"), 1u) << seen();
	ASSERT_TRUE(key_while_held("", "; /bin/sh -c 'echo ran-$((1 + 1))'", '\x1a')) << seen();
	EXPECT_TRUE(shell->wait_for("ran-2") && prompt()) << seen();
	ASSERT_TRUE(run("trap - TSTP")) << seen();
	ASSERT_TRUE(key_while_held("", "; /bin/sleep 1000", '\x1a')) << seen();
	EXPECT_TRUE(shell->wait_for("lesh: suspended  /bin/sleep 1000") && prompt()) << seen();
}

// CTRL-Z IN THE MIDDLE OF A READER (#484). The reader's file is a fifo that the
// test feeds, so it is in the middle for as long as the test wants, and a key
// typed at any moment of that has the same answer.
class UiPtyStoppedReader : public UiPtyJobs {
protected:
	class feeder {
	public:
		// Once somebody has it open to read.
		explicit feeder(const std::string& path) : _path(path) {
			const auto limit = awake_clock::now() + std::chrono::seconds{20};
			while ((_fd = ::open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC)) < 0 && errno == ENXIO &&
			       awake_clock::now() < limit)
				std::this_thread::sleep_for(std::chrono::milliseconds{1});
			EXPECT_GE(_fd, 0) << path;
			_keeps = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		}
		// macOS sometimes leaves a reader in its read(2) when the last writer has
		// gone, /bin/cat too; the end of another writer wakes it. So until nobody
		// has the fifo open to read.
		~feeder() {
			const auto limit = awake_clock::now() + std::chrono::seconds{20};
			if (_keeps >= 0)
				::close(_keeps);
			do {
				::close(std::exchange(_fd, -1));
				std::this_thread::sleep_for(std::chrono::milliseconds{5});
			} while (awake_clock::now() < limit &&
			         (_fd = ::open(_path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC)) >= 0);
			(void)std::signal(SIGPIPE, _was);
		}
		feeder(const feeder&) = delete;
		feeder& operator=(const feeder&) = delete;
		// Nothing more once the reader has all it wants.
		void write(std::string_view text) const {
			const auto limit = awake_clock::now() + std::chrono::seconds{20};
			while (!text.empty() && awake_clock::now() < limit) {
				const ssize_t put = ::write(_fd, text.data(), text.size());
				if (put > 0) {
					text.remove_prefix(static_cast<std::size_t>(put));
					if (_keeps >= 0)
						wait_for_the_reader(static_cast<int>(put));
				} else if (errno == EPIPE) {
					return;
				} else {
					std::this_thread::sleep_for(std::chrono::milliseconds{1});
				}
			}
			EXPECT_TRUE(text.empty());
		}

	private:
		// The first of it has been read, so the reader is past its open(2). A key
		// that finds it still in there has that begun anew, and with no reader in
		// between what was in the fifo is gone: `_keeps` is one meanwhile.
		void wait_for_the_reader(int put) const {
			const auto limit = awake_clock::now() + std::chrono::seconds{20};
			int left = put;
			while (::ioctl(_keeps, FIONREAD, &left) == 0 && left >= put && awake_clock::now() < limit)
				std::this_thread::sleep_for(std::chrono::milliseconds{1});
			EXPECT_LT(left, put);
			::close(std::exchange(_keeps, -1));
		}

		std::string _path;
		int _fd = -1;
		mutable int _keeps = -1;
		void (*_was)(int) = std::signal(SIGPIPE, SIG_IGN);
	};

	std::string parts[3];

	void SetUp() override {
		UiPtyJobs::SetUp();
		// More than a pipe and a block hold, with the words at both sides of the
		// cuts, and a cut in the middle of a line.
		for (int i = 1; i <= 9000; ++i)
			parts[i <= 4500 ? 0 : i <= 5000 ? 1 : 2] +=
				"line " + std::to_string(i) + (i % 1500 <= 1 ? " needle" : " straw") + "\n";
		parts[0] += "a li";
		parts[1].insert(0, "ne with a needle in two\n");
		ASSERT_TRUE(run("cd")) << seen();
		ASSERT_EQ(::mkdir((home.path() + "/whole").c_str(), 0700), 0);
		std::ofstream{home.path() + "/whole/p"} << parts[0] << parts[1] << parts[2];
		for (const char* small : {"/small", "/whole/small"})
			std::ofstream{home.path() + small} << "one needle\n\n\ntwo\n";
		ASSERT_EQ(::mkfifo((home.path() + "/p").c_str(), 0600), 0);
	}
	[[nodiscard]] bool stopped(const std::string& text) {
		const std::string report = "suspended  " + text;
		const std::size_t reports = shell->count_of(report) + 1;
		shell->type("\x1a");
		return shell->wait_for(report, reports);
	}
	[[nodiscard]] std::string contents(const std::string& name) const {
		std::ifstream in{home.path() + "/" + name};
		return {std::istreambuf_iterator<char>{in}, {}};
	}
	// `command`'s output for the fifo `p`, stopped twice, is that for the file `whole/p`.
	void comes_out_whole(const std::string& command) {
		SCOPED_TRACE(command);
		std::string line = command;
		line.replace(line.find('@'), 1, "p");
		const std::string name = command.substr(0, command.find(' '));
		ASSERT_TRUE(run("cd whole; " + line + " >../want; echo $? >../want-status; cd ..")) << seen();
		shell->type(line + " >out\r");
		{
			feeder feed{home.path() + "/p"};
			feed.write(parts[0]);
			ASSERT_TRUE(stopped(name) && prompt()) << seen();
#if !defined(__APPLE__)
			if (name != "grep")  // the system's there, a process of its own
#endif
			EXPECT_TRUE(shell->a_builtin_is_stopped());
			shell->type("fg\r");
			ASSERT_TRUE(shell->wait_for("continued  " + name)) << seen();
			feed.write(parts[1]);
			ASSERT_TRUE(shell->wait_until_continued() && stopped(name)) << seen();
			shell->type("bg; wait %1; echo $? >out-status\r");
			feed.write(parts[2]);
		}
		ASSERT_TRUE(prompt()) << seen();
		EXPECT_EQ(contents("out-status"), contents("want-status")) << seen();
		EXPECT_TRUE(contents("out") == contents("want"))
			<< contents("out").size() << " bytes for " << contents("want").size();
		shell.reset();
		start();
		ASSERT_TRUE(run("cd")) << seen();
	}
};

INSTANTIATE_TEST_SUITE_P(Execution, UiPtyStoppedReader, ::testing::Values(nullptr, "inline"),
                         [](const auto& mode) { return mode.param == nullptr ? "Fiber" : "Inline"; });

TEST_P(UiPtyStoppedReader, CatWritesEveryByteOnce) {
	for (const char* command : {"cat @", "cat -n @", "cat -s -n small @ small", "cat <@"})
		comes_out_whole(command);
}

TEST_P(UiPtyStoppedReader, HeadAndTailWriteEveryByteOnce) {
	for (const char* command : {"head -c 120000 @", "head -n 8800 small @", "tail -n +3 @",
	                            "tail -n 7000 small @", "head -n -20 @"})
		comes_out_whole(command);
}

TEST_P(UiPtyStoppedReader, GrepCountsAndPrintsEveryLineOnce) {
	for (const char* command : {"grep -c needle @", "grep -c needle small @ small", "grep -n -C2 needle @",
	                            "grep -n -m 9 needle @", "grep -v -n straw small @", "grep -q 'line 8999 ' @",
	                            "grep -q nowhere @"})
		comes_out_whole(command);
}

TEST_P(UiPtyStoppedReader, IsAJobLikeTheExternal) {
	// Stopped before anybody writes to the fifo, and then between two operands.
	shell->type("cat small p\r");
	ASSERT_TRUE(shell->wait_for("two\r\n")) << seen();
	ASSERT_TRUE(stopped("cat small p") && run("echo st-$?")) << seen();
	EXPECT_EQ(shell->count_of("st-" + std::to_string(128 + SIGTSTP)), 1u) << seen();
	ASSERT_TRUE(run("kill %1; wait %1; echo st-$?; jobs")) << seen();
	EXPECT_EQ(shell->count_of("st-143"), 1u) << seen();
	EXPECT_EQ(shell->count_of("two\r\n"), 1u) << seen();
	// Ctrl-C after `fg` ends the job and not the shell.
	shell->type("cat p\r");
	{
		const feeder feed{home.path() + "/p"};
		feed.write("first-$\n");
		ASSERT_TRUE(shell->wait_for("first-$")) << seen();
		ASSERT_TRUE(stopped("cat p") && prompt()) << seen();
		shell->type("fg\r");
		ASSERT_TRUE(shell->wait_for("continued  cat p")) << seen();
		feed.write("second-$\n");
		ASSERT_TRUE(shell->wait_for("second-$")) << seen();
		shell->type("\x03");
		ASSERT_TRUE(run("echo st-$?; jobs | grep -c . | sed s/^/left/")) << seen();
	}
	EXPECT_TRUE(shell->wait_for("st-130") && shell->wait_for("left0")) << seen();
	// In a pipeline it is a child already. More than the fifo and the pipe hold,
	// so /bin/cat has read: macOS can lose a SIGTSTP that finds a process in the
	// middle of its exec, and then only the first stage stops.
	const std::string all = parts[0] + parts[1] + parts[2];
	shell->type("cat p | /bin/cat >out\r");
	{
		const feeder feed{home.path() + "/p"};
		feed.write(all);
		ASSERT_TRUE(stopped("cat p | /bin/cat") && prompt()) << seen();
		shell->type("fg\r");
		ASSERT_TRUE(shell->wait_for("continued  cat p | /bin/cat")) << seen();
		feed.write(parts[1]);
	}
	ASSERT_TRUE(prompt()) << seen();
	EXPECT_EQ(contents("out"), all + parts[1]);
}

TEST_P(UiPtyStoppedReader, WhatIsLeftOfAConstructWaitsForFg) {
	ASSERT_TRUE(run("f() { cat p >>out; echo after-$((1 + 1)); }")) << seen();
	std::size_t round = 0;
	for (const char* line : {"f; echo dropped-$((1 + 1))",
	                         "{ cat p >>out; echo after-$((1 + 1)); }; echo dropped-$((1 + 1))",
	                         "for i in 1; do cat p >>out; echo after-$((1 + 1)); done; echo dropped-$((1 + 1))"}) {
		SCOPED_TRACE(line);
		++round;
		shell->type(std::string{line} + "\r");
		{
			const feeder feed{home.path() + "/p"};
			feed.write("one\n");
			ASSERT_TRUE(stopped("") && prompt()) << seen();
			EXPECT_EQ(shell->count_of("after-2"), round - 1) << seen();
			shell->type("fg\r");
			ASSERT_TRUE(shell->wait_for("continued", round)) << seen();
			feed.write("two\n");
		}
		ASSERT_TRUE(shell->wait_for("after-2", round) && prompt()) << seen();
	}
	EXPECT_EQ(shell->count_of("dropped-2"), 0u) << seen();
	EXPECT_EQ(contents("out"), "one\ntwo\none\ntwo\none\ntwo\n");
}

TEST_P(UiPtyStoppedReader, WhereItMayNotForkItReadsOn) {
	// A `$( )`, a hook, Lua, a trap on the key, and two outputs with a writer
	// that the shell waits for. The key was the line's, and the line is over.
	home.write_config("init.lua", "lesh.on('chpwd', function() if lesh.var.FROM_LUA then lesh.cmd('unset FROM_LUA; cat ~/p >~/out') end end)\n"
	                              "lesh.builtin('from_lua', function() lesh.cmd('cat p >out') end)\n");
	shell.reset();
	start();
	ASSERT_TRUE(run("cd; chpwd() { [[ -z $FROM_HOOK ]] || cat p >out; }")) << seen();
	for (const char* line : {"x=$(cat p); print -r -- $x >out", "FROM_HOOK=1; cd .; FROM_HOOK=", "from_lua",
	                         "trap '' TSTP; cat p >out; trap - TSTP",
	                         "cat p >out >two", "FROM_LUA=1; cd whole"}) {
		SCOPED_TRACE(line);
		const std::size_t keys = shell->count_of("^Z") + 1;
		shell->type(std::string{line} + "\r");
		{
			const feeder feed{home.path() + "/p"};
			feed.write("one\n");
			shell->type("\x1a");
			ASSERT_TRUE(shell->wait_for("^Z", keys)) << seen();
			feed.write("two\n");
		}
		ASSERT_TRUE(prompt()) << seen();
		EXPECT_EQ(contents("out"), "one\ntwo\n");
	}
	EXPECT_EQ(shell->count_of("suspended"), 0u) << seen();
	EXPECT_EQ(contents("two"), "one\ntwo\n");
}

// --- the last stage of a pipeline is the shell's (#523) ------------------------
//
// The stage before it owns the terminal, so a line typed here comes to it: that
// is how each case moves on. `gate` below is a file the shell's stage waits for.

// Says up-2, takes a line from the terminal and hands it down the pipe.
constexpr std::string_view kProducer =
	"/bin/sh -c 'echo up-$((1 + 1)) >&2; read q </dev/tty; echo $q'";
// The same, and Ctrl-C does nothing to it.
constexpr std::string_view kDeafProducer =
	"/bin/sh -c 'trap \"\" INT; echo up-$((1 + 1)) >&2; read q </dev/tty; echo $q'";

TEST_P(UiPtyJobs, TheLastStageKeepsWhatItSets) {
	ASSERT_TRUE(run("/bin/echo a | read x; echo \"one:$x:$?:$pipestatus:\"")) << seen();
	EXPECT_TRUE(shell->wait_for("one:a:0:0 0:")) << seen();
	ASSERT_TRUE(run("/bin/echo b | cat | { read y; z=1 }; echo \"two:$y$z:$pipestatus:\"")) << seen();
	EXPECT_TRUE(shell->wait_for("two:b1:0 0 0:")) << seen();
	ASSERT_TRUE(run("print -l 1 2 3 | while read l; do ((n += l)); done; echo three:$n:")) << seen();
	EXPECT_TRUE(shell->wait_for("three:6:")) << seen();
	ASSERT_TRUE(run("(exit 3) | v=1; echo \"four:$?:$v:$pipestatus:\"")) << seen();
	EXPECT_TRUE(shell->wait_for("four:3:1:3:")) << seen();
	ASSERT_TRUE(run("setopt pipefail; (exit 4) | { w=1 }; echo \"five:$?:$w:\"; unsetopt pipefail"))
		<< seen();
	EXPECT_TRUE(shell->wait_for("five:4:1:")) << seen();
	ASSERT_TRUE(run("! /bin/echo c | read x; echo \"six:$?:$x:\"")) << seen();
	EXPECT_TRUE(shell->wait_for("six:1:c:")) << seen();
	// A producer that is a function, and a `return` and a `break` of the stage.
	ASSERT_TRUE(run("f() { echo p; /bin/echo q }; f | while read l; do r=$r$l; done; echo seven:$r:"))
		<< seen();
	EXPECT_TRUE(shell->wait_for("seven:pq:")) << seen();
	ASSERT_TRUE(run("g() { /bin/echo a | return 7; echo wr$((1 + 1))ong }; g; echo eight:$?:")) << seen();
	EXPECT_TRUE(shell->wait_for("eight:7:")) << seen();
	ASSERT_TRUE(run("for i in 1 2 3; do /bin/echo a | break; done; echo nine:$i:")) << seen();
	EXPECT_TRUE(shell->wait_for("nine:1:")) << seen();
	ASSERT_TRUE(run("/bin/echo a | cd /; echo ten:$PWD:")) << seen();
	EXPECT_TRUE(shell->wait_for("ten:/:")) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
}

TEST_P(UiPtyJobs, TheLastStageTakesWordsThatLookLikeCode) {
	ASSERT_TRUE(run("print -l a b | while read l; do arr+=($l); done; echo one:$#arr:")) << seen();
	EXPECT_TRUE(shell->wait_for("one:2:")) << seen();
	ASSERT_TRUE(run("print -l 1 2 | while read n; do (( s += (n*(n+1)) )); t=$(( (n+1)*(n+2) )); done; "
	                "echo two:$s:$t:")) << seen();
	EXPECT_TRUE(shell->wait_for("two:8:12:")) << seen();
	ASSERT_TRUE(run("echo a.txt | { read x; case $x in (*.txt|e*) y=\"see (e) it's\"; esac }; echo three:$y:"))
		<< seen();
	EXPECT_TRUE(shell->wait_for("three:see (e) it's:")) << seen();
	// And these do hold code.
	ASSERT_TRUE(run("x=0; : >~/f1; echo a | { read x; y=(~/f*(e:true:)) }; echo four:$x:$#y:")) << seen();
	EXPECT_TRUE(shell->wait_for("four:a:1:")) << seen();
	ASSERT_TRUE(run("setopt promptsubst; echo a | { read x; y=$(print -P '$(/bin/echo $x)') }; echo five:$y:")) << seen();
	EXPECT_TRUE(shell->wait_for("five:a:")) << seen();
}

TEST_P(UiPtyJobs, TheLastStageRunsFunctionsAndShellCode) {
	// A function named as a program, an autoloaded one, an alias, `eval`, `.`, a hook.
	ASSERT_TRUE(run("cat() { read x; y=fun }; /bin/echo a | cat; echo one:$x:$y:; unset -f cat")) << seen();
	EXPECT_TRUE(shell->wait_for("one:a:fun:")) << seen();
	ASSERT_TRUE(run("mkdir ~/fn; echo 'read x; y=auto' >~/fn/af; fpath=(~/fn); autoload af; /bin/echo b | af; "
	                "echo two:$x:$y:")) << seen();
	EXPECT_TRUE(shell->wait_for("two:b:auto:")) << seen();
	ASSERT_TRUE(run("alias rd='read x'")) << seen();
	ASSERT_TRUE(run("/bin/echo c | rd; echo three:$x:")) << seen();
	EXPECT_TRUE(shell->wait_for("three:c:")) << seen();
	ASSERT_TRUE(run("echo 'read y' >~/code; /bin/echo d | eval 'read x'; /bin/echo e | . ~/code; echo four:$x$y:"))
		<< seen();
	EXPECT_TRUE(shell->wait_for("four:de:")) << seen();
	ASSERT_TRUE(run("chpwd() { z=$(/bin/echo hook) }; /bin/echo f | { read x; cd / }; unset -f chpwd; echo five:$x$z:"))
		<< seen();
	EXPECT_TRUE(shell->wait_for("five:fhook:")) << seen();
	// `exit` in a function is the shell's. A job it starts is, too.
	ASSERT_TRUE(run("/bin/echo g | { read x; /bin/sleep 0.2 & wait; z=waited }; echo six:$x:$z:")) << seen();
	EXPECT_TRUE(shell->wait_for("six:g:waited:")) << seen();
	ASSERT_TRUE(run("ff() { sleep 1000 & wait; echo wr$((1 + 1))ong }")) << seen();
	shell->type("/bin/sh -c 'echo up-$((1 + 1)); exec sleep 1000' | { read x; echo $x; ff }\r");
	ASSERT_TRUE(shell->wait_until_up() && shell->wait_until_running("sleep", 2)) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo \"st:$?:\"")) << seen();
	EXPECT_TRUE(shell->wait_for("st:130:")) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	// `exec` has the terminal.
	ASSERT_TRUE(run("gg() { read x; exec /bin/sh -c 'echo ex-$((1 + 1)); read q </dev/tty; echo q:$q:' }")) << seen();
	shell->type("/bin/sh -c 'echo h; exec sleep 1000' | gg\r");
	ASSERT_TRUE(shell->wait_for("ex-2")) << seen();
	shell->type("l\r");
	EXPECT_TRUE(shell->wait_for("q:l:")) << seen();
}

// In a last stage behind /bin/echo: what comes after it runs once the producer is over
// and the shell has the terminal back. A key typed while the producer ends is lost (see
// last_stage.cpp). NO TEST COVERS THAT; those with kOver only keep out of it.
constexpr const char* kOver = "read x; read none; ";

TEST_P(UiPtyJobs, LeshnicisBuiltinsInTheLastStage) {
	ASSERT_TRUE(run("set -o leshnici; mkfifo ~/fifo; echo a >~/ff")) << seen();
	ASSERT_TRUE(run("print -l ff ff | while read f; do x=$x$(head -1 ~/$f); head -1 ~/$f; done; echo one:$x:")) << seen();
	EXPECT_TRUE(shell->wait_for("one:aa:")) << seen();
	// Reading the pipe, and waiting for a file, with the producer alive and over (kOver).
	for (const std::string producer : {"sleep 1000", "/bin/echo a"}) {
		for (const std::string stage : {"cat", "cat ~/fifo", "tail -f ~/ff"}) {
			if (producer != "sleep 1000" && stage == "cat")
				continue;
			const std::string line =
				producer + " | { " + (producer == "sleep 1000" ? "" : kOver) + "echo up-$((1 + 1)); " +
				stage + "; echo wr$((1 + 1))ong }; echo wr$((1 + 1))ong\r";
			std::size_t up = shell->count_of("up-2") + 1;
			const std::size_t ended = shell->count_of("st:130:") + 1;
			shell->type(line);
			// Darwin drops a stop signal for a process that is in the middle of an exec.
			const auto runs = [&] { return producer != "sleep 1000" || shell->wait_until_running("sleep"); };
			ASSERT_TRUE(shell->wait_until_up(up) && runs()) << line << seen();
			shell->type("\x03");
			ASSERT_TRUE(run("echo \"st:$?:\"")) << line << seen();
			ASSERT_TRUE(shell->wait_for("st:130:", ended)) << line << seen();
			const std::size_t stopped = shell->count_of("lesh: suspended") + 1;
			shell->type(line);
			ASSERT_TRUE(shell->wait_until_up(up + 1) && runs()) << line << seen();
			shell->type("\x1a");
			ASSERT_TRUE(shell->wait_for("lesh: suspended", stopped) && prompt()) << line << seen();
			shell->type("fg\r");
			ASSERT_TRUE(shell->wait_until_none_stopped()) << line << seen();
			shell->type("\x03");
			ASSERT_TRUE(run("echo \"left:$(jobs | wc -l | tr -d ' '):\"")) << line << seen();
			ASSERT_TRUE(shell->wait_for("left:0:", up / 2 + 1)) << line << seen();
		}
	}
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
}

TEST_P(UiPtyJobs, WhatTheLastStageReadsAndWritesByTheWay) {
	ASSERT_TRUE(run("/bin/echo a | read x </dev/null; echo one:$x:")) << seen();
	EXPECT_TRUE(shell->wait_for("one:a:")) << seen();
	ASSERT_TRUE(run("x=; /bin/echo a | while read l; do x=$x$l; done <<<b; echo two:$x:")) << seen();
	EXPECT_TRUE(shell->wait_for("two:ab:")) << seen();
	ASSERT_TRUE(run("/bin/echo a | { read x; print $x >~/m1 >~/m2; /bin/echo $x >~/m3 >~/m4; "
	                "y=$(cat ~/m[1-4] | tr -d '\n') }; echo three:$x:$y:")) << seen();
	EXPECT_TRUE(shell->wait_for("three:a:aaaa:")) << seen();
	ASSERT_TRUE(run("/bin/echo a | { read x; read y < <(/bin/echo b); read z < =(/bin/echo c) }; echo four:$x$y$z:"))
		<< seen();
	EXPECT_TRUE(shell->wait_for("four:abc:")) << seen();
	ASSERT_TRUE(run("x=; /bin/echo a | { read x; echo $x > >(cat >~/o); y=$(<~/o) }; echo five:$x$y:")) << seen();
	EXPECT_TRUE(shell->wait_for("five:aa:")) << seen();
}

TEST_P(UiPtyJobs, ACommandSubstitutionReadsThePipeBehindAProducerOnTheTerminal) {
	// The producer keeps the terminal, and what the stage starts for a `$( )` never
	// takes it: in the stage's words, in a glob's code, in a trap.
	ASSERT_TRUE(run(": >~/f1; g='~/f1(e:gg:)'; gg() { v=$(/usr/bin/head -1) }; "
	                "trap 'v=$(/usr/bin/head -1); /bin/sh -c '\\''echo sec-$((1 + 1)) >&2; exec head -1'\\'' >~/w' USR1")) << seen();
	for (const std::string stage : {"v=$(/usr/bin/head -1)", "v=$(z=1; /usr/bin/head -1)",
	                                "v=$(/usr/bin/head -1 | /bin/cat)", ": ${~g}",
	                                "/bin/kill -USR1 $$; w=$(<~/w)"}) {
		const std::size_t up = shell->count_of("up-2") + 1;
		shell->type("w=; /bin/sh -c 'echo a; echo up-$((1 + 1)) >&2; exec cat' | { read x; " + stage +
		            " }; echo \"got:$x:$v:$w:\"\r");
		ASSERT_TRUE(shell->wait_until_up(up)) << stage << seen();
		shell->type("one\r");
		const bool trap = stage.find("USR1") != std::string::npos;
		if (trap) {
			ASSERT_TRUE(shell->wait_for("sec-2")) << seen();
			shell->type("two\r");
		}
		shell->type("\x04");
		ASSERT_TRUE(trap ? shell->wait_for("got:a:one:two:") : shell->wait_for("got:a:one::", up)) << stage << seen();
		ASSERT_TRUE(prompt()) << stage << seen();
	}
}

TEST_P(UiPtyJobs, KeysInACommandSubstitutionOfTheLastStage) {
	for (const std::string& producer : {std::string{"/bin/echo a"},
	                                    std::string{"/bin/sh -c 'echo a; exec sleep 1000'"}}) {
		for (const std::string body : {"/bin/sh -c 'echo up-$((1 + 1)) >&2; read q </dev/tty; echo $q'",
		                               "z=1; /bin/sh -c 'echo up-$((1 + 1)) >&2; read q </dev/tty; echo $q'",
		                               "/bin/sh -c 'echo up-$((1 + 1)) >&2; read q </dev/tty; echo $q' | /bin/cat"}) {
			const std::string line = producer + " | { read x; y=$(" + body + "); echo in-$y-; }; echo wr$((1 + 1))ong\r";
			std::size_t up = shell->count_of("up-2") + 1;
			const std::size_t over = shell->count_of("st:130:") + 1;
			shell->type(line);
			ASSERT_TRUE(shell->wait_until_up(up)) << body << seen();
			shell->type("\x03");
			ASSERT_TRUE(run("echo \"st:$?:\"")) << body << seen();
			ASSERT_TRUE(shell->wait_for("st:130:", over)) << body << seen();
		}
	}
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	EXPECT_EQ(shell->count_of("in--"), 0u) << seen();
	// A Ctrl-Z stops nothing there, as at a prompt, and the stage once it is over.
	shell->type("/bin/sh -c 'echo a; exec sleep 1000' | { read x; y=$(/bin/sh -c 'echo up-$((1 + 1)) >&2; "
	            "read q </dev/tty; echo $q'); echo in-$y-; }; echo wr$((1 + 1))ong\r");
	ASSERT_TRUE(shell->wait_until_up(shell->count_of("up-2") + 1)) << seen();
	shell->type("\x1a");
	ASSERT_TRUE(shell->wait_for("^Z")) << seen();
	shell->type("l\r");
	ASSERT_TRUE(shell->wait_for("lesh: suspended") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	EXPECT_TRUE(shell->wait_for("in-l-")) << seen();
	shell->type("fg\r");
	// A Ctrl-C before `fg` is read takes the rest of the word with it.
	ASSERT_TRUE(shell->wait_until_continued()) << seen();
	shell->type("\x03");
	EXPECT_TRUE(prompt()) << seen();
}

TEST_P(UiPtyJobs, ACommandSubstitutionThatIsNotInTheTextReadsTheTerminal) {
	// A glob with code in a value. The body reads the terminal, and hears its keys.
	ASSERT_TRUE(run(": >~/f1; g='~/f1(e:gg:)'; gg() { v=$(/bin/sh -c 'echo up-$((1 + 1)) >&2; read q </dev/tty; "
	                "echo $q') }")) << seen();
	std::size_t up = 0;
	for (const std::string& producer : {std::string{"/bin/echo a"}, std::string{"/bin/sh -c 'echo a; read q </dev/tty; echo $q'"}}) {
		// The producer that reads it too gets the other line.
		const std::string line = producer + " | { read x; : ${~g}; read z }; echo got:$x:$v:$z:\r";
		shell->type(line);
		ASSERT_TRUE(shell->wait_until_up(++up)) << seen();
		shell->type("l\r");
		if (up == 3)
			shell->type("m\r");
		ASSERT_TRUE(shell->wait_for("got:a:", up / 2 + 1) && prompt()) << seen();
		EXPECT_EQ(shell->count_of("got:a:l::") + shell->count_of("got:a:l:m:") + shell->count_of("got:a:m:l:"),
		          up / 2 + 1)
			<< seen();
		shell->type(line);
		ASSERT_TRUE(shell->wait_until_up(++up)) << seen();
		shell->type("\x03");
		ASSERT_TRUE(run("echo \"st:$?:\"")) << seen();
		EXPECT_TRUE(shell->wait_for("st:130:", up / 2)) << seen();
	}
}

TEST_P(UiPtyJobs, AProgramStopsWithItsProducersAndGivesThePromptBack) {
	ASSERT_TRUE(run(": >~/f1; g='~/f1(e:gg:)'; gg() { /bin/sh -c 'echo up-$((1 + 1)) >&2; read q </dev/tty; "
	                "echo p:$q:'; true }")) << seen();
	shell->type("/bin/sh -c 'echo a; exec sleep 1000' | { read x; : ${~g}; echo rest-$((1 + 1)) }; echo wr$((1 + 1))ong\r");
	ASSERT_TRUE(shell->wait_until_up() && shell->wait_until_running("sleep")) << seen();
	shell->type("\x1a");
	// One job, and what is left of the stage waits for the program alone.
	ASSERT_TRUE(shell->wait_for("lesh: suspended") && run("echo st:$?:")) << seen();
	EXPECT_TRUE(shell->wait_for("st:" + std::to_string(128 + SIGTSTP) + ":")) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued")) << seen();
	shell->type("l\r");
	EXPECT_TRUE(shell->wait_for("p:l:") && shell->wait_for("rest-2")) << seen();
	shell->type("\x03");
	EXPECT_TRUE(run("echo left:$(jobs | wc -l | tr -d ' '):")) << seen();
	EXPECT_TRUE(shell->wait_for("left:0:")) << seen();
}

TEST_P(UiPtyJobs, AProgramOfTheLastStageIsInTheProducersJob) {
	// Its group is theirs, and what the stage set after it stays.
	ASSERT_TRUE(run("/bin/sh -c 'echo $$; echo b; exec sleep 0.2' | { read p; "
	                "/bin/sh -c 'ps -o pgid= -p $$ >~/group'; read y; ( z=1 ); /usr/bin/false }; st=$?; "
	                "read g <~/group; echo \"one:$((g == p)):$y$z:$st:\"")) << seen();
	EXPECT_TRUE(shell->wait_for("one:1:b:1:")) << seen();
	// The producer reads the terminal again while a program runs, and so does one.
	shell->type("/bin/sh -c 'while read q; do echo $q; [ $q = 3 ] && exit; done </dev/tty' | "
	            "while read l; do /bin/sh -c 'echo got-$0' $l; done; echo two:$l:\r");
	for (const std::string line : {"1", "2", "3"}) {
		shell->type(line + "\r");
		ASSERT_TRUE(shell->wait_for("got-" + line)) << seen();
	}
	ASSERT_TRUE(shell->wait_for("two::") && prompt()) << seen();
	shell->type("/bin/sh -c 'echo a; while [ ! -e ~/gate ]; do sleep 0.02; done' | { read x; " +
	            std::string{kProducer} + "; ( " + std::string{kProducer} + " ); : >~/gate }; echo three:$x:\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("k\r");
	ASSERT_TRUE(shell->wait_until_up(2)) << seen();
	shell->type("l\r");
	EXPECT_TRUE(shell->wait_for("three:a:") && prompt()) << seen();
}

TEST_P(UiPtyJobs, AKeyComesOnceToAProgramOfTheLastStage) {
	// Up, it has the key from the terminal, and the shell sends it no second one when
	// the producer dies.
	shell->type("/bin/sh -c 'echo a; exec sleep 1000' | { read x; /bin/sh -c 'trap \"echo int >>~/ints\" INT; "
	            "sleep 0.3; echo up-$((1 + 1)); while [ ! -s ~/ints ]; do sleep 0.02; done; sleep 0.2; "
	            "sleep 0.1'; echo wr$((1 + 1))ong }; echo wr$((1 + 1))ong\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo st:$?:$(wc -l <~/ints | tr -d ' '):")) << seen();
	EXPECT_TRUE(shell->wait_for("st:130:1:")) << seen();
	// Typed before there is a program - the shell is about to start it, and waits
	// for its last word - it is the program's too.
	const std::string fifo = home.path() + "/fifo";
	for (const std::string key : {"\x03", "\x1a"}) {
		(void)::unlink(fifo.c_str());
		ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
		const std::size_t up = shell->count_of("up-2") + 1;
		shell->type("/bin/sh -c 'echo a; echo up-$((1 + 1)) >&2; exec sleep 1000' | { read x; "
		            "/bin/sh -c 'sleep 0.3; echo ran-$0' $(<~/fifo); echo wr$((1 + 1))ong }; echo wr$((1 + 1))ong\r");
		ASSERT_TRUE(shell->wait_until_up(up) && shell->wait_until_running("sleep")) << seen();
		shell->type(key);
		ASSERT_TRUE(shell->wait_for(key == "\x03" ? "^C" : "^Z", key == "\x03" ? 2 : 1)) << seen();
		shell->drain_for(std::chrono::milliseconds{50});
		const int go = ::open(fifo.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
		ASSERT_EQ(::write(go, "w", 1), 1);
		shell->drain_for(std::chrono::milliseconds{200});
		(void)::close(go);
		ASSERT_TRUE(run("echo \"at:$?:\"")) << seen();
		EXPECT_TRUE(shell->wait_for(key == "\x03" ? "at:130:" : "at:" + std::to_string(128 + SIGTSTP) + ":"))
			<< seen();
		EXPECT_EQ(shell->count_of("ran-w"), 0u) << seen();
	}
	shell->type("fg\r");
	EXPECT_TRUE(shell->wait_for("ran-w")) << seen();
	shell->type("\x03");
	EXPECT_TRUE(prompt()) << seen();
}

TEST_P(UiPtyJobs, AProgramAndAFullPipeStopTwice) {
	// The producer cannot write until the rest reads, and the rest waits for the
	// program alone.
	shell->type("/usr/bin/seq 1 40000 | { read x; /bin/sh -c 'echo up-$((1 + 1)); read q </dev/tty; echo p:$q:'; "
	            "while read y; do z=$y; done; echo end:$x:$z: }; echo wr$((1 + 1))ong\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	for (std::size_t times = 1; times <= 2; ++times) {
		shell->type("\x1a");
		ASSERT_TRUE(shell->wait_for("lesh: suspended  /usr/bin/seq", times) && prompt()) << seen();
		shell->type("fg\r");
		ASSERT_TRUE(shell->wait_for("[1]  + continued", times) && shell->wait_until_none_stopped()) << seen();
	}
	shell->type("l\r");
	EXPECT_TRUE(shell->wait_for("p:l:") && shell->wait_for("end:1:40000:") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	// One that stops itself takes the producer with it.
	shell->type("/bin/sh -c 'echo a; exec sleep 1000' | { read x; /bin/sh -c 'kill -STOP $$; echo on-$((1 + 1))' }\r");
	ASSERT_TRUE(shell->wait_for("suspended (signal)") && prompt()) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("on-2")) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo left:$(jobs | wc -l | tr -d ' '):")) << seen();
	EXPECT_TRUE(shell->wait_for("left:0:")) << seen();
}

TEST_P(UiPtyJobs, ControlZInAHooksLastStageAfterItsProducers) {
	// No line is open there, and the shell itself has the terminal.
	// The stage says in-2 once the shell has it back.
	ASSERT_TRUE(run("precmd() { [[ -n $go ]] || return; go=; /bin/echo h | { read h; read none; echo in-$((1 + 1)); "
	                "while [[ ! -e ~/gate ]]; do :; done; echo end:$h: } }")) << seen();
	shell->type("go=1\r");
	ASSERT_TRUE(shell->wait_for("in-2")) << seen();
	shell->type("\x1a");
	ASSERT_TRUE(shell->wait_for("lesh: suspended") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("end:h:"), 0u) << seen();
	ASSERT_TRUE(run(": >~/gate")) << seen();
	shell->type("fg\r");
	EXPECT_TRUE(shell->wait_for("end:h:") && prompt()) << seen();
}

TEST_P(UiPtyJobs, TheLastStageThatStaysAProcess) {
	// `exec cmd` as the whole stage, unlike zsh: nobody means to close the terminal
	// with a pipeline.
	ASSERT_TRUE(run("/bin/echo a | exec cat; echo one-$((1 + 1))")) << seen();
	EXPECT_TRUE(shell->wait_for("one-2")) << seen();
	ASSERT_TRUE(run("x=0; /bin/echo a | (read x); echo two:$x:")) << seen();
	EXPECT_TRUE(shell->wait_for("two:0:")) << seen();
	ASSERT_TRUE(run("/bin/echo a | read x &")) << seen();
	ASSERT_TRUE(run("wait; echo three:$x:")) << seen();
	EXPECT_TRUE(shell->wait_for("three:0:")) << seen();
	// With redirections alone `exec` is the shell's.
	ASSERT_TRUE(run("/bin/echo a | exec 7>~/there; echo four >&7; exec 7>&-; echo $(<~/there)-4")) << seen();
	EXPECT_TRUE(shell->wait_for("four-4")) << seen();
	for (const char* preset : {"bash", "sh"}) {
		start(preset);
		ASSERT_TRUE(run("x=0; echo a | read x; echo five:$x:")) << preset << seen();
		EXPECT_TRUE(shell->wait_for("five:0:")) << preset << seen();
	}
}

TEST_P(UiPtyJobs, ControlCEndsTheShellsLastStageAndTheLine) {
	for (const std::string& stage : {"read x", "{ read x; z=1 }", "while read x; do z=1; done",
	                                "{ y=kept; while :; do :; done }"}) {
		const std::size_t up = shell->count_of("up-2") + 1;
		shell->type(std::string{kProducer} + " | cat | " + stage + "; echo wr$((1 + 1))ong\r");
		ASSERT_TRUE(shell->wait_until_up(up)) << stage << seen();
		shell->type("\x03");
		ASSERT_TRUE(run("echo \"st:$?:$pipestatus:\"")) << stage << seen();
		ASSERT_TRUE(shell->wait_for("st:130:130 130 130:", up)) << stage << seen();
	}
	ASSERT_TRUE(run("echo \"end:$z:$y:\"")) << seen();
	EXPECT_TRUE(shell->wait_for("end::kept:")) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	// The producer is over, and the terminal the shell's.
	shell->type(std::string{"/bin/echo a | { "} + kOver + "echo in-$((1 + 1)); while :; do :; done }\r");
	ASSERT_TRUE(shell->wait_for("in-2")) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo over:$?:")) << seen();
	EXPECT_TRUE(shell->wait_for("over:130:")) << seen();
}

TEST_P(UiPtyJobs, AProducerThatTakesControlCLeavesItsLastLines) {
	// ping, which prints its sums and leaves with 0.
	shell->type("/bin/sh -c 'trap \"echo sums; exit 0\" INT; echo up-$((1 + 1)) >&2; "
	            "while :; do sleep 0.05; done' | while read l; do last=$l; done; echo got:$last:\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("\x03");
	EXPECT_TRUE(shell->wait_for("got:sums:")) << seen();
	EXPECT_TRUE(prompt()) << seen();
}

TEST_P(UiPtyJobs, ControlZStopsWhereTheProducerIsDeafToControlC) {
	// The Ctrl-C comes to nobody who says so; the Ctrl-Z gives the prompt back.
	for (const std::string& stage : {"{ while [[ ! -e ~/gate ]]; do :; done; read x; echo in:$x: }",
	                                "while read x; do echo in:$x:; done"}) {
		const std::size_t up = shell->count_of("up-2") + 1;
		shell->type(std::string{kDeafProducer} + " | " + stage + "\r");
		ASSERT_TRUE(shell->wait_until_up(up)) << seen();
		shell->type("\x03\x1a");
		ASSERT_TRUE(shell->wait_for("lesh: suspended", up) && prompt()) << seen();
		ASSERT_TRUE(run(": >~/gate; echo st-$?")) << seen();
		shell->type("fg\r");
		ASSERT_TRUE(shell->wait_for("[1]  + continued", up)) << seen();
		shell->type("late\r");
		ASSERT_TRUE(shell->wait_for("in:late:", up) && prompt()) << seen();
		ASSERT_TRUE(run("/bin/rm ~/gate")) << seen();
	}
}

TEST_P(UiPtyJobs, AStoppedLastStageGoesOnWithFgAndStopsAgain) {
	shell->type(std::string{kProducer} + " | { read x; echo in:$x:; read y; echo end:$x:$y: }; echo wr$((1 + 1))ong\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("\x1a");
	ASSERT_TRUE(shell->wait_for("lesh: suspended") && run("echo st:$?:$x:")) << seen();
	EXPECT_TRUE(shell->wait_for("st:" + std::to_string(128 + SIGTSTP) + "::")) << seen();
	ASSERT_TRUE(run("jobs -l | grep -c suspended | sed s/^/stages/")) << seen();
	EXPECT_TRUE(shell->wait_for("stages2")) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued") && shell->wait_until_none_stopped()) << seen();
	shell->type("\x1a");
	ASSERT_TRUE(shell->wait_for("lesh: suspended", 2) && prompt()) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued", 2)) << seen();
	shell->type("late\r");
	ASSERT_TRUE(shell->wait_for("in:late:") && shell->wait_for("end:late::") && prompt()) << seen();
	ASSERT_TRUE(run("jobs | grep -c . | sed s/^/left/")) << seen();
	EXPECT_TRUE(shell->wait_for("left0")) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
}

TEST_P(UiPtyJobs, AComputingLastStageStops) {
	// The producer over, and alive: what was set before the key stays.
	for (const std::string& producer : {std::string{"/bin/echo q"}, std::string{kProducer}}) {
		const std::size_t in = shell->count_of("in-2") + 1;
		shell->type(producer + " | { " + (in == 1 ? kOver : "") +
		            "v=$((v + 1)); echo in-$((1 + 1)); while [[ ! -e ~/gate ]]; do :; done; " +
		            (in == 1 ? "" : "read x; ") + "echo end:$v:$x: }\r");
		ASSERT_TRUE(shell->wait_for("in-2", in)) << seen();
		if (in == 2)
			ASSERT_TRUE(shell->wait_until_up()) << seen();
		shell->type("\x1a");
		ASSERT_TRUE(shell->wait_for("lesh: suspended", in) && run("echo v:$v:; : >~/gate")) << seen();
		EXPECT_TRUE(shell->wait_for("v:" + std::to_string(in) + ":")) << seen();
		shell->type("fg\r");
		// The first producer may be over: then it has a row of its own.
		ASSERT_TRUE(shell->wait_for("continued  ", in)) << seen();
		EXPECT_EQ(shell->count_of("exit 127"), 0u) << seen();
		if (in == 2)
			shell->type("q\r");
		ASSERT_TRUE(shell->wait_for("end:" + std::to_string(in) + ":q:") && prompt()) << seen();
		ASSERT_TRUE(run("/bin/rm ~/gate")) << seen();
	}
}

TEST_P(UiPtyJobs, TheRestOfALoopWaitsForItsStoppedLastStage) {
	shell->type("for i in 1 2; do " + std::string{kProducer} + " | read x; echo got:$i:$x:; done\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("\x1a");
	ASSERT_TRUE(shell->wait_for("lesh: suspended") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("got:1:"), 0u) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued")) << seen();
	shell->type("one\r");
	ASSERT_TRUE(shell->wait_for("got:1:one:") && shell->wait_until_up(2)) << seen();
	shell->type("two\r");
	EXPECT_TRUE(shell->wait_for("got:2:two:") && prompt()) << seen();
}

TEST_P(UiPtyJobs, TheLastStageReadsTheTerminalBesideALiveProducer) {
	// What is typed is the read's, and no command: in zsh it is run.
	shell->type("/bin/sh -c 'echo a; while [ ! -e ~/gate ]; do sleep 0.02; done' | "
	            "{ read x; echo in-$((1 + 1)); read y </dev/tty; read -k k </dev/tty; : >~/gate }; "
	            "echo \"got:$x:$y:$k:\"\r");
	ASSERT_TRUE(shell->wait_for("in-2")) << seen();
	shell->type("echo wr$((1 + 1))ong\r");
	shell->type("k");
	ASSERT_TRUE(shell->wait_for("got:a:echo wr$((1 + 1))ong:k:")) << seen();
	EXPECT_TRUE(prompt()) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	// The producer wants it as well, and has it when the shell has read.
	shell->type(std::string{kProducer} + " | { echo in-$((1 + 1)); read y </dev/tty; read x; }; echo two:$x$y:\r");
	ASSERT_TRUE(shell->wait_until_up() && shell->wait_for("in-2", 2)) << seen();
	shell->type("l\r");
	shell->type("l\r");
	EXPECT_TRUE(shell->wait_for("two:ll:") && prompt()) << seen();
}

TEST_P(UiPtyJobs, VaredAsTheLastStage) {
	shell->type("v=ab; /bin/echo q | vared -p 'edit>' v; echo got:$v:\r");
	ASSERT_TRUE(shell->wait_for("edit>", 2)) << seen();
	shell->type("c\r");
	EXPECT_TRUE(shell->wait_for("got:abc:") && prompt()) << seen();
}

TEST_P(UiPtyJobs, TrapsDuringTheLastStage) {
	// Each trap has a pipeline of its own, inside the one it came in.
	ASSERT_TRUE(run("trap '/bin/echo i | read t; echo int:$t:' INT")) << seen();
	shell->type(std::string{kProducer} + " | { read x; z=1 }; echo after:$z:\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("\x03");
	EXPECT_TRUE(shell->wait_for("int:i:") && shell->wait_for("after:1:") && prompt()) << seen();
	ASSERT_TRUE(run("trap - INT; TRAPINT() { echo fn-$((1 + 1)); return 1 }")) << seen();
	shell->type(std::string{kProducer} + " | { read x; z=1 }; echo wr$((1 + 1))ong\r");
	ASSERT_TRUE(shell->wait_until_up(2)) << seen();
	shell->type("\x03");
	ASSERT_TRUE(shell->wait_for("fn-2") && run("echo st:$?:")) << seen();
	EXPECT_TRUE(shell->wait_for("st:130:")) << seen();
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
	ASSERT_TRUE(run("unfunction TRAPINT; trap '/bin/echo c | read t; echo chld:$t:' CHLD")) << seen();
	shell->type("sleep 0.2 & " + std::string{kProducer} + " | { read x; z=2 }; echo last:$x:$z:\r");
	ASSERT_TRUE(shell->wait_until_up(3)) << seen();
	ASSERT_TRUE(shell->wait_for("chld:c:")) << seen();
	shell->type("b\r");
	EXPECT_TRUE(shell->wait_for("last:b:2:")) << seen();
	EXPECT_TRUE(run("trap - CHLD")) << seen();
}

TEST_P(UiPtyJobs, ATrapOnChldDoesNotHearOfTheLastStage) {
	// Its producers and programs are the job in the foreground (#531). zsh runs the
	// trap once when the stage has waited for a program.
	ASSERT_TRUE(run("n=0; trap 'echo heard; ((++n))' CHLD")) << seen();
	ASSERT_TRUE(run("/bin/sh -c 'echo a; exec sleep 0.4' | { read x; /usr/bin/true; y=$(/bin/echo b); /bin/echo c | "
	                "/bin/cat | read z; (/usr/bin/true); /bin/sleep 0.6; /usr/bin/true }; echo one:$x$y$z:$n:")) << seen();
	EXPECT_TRUE(shell->wait_for("one:abc:0:")) << seen();
	ASSERT_TRUE(run("trap - CHLD; /bin/sh -c 'echo a; exec sleep 0.2' | { trap 'echo heard; ((++n))' CHLD; read x; "
	                "/bin/sleep 0.4 }; echo two:$x:$n:")) << seen();
	EXPECT_TRUE(shell->wait_for("two:a:0:")) << seen();
	// Of a `&` in it once, as anywhere. One that ends while the trap waits for a
	// program is dropped, whether that joined producers or not.
	ASSERT_TRUE(run("/bin/sh -c 'echo a; exec sleep 0.8' | { read x; /bin/sleep 0.2 & /bin/sleep 0.5 }; echo three:$x:$n:"))
		<< seen();
	EXPECT_TRUE(shell->wait_for("three:a:1:")) << seen();
	ASSERT_TRUE(run("trap '((++n)); : >~/in; /bin/sh -c \"until [ -e ~/out ]; do sleep 0.02; done\"' CHLD")) << seen();
	const std::string second = "/bin/sh -c 'until [ -e ~/in ]; do sleep 0.02; done; (sleep 0.3; : >~/out) &' & ";
	for (const std::string producer : {"/bin/sh -c 'echo a; until [ -e ~/gate ]; do sleep 0.02; done'", "/bin/echo a"}) {
		ASSERT_TRUE(run("n=0; rm -f ~/in ~/out ~/gate")) << seen();
		ASSERT_TRUE(run(second + "/bin/sleep 0.1 & " + producer +
		                " | { read x; repeat 5 /bin/sleep 0.05; : >~/gate }; echo four:$x:$n:")) << seen();
		EXPECT_TRUE(shell->wait_for("four:a:1:", producer == "/bin/echo a" ? 2 : 1)) << seen();
	}
	EXPECT_TRUE(run("trap - CHLD")) << seen();
}

TEST_P(UiPtyJobs, AProducerReadsTheTerminalWhileATrapRunsAPipeline) {
	// The trap's pipeline is in the producers' group, and waits until one has read.
	ASSERT_TRUE(run("trap '[[ ! -s ~/pid || -e ~/on ]] || { /bin/sh -c \": >~/on; echo up-\\$((1 + 1)) >&2; "
	                "until [ -e ~/read ]; do sleep 0.02; done; echo c\" | read t; echo chld:$t: }' CHLD"))
		<< seen();
	shell->type("/bin/sh -c 'until [ -s ~/pid ]; do sleep 0.02; done' & /bin/sh -c 'echo $$ >~/pid; "
	            "until [ -e ~/on ]; do sleep 0.02; done; read q </dev/tty; : >~/read; echo $q' | read x; "
	            "echo last:$x:\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("b\r");
	ASSERT_TRUE(shell->wait_for("chld:c:")) << seen();
	EXPECT_TRUE(shell->wait_for("last:b:")) << seen();
	EXPECT_TRUE(run("trap - CHLD")) << seen();
}

TEST_P(UiPtyJobs, APipelineInTheLastStage) {
	ASSERT_TRUE(run("print -l a b | while read l; do echo $l | read y; echo $l | cat | read z; v=$v$y$z; done; "
	                "echo one:$v:")) << seen();
	EXPECT_TRUE(shell->wait_for("one:aabb:")) << seen();
	// Its processes are in the producers' group, and one of them reads the terminal.
	shell->type("/bin/sh -c 'echo $$; while [ ! -e ~/gate ]; do sleep 0.02; done' | { read p; " +
	            std::string{kProducer} + " | cat | read y; /bin/sh -c 'ps -o pgid= -p $$' | cat | read g; "
	            ": >~/gate }; echo \"two:$y:$((g == p)):\"\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("k\r");
	EXPECT_TRUE(shell->wait_for("two:k:1:") && prompt()) << seen();
	// Ctrl-C and Ctrl-Z reach all of them, with the outer producer alive and over.
	std::size_t turn = 0;
	for (const std::string outer : {"/bin/echo a", "/bin/sh -c 'echo a; exec sleep 1000'"}) {
		++turn;
		const std::size_t up = shell->count_of("up-2") + 1;
		const std::string line = outer + " | while read x; do echo q | { read w; /bin/cat </dev/null; " +
		                         std::string{kProducer} + " | read y }; echo in:$x:$y:; done; echo wr$((1 + 1))ong\r";
		shell->type(line);
		ASSERT_TRUE(shell->wait_until_up(up)) << seen();
		shell->type("\x03");
		ASSERT_TRUE(run("echo \"st:$?:\"")) << seen();
		ASSERT_TRUE(shell->wait_for("st:130:", turn)) << seen();
		shell->type(line);
		ASSERT_TRUE(shell->wait_until_up(up + 1)) << seen();
		shell->type("\x1a");
		ASSERT_TRUE(shell->wait_for("lesh: suspended  while", turn) && prompt()) << seen();
		shell->type("fg\r");
		ASSERT_TRUE(shell->wait_for("continued  ", turn)) << seen();
		shell->type("l\r");
		ASSERT_TRUE(shell->wait_for("in:a:l:", turn)) << seen();
		if (turn == 2)
			shell->type("\x03");
		ASSERT_TRUE(run("echo left:$(jobs | wc -l | tr -d ' '):")) << seen();
		ASSERT_TRUE(shell->wait_for("left:0:", turn)) << seen();
	}
	EXPECT_EQ(shell->count_of("wr2ong"), 0u) << seen();
}

TEST_P(UiPtyJobs, ALastStageInAHookAndInAWidget) {
	ASSERT_TRUE(run("precmd() { /bin/echo h | read h }")) << seen();
	ASSERT_TRUE(run("echo hook:$h:")) << seen();
	EXPECT_TRUE(shell->wait_for("hook:h:")) << seen();
	ASSERT_TRUE(run("unfunction precmd; w() { /bin/echo w | read w; zle -M widget:$w: }; zle -N w; "
	                "bindkey '^G' w")) << seen();
	// At the prompt, and no key of the terminal's own: macOS answers Ctrl-T itself
	// while a command runs.
	ASSERT_TRUE(shell->wait_until_editing()) << seen();
	shell->type("\x07");
	EXPECT_TRUE(shell->wait_for("widget:w:")) << seen();
	EXPECT_TRUE(prompt()) << seen();
}

TEST_P(UiPtyJobs, LeavingInTheLastStage) {
	// After the producers, and not at all when a Ctrl-C comes first.
	shell->type(std::string{kProducer} + " | exit 3\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo st:$?:")) << seen();
	EXPECT_TRUE(shell->wait_for("st:130:")) << seen();
	// With a suspended loop in the table `exit` warns once, there too.
	shell->type(std::string{kProducer} + " | while read x; do :; done\r");
	ASSERT_TRUE(shell->wait_until_up(2)) << seen();
	shell->type("\x1a");
	ASSERT_TRUE(shell->wait_for("lesh: suspended") && prompt()) << seen();
	shell->type("/bin/echo a | exit 4\r");
	ASSERT_TRUE(shell->wait_for("you have suspended jobs.")) << seen();
	shell->type("/bin/echo a | exit 4\r");
	const std::optional<int> status = shell->reap();
	ASSERT_TRUE(status.has_value()) << seen();
	EXPECT_EQ(WIFEXITED(*status) ? WEXITSTATUS(*status) : -1, 4) << seen();
}

TEST_P(UiPtyJobs, LeshSubshellForkMakesTheLastStageAProcess) {
	const terminal_env_scope forks{{{"LESH_SUBSHELL", "fork"}}};
	start();
	ASSERT_TRUE(run("x=0; /bin/echo a | read x; echo got:$x:")) << seen();
	EXPECT_TRUE(shell->wait_for("got:0:")) << seen();
}

// As cat(1), so that a Ctrl-C keeps what was typed.
TEST_P(UiPtyJobs, CatHandsALineOnBeforeItWaitsForTheNext) {
	ASSERT_TRUE(prompt()) << seen();
	std::size_t ended = 0;
	for (const char* letters : {"-u", "-n"}) {
		SCOPED_TRACE(letters);
		const std::string out = home.path() + "/out" + letters;
		const auto came = [&] {
			std::ifstream in{out};
			return std::string{std::istreambuf_iterator<char>{in}, {}}.ends_with("typed\n");
		};
		shell->type(std::string{"PATH=/nonexistent cat "} + letters + " >" + out + "\rtyped\r");
		EXPECT_TRUE(until(came)) << seen();
		shell->type("\x03");
		// Linux gives a line typed right behind the key to the reader it ends.
		ASSERT_TRUE(shell->wait_for("133;D;130", ++ended) && prompt()) << seen();
		EXPECT_TRUE(came());
	}
}

TEST_P(UiPtyJobs, ABuiltinThatWaitsStops) {
	const std::string log = home.path() + "/log";
	ASSERT_TRUE(run("echo up-$((1 + 1)) > " + log)) << seen();
	ASSERT_TRUE(stop("PATH=/nonexistent cat " + log + " -")) << seen();
	EXPECT_EQ(shell->count_of("lesh: suspended  PATH=/nonexistent cat"), 1u) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued  PATH=/nonexistent cat")) << seen();
	shell->type("typed\r");
	ASSERT_TRUE(shell->wait_for("typed\r\ntyped\r\n")) << seen();
	shell->type("\x04");
	ASSERT_TRUE(prompt()) << seen();
	// A numbered line comes before the next is read.
	shell->type("PATH=/nonexistent cat -n\rthird\r");
	ASSERT_TRUE(shell->wait_for("1\tthird\r\n")) << seen();
	shell->type("\x04");
	ASSERT_TRUE(prompt()) << seen();

	ASSERT_TRUE(stop("PATH=/nonexistent tail -f -s 0.05 " + log)) << seen();
	EXPECT_EQ(shell->count_of("lesh: suspended  PATH=/nonexistent tail"), 1u) << seen();
	ASSERT_TRUE(run("echo more-$((3 + 4)) >> " + log)) << seen();
	EXPECT_EQ(shell->count_of("more-7"), 0u) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("more-7")) << seen();
	shell->type("\x03");
	ASSERT_TRUE(prompt()) << seen();
	ASSERT_TRUE(run("jobs; echo none-$((3 + 5))")) << seen();
	EXPECT_EQ(shell->count_of("[1]  + suspended"), 0u) << seen();
}

// zsh's `kill` of a stopped job continues it, and the job counts as running from
// there: `wait` on the same line waits for it. bash and dash return at once.
TEST_P(UiPtyJobs, AStoppedJobThatIsKilledIsWaitedFor) {
	ASSERT_TRUE(run("bg 2>&1 | sed s/^/none-/; bg")) << seen();
	EXPECT_TRUE(shell->wait_for("bg: no current job")) << seen();
	ASSERT_TRUE(stop("/bin/sh -c 'echo up-$((1 + 1)); exec /bin/sleep 1000'", 1)) << seen();
	ASSERT_TRUE(run("kill %1; wait; echo first-${#jobstates}-")) << seen();
	EXPECT_TRUE(shell->wait_for("[1]  + terminated") && shell->wait_for("first-0-")) << seen();
	ASSERT_TRUE(stop("/bin/sleep 1000 | /bin/sh -c 'echo up-$((1 + 1)); exec /bin/sleep 1000'", 2)) << seen();
	ASSERT_TRUE(run("kill -HUP %1; wait; echo second-${#jobstates}-")) << seen();
	EXPECT_TRUE(shell->wait_for("[1]  + hangup") && shell->wait_for("second-0-")) << seen();
}

// The handler is a subshell and one job: Ctrl-Z, fg and Ctrl-C reach what it
// runs, and what it runs hands the terminal to nobody (#384).
TEST_P(UiPtyJobs, ACommandNotFoundHandlerIsOneJob) {
	ASSERT_TRUE(run("command_not_found_handler() { " + std::string{kReader} + "; echo st-$?-; return 5; }"))
		<< seen();
	ASSERT_TRUE(stop("nosuch-384")) << seen();
	EXPECT_TRUE(shell->wait_for("lesh: suspended  nosuch-384")) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(shell->wait_for("[1]  + continued  nosuch-384")) << seen();
	shell->type("one\rtwo\r");
	// The mark a prompt starts with says the status of the line before it.
	ASSERT_TRUE(shell->wait_for("end-two-") && shell->wait_for("st-0-")) << seen();
	ASSERT_TRUE(shell->wait_for("]133;D;5;") && prompt()) << seen();
	const std::size_t up = shell->count_of("up-2") + 1;
	shell->type("nosuch-385\r");
	ASSERT_TRUE(shell->wait_until_up(up)) << seen();
	shell->type("\x03");
	ASSERT_TRUE(shell->wait_for("]133;D;130;") && prompt()) << seen();
	// `exec` of a name not found leaves the prompt its shell.
	ASSERT_TRUE(run("command_not_found_handler() { return 6; }; exec nosuch-386")) << seen();
	EXPECT_TRUE(shell->wait_for("]133;D;6;")) << seen();
}

TEST_P(UiPtyJobs, MonitorIsOnAtAPromptAndTurnsOffWhereItMay) {
	// `row-<name>:<$->:<set -o>:<whether a job leads a group>`.
	const std::string say =
		"say() { /bin/sleep 1000 & set -o > \"$HOME/o\"; [ $(ps -o pgid= -p $!) = $! ]; group=$?; "
		"case $- in *m*) flag=m;; *) flag=no;; esac; "
		"echo row-$1:$flag:$(grep monitor \"$HOME/o\" | tr -d ' \\t'):$group-; kill -9 $!; }";
	const auto row = [&](std::string_view name, bool on, bool leads) {
		return shell->wait_for("row-" + std::string{name} + (on ? ":m:monitoron:" : ":no:monitoroff:") +
		                       (leads ? "0-" : "1-"));
	};
	ASSERT_TRUE(run(say)) << seen();
	ASSERT_TRUE(run("say a; set +m; say b; set +o monitor; say c; (case $- in *m*) echo sub-\"m\";; *i*) echo sub-\"i\";; esac)")) << seen();
	// The editor's job control is not a line's to end (ADR-0015), but a job begins
	// without it (#541). A subshell has none, and zsh says so.
	EXPECT_TRUE(row("a", true, true) && row("b", true, false) && row("c", true, false)) << seen();
	EXPECT_TRUE(shell->wait_for("sub-i")) << seen();
	for (const char* preset : {"bash", "sh"}) {
		SCOPED_TRACE(preset);
		start(preset);
		ASSERT_TRUE(run(say)) << seen();
		ASSERT_TRUE(run("say a; set +m; say b; set -m; say c; (set +e; say d)")) << seen();
		EXPECT_TRUE(row("a", true, true) && row("b", false, false) && row("c", true, true)) << seen();
		// Told from its parent, whose job control it does not have.
		EXPECT_TRUE(shell->wait_for("row-d:m:monitoron:1-")) << seen();
		ASSERT_TRUE(run("(set -m; say e)")) << seen();
		EXPECT_TRUE(row("e", true, true)) << seen();
	}
}

// #541: SIGINT and SIGQUIT are ignored in a job that begins without job control, and the
// stop signals are not. The job is asked, because it would not stop here: it is in the
// group of a session leader, where the kernel drops SIGTSTP, SIGTTIN and SIGTTOU.
TEST_P(UiPtyJobs, AJobWithoutJobControlIgnoresTheInterruptsAlone) {
	const std::string interrupts = std::to_string(SIGINT) + ',' + std::to_string(SIGQUIT) + ',';
	const std::string all = std::to_string(SIGINT) + ' ' + std::to_string(SIGQUIT) + ' ' +
	                        std::to_string(SIGTSTP) + ' ' + std::to_string(SIGTTIN) + ' ' +
	                        std::to_string(SIGTTOU);
	const std::string probe =
		"/usr/bin/perl -MPOSIX -e 'print shift, \":\", (map { my $o = POSIX::SigAction->new; "
		"sigaction($_, undef, $o); $o->handler eq \"IGNORE\" ? \"$_,\" : () } @ARGV), \"-\\n\"' ";
	for (const char* preset : {"", "bash", "sh"}) {
		SCOPED_TRACE(preset);
		start(preset);
		ASSERT_TRUE(run("set +m; " + probe + "row-one " + all + " &")) << seen();
		EXPECT_TRUE(shell->wait_for("row-one:" + interrupts + "-")) << seen();
		// One that the user ignores stays ignored.
		ASSERT_TRUE(run("trap '' TSTP; " + probe + "row-two " + all + " &")) << seen();
		EXPECT_TRUE(shell->wait_for("row-two:" + interrupts + std::to_string(SIGTSTP) + ",-")) << seen();
	}
}

// ===========================================================================
// SIGNAL KEYS TYPED AHEAD (#483)
// ===========================================================================
//
// On the fiber or inline: what a key does is decided by what was typed before it, and never by when the shell got to it.

class UiPtyTypedAhead : public UiPtyJobs {
protected:
	// Whether a Ctrl-Z behind an Enter reaches the command when the shell left it
	// unread. Darwin reads raw input again, signals and all, once the terminal is
	// cooked; on Linux it stays a byte of input, as under zsh.
	// With an answer still owed the first Enter reads on for it, one line far.
	[[nodiscard]] bool answered() {
		shell->type("\x1b[?62;22c");
		return run("true") && shell->wait_until_editing();
	}
	[[nodiscard]] static bool an_unread_stop_is_one() {
#if defined(__APPLE__)
		return true;
#else
		return false;
#endif
	}
};

INSTANTIATE_TEST_SUITE_P(Execution, UiPtyTypedAhead, ::testing::Values(nullptr, "inline"),
                         [](const auto& mode) { return mode.param == nullptr ? "Fiber" : "Inline"; });

TEST_P(UiPtyTypedAhead, ControlZStopsTheCommandItsEnterStarted) {
	ASSERT_TRUE(shell->type_while_held({"/bin/sleep 1000\r", "\x1a", "echo then-$((3 * 3))\r"}));
	ASSERT_TRUE(shell->wait_for("lesh: suspended  /bin/sleep 1000")) << seen();
	EXPECT_TRUE(shell->wait_for("then-9")) << seen();
	// It can be ended before it has gone on, and it can go on.
	ASSERT_TRUE(run("kill %1; wait %1; echo st-$?")) << seen();
	EXPECT_TRUE(shell->wait_for("st-143")) << seen();
	// The first line's was read, with what the terminal had to answer.
	if (!an_unread_stop_is_one())
		return;
	ASSERT_TRUE(shell->type_while_held({"/bin/sh -c 'echo up-$((1 + 1))' | cat\r", "\x1a"}));
	ASSERT_TRUE(shell->wait_for("lesh: suspended  /bin/sh -c") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("up-2"), 0u) << seen();
	shell->type("fg\r");
	EXPECT_TRUE(shell->wait_until_up() && prompt()) << seen();
}

// #545. The first line's key was read with the Enter, the second's is on the queue.
TEST_P(UiPtyTypedAhead, ControlBackslashEndsTheCommandItsEnterStarted) {
	ASSERT_TRUE(shell->type_while_held({"/bin/sleep 1000\r", "\x1c", "echo then-$((3 * 3))-$?\r"}));
	ASSERT_TRUE(shell->wait_for("lesh: quit       /bin/sleep 1000")) << seen();
	EXPECT_TRUE(shell->wait_for("then-9-131") && prompt()) << seen();
	if (!an_unread_stop_is_one())
		return;
	ASSERT_TRUE(shell->wait_until_editing() && shell->type_while_held({"/bin/sleep 1000 | cat\r", "\x1c"}));
	ASSERT_TRUE(shell->wait_for("lesh: quit       /bin/sleep 1000", 2) && run("echo st-$?")) << seen();
	EXPECT_TRUE(shell->wait_for("st-131")) << seen();
	// No job of the line takes it: it is not the next line's.
	ASSERT_TRUE(shell->type_while_held({"echo ran-$((1 + 1))\r", "\x1c"})) << seen();
	EXPECT_TRUE(shell->wait_for("ran-2") && run("/bin/sh -c 'echo later-$((3 * 3))'")) << seen();
	EXPECT_TRUE(shell->wait_for("later-9")) << seen();
}

TEST_P(UiPtyTypedAhead, ControlZWithNoJobToStopLosesNothing) {
	// A builtin's line, and the job of the line after it is not its own.
	ASSERT_TRUE(shell->type_while_held({"echo ran-$((1 + 1))\r", "\x1a",
	                                    "/bin/sh -c 'echo later-$((3 * 3))'\r"}));
	EXPECT_TRUE(shell->wait_for("ran-2") && shell->wait_for("later-9") && prompt()) << seen();
	// In the middle of a line, with Ctrl-\\ and Ctrl-Y, which are keys too.
	ASSERT_TRUE(shell->type_while_held({"echo ab", "\x1a", "c", "\x1c", "d-$((1 + 1))\r"}));
	EXPECT_TRUE(shell->wait_for("abcd-2") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("suspended"), 0u) << seen();
}

TEST_P(UiPtyTypedAhead, AControlZDropsWhatWasTypedBeforeItAndNothingBehindIt) {
	// The terminal's driver throws the line away with the key, as under any
	// command and in zsh. What is typed behind the key is the next prompt's.
	if (!an_unread_stop_is_one())
		GTEST_SKIP() << "a Ctrl-Z typed ahead stays a byte here";
	ASSERT_TRUE(answered()) << seen();
	ASSERT_TRUE(shell->type_while_held({"/bin/sleep 1000\r", "echo one-$((1 + 1))\r", "\x1a",
	                                    "jobs | sed s/^/row/\r"}));
	ASSERT_TRUE(shell->wait_for("row[1]  + suspended  /bin/sleep 1000") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("one-2"), 0u) << seen();
}

TEST_P(UiPtyTypedAhead, ControlCCancelsWhatCameBeforeItAndNothingBehindIt) {
	ASSERT_TRUE(shell->type_while_held({"echo no-$((1 + 1))", "\x03", "echo yes-$((1 + 1))-$?\r"}));
	EXPECT_TRUE(shell->wait_for("yes-2-130") && prompt()) << seen();
	// Behind an Enter nobody has read: the driver threw both away, and a
	// command that was cancelled does not run.
	ASSERT_TRUE(shell->type_while_held({"echo no-$((1 + 1))\r", "\x03"}));
	ASSERT_TRUE(run("echo st-$?")) << seen();
	EXPECT_TRUE(shell->wait_for("st-130")) << seen();
	EXPECT_EQ(shell->count_of("no-2"), 0u) << seen();
	// Behind one that was read, it is the command's.
	shell->type("trap 'echo TRAPPED' INT; /bin/sh -c 'echo up-$((1 + 1)); exec sleep 1000'\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo after-$?")) << seen();
	EXPECT_TRUE(shell->wait_for("after-130")) << seen();
}

TEST_P(UiPtyTypedAhead, UnderTheKittyProtocolTheKeysOfAnEarlierPromptStayKeys) {
	shell->type("\x1b[?0u\x1b[?62;22c");  // kitty's answers
	ASSERT_TRUE(run("true") && shell->wait_until_editing()) << seen();
	ASSERT_TRUE(shell->type_while_held({"echo no-$((1 + 1))", "\x1b[99;5u", "bad", "\x1b[99;5u",
	                                    "echo yes-$((1 + 1))\r"}));
	EXPECT_TRUE(shell->wait_for("yes-2") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("no-2"), 0u) << seen();
	// Behind an Enter, before the terminal has heard to stop encoding: no signal
	// for the command, and a key again at the next prompt (#500).
	ASSERT_TRUE(shell->type_while_held({"/bin/sleep 0.2; echo ran-$((1 + 1))\r", "echo no-$((1 + 1))",
	                                    "\x1b[99;5u", "echo next-$((1 + 1))\r"}));
	EXPECT_TRUE(shell->wait_for("ran-2") && shell->wait_for("next-2") && prompt()) << seen();
	EXPECT_EQ(shell->count_of("no-2"), 0u) << seen();
}

TEST_P(UiPtyTypedAhead, UnderTheKittyProtocolASignalKeyWorksOnceTheTerminalHasTheSwitchOff) {
	// Sent when the Enter is read, so also while the shell is still in its hooks.
	shell->type("\x1b[?0u\x1b[?62;22c");
	ASSERT_TRUE(run("preexec() { [[ $1 == */sleep* ]] && /bin/sleep 0.3; }") && shell->wait_until_editing())
		<< seen();
	const auto start_one = [&] {
		const std::size_t off = shell->count_of("\x1b[<u");
		shell->type("/bin/sleep 1000\r");
		return shell->wait_for("\x1b[<u", off + 1);
	};
	ASSERT_TRUE(start_one()) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo st-$?") && shell->wait_for("st-130")) << seen();
	ASSERT_TRUE(shell->wait_until_editing() && start_one()) << seen();
	std::this_thread::sleep_for(std::chrono::milliseconds{600});
	shell->type("\x1a");
	EXPECT_TRUE(shell->wait_for("lesh: suspended  /bin/sleep 1000") && prompt()) << seen();
}

// ===========================================================================
// LINES SENT WITHOUT PASTE MARKS (#500)
// ===========================================================================
//
// Every line runs, once, in order and as it was typed: checked in the file the
// lines write, not on the screen. The writer never waits longer than it must,
// which is what spoiled the kernel's queue.

namespace {

[[nodiscard]] std::string file_text(const std::string& path) {
	std::ifstream in{path, std::ios::binary};
	return {std::istreambuf_iterator<char>{in}, {}};
}

[[nodiscard]] std::string numbered(int number, const char* format) {
	char text[96];
	std::snprintf(text, sizeof text, format, number);
	return text;
}

} // namespace

class UiPtyUnmarkedPaste : public UiPtyTypedAhead {
protected:
	void every_line_runs(const char* kind, const char* line, const char* wrote) {
		for (const int lines : {25, 200}) {
			SCOPED_TRACE(std::to_string(lines) + " lines");
			std::string typed, wanted;
			for (int i = 0; i < lines; ++i) {
				typed += numbered(i, line);
				wanted += numbered(i, wrote);
			}
			const std::string out = home.path() + "/out";
			::unlink(out.c_str());
			ASSERT_TRUE(shell->wait_until_editing());
			shell->type(typed, std::chrono::milliseconds{1});
			const std::string done = std::string{kind} + std::to_string(lines);
			shell->type("echo " + done + "-$((1 + 1))\r");
			ASSERT_TRUE(shell->wait_for(done + "-2", 1, std::chrono::seconds{60}) && prompt()) << seen();
			EXPECT_EQ(file_text(out), wanted);
		}
	}
};

INSTANTIATE_TEST_SUITE_P(Execution, UiPtyUnmarkedPaste, ::testing::Values(nullptr, "inline"),
                         [](const auto& mode) { return mode.param == nullptr ? "Fiber" : "Inline"; });

TEST_P(UiPtyUnmarkedPaste, EveryBuiltinLineRunsAsTyped) {
	every_line_runs("builtin", "echo row-%04d >>~/out\r", "row-%04d\n");
}

TEST_P(UiPtyUnmarkedPaste, EveryExternalLineRunsAsTyped) {
	every_line_runs("external", "/bin/echo row-%04d >>~/out\r", "row-%04d\n");
}

TEST_P(UiPtyUnmarkedPaste, EveryReadTakesTheLineBehindIt) {
	ASSERT_TRUE(answered()) << seen();
	every_line_runs("read", "read x; echo \"got $x\" >>~/out\rtext %04d\r", "got text %04d\n");
}

TEST_P(UiPtyUnmarkedPaste, EveryLineRunsAtAnyPace) {
	// What spoils a queue is a write between the shell's look at it and its
	// switch, so the writer has no one speed: everything at once, or pieces of
	// any size with pauses of any length.
	const std::string out = home.path() + "/out";
	std::random_device entropy;
	for (int round = 0; round < 6; ++round) {
		const unsigned seed = entropy();
		SCOPED_TRACE("round " + std::to_string(round) + ", seed " + std::to_string(seed));
		std::mt19937 pick{seed};
		std::string typed, wanted;
		for (int i = 0; i < 60; ++i) {
			typed += numbered(i, pick() % 2 == 0 ? "echo row-%04d >>~/out\r" : "/bin/echo row-%04d >>~/out\r");
			wanted += numbered(i, "row-%04d\n");
		}
		const std::string done = "done" + std::to_string(round);
		typed += "echo " + done + "-$((1 + 1))\r";
		::unlink(out.c_str());
		ASSERT_TRUE(shell->wait_until_editing()) << seen();
		for (std::string_view rest = typed; !rest.empty();) {
			const std::size_t sizes[] = {1 + pick() % 80, 1 + pick() % 1100, 26, rest.size()};
			const std::size_t size = round % 2 == 0 ? rest.size() : std::min(rest.size(), sizes[pick() % 4]);
			shell->type(rest.substr(0, size), std::chrono::milliseconds{1});
			rest.remove_prefix(size);
			const unsigned longest[] = {1, 300, 4000, 30'000};
			std::this_thread::sleep_for(std::chrono::microseconds{pick() % longest[pick() % 4]});
		}
		ASSERT_TRUE(shell->wait_for(done + "-2", 1, std::chrono::seconds{60}) && prompt()) << seen();
		ASSERT_EQ(file_text(out), wanted);
	}
}

TEST_P(UiPtyTypedAhead, WhatIsTypedBeforeTheFirstPromptAndDuringACommandRuns) {
	// Below what a cooked terminal takes: past 1,024 bytes the kernel drops.
	std::string typed, wanted;
	for (int i = 0; i < 30; ++i) {
		typed += numbered(i, "echo row-%04d >>~/out\r");
		wanted += numbered(i, "row-%04d\n");
	}
	shell.emplace(home, "xterm-256color", GetParam());
	shell->type(typed + "echo first-$((1 + 1))\r");
	ASSERT_TRUE(shell->wait_for("first-2") && shell->wait_until_editing()) << seen();
	EXPECT_EQ(file_text(home.path() + "/out"), wanted);
	shell->type(std::string{kSayUp} + "/bin/sleep 0.3\r");
	ASSERT_TRUE(shell->wait_until_up()) << seen();
	shell->type(typed + "echo later-$((1 + 1))\r");
	ASSERT_TRUE(shell->wait_for("later-2")) << seen();
	EXPECT_EQ(file_text(home.path() + "/out"), wanted + wanted);
}

TEST_P(UiPtyTypedAhead, ACommandReadsWhatWasTypedForIt) {
	// Behind the little a person types ahead the terminal is as always: Ctrl-D
	// ends the input.
	std::string text;
	for (int i = 0; i < 20; ++i)
		text += numbered(i, "line %04d\n");
	ASSERT_TRUE(answered()) << seen();
	ASSERT_TRUE(shell->type_while_held({"/bin/cat >~/out\r", text}));
	ASSERT_TRUE(until([&] { return shell->foreground() != shell->child(); })) << seen();
	shell->type("\x04");
	ASSERT_TRUE(prompt()) << seen();
	EXPECT_EQ(file_text(home.path() + "/out"), text);
}

#if defined(__APPLE__)
// `line` starts with more behind it than a person types ahead, more than a ring
// of bytes since the queue was last empty: the state in which ICANON stays off.
class UiPtyWrappedQueue : public UiPtyTypedAhead {
protected:
	// Not a fifo: macOS does not always tell its reader that the writer has gone.
	static constexpr const char* kGate = "/bin/sh -c 'until [ -e ~/gate ]; do sleep 0.02; done'\r";
	void run_wrapped(const std::string& line, std::string_view text, bool answers = true) {
		if (answers)
			ASSERT_TRUE(answered()) << seen();
		ASSERT_TRUE(shell->type_while_held(
			{": " + std::string(600, 'x') + "; " + std::string{kSayUp} + kGate, line + "\r"}));
		ASSERT_TRUE(shell->wait_until_up()) << seen();
		shell->type(text.substr(0, 600));
		std::ofstream{home.path() + "/gate"} << "\n";
		shell->type(text.substr(std::min<std::size_t>(600, text.size())));
	}
	[[nodiscard]] bool line_editing() {
		struct termios now {};
		return shell->modes(now) && (now.c_lflag & ICANON) != 0;
	}
};

INSTANTIATE_TEST_SUITE_P(Execution, UiPtyWrappedQueue, ::testing::Values(nullptr, "inline"),
                         [](const auto& mode) { return mode.param == nullptr ? "Fiber" : "Inline"; });

TEST_P(UiPtyWrappedQueue, TheCommandGetsEveryByteAndLineEditingComesBackWithFg) {
	std::string text;
	for (int i = 0; i < 300; ++i)
		text += numbered(i, "line %04d\n");
	const std::string out = home.path() + "/out";
	run_wrapped("/bin/sh -c 'head -c 3000 >~/out; kill -STOP $$; exec cat >>~/out'", text);
	ASSERT_TRUE(until([&] { return file_text(out).size() >= text.size(); })) << seen();
	EXPECT_EQ(file_text(out), text);
	ASSERT_TRUE(shell->wait_for("lesh: suspended") && prompt()) << seen();
	shell->type("fg\r");
	ASSERT_TRUE(until([&] { return line_editing(); })) << seen();
	shell->type("end\r\x04");
	ASSERT_TRUE(prompt()) << seen();
	EXPECT_EQ(file_text(out), text + "end\n");
	// And the parent never gets a terminal without it.
	shell->type("exit\r");
	ASSERT_TRUE(shell->reap().has_value()) << seen();
	EXPECT_TRUE(line_editing());
}

TEST_P(UiPtyWrappedQueue, ControlCEndsWhatControlDCannot) {
	run_wrapped("/bin/cat >~/out", std::string(599, 'y') + "\n");
	ASSERT_TRUE(until([&] { return file_text(home.path() + "/out").size() == 600; })) << seen();
	EXPECT_FALSE(line_editing());
	shell->type("\x04");
	ASSERT_TRUE(until([&] { return file_text(home.path() + "/out").size() == 601; })) << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo st-$?") && shell->wait_for("st-130")) << seen();
	ASSERT_TRUE(run("/bin/stty -a | grep -o '.icanon' | sed s/^/mode/")) << seen();
	EXPECT_EQ(shell->count_of("mode-icanon"), 0u) << seen();
}

TEST_P(UiPtyWrappedQueue, ALineReadAheadForAnAnswerTakesNothingBehindItAlong) {
	// The terminal answers no query, so the first Enter reads one line on.
	run_wrapped("/bin/cat >~/out", std::string(599, 'y') + "\n", false);
	ASSERT_TRUE(until([&] { return file_text(home.path() + "/out").size() == 600; }))
		<< file_text(home.path() + "/out").size() << (line_editing() ? " cooked " : " ") << seen();
	shell->type("\x03");
	ASSERT_TRUE(run("echo st-$?") && shell->wait_for("st-130")) << seen();
}

TEST_P(UiPtyWrappedQueue, ExecGivesLineEditingBackWhenTheQueueIsEmpty) {
	run_wrapped("read x; exec /bin/cat >~/out", std::string(599, 'y') + "\n");
	ASSERT_TRUE(until([&] { return line_editing() && ::access((home.path() + "/out").c_str(), F_OK) == 0; }))
		<< seen();
	shell->type("end\r\x04");
	ASSERT_TRUE(shell->reap().has_value()) << seen();
	EXPECT_EQ(file_text(home.path() + "/out"), "end\n");
}
#endif

TEST_P(UiPtyTypedAhead, ACommandFindsTheKeysAsTheUserHadThem) {
	// A command, a bound function's, and one in a job that stopped and went on.
	const std::string modes = "stty -a | tr ';\\n' '  ' | grep -oE 'susp = [^ ]*|quit = [^ ]*|.noflsh'"
	                          " | tr -d ' \\n'; echo";
	ASSERT_TRUE(run("f() { " + modes + "; }; bind -x '<C-t>' f")) << seen();
	const auto kept = [&](std::size_t times) {
		return shell->wait_for("susp=^Z", times) && shell->wait_for("quit=^\\", times)
		       && shell->wait_for("-noflsh", times);
	};
	ASSERT_TRUE(run("f")) << seen();
	EXPECT_TRUE(kept(1)) << seen();
	ASSERT_TRUE(shell->wait_until_editing());
	shell->type("\x14");
	EXPECT_TRUE(kept(2) && prompt()) << seen();
	if (an_unread_stop_is_one()) {
		ASSERT_TRUE(shell->type_while_held({"(f)\r", "\x1a"}));
		ASSERT_TRUE(shell->wait_for("suspended") && prompt()) << seen();
		ASSERT_TRUE(run("f")) << seen();
		EXPECT_TRUE(kept(3)) << seen();
		ASSERT_TRUE(run("fg")) << seen();
		EXPECT_TRUE(kept(4)) << seen();
	}
	// And the parent shell, when this one is gone.
	shell->type("exit\r");
	ASSERT_TRUE(shell->reap().has_value()) << seen();
	struct termios left {};
	ASSERT_TRUE(shell->modes(left));
	EXPECT_EQ(left.c_cc[VSUSP], 0x1a);
	EXPECT_EQ(left.c_cc[VQUIT], 0x1c);
	EXPECT_EQ(left.c_lflag & NOFLSH, 0u);
}

// `tail -f` ON THE REAL BINARY, IN BOTH MODES (#179).
//
// The builtin that waits on a CLOCK rather than on a child or a descriptor: its
// interval goes through `await_deadline`, which parks the execution fiber in the
// default mode and sleeps in `poll` in the inline one. What a user sees must be
// the same in both - the appended line arrives, and Ctrl-C ends the follow with
// 130 and a usable prompt.
//
// `PATH=/nonexistent` IN FRONT is what proves it is the BUILTIN: an external
// `tail` would not be found, and an external `tail` killed by SIGINT reports 130
// too, so the status alone could not tell them apart.
TEST(UiPtyExecution, TailFollowWritesWhatIsAppendedAndControlCEndsItWith130InBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string log = home.path() + "/followed.log";
		{
			std::ofstream out{log};
			out << "first-line\n";
		}
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("PATH=/nonexistent tail -f -s 0.05 " + log + "\r");
		// The file's own line, which nothing but the follow's first pass writes.
		ASSERT_TRUE(shell.wait_for("first-line"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		{
			std::ofstream out{log, std::ios::app};
			out << "appended-later\n";
		}
		EXPECT_TRUE(shell.wait_for("appended-later"))
			<< mode_name(execution) << ": the follow did not write the new line; saw: "
			<< shell.seen();
		// STILL FOLLOWING: no second prompt until the interrupt.
		EXPECT_EQ(shell.count_of(kPrompt), 1u)
			<< mode_name(execution) << ": saw: " << shell.seen();

		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": Ctrl-C did not end the follow; saw: " << shell.seen();
		shell.type("echo st=$? alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("st=130 alive-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// AND ON A WATCH THE INTERVAL IS NOT WHAT TIMES THE LINE (#217). `-s 60` and a
// 3-second budget: the appended line can only arrive in time if the follow woke
// for the file, which on the fiber is the execution fiber parked on the watch's
// descriptor in the loop's own poll, and inline is the no-op's `poll` on it.
// The quiet follow is then still ended by Ctrl-C with 130 - an input wait with
// no deadline must end on the interrupt that abandons the command (#242).
// With job control off, or the follow is a child's and not the shell's (#275).
TEST(UiPtyExecution, TailFollowOnAWatchWritesTheLineLongBeforeTheIntervalInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string log = home.path() + "/watched.log";
		{
			std::ofstream out{log};
			out << "first-line\n";
		}
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		shell.type("emulate bash; set +m; PS1='lesh''-test>'\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);

		shell.type("PATH=/nonexistent tail -f -s 60 " + log + "\r");
		ASSERT_TRUE(shell.wait_for("first-line"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		for (const char* line : {"appended-once", "appended-twice"}) {
			{
				std::ofstream out{log, std::ios::app};
				out << line << "\n";
			}
			EXPECT_TRUE(shell.wait_for(line, 1, std::chrono::seconds{3}))
				<< mode_name(execution) << ": the line waited for the interval; saw: "
				<< shell.seen();
		}

		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for(kPrompt, 3, std::chrono::seconds{3}))
			<< mode_name(execution) << ": Ctrl-C did not end the follow; saw: " << shell.seen();
		shell.type("echo st=$? alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("st=130 alive-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();

		// A trap's SIGTERM ends it too (#470), and is no byte in the loop's pipe.
		// Sent until the shell is gone, so one before the wait does no harm.
		shell.type("trap : TERM; (while sleep 0.2 && kill -TERM $$; do :; done) & "
		           "PATH=/nonexistent tail -f -s 60 " + log + "; echo ended-$?\r");
		EXPECT_TRUE(shell.wait_for("ended-143"))
			<< mode_name(execution) << ": SIGTERM did not end the follow; saw: " << shell.seen();
	}
}

// Ctrl-C ENDS `wait` AND `select` (#472), as it does in bash and dash, and for
// `wait $!` in zsh: 130, with no trap. With one, `wait` answers 130 and the trap
// runs. On the fiber the wait was parked on the child alone, and select's read
// began again.
TEST(UiPtyExecution, ControlCEndsWaitAndSelectInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;
		const auto interrupted = [&](const std::string& line, const char* running,
		                             const std::string& answer) {
			shell.type(line + "\r");
			ASSERT_TRUE(shell.wait_for(running))
				<< mode_name(execution) << ": " << line << "; saw: " << shell.seen();
			// Again if it came before the wait: that ends the line, or runs the trap.
			shell.type("\x03");
			ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts))
				<< mode_name(execution) << ": Ctrl-C did not end " << line << "; saw: "
				<< shell.seen();
			shell.type("echo \"" + answer.substr(0, answer.find('=')) + "=$?.\"\r");
			EXPECT_TRUE(shell.wait_for(answer))
				<< mode_name(execution) << ": " << line << "; saw: " << shell.seen();
			ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << mode_name(execution);
		};
		interrupted("sleep 300 & echo go-$((1 + 1)); wait $!", "go-2", "w=130.");
		interrupted("select x in aa bb; do :; done", "?# ", "s=130.");
		shell.type("trap 'echo tr$((1 + 1))ap' INT\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << mode_name(execution);
		interrupted("echo go-$((1 + 2)); wait", "go-3", "t=130.");
		EXPECT_TRUE(shell.wait_for("tr2ap")) << mode_name(execution) << "; saw: " << shell.seen();
		// `read` runs the trap at once and goes on.
		shell.type("echo go-$((2 + 2)); read x\r");
		ASSERT_TRUE(shell.wait_for("go-4")) << mode_name(execution);
		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for("tr2ap", 2)) << mode_name(execution) << "; saw: " << shell.seen();
		shell.type("line\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << mode_name(execution);
		shell.type("echo \"r=$?-$x.\"\r");
		EXPECT_TRUE(shell.wait_for("r=0-line.")) << mode_name(execution) << "; saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << mode_name(execution);
		shell.type("kill $!; exit\r");
	}
}

// THE HOST'S SIGPIPE IGNORE IS ITS OWN. The editing loop ignores SIGPIPE for
// itself (ui/loop.cpp), and SIG_IGN is the one disposition that survives
// execve: every command an interactive lesh ran inherited it, where zsh and bash
// hand theirs the default, and `yes | head -1` said `yes: stdout: Broken pipe`.
// A user's `trap '' PIPE` is different - POSIX has an ignored trap inherited -
// and so is the reporter's verdict on it. The reporter is `/bin/sh` sending
// itself SIGPIPE: killed is 141, ignored prints a marker only arithmetic makes.
TEST(UiPtyExecution, ACommandGetsTheDefaultSigpipeUnlessTheUserIgnoredItInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;
		const auto run = [&](const std::string& line) {
			shell.type(line + "\r");
			++prompts;
			EXPECT_TRUE(shell.wait_for(kPrompt, prompts))
				<< mode_name(execution) << ": no prompt after `" << line << "`; saw: "
				<< shell.seen();
		};

		run("/bin/sh -c 'kill -PIPE $$; echo ign-$((1 + 1))'; echo \"st=$?.\"");
		EXPECT_TRUE(shell.wait_for("st=141."))
			<< mode_name(execution) << ": the command inherited an ignored SIGPIPE; saw: "
			<< shell.seen();
		EXPECT_FALSE(shell.wait_for("ign-2", 1, std::chrono::milliseconds{0}))
			<< mode_name(execution) << ": saw: " << shell.seen();

		run("yes | head -1; echo done-$((1 + 1))");
		EXPECT_TRUE(shell.wait_for("done-2")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.seen().find("Broken pipe"), std::string::npos)
			<< mode_name(execution) << ": `yes` saw EPIPE instead of dying of SIGPIPE; saw: "
			<< shell.seen();

		run("trap '' PIPE");
		run("/bin/sh -c 'kill -PIPE $$; echo ign-$((1 + 1))'; echo \"st=$?.\"");
		EXPECT_TRUE(shell.wait_for("ign-2"))
			<< mode_name(execution) << ": the user's `trap '' PIPE` did not reach the command; saw: "
			<< shell.seen();
		EXPECT_TRUE(shell.wait_for("st=0.")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// AND THE BUILTIN `tail` ANSWERS BY THE SAME RULE. A forked stage that runs it
// never execs, so it still holds the host's SIG_IGN; asking the kernel answered
// 1 there, where an exec'd tail - now handed the default - is killed and bash
// with gtail reads 141. A user's `trap '' PIPE` is what an exec'd tail would
// inherit, and then it is 1.
TEST(UiPtyExecution, TailIntoAGoneReaderIs141UnlessTheUserIgnoredSigpipeInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string log = home.path() + "/quiet.log";
		{
			std::ofstream out{log};
			out << "only-line\n";
		}
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		const std::string line = "( PATH=/nonexistent tail -f -s 0.05 " + log +
		                         "; echo \"tailst=$?.\" >&2 ) | head -1\r";
		shell.type(line);
		EXPECT_TRUE(shell.wait_for("tailst=141."))
			<< mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution) << ": saw: " << shell.seen();

		shell.type("trap '' PIPE\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type(line);
		EXPECT_TRUE(shell.wait_for("tailst=1."))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, 4)) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, TheExitBuiltinEndsTheSessionInBothModes) {
	// Point 8: `exit` is a status the shell reports from inside the `execute` the
	// loop is waiting on, and the execution fiber must be left in a state the
	// process can die in - parked on its inbox owning nothing, which is what the
	// leak gate judges. On a fiber the `request_stop` happens one stack away from
	// where it is read, and the flag is still settled by the statement after
	// `run_the_line` returns.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		// A command first, so the fiber exists and has parked on its inbox before
		// the session ends - which is the shutdown shape point 8 is about.
		shell.type("echo before-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("before-2")) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);

		shell.type("exit 5\r");
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value())
			<< mode_name(execution) << ": the session did not end; saw: " << shell.seen();
		ASSERT_TRUE(WIFEXITED(*status)) << mode_name(execution);
		EXPECT_EQ(WEXITSTATUS(*status), 5) << mode_name(execution);

		struct termios after{};
		ASSERT_TRUE(shell.modes(after)) << mode_name(execution);
		EXPECT_TRUE(is_cooked(after)) << mode_name(execution) << ": `exit` left the terminal raw";
	}
}

// ===========================================================================
// `read` ON THE REAL BINARY, IN BOTH MODES (#209)
// ===========================================================================
//
// The interactive `read` is the one shape where the shell blocks for as long as
// a user is willing to think, and until this ticket it did it on the thread that
// is also the line editor. What these assert is that it now does it through
// `await_readable` in the default mode and through a blocking `::read` in the
// inline one, and that a user cannot tell the two apart.
//
// EVERY MARKER IS COMPUTED, as in the block above: `$((1 + 1))` is five
// characters on the wire the moment it is keyed, so a shell that only echoed
// could not produce one.

TEST(UiPtyExecution, ReadTakesATypedLineInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type(std::string{kSayUp} + "read x\r");
		// THE PROMPT DOES NOT COME BACK HERE, and that is the point: `read` is
		// still running, on a parked fiber in one mode and on a blocked thread in
		// the other. The line is typed into the COMMAND, not into the editor.
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("hello world\r");

		shell.type("echo got=[$x]-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("got=[hello world]-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #511: at a prompt too, zsh's `time` has a line for each process in the order
// written, and the time each took itself, whichever ends first.
TEST(UiPtyExecution, TimeReportsEveryStageOfAPipelineInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		shell.type("TIMEFMT='R[%J]=%*E;'\r");

		// What the report says of a stage, once it is there; -1 if it is not.
		const auto seconds = [&](const std::string& stage, size_t from) {
			const std::string label = "R[" + stage + "]=";
			const size_t at = shell.seen().find(label, from);
			return at == std::string::npos ? -1.0 : std::atof(shell.seen().c_str() + at + label.size());
		};
		int turn = 0;
		for (const auto& [first, second] : {std::pair{"sleep 1", "sleep 0.1"}, {"sleep 0.2", "sleep 1.1"}}) {
			const size_t from = shell.seen().size();
			shell.type("time " + std::string{first} + " | " + second + "; echo end-$((1 + " +
			           std::to_string(++turn) + "))\r");
			ASSERT_TRUE(shell.wait_for("end-" + std::to_string(1 + turn)))
				<< mode_name(execution) << ": saw: " << shell.seen();
			EXPECT_LT(shell.seen().find("R[" + std::string{first} + "]=", from),
			          shell.seen().find("R[" + std::string{second} + "]=", from));
			const double a = seconds(first, from);
			const double b = seconds(second, from);
			EXPECT_GT(a, 0) << mode_name(execution) << ": saw: " << shell.seen();
			EXPECT_EQ(a < b, std::string_view{first} == "sleep 0.2") << a << " and " << b;
		}

		shell.type("echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, AWhileReadLoopTakesThreeLinesInBothModes) {
	// The shape the ticket names beside `read x`, and the one that would have
	// found a table entry left behind: three awaits per line, one after another,
	// each on the same descriptor, with the entry removed before the fiber runs
	// again. A leak of one entry would put a stale pointer into the poll set on
	// the second line.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type(std::string{kSayUp} + "while read l; do echo \"[$l]\"; done\r");
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		for (const char* line : {"one", "two", "three"}) {
			shell.type(std::string{line} + "\r");
			EXPECT_TRUE(shell.wait_for(std::string{"["} + line + "]"))
				<< mode_name(execution) << ": saw: " << shell.seen();
		}
		// Ctrl-D ends the loop's input, which is the only way out of a `while read`
		// that has no more lines.
		shell.type("\x04");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": the loop did not end; saw: " << shell.seen();

		shell.type("echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ControlCDuringAReadAbandonsTheLineAndAssignsNothingInBothModes) {
	// #242, which reverses #209's "behaves exactly as it always has": that ticket
	// changed no behaviour on purpose, and what it kept was a `read` that went on
	// reading after Ctrl-C. zsh and bash both end the read at once, abandon the
	// rest of the line and prompt again; `$?` is 130 as zsh says (bash says 1),
	// and the variable keeps its old value as bash leaves it (zsh empties it).
	//
	// Three shapes, because the interrupt has to travel out of each: the builtin
	// at the top level, inside a function, and as a `while` condition.
	for (const char* execution : kExecutionModes) {
		// The mark comes after `x=old`: an interrupt before it abandons that too.
		const std::string start = "x=old; " + std::string{kSayUp};
		for (const std::string& line :
		     {start + "read x; echo after-$((1 + 1))",
		      "f() { read x; echo in-f-$((1 + 1)); }; " + start + "f; echo after-$((1 + 1))",
		      start + "while read x; do :; done; echo after-$((1 + 1))"}) {
			const scratch_home home{kRc};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

			shell.type(line + "\r");
			ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type("\x03");
			EXPECT_TRUE(shell.wait_for(kPrompt, 2))
				<< mode_name(execution) << ": `" << line << "`: Ctrl-C did not end the read; saw: "
				<< shell.seen();
			shell.drain_for(std::chrono::milliseconds{300});
			EXPECT_EQ(shell.count_of(kPrompt), 2u)
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
			EXPECT_EQ(shell.count_of("after-2"), 0u)
				<< mode_name(execution) << ": `" << line << "`: the line went on; saw: "
				<< shell.seen();
			EXPECT_EQ(shell.count_of("in-f-2"), 0u) << mode_name(execution);

			shell.type("echo \"got=[$x] st=$?\"\r");
			EXPECT_TRUE(shell.wait_for("got=[old] st=130"))
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
		}
	}
}

TEST(UiPtyExecution, ControlCDuringAReadWithAnIntTrapRunsItOnceAndTheReadGoesOnInBothModes) {
	// zsh: with a trap the read is not ended - the trap runs and the read takes
	// the line typed after it. zsh runs the trap at the keypress; lesh runs it at
	// the command boundary after the read, as every other trap. Once either way.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("trap 'echo caught-$((1 + 1))' INT\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type(std::string{kSayUp} + "read x; echo got=[$x]-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x03");
		// The terminal echoes the key once it has raised the signal and dropped
		// what was queued, so what is typed after this is the read's.
		ASSERT_TRUE(shell.wait_for("^C")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("typed\r");
		EXPECT_TRUE(shell.wait_for("got=[typed]-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);
		shell.drain_for(std::chrono::milliseconds{300});
		EXPECT_EQ(shell.count_of("caught-2"), 1u)
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of(kPrompt), 3u)
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ReadFromAPipeAndFromAFileInBothModes) {
	// The two non-tty descriptors the ticket names. The pipe is read by the shell
	// itself, which runs the last stage (#523) and parks for it as for a terminal;
	// the redirected `read` is a regular file, which is readable the instant it is
	// asked about.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("y=old; echo hi | read y; echo \"pipe=[$y]\"-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("pipe=[hi]-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();

		shell.type("printf 'from-a-file\\n' > \"$HOME/in\"; read z < \"$HOME/in\";"
		           " echo file=[$z]-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("file=[from-a-file]-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();

		// AND `read` DOES NOT OVER-READ, which is read-p.tst's own assertion made
		// interactively: the `cat` after it gets the second line.
		shell.type("printf 'a\\nb\\n' > \"$HOME/two\"; { read p; cat; } < \"$HOME/two\";"
		           " echo p=[$p]-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("p=[a]-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// ===========================================================================
// THE RC RUNS IN THE FOREGROUND (#236)
// ===========================================================================
//
// `~/.leshrc` is sourced before the first read, and every external command in
// it used to be reported as stopped and
// never run: the child moves into its own group and takes the terminal with
// `tcsetpgrp` from what is, for that instant, a background group - legal only
// while SIGTTOU is ignored, and nothing ignored it until the editor's first
// read entry. The kernel stopped every child before its exec. These assert the
// rc's commands run exactly as a typed one does, in both execution modes.

TEST(UiPtyExecution, AnRcRunsItsExternalCommandsInTheForegroundInBothModes) {
	const std::string rc = std::string{kRc} +
		"/usr/bin/touch \"$HOME/rc-touched\"\n"
		"/bin/echo rc-external-visible\n"
		"x=$(/bin/echo subst); /bin/echo \"rc-got-$x\"\n"
		"/bin/echo rc-piped | /usr/bin/tr p P\n" +
		owns_terminal_probe("rc") + "\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt))
			<< mode_name(execution) << ": no prompt; saw: " << shell.seen();

		EXPECT_TRUE(shell.wait_for("rc-external-visible", 1, std::chrono::milliseconds{0}))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("rc-got-subst", 1, std::chrono::milliseconds{0}))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("rc-PiPed", 1, std::chrono::milliseconds{0}))
			<< mode_name(execution) << ": saw: " << shell.seen();
		// The rc's command was the terminal's foreground group while it ran.
		EXPECT_TRUE(shell.wait_for("rc2=owns", 1, std::chrono::milliseconds{0}))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(::access((home.path() + "/rc-touched").c_str(), F_OK), 0)
			<< mode_name(execution);
		EXPECT_EQ(shell.seen().find("stopped:"), std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();

		// And the session the rc handed over to runs a typed external as before.
		shell.type("/bin/echo typed-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("typed-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// --- Interactive startup's job control (#243) ------------------------------
//
// Each of these starts lesh from ANOTHER shell on the pty, because the cases
// are about the process group lesh lands in: a group whose only outside parent
// is this test process is orphaned, and the driver never stops an orphaned
// group - so a Ctrl-Z that should have stopped it would pass unnoticed here.

namespace {

constexpr const char* kParentShell = "/bin/sh";

} // namespace

TEST(UiPty, ControlCEndsAScriptAndTheCommandItIsWaitingOn) {
	// #304. `lesh script.sh` started from an interactive shell is that shell's
	// foreground job, and with no job control of its own every command the
	// script runs stays in that one group - so the terminal's SIGINT reaches the
	// `sleep` as well as the script. In a group of its own the sleep was out of
	// the driver's reach: the script died and left it running. dash is run the
	// same way on the same pty, and the two must report the same status.
	const scratch_home home{kRc};
	const std::string script = home.path() + "/script.sh";
	std::ofstream{script} << "echo started\n"
	                         "/bin/sh -c 'echo $$ >\"$HOME/sleep.pid\"; exec /bin/sleep 30'\n"
	                         "echo after-sleep\n";
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 120, 24, kParentShell};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for("parent$ "));

	std::vector<std::string> runners{"\"$LESH\""};
	if (::access("/bin/dash", X_OK) == 0)
		runners.emplace_back("/bin/dash");
	const std::string pid_file = home.path() + "/sleep.pid";
	for (std::size_t at = 0; at < runners.size(); ++at) {
		const std::string tag = std::to_string(at);
		std::remove(pid_file.c_str());
		// The status is asked for on a line of its own, after the parent's next
		// prompt. Written as `script; echo $?`, the answer depended on the PARENT:
		// bash, macOS's /bin/sh, goes on with the list after its job dies of
		// SIGINT, while an interactive dash - Linux's /bin/sh - abandons the rest
		// of the line, so the echo never ran for either runner (#364). Both set
		// `$?` to 130 either way, and that is the runner's status this reads.
		const std::size_t prompts = shell.count_of("parent$ ");
		shell.type(runners[at] + " ~/script.sh\r");
		ASSERT_TRUE(shell.wait_for("started", at + 1)) << runners[at] << ": " << shell.seen();
		// The sleep is running once its pid is written; the Ctrl-C must land then.
		pid_t sleep_pid = 0;
		for (int i = 0; i < 500 && sleep_pid <= 0; ++i) {
			std::this_thread::sleep_for(std::chrono::milliseconds{10});
			std::ifstream{pid_file} >> sleep_pid;
		}
		ASSERT_GT(sleep_pid, 0) << runners[at] << ": " << shell.seen();
		std::this_thread::sleep_for(std::chrono::milliseconds{100});
		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for("parent$ ", prompts + 1)) << runners[at] << ": " << shell.seen();
		shell.type("echo status" + tag + "=$((0 + $?))\r");
		EXPECT_TRUE(shell.wait_for("status" + tag + "=130"))
			<< runners[at] << ": " << shell.seen();
		bool gone = false;
		for (int i = 0; i < 500 && !gone; ++i) {
			gone = ::kill(sleep_pid, 0) == -1 && errno == ESRCH;
			if (!gone)
				std::this_thread::sleep_for(std::chrono::milliseconds{10});
		}
		EXPECT_TRUE(gone) << runners[at] << ": Ctrl-C left the script's sleep running";
		if (!gone)
			(void)::kill(sleep_pid, SIGKILL);
	}
	EXPECT_EQ(shell.count_of("after-sleep"), 0u) << shell.seen();
}

TEST(UiPtyExecution, AnInteractiveShellsJobsEachLeadAGroupInBothModes) {
	// JOB CONTROL FORMS THE GROUPS, AND ONLY JOB CONTROL (#304). A script keeps
	// every child in its own group; the interactive session turns forming on, so
	// a foreground command, a pipeline stage, the command inside a `( )` and an
	// `&` job each run in a group that is not the shell's. The terminal probes
	// above cannot tell this apart: a child left in the shell's group would be
	// the foreground group too.
	//
	// `$$` is expanded by lesh, so `$0` is the interactive shell's pid - its
	// pgid, since it leads its own group - and `$$` inside the single quotes is
	// the pid of the `sh` that is the job.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		auto probe = [](std::string_view tag) {
			return std::string{R"(sh -c 'g=$(ps -o pgid= -p $$); [ -n "$g" ] && )"
			                   R"([ "$g" != "$0" ] && echo )"} +
			       std::string{tag} + R"($((1 + 1))=own || echo )" + std::string{tag} +
			       R"($((1 + 1))=shared' $$)";
		};
		shell.type(probe("fg") + "\r");
		EXPECT_TRUE(shell.wait_for("fg2=own")) << mode_name(execution) << ": " << shell.seen();
		shell.type("sleep 1 | " + probe("pipe") + "\r");
		EXPECT_TRUE(shell.wait_for("pipe2=own")) << mode_name(execution) << ": " << shell.seen();
		shell.type("(" + probe("sub") + ")\r");
		EXPECT_TRUE(shell.wait_for("sub2=own")) << mode_name(execution) << ": " << shell.seen();
		shell.type(probe("bg") + " &\r");
		EXPECT_TRUE(shell.wait_for("bg2=own")) << mode_name(execution) << ": " << shell.seen();
		EXPECT_EQ(shell.count_of("2=shared"), 0u) << mode_name(execution) << ": " << shell.seen();
	}
}


TEST(UiPtyExecution, ControlZWhileTheRcRunsDoesNotStopTheShellInBothModes) {
	// zsh and bash ignore SIGTSTP before they read a startup file. lesh ignored
	// it only when the signal hub installed, after the rc, so a Ctrl-Z in a
	// builtin-only stretch of `~/.leshrc` stopped the shell itself.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{
			"PS1='lesh-test>'\n"
			"echo rc-start; i=0; while [ $i -lt 100000 ]; do i=$((i + 1)); done; echo rc-end\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution, 120, 24, kParentShell};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("parent$ ")) << mode_name(execution);

		shell.type("\"$LESH\"\r");
		ASSERT_TRUE(shell.wait_for("rc-start")) << mode_name(execution) << ": " << shell.seen();
		shell.type("\x1a");
		EXPECT_TRUE(shell.wait_for("rc-end", 1, std::chrono::seconds{60}))
			<< mode_name(execution) << ": Ctrl-Z stopped the shell in its rc; saw: "
			<< shell.seen();
		EXPECT_LT(shell.seen().find("^Z"), shell.seen().find("rc-end"))
			<< mode_name(execution) << ": the rc ended before the Ctrl-Z, so this proved "
			<< "nothing; saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": " << shell.seen();
		shell.type("echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2")) << mode_name(execution) << ": " << shell.seen();
	}
}

TEST(UiPtyExecution, AShellStartedInTheBackgroundWaitsForFgAndThenWorksInBothModes) {
	// bash and zsh stop themselves until `fg` rather than painting over, and
	// reading from under, the job that has the terminal (bash's
	// `initialize_job_control` loop on `tcgetpgrp` with SIGTTIN).
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution, 120, 24, kParentShell};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("parent$ ")) << mode_name(execution);

		shell.type("\"$LESH\" &\r");
		std::this_thread::sleep_for(std::chrono::milliseconds{1000});
		EXPECT_EQ(shell.count_of(kPrompt), 0u)
			<< mode_name(execution) << ": a background lesh painted; saw: " << shell.seen();
		shell.type("jobs; echo listed-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("listed-2")) << mode_name(execution) << ": " << shell.seen();
		EXPECT_NE(shell.seen().find("Stopped"), std::string::npos)
			<< mode_name(execution) << ": a background lesh did not stop; saw: " << shell.seen();

		shell.type("fg\r");
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": " << shell.seen();
		shell.type("echo inside-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("inside-2")) << mode_name(execution) << ": " << shell.seen();
		const std::size_t parent_prompts = shell.count_of("parent$ ");
		shell.type("exit\r");
		ASSERT_TRUE(shell.wait_for("parent$ ", parent_prompts + 1))
			<< mode_name(execution) << ": " << shell.seen();
		shell.type("echo parent-$((2 + 1))\r");
		EXPECT_TRUE(shell.wait_for("parent-3")) << mode_name(execution) << ": " << shell.seen();
	}
}

TEST(UiPtyExecution, AShellThatIsNotAGroupLeaderLeadsOneAndGivesTheTerminalBackInBothModes) {
	// `sh -c 'lesh; ...'` runs lesh in the script's own process group. zsh and
	// bash put themselves in a group of their own with the terminal, and give
	// both back on the way out - which is what lets the `read` after it, in the
	// script's group, still reach the terminal.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution, 120, 24, kParentShell};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("parent$ ")) << mode_name(execution);

		shell.type("sh -c '\"$LESH\"; echo back-$((2 + 1)); read y; echo parent-read=$y-$((2 + 1))'\r");
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": " << shell.seen();
		shell.type("[ \"$(ps -o pgid= -p $$ | tr -d ' ')\" = \"$$\" ] && echo leads-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("leads-2"))
			<< mode_name(execution) << ": lesh is not its group's leader; saw: " << shell.seen();
		shell.type("exit\r");
		ASSERT_TRUE(shell.wait_for("back-3")) << mode_name(execution) << ": " << shell.seen();
		shell.type("typed\r");
		EXPECT_TRUE(shell.wait_for("parent-read=typed-3"))
			<< mode_name(execution) << ": the terminal did not go back; saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, AnRcReadTakesALineFromTheTerminalInBothModes) {
	// zsh and bash both let a startup file `read` from the terminal: the shell
	// owns it before the file is read. The line is typed before the first prompt.
	const std::string rc = std::string{kRc} + "echo rc-up; read rcline; echo \"rc-read=[$rcline]\"\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("rc-up")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("from-tty\r");
		EXPECT_TRUE(shell.wait_for("rc-read=[from-tty]"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.seen().find("stopped:"), std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// --- init.lua (#258, ADR-0012) ---------------------------------------------
//
// Through the real binary, because main.cpp's lookup and the session's order
// are both on the path. Every case starts twice per mode: once to parse and
// write the cache, once to load from it - a cached start that behaved
// differently from a parsed one is the bug the cache could introduce.

TEST(UiPtyExecution, InitLuaSetsAVariableAndAnOptionAndTheShellSeesBothInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{""};
		home.write_config("init.lua",
		                  "lesh.var.PS1 = 'lesh-test>'\n"
		                  "lesh.env.FROM_LUA = 'lua-' .. (1 + 1)\n"
		                  "lesh.opt.noglob = true\n");
		for (int start = 0; start < 2; ++start) {
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt))
				<< mode_name(execution) << " start " << start << ": saw: " << shell.seen();
			shell.type("echo \"got=$FROM_LUA\"; case $- in *F*) echo noglob-on-$((1 + 1));; esac\r");
			EXPECT_TRUE(shell.wait_for("got=lua-2"))
				<< mode_name(execution) << ": saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for("noglob-on-2"))
				<< mode_name(execution) << ": noglob is not on; saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for(kPrompt, 2))
				<< mode_name(execution) << ": saw: " << shell.seen();
		}
		EXPECT_TRUE(std::filesystem::exists(home.path() + "/.cache/lesh/luac"))
			<< mode_name(execution);
	}
}

TEST(UiPtyExecution, InitLuasGarbageIsGoneBehindTheFirstPromptInBothModes) {
	// #282: the shell collects it as idle work. Nothing else here would: no Lua
	// runs but `luaheap`, which allocates next to nothing.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "local t = {}\n"
		                  "for i = 1, 20000 do t[i] = 'garbage number ' .. i end\n"
		                  "lesh.builtin('luaheap', function()\n"
		                  "  local kb = collectgarbage('count')\n"
		                  "  print(kb < 600 and 'heap-' .. 'small' or 'heap-' .. 'large')\n"
		                  "  return 0\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		// A key is answered between two slices, so the first may come early.
		bool small = false;
		for (int asked = 1; asked <= 50 && !small; ++asked) {
			shell.type("luaheap\r");
			ASSERT_TRUE(shell.wait_for(kPrompt, asked + 1)) << mode_name(execution) << ": saw: " << shell.seen();
			small = shell.seen().find("heap-small") != std::string::npos;
		}
		EXPECT_TRUE(small) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, AConfigsAsyncSleepLoadsAModuleBehindTheFirstPromptInBothModes) {
	// What `lesh.defer` would have done (#282), as the reference shows it.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{"order=\"$order,rc\"\n" + std::string{kRc}};
		home.write_config("lua/late.lua",
		                  "lesh.var.order = lesh.var.order .. ',late'\n"
		                  "lesh.builtin('late', function() print('order=[' .. lesh.var.order .. ']') return 0 end)\n");
		home.write_config("init.lua",
		                  "lesh.async(function() lesh.sleep(0); require('late') end)\n"
		                  "lesh.var.order = lesh.var.order .. ',init'\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		// Keys that were there already are answered before the module is in.
		bool found = false;
		for (int asked = 1; asked <= 50 && !found; ++asked) {
			shell.type("late | /usr/bin/tr i I\r");
			ASSERT_TRUE(shell.wait_for(kPrompt, asked + 1)) << mode_name(execution) << ": saw: " << shell.seen();
			found = shell.seen().find("order=[,rc,InIt,late]") != std::string::npos;
		}
		EXPECT_TRUE(found) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, InitLuaRunsAfterTheRcAndBothRunInBothModes) {
	const std::string rc = std::string{kRc} + "order=rc\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		home.write_config("init.lua", "lesh.var.order = lesh.var.order .. ',lua'\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo \"order=[$order]\" | /usr/bin/tr a A\r");
		EXPECT_TRUE(shell.wait_for("order=[rc,luA]"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// The env file (#355): before the other two, and what it exports decides where
// init.lua is.
TEST(UiPtyExecution, TheEnvFileIsReadBeforeTheOtherFilesInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{std::string{kRc} + "rc=\"after-$order\"\n"};
		home.write_config("env",
		                  "order=env\nexport XDG_CONFIG_HOME=\"$HOME/.config/lesh/moved\"\n"
		                  "alias al='echo alias-from-env'\nfalse\nset -e\n");
		home.write_config("init.lua", "lesh.var.place = 'old'\n");
		home.write_config("moved/lesh/init.lua", "lesh.var.place = 'moved-' .. lesh.var.order\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		// `set -e` stayed in the file: this would end the shell.
		shell.type("false\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo \"[$rc/$place]\" | /usr/bin/tr a A; al | /usr/bin/tr f F\r");
		EXPECT_TRUE(shell.wait_for("[After-env/moved-env]"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("alias-From-env"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// As in zsh, Ctrl-C ends a file that hangs and the prompt comes up.
TEST(UiPtyExecution, ControlCEndsAnEnvFileThatHangsInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("env", "echo hanging-now; /bin/sleep 60\nlate=yes\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("hanging-now")) << mode_name(execution) << ": saw: " << shell.seen();
		std::this_thread::sleep_for(std::chrono::milliseconds{200});
		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo \"late=[$late]\" | /usr/bin/tr l L\r");
		EXPECT_TRUE(shell.wait_for("Late=[]")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ASyntaxErrorInInitLuaIsOneDiagnosticAndThePromptComesUpInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.var.x = 1\nlocal = 2\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("lesh: init.lua:2:", 1, std::chrono::milliseconds{0}))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("lesh:", 1, std::chrono::milliseconds{0}));
		EXPECT_FALSE(shell.wait_for("lesh:", 2, std::chrono::milliseconds{0}))
			<< mode_name(execution) << ": more than one diagnostic: " << shell.seen();
		// And the shell works.
		shell.type("echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, InitLuaRequiresAModuleUnderLuaInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("lua/greet.lua", "return { word = 'hello-from-module' }\n");
		home.write_config("init.lua",
		                  "lesh.var.greeting = require('greet').word\n"
		                  "lesh.cmd('lua_status_seen=yes')\n");
		for (int start = 0; start < 2; ++start) {
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt))
				<< mode_name(execution) << ": saw: " << shell.seen();
			shell.type("echo \"[$greeting/$lua_status_seen]\" | /usr/bin/tr h H\r");
			EXPECT_TRUE(shell.wait_for("[Hello-from-module/yes]"))
				<< mode_name(execution) << " start " << start << ": saw: " << shell.seen();
		}
	}
}

// #276: the table forms reach the shell's own tables, and an unknown option is
// one warning line after which init.lua keeps loading - parsed and cached.
TEST(UiPtyExecution, InitLuaTableFormsAndAnUnknownOptionWarningInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.alias{ hi = 'echo alias-says-hi' }\n"
		                  "lesh.opt{ noglob = true, noclober = true }\n"
		                  "lesh.env{ FROM_TABLE = 'env-ok' }\n"
		                  "lesh.var{ plain_var = 'var-ok' }\n");
		for (int start = 0; start < 2; ++start) {
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt))
				<< mode_name(execution) << " start " << start << ": saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for(
				"lesh: init.lua:2: unknown option 'noclober' (did you mean 'noclobber'?)", 1,
				std::chrono::milliseconds{0}))
				<< mode_name(execution) << ": saw: " << shell.seen();
			shell.type("hi; echo \"[$FROM_TABLE/$plain_var]\"; case $- in *F*) echo glob-$((1 + 1))-off;; esac\r");
			EXPECT_TRUE(shell.wait_for("alias-says-hi"))
				<< mode_name(execution) << " start " << start << ": saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for("[env-ok/var-ok]"))
				<< mode_name(execution) << ": saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for("glob-2-off")) << mode_name(execution) << ": saw: " << shell.seen();
		}
	}
}

// #214: Tab with several matches must PAINT the menu. The pager state machine
// always worked - keys cycled, Enter accepted - but no repaint was requested,
// so the menu was invisible and Tab read as a hang. On the real binary, over
// the pty, because every unit suite passed while the screen showed nothing.
TEST(UiPtyCompletion, TabPaintsTheCompletionMenu) {
	const scratch_home home{kRc};
	{
		std::ofstream a{home.path() + "/file_a.txt"};
		std::ofstream b{home.path() + "/file_b.txt"};
	}
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();

	shell.type("cd \"$HOME\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
	shell.type("cat ./file_");
	ASSERT_TRUE(shell.wait_for_uncoloured("./file_")) << "saw: " << shell.seen();

	shell.type("\t");
	EXPECT_TRUE(shell.wait_for_uncoloured("file_a.txt"))
		<< "the menu never painted; saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("file_b.txt"))
		<< "half a menu; saw: " << shell.seen();
}

// #308: `cd <Tab>` asks the provider registry, which offers directories only.
// A directory and a file share the prefix; the trio would list both and write
// nothing, the provider has one answer and writes it. The line speaks by
// running: `pwd` prints where the completed `cd` went.
TEST(UiPtyCompletion, CdTabOffersOnlyDirectories) {
	const scratch_home home{kRc};
	std::filesystem::create_directory(home.path() + "/place_dir");
	{
		std::ofstream file{home.path() + "/place_file.txt"};
	}
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
	shell.type("cd \"$HOME\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();

	shell.type("cd place_");
	ASSERT_TRUE(shell.wait_for_uncoloured("cd place_")) << "saw: " << shell.seen();
	shell.type("\t");
	ASSERT_TRUE(shell.wait_for("dir/")) << "nothing written; saw: " << shell.seen();
	shell.type("\r");
	shell.type("pwd\r");
	EXPECT_TRUE(shell.wait_for("place_dir\r\n")) << "saw: " << shell.seen();
	EXPECT_EQ(shell.seen().find("place_file.txt"), std::string::npos)
		<< "a file was offered; saw: " << shell.seen();
}

// #464: `git commit --am<Tab>` through an alias, and an option that only git
// itself knows: the first Tab has it asked, aside, and a later one offers it.
// The git is a script that prints its arguments.
TEST(UiPtyCompletion, GitsOptionsFromLeshAndFromGitItself) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		std::filesystem::create_directory(home.path() + "/bin");
		const std::string git = home.path() + "/bin/git";
		std::ofstream{git} << "#!/bin/sh\ncase \"$*\" in\n"
							  "*--list-cmds=parseopt) echo commit;;\n"
							  "*commit*--git-completion-helper-all) echo '--amend --zebra-crossing'\n"
							  "  : >\"${0%/bin/git}/asked\";;\n"
							  "*) echo \"ran<$*>\";;\nesac\n";
		std::filesystem::permissions(git, std::filesystem::perms::owner_all);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
		shell.type("PATH=\"$HOME/bin:/usr/bin:/bin\"; alias gc='git commit'\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();

		shell.type("gc --am\t");
		ASSERT_TRUE(shell.wait_for("end")) << "nothing written; saw: " << shell.seen();
		for (int i = 0; i < 1000 && !std::filesystem::exists(home.path() + "/asked"); ++i)
			::usleep(10'000);
		ASSERT_TRUE(std::filesystem::exists(home.path() + "/asked")) << "git was never asked";
		shell.type("\r");
		ASSERT_TRUE(shell.wait_for("ran<commit --amend>")) << "saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << "saw: " << shell.seen();
		shell.type("gc --ze\t");
		ASSERT_TRUE(shell.wait_for("bra-crossing")) << "saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("ran<commit --zebra-crossing>")) << "saw: " << shell.seen();
	}
}

// #519: an alias of a pack at a real prompt. It has the alias's colour, Tab behind
// it offers what its command takes, a word left out is a word nobody knows, and a
// reload takes the pack away. The git is a script that prints its arguments; the
// branches are files.
TEST(UiPtyCompletion, APacksAliasIsAnAliasAtThePrompt) {
	for (const char* execution : kExecutionModes) {
		const lesh::testing::working_directory_guard back;
		const scratch_home home{"PS1='lesh-test>'\nLESH_COLOR_COMMAND_ALIAS=magenta\n"
		                        "PATH=\"$HOME/bin:/usr/bin:/bin\"\n"};
		home.write_config("init.lua", "lesh.plugins{ git = { except = { 'gss' } } }\n");
		std::filesystem::create_directory(home.path() + "/bin");
		const std::string git = home.path() + "/bin/git";
		std::ofstream{git} << "#!/bin/sh\necho \"ran<$*>\"\n";
		std::filesystem::permissions(git, std::filesystem::perms::owner_all);
		const std::string repository = home.path() + "/work/.git";
		std::filesystem::create_directories(repository + "/refs/heads");
		std::filesystem::create_directories(repository + "/objects");
		std::ofstream{repository + "/HEAD"} << "ref: refs/heads/main\n";
		for (const char* const branch : {"main", "topic-seventeen"})
			std::ofstream{repository + "/refs/heads/" + branch} << std::string(40, 'a') << "\n";
		std::filesystem::current_path(home.path() + "/work");

		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
		const std::size_t unknown = shell.count_of(kUnknown);
		shell.type("gss");
		ASSERT_TRUE(shell.wait_for(kUnknown, unknown + 1)) << "saw: " << shell.seen();
		shell.type("\x15gco");
		ASSERT_TRUE(shell.wait_for("38;5;5")) << "no alias's colour; saw: " << shell.seen();
		shell.type(" to\t");
		ASSERT_TRUE(shell.wait_for("pic-seventeen")) << "no branch; saw: " << shell.seen();
		shell.type("\r");
		ASSERT_TRUE(shell.wait_for("ran<checkout topic-seventeen>")) << "saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();

		home.write_config("init.lua", "\n");
		shell.type("leshper lua reload; alias gco || echo gone-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("gone-2")) << "saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << "saw: " << shell.seen();
		const std::size_t still = shell.count_of(kUnknown);
		shell.type("gco");
		EXPECT_TRUE(shell.wait_for(kUnknown, still + 1)) << "saw: " << shell.seen();
	}
}

// #407: Docker's containers come over its socket, here one of the test's own that
// answers when the test lets it. The popup opens on the files meanwhile, and the
// containers come into it by themselves.
TEST(UiPtyCompletion, DockerAnswersIntoTheOpenPopup) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.complete{ menu = 'popup', auto = true }\n");
		std::ofstream{home.path() + "/weary"} << "";
		std::ofstream{home.path() + "/worn"} << "";
		const std::string at = home.path() + "/d";
		struct sockaddr_un address {};
		address.sun_family = AF_UNIX;
		ASSERT_LT(at.size(), sizeof address.sun_path);
		std::copy(at.begin(), at.end(), address.sun_path);
		const int listening = ::socket(AF_UNIX, SOCK_STREAM, 0);
		ASSERT_EQ(::bind(listening, reinterpret_cast<const struct sockaddr*>(&address), sizeof address), 0);
		ASSERT_EQ(::listen(listening, 8), 0);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		std::atomic<bool> answers{false};
		std::atomic<bool> over{false};
		std::thread docker{[&] {
			while (!over) {
				const int with = ::accept(listening, nullptr, nullptr);
				if (with < 0)
					return;
				char asked[256];
				(void)!::read(with, asked, sizeof asked);
				while (!answers && !over)
					::usleep(5'000);
				constexpr std::string_view said =
					"HTTP/1.0 200 OK\r\n\r\n[{\"Names\":[\"/wharf\"],\"Image\":\"nginx\","
					"\"State\":\"running\",\"Status\":\"Up 1 hour\"}]";
				(void)!::write(with, said.data(), said.size());
				::close(with);
			}
		}};
		const auto rows = [&] {
			ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
			shell.type("cd \"$HOME\"; export DOCKER_HOST=unix://$HOME/d\r");
			ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
			shell.type("docker stop w");
			ASSERT_TRUE(shell.wait_for_uncoloured("f worn")) << "no files; saw: " << shell.seen();
			EXPECT_EQ(shell.seen().find("nginx"), std::string::npos);
			answers = true;
			EXPECT_TRUE(shell.wait_for_uncoloured("nginx, Up 1 hour")) << "saw: " << shell.seen();
		};
		rows();
		// The listener is asked once more so that the thread sees the end.
		over = true;
		const int last = ::socket(AF_UNIX, SOCK_STREAM, 0);
		(void)::connect(last, reinterpret_cast<const struct sockaddr*>(&address), sizeof address);
		(void)!::write(last, "x", 1);
		docker.join();
		::close(last);
		::close(listening);
	}
}

// #407: `kill` and a part of the name puts the number there, and it is the right one.
TEST(UiPtyCompletion, KillByNameTakesTheProcessesNumber) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		std::filesystem::copy_file(LESH_IDLE_PROCESS, home.path() + "/leshzz-pty");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
		shell.type("$HOME/leshzz-pty & echo number=$!.\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
		const std::string& seen = shell.seen();
		const std::size_t at = seen.rfind("number=") + 7;
		const std::string number = seen.substr(at, seen.find('.', at) - at);
		ASSERT_FALSE(number.empty());
		ASSERT_EQ(number.find_first_not_of("0123456789"), std::string::npos) << number;
		// The answer may come behind the list on a machine that is slow enough.
		bool there = false;
		for (int i = 0; i < 20 && !there; ++i) {
			shell.type("\x15kill leshzz-p\t");
			// Behind the job's line and the one `echo` wrote.
			there = shell.wait_for(number, 3, std::chrono::seconds{2});
		}
		ASSERT_TRUE(there) << "saw: " << shell.seen();
		shell.type("; wait $!; echo ended=$?\r");
		EXPECT_TRUE(shell.wait_for("ended=143")) << "saw: " << shell.seen();
	}
}

// #407: the files a command takes come first, and the others are there.
TEST(UiPtyCompletion, TheFilesThatSuitTheCommandComeFirst) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		for (const char* name : {"/aa.txt", "/zz.ts", "/mm.md"})
			std::ofstream{home.path() + name} << "";
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
		shell.type("cd \"$HOME\"\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
		shell.type("tsc \t");
		ASSERT_TRUE(shell.wait_for_uncoloured("mm.md")) << "saw: " << shell.seen();
		const std::string seen = shell.seen();
		const std::size_t suits = seen.rfind("zz.ts");
		const std::size_t other = seen.rfind("aa.txt");
		ASSERT_NE(suits, std::string::npos);
		ASSERT_NE(other, std::string::npos);
		EXPECT_LT(suits, other) << "saw: " << seen;
	}
}

// #475: `ga ze<Tab>` offers a file that only `git status` names. It may come
// after the list without it, on a machine that is slow enough, so the line is
// written again until it is there.
TEST(UiPtyCompletion, GitAddOffersWhatGitStatusNames) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		std::filesystem::create_directory(home.path() + "/bin");
		const std::string git = home.path() + "/bin/git";
		std::ofstream{git} << "#!/bin/sh\ncase \"$*\" in\n"
							  "*rev-parse*) printf 'true\\n/x/.git\\n.git\\n\\n';;\n"
							  "*' config '*) ;;\n"
							  "*status*) printf '? zebra-crossing\\0';;\n"
							  "--no-pager*) exit 1;;\n"
							  "*) echo \"ran<$*>\";;\nesac\n";
		std::filesystem::permissions(git, std::filesystem::perms::owner_all);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
		shell.type("PATH=\"$HOME/bin:/usr/bin:/bin\"; alias ga='git add'\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
		bool there = false;
		for (int i = 0; i < 20 && !there; ++i) {
			shell.type("\x15ga ze\t");
			there = shell.wait_for("bra-crossing", 1, std::chrono::seconds{2});
		}
		ASSERT_TRUE(there) << "saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("ran<add zebra-crossing>")) << "saw: " << shell.seen();
	}
}

// #371: the completion settings on the real binary. `lesh.complete{}` in
// init.lua, then smart case (lowercase `do` finds `Documents.txt` and
// `Downloads.txt`, and the first Tab writes their agreement in THEIR case) and
// the select menu (the second Tab opens on the first entry, the third moves to
// the second, Enter takes it). The buffer speaks by running: `cat` prints the
// file the menu picked.
TEST(UiPtyCompletion, SmartCaseAndTheSelectMenuFromInitLua) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.complete{ case = 'smart', menu = 'select' }\n");
	{
		std::ofstream documents{home.path() + "/Documents.txt"};
		documents << "content-of-documents\n";
		std::ofstream downloads{home.path() + "/Downloads.txt"};
		downloads << "content-of-downloads\n";
	}
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
	shell.type("cd \"$HOME\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();

	shell.type("cat do");
	ASSERT_TRUE(shell.wait_for_uncoloured("cat do")) << "saw: " << shell.seen();
	shell.type("\t");   // F-30: `Do`, in the names' case
	shell.type("\t");   // the menu, on `Documents.txt`
	ASSERT_TRUE(shell.wait_for_uncoloured("Documents.txt")) << "no menu; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for_uncoloured("Downloads.txt")) << "half a menu; saw: " << shell.seen();
	shell.type("\t");   // the bar moves to `Downloads.txt`
	shell.type("\r");   // and Enter takes it
	shell.type("\r");   // then runs the line
	EXPECT_TRUE(shell.wait_for("content-of-downloads")) << "saw: " << shell.seen();
	EXPECT_FALSE(shell.wait_for("content-of-documents", 1, std::chrono::milliseconds{0}))
		<< "saw: " << shell.seen();
}

// #381: the completion popup on the real binary, in both execution modes. Each
// step speaks by running: `cat` prints the file the popup picked, and Enter on
// a popup nobody moved runs the line as typed (B6), which `cat` answers with
// an error about `al`.
//
// THE WAITS ARE LOOSER THAN THEY READ (#396). Opening and closing the popup
// repaints the frame, prompt and all, so `kPrompt` is on the wire more often
// than once a line and the prompt counts below are met early; so are the
// second `al: No such file` and every `cat al`. Only `content-of-alpha` and
// `content-of-album` are waited for. Steps three and four are therefore typed
// ahead, while a command runs and across an accept, which is how this case
// found the push-back reordering the keys after an Enter.
TEST(UiPtyCompletion, ThePopupOpensMovesFiltersAndKeepsEntersRuleInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.complete{ menu = 'popup' }\n");
		{
			std::ofstream album{home.path() + "/album.txt"};
			album << "content-of-album\n";
			std::ofstream alpha{home.path() + "/alpha.txt"};
			alpha << "content-of-alpha\n";
		}
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		shell.type("cd \"$HOME\"\r");
		std::size_t prompts = 2;
		ASSERT_TRUE(shell.wait_for(kPrompt, prompts)) << mode_name(execution);

		const auto open_popup = [&] {
			shell.type("cat al");
			EXPECT_TRUE(shell.wait_for_uncoloured("cat al")) << mode_name(execution);
			shell.type("\t");
			// The kind letter beside each label: a popup, not the below menu.
			EXPECT_TRUE(shell.wait_for_uncoloured("f album.txt"))
				<< mode_name(execution) << ": no popup; saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for_uncoloured("f alpha.txt"))
				<< mode_name(execution) << ": half a popup; saw: " << shell.seen();
		};
		// Each expected line counted, so a later step that expects the same
		// line as an earlier one waits for its own (#381 follow-up: the third
		// step's `al: No such file` was satisfied by the first's, and the
		// fourth step's keys reached the third's command).
		std::map<std::string, std::size_t> expected_counts;
		const auto ran = [&](const std::string& expect) {
			++prompts;
			const std::size_t times = ++expected_counts[expect];
			EXPECT_TRUE(shell.wait_for(expect, times))
				<< mode_name(execution) << ": wanted `" << expect << "`; saw: " << shell.seen();
			// A prompt after a command, counted by the bracketed-paste toggle
			// each read entry writes: a frame repainted under the popup draws
			// the prompt's text again and is not one.
			EXPECT_TRUE(shell.wait_for("\x1b[?2004h", prompts))
				<< mode_name(execution) << ": no prompt; saw: " << shell.seen();
		};

		// Tab is in the first row: Enter takes it, the second one runs it.
		open_popup();
		shell.type("\r");
		shell.type("\r");
		ran("content-of-album");

		// Escape gives back what was typed, and Enter runs that.
		open_popup();
		shell.type("\x1b[27u");
		shell.type("\r");
		ran("al: No such file");

		// A letter keeps the name and is the next word's: Enter runs both.
		open_popup();
		shell.type("p");
		shell.type("\r");
		++expected_counts["content-of-album"];
		ran("p: No such file");

		// `album.txt` opens highlighted; Down moves to `alpha.txt`, Enter
		// takes it and the second Enter runs it.
		open_popup();
		shell.type("\x1b[B");
		shell.type("\r");
		shell.type("\r");
		ran("content-of-alpha");

		// A key the list has no use for closes it after a move, and Enter is the
		// line's.
		open_popup();
		shell.type("\x1b[B");
		shell.type("\x15" "cat al\r");
		ran("al: No such file");

		// Tab goes on, Shift-Tab goes back, and Ctrl-Y keeps what is there.
		open_popup();
		shell.type("\t");
		shell.type("\x1b[Z");
		shell.type("\x19");
		shell.type("\r");
		ran("content-of-album");
	}
}

// #381, ADR-0023 B15: the frame's screen row, asked with DECXCPR once per prompt
// when the popup is the menu. The harness plays the terminal's part and answers.
// No emulator here, so the placement is read off the bytes: a reserve made at
// the screen's bottom is newlines from the last row and then a climb of as many
// rows to the frame's new top - the prompt's row is where the cursor was.
namespace {

constexpr std::string_view kPositionQuery = "\x1b[?6n";

// The prompt after the first command has asked where it is. The first prompt may
// not have: with its line already typed it leaves the question out (#500).
[[nodiscard]] bool asked_for_the_row(shell_on_a_pty& shell) {
	constexpr std::string_view kEnded = "\x1b]133;D";
	if (!shell.wait_for(kEnded))
		return false;
	const std::size_t before = shell.seen().substr(0, shell.seen().rfind(kEnded)).size();
	std::size_t asked = 0;
	for (std::size_t at = 0; (at = shell.seen().find(kPositionQuery, at)) < before; ++at)
		++asked;
	return shell.wait_for(kPositionQuery, asked + 1);
}
// Two candidates, the cursor on the screen's last row (frame row 0): two
// newlines scroll the screen, and the paint climbs two rows to the reserve.
constexpr std::string_view kReserveOfTwo = "\r\n\r\n\r\x1b[2A";   // the pty maps \n to \r\n

void with_al_files(const scratch_home& home) {
	std::ofstream album{home.path() + "/album.txt"};
	album << "content-of-album\n";
	std::ofstream alpha{home.path() + "/alpha.txt"};
	alpha << "content-of-alpha\n";
}

} // namespace

TEST(UiPtyCompletion, AtTheScreensBottomThePopupOpensAboveAndThePromptKeepsItsRow) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.complete{ menu = 'popup', popup = { placement = 'above' } }\n");
		with_al_files(home);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		shell.type("cd \"$HOME\"\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		ASSERT_TRUE(asked_for_the_row(shell))
			<< mode_name(execution) << ": the prompt asked nothing; saw: " << shell.seen();
		shell.type("\x1b[?24;1R");   // the last row of 24
		shell.type("cat al");
		ASSERT_TRUE(shell.wait_for_uncoloured("cat al")) << mode_name(execution);
		shell.type("\t");
		EXPECT_TRUE(shell.wait_for(kReserveOfTwo))
			<< mode_name(execution) << ": no reserve made; saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for_uncoloured("f alpha.txt"))
			<< mode_name(execution) << ": no popup; saw: " << shell.seen();
		shell.type("\x1b[B\r\r");
		EXPECT_TRUE(shell.wait_for("content-of-alpha"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);
	}
}

TEST(UiPtyCompletion, MidScreenThePopupOpensBelowAndNothingScrolls) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.complete{ menu = 'popup' }\n");
	with_al_files(home);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("cd \"$HOME\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	ASSERT_TRUE(asked_for_the_row(shell)) << "saw: " << shell.seen();
	shell.type("\x1b[?5;1R");
	shell.type("cat al\t");
	EXPECT_TRUE(shell.wait_for_uncoloured("f alpha.txt")) << "saw: " << shell.seen();
	EXPECT_EQ(shell.seen().find(kReserveOfTwo), std::string::npos) << "saw: " << shell.seen();
	// THE DEFAULT CARD (owner, 2026-12-21): no border, one cell of padding
	// each side, drawn by the real binary.
	EXPECT_TRUE(shell.wait_for_uncoloured(" f alpha.txt ")) << "saw: " << shell.seen();
	EXPECT_EQ(shell.uncoloured().find("╭"), std::string::npos) << "saw: " << shell.seen();
}

// #431: a row template built from typed parts, with a width rule and a group,
// drawn by the real binary: the label cut to six cells with its `…`, the
// source behind a `·` that shows with it.
TEST(UiPtyCompletion, ATypedRowTemplateWithAWidthRuleAndAGroupDrawsThePopup) {
	const scratch_home home{kRc};
	home.write_config("init.lua",
	                  "local R = lesh.complete.row\n"
	                  "lesh.complete{ menu = 'popup', popup = { row = R(R.kind(), ' ',\n"
	                  "  R.label('match', { type = 'max=6' }), R.group(' · ', R.source('extra'))) } }\n");
	with_al_files(home);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("cd \"$HOME\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	ASSERT_TRUE(asked_for_the_row(shell)) << "saw: " << shell.seen();
	shell.type("\x1b[?5;1R");
	shell.type("cat al\t");
	EXPECT_TRUE(shell.wait_for_uncoloured("f album… · file")) << "saw: " << shell.uncoloured();
	EXPECT_TRUE(shell.wait_for_uncoloured("f alpha… · file")) << "saw: " << shell.uncoloured();
	shell.type("\x1b[B\r\r");
	EXPECT_TRUE(shell.wait_for("content-of-alpha")) << "saw: " << shell.seen();
}

// The default placement (owner, 2026-12-21): below the word even at the
// screen's bottom, the frame growing by the popup - no reserve above.
TEST(UiPtyCompletion, AtTheScreensBottomThePopupStillOpensBelow) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.complete{ menu = 'popup' }\n");
	with_al_files(home);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("cd \"$HOME\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	ASSERT_TRUE(asked_for_the_row(shell)) << "saw: " << shell.seen();
	shell.type("\x1b[?24;1R");
	shell.type("cat al");
	ASSERT_TRUE(shell.wait_for_uncoloured("cat al"));
	shell.type("\t");
	EXPECT_TRUE(shell.wait_for_uncoloured("f alpha.txt")) << "saw: " << shell.seen();
	EXPECT_EQ(shell.seen().find(kReserveOfTwo), std::string::npos) << "saw: " << shell.seen();
	shell.type("\x1b[B\r\r");
	EXPECT_TRUE(shell.wait_for("content-of-alpha")) << "saw: " << shell.seen();
}

// THE TRIGGER IS AN ACTION (owner, 2026-12-21): `complete_popup` opens the
// popup from any key while Tab keeps the menu below the line, and the popup
// it opens asks for the frame's row the prompt did not.
TEST(UiPtyCompletion, ThePopupOpensFromAnyKeyBoundToCompletePopup) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.keymap.set('emacs', 'ctrl+k', 'complete_popup')\n");
		with_al_files(home);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		shell.type("cd \"$HOME\"\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("cat al");
		ASSERT_TRUE(shell.wait_for_uncoloured("cat al")) << mode_name(execution);
		EXPECT_EQ(shell.seen().find(kPositionQuery), std::string::npos)
			<< mode_name(execution) << ": the default menu asked the terminal";
		shell.type("\x0b");   // Ctrl-K
		EXPECT_TRUE(shell.wait_for_uncoloured("f alpha.txt"))
			<< mode_name(execution) << ": no popup; saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPositionQuery))
			<< mode_name(execution) << ": the popup did not ask for its row; saw: " << shell.seen();
		// The popup's keys: Down, Enter takes it, Enter runs the line.
		shell.type("\x1b[B\r\r");
		EXPECT_TRUE(shell.wait_for("content-of-alpha"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);
	}
}

TEST(UiPtyCompletion, WithNoAnswerThePopupOpensBelowAndWithTheDefaultMenuNothingIsAsked) {
	{
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.complete{ menu = 'popup' }\n");
		with_al_files(home);
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.wait_for(kPrompt));
		shell.type("cd \"$HOME\"\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		ASSERT_TRUE(asked_for_the_row(shell)) << "saw: " << shell.seen();
		shell.type("cat al\t");   // never answered: nothing waits on it
		EXPECT_TRUE(shell.wait_for_uncoloured("f alpha.txt")) << "saw: " << shell.seen();
		EXPECT_EQ(shell.seen().find(kReserveOfTwo), std::string::npos);
	}
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("echo asked-$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("asked-2"));
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	EXPECT_EQ(shell.seen().find(kPositionQuery), std::string::npos)
		<< "the default menu asked the terminal";
}

// A bad value is a config-time error with the key in it, and the shell comes
// up with the defaults.
TEST(UiPtyCompletion, ABadCompletionSettingIsReportedAtStartup) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.complete{ menu = 'grid' }\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for(
		"init.lua:1: lesh.complete: menu: expected 'select', 'cycle', 'list', 'below' or 'popup', not 'grid'", 1,
		std::chrono::milliseconds{0}))
		<< "saw: " << shell.seen();
}

// ---------------------------------------------------------------------------
// #230: typing over the open menu edits the BUFFER, and the menu narrows
// because the token grew. These three run the exact reported reproduction -
// `cat al`, Tab, then a printable - against the real binary, because the
// defect was invisible to every layer below the wire: the retired F-29 filter
// narrowed the menu while the input line and the buffer still read `cat al`.
//
// HOW EACH HALF IS ASSERTED. The wire: a keystroke reaches the terminal as a
// one-character diff, so `cat alp` is made contiguous by forcing one full
// repaint with a resize - the report's own Ctrl-L check, in the one spelling
// the harness can trigger - and everything painted after its first contiguous
// appearance is the narrowed state, which is what makes "album.txt never
// again" a sound assertion on an append-only wire. The buffer: by RUNNING it -
// close the menu (Ctrl-G) or let a closed menu's Enter accept the line, and
// only execution reads the buffer itself, so `cat: alp: No such file` is the
// buffer speaking.
// ---------------------------------------------------------------------------

namespace {

// The reported reproduction's `$HOME`: two names agreeing on `al` and nothing
// further, so Tab on `cat al` opens the menu rather than inserting (F-30).
void make_al_files(const scratch_home& home) {
	std::ofstream album{home.path() + "/album.txt"};
	std::ofstream alpha{home.path() + "/alpha.txt"};
}

// Up to the open menu: prompt, `cd "$HOME"`, `cat al`, Tab, both names shown.
[[nodiscard]] bool menu_is_open(shell_on_a_pty& shell) {
	if (!shell.wait_for(kPrompt))
		return false;
	shell.type("cd \"$HOME\"\r");
	if (!shell.wait_for(kPrompt, 2))
		return false;
	shell.type("cat al");
	if (!shell.wait_for_uncoloured("cat al"))
		return false;
	shell.type("\t");
	return shell.wait_for_uncoloured("album.txt") && shell.wait_for_uncoloured("alpha.txt");
}

// A keystroke, then a forced full repaint at `columns` - in THAT order, which
// the wire alone does not promise (#358). The key goes through the pty's input
// queue and the SIGWINCH goes straight to the process, so a shell that was off
// the CPU when both arrived wakes with both pending and may serve the resize
// first: the repaint then shows the line BEFORE the key, and the key's own
// one-character diff follows it - the right final screen, but never the
// contiguous text the caller waits for, so the wait ran out its budget. Seen
// in 8 of 30 runs at load 25. Waiting for the key's diff (`marker`, a piece
// of text that diff must write and that the wire shows one more time once it
// has) before resizing makes the order the one the test means.
[[nodiscard]] bool type_then_repaint(shell_on_a_pty& shell, std::string_view key,
                                     std::string_view marker, unsigned short columns) {
	const std::size_t before = shell.count_of_uncoloured(marker);
	shell.type(key);
	if (!shell.wait_for_uncoloured(marker, before + 1))
		return false;
	shell.resize(columns);
	return true;
}

} // namespace

TEST(UiPtyCompletion, ALetterBehindTheNameKeepsItAndClosesTheMenu) {
	const scratch_home home{kRc};
	make_al_files(home);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(menu_is_open(shell)) << "saw: " << shell.seen();

	ASSERT_TRUE(type_then_repaint(shell, "p", "p", 100)) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for_uncoloured("cat album.txt p")) << "saw: " << shell.seen();
	const std::string plain = shell.uncoloured();
	EXPECT_EQ(plain.find("alpha.txt", plain.rfind("cat album.txt p")), std::string::npos)
		<< "the menu stayed; saw: " << shell.seen();

	// The list is gone, so Enter is the line's.
	shell.type("\r");
	EXPECT_TRUE(shell.wait_for_uncoloured("cat: p: No such file")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for(kPrompt, 3)) << "no prompt after the run; saw: " << shell.seen();
}

TEST(UiPtyCompletion, BackspaceBehindTheNameTakesItsSpaceAndClosesTheMenu) {
	const scratch_home home{kRc};
	make_al_files(home);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(menu_is_open(shell)) << "saw: " << shell.seen();
	shell.type("\x7fx\r");
	EXPECT_TRUE(shell.wait_for_uncoloured("cat: album.txtx: No such file")) << "saw: " << shell.seen();
}

// #492: a key the list does not bind closes it and does what it does without one,
// a bound function and a sequence included, in every menu and in both keymaps.
TEST(UiPtyCompletion, AKeyTheListDoesNotBindClosesItAndDoesItsOwnWork) {
	struct row {
		const char* keys;
		const char* runs;   // what the line then prints
	};
	for (const char* execution : kExecutionModes)
		for (const char* menu : {"select", "cycle", "list", "popup"})
			for (const char* keymap : {"-e", "-v"}) {
				const scratch_home home{
					std::string{kRc} + "bindkey " + keymap
					+ "\nput() { BUFFER='echo widget=1'; CURSOR=$#BUFFER; }\nzle -N put\n"
					  "bindkey '^X^P' put\nbindkey ',' put\n"};
				make_al_files(home);
				home.write_config("init.lua",
				                  std::string{"lesh.complete{ menu = '"} + menu
				                      + "' }\nfor _, map in ipairs{ 'emacs', 'vi_insert' } do lesh.keymap.set(map, 'ctrl+o',\n"
				                        "  function(buf) buf:replace(1, buf:len(), 'echo lua=1') end) end\n");
				shell_on_a_pty shell{home, "xterm-256color", execution};
				ASSERT_TRUE(shell.alive());
				ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();
				shell.type("cd \"$HOME\"\r");
				ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
				std::size_t prompts = 2;
				for (const row& one : std::initializer_list<row>{
						 {"\x15" "echo all=$((1+1))", "all=2"},
						 {"\x17\x17" "echo word=$((1+2))", "word=3"},
						 {"\x1b[Hecho home=$((2+2)) ", "home=4 cat al"},
						 {"\x1b[H\x05; echo end=$((2+3))", "end=5"},
						 {"\x18\x10", "widget=1"},
						 {",", "widget=1"},
						 {"\x0f", "lua=1"}}) {
					shell.type("cat al");
					const std::size_t lists = shell.count_of_uncoloured("alpha.txt");
					shell.type("\t");
					ASSERT_TRUE(shell.wait_for_uncoloured("alpha.txt", lists + 1))
						<< menu << keymap << " saw: " << shell.seen();
					const std::size_t times = shell.count_of_uncoloured(one.runs);
					shell.type(std::string{one.keys} + "\r");
					EXPECT_TRUE(shell.wait_for_uncoloured(one.runs, times + 1))
						<< menu << keymap << " " << one.runs << " saw: " << shell.seen();
					ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << "saw: " << shell.seen();
				}
			}
}

// ---------------------------------------------------------------------------
// #231: growth at the screen's last row. A frame that grows downward - a menu
// opening under a prompt that sits on the bottom row - must scroll the screen
// deliberately, frame and cursor together; ESC[B clamps there, and the menu
// painted over the input line ("the menu appeared too high", "hides the whole
// line"). The wire alone cannot say WHERE a byte landed, so this section owns
// the one thing `after_the_last_erase` deliberately is not: a model screen
// that replays the moves.
// ---------------------------------------------------------------------------

namespace {

// A model screen, replaying the wire the way a VT does: the blitter's floor
// (`\r`, ESC[nA/B/C, ESC[K, ESC[J, SGR - dropped - and `\n`, #231's one
// addition), plus autowrap with pending-wrap semantics and the scroll, because
// the scroll is the entire question this section asks. ESC[B clamps at the
// bottom row and `\n` scrolls there - the distinction under test.
class replayed_screen {
public:
	replayed_screen(std::string_view wire, std::uint16_t columns, std::uint16_t rows)
	    : _columns(columns), _rows(rows),
	      _cells(static_cast<std::size_t>(columns) * rows, " "),
	      _pens(static_cast<std::size_t>(columns) * rows) {
		feed(wire);
	}

	// The row's text with its colours (#462): `{2}` where indexed colour 2
	// begins, `{u1}` for underlined 1, `{}` back to none. Blanks have no colour,
	// as nobody sees one on them.
	[[nodiscard]] std::string painted_row(std::uint16_t at) const {
		std::string out;
		std::string pen;
		const std::size_t from = static_cast<std::size_t>(at) * _columns;
		for (std::size_t cell = from; cell < from + row(at).size(); ++cell) {
			if (_cells[cell] != " " && _pens[cell] != pen) {
				pen = _pens[cell];
				out += "{" + pen + "}";
			}
			out += _cells[cell];
		}
		return out;
	}

	// The row's text, trailing blanks trimmed. A cell holds a whole UTF-8
	// sequence, so a box-drawing glyph is one column here as it is on a VT.
	[[nodiscard]] std::string row(std::uint16_t at) const {
		std::string text;
		for (std::uint16_t column = 0; column < _columns; ++column)
			text += _cells[static_cast<std::size_t>(at) * _columns + column];
		while (!text.empty() && text.back() == ' ')
			text.pop_back();
		return text;
	}

	// The first row holding `needle`, or -1.
	[[nodiscard]] int row_holding(std::string_view needle) const {
		for (std::uint16_t at = 0; at < _rows; ++at)
			if (row(at).find(needle) != std::string::npos)
				return at;
		return -1;
	}

	[[nodiscard]] std::uint16_t cursor_row() const noexcept { return _row; }
	[[nodiscard]] std::uint16_t cursor_column() const noexcept { return _column; }

	// Every row on one line - the failure message a geometry assertion owes.
	[[nodiscard]] std::string dump() const {
		std::string out;
		for (std::uint16_t at = 0; at < _rows; ++at) {
			out += "[" + row(at) + "]";
		}
		return out;
	}

private:
	[[nodiscard]] std::string& cell(std::uint16_t row_at, std::uint16_t column_at) {
		return _cells[static_cast<std::size_t>(row_at) * _columns + column_at];
	}

	void scroll() {
		std::copy(_cells.begin() + _columns, _cells.end(), _cells.begin());
		std::fill(_cells.end() - _columns, _cells.end(), " ");
		std::copy(_pens.begin() + _columns, _pens.end(), _pens.begin());
	}

	// LF and the spent wrap share this: down one row, scrolling on the last.
	void down_or_scroll() {
		if (_row + 1 == _rows)
			scroll();
		else
			++_row;
	}

	// One glyph - a whole UTF-8 sequence - into one cell. Width one assumed,
	// which is true of everything these tests send (the box-drawing set is
	// narrow); a wide cluster would need the real measurer and no test here
	// sends one.
	void put(std::string_view glyph) {
		if (_pending_wrap) {
			down_or_scroll();
			_column = 0;
			_pending_wrap = false;
		}
		cell(_row, _column) = glyph;
		_pens[static_cast<std::size_t>(_row) * _columns + _column] =
			(_underlined ? "u" : "") + _colour;
		if (_column + 1 == _columns)
			_pending_wrap = true;  // the cursor holds the last column (DECAWM)
		else
			++_column;
	}

	// SGR, the part the theme's defaults use.
	void sgr(std::string_view parameters) {
		std::vector<std::string> all{""};
		for (const char byte : parameters) {
			if (byte == ';')
				all.emplace_back();
			else
				all.back() += byte;
		}
		for (std::size_t at = 0; at < all.size(); ++at) {
			if (all[at].empty() || all[at] == "0") {
				_colour.clear();
				_underlined = false;
			} else if (all[at] == "38" && at + 2 < all.size()) {
				_colour = all[at + 2];
				at += 2;
			} else if (all[at] == "39") {
				_colour.clear();
			} else if (all[at] == "4" || all[at] == "24") {
				_underlined = all[at] == "4";
			}
		}
	}

	void csi(char final, unsigned count, bool counted) {
		const unsigned n = counted ? (count == 0 ? 1 : count) : 1;
		switch (final) {
			case 'A':
				_row = n >= _row ? 0 : static_cast<std::uint16_t>(_row - n);
				_pending_wrap = false;
				break;
			case 'B':
				// THE CLAMP, deliberately: xterm's CUD stops at the bottom
				// margin. This is the byte's real behaviour and the reason the
				// defect painted where it did.
				_row = static_cast<std::uint16_t>(
					std::min<unsigned>(_row + n, _rows > 0 ? _rows - 1u : 0u));
				_pending_wrap = false;
				break;
			case 'C':
				_column = static_cast<std::uint16_t>(
					std::min<unsigned>(_column + n, _columns > 0 ? _columns - 1u : 0u));
				_pending_wrap = false;
				break;
			case 'D':
				_column = n >= _column ? 0 : static_cast<std::uint16_t>(_column - n);
				_pending_wrap = false;
				break;
			case 'K':
				for (std::uint16_t at = _column; at < _columns; ++at)
					cell(_row, at) = " ";
				break;
			case 'J':
				for (std::uint16_t at = _column; at < _columns; ++at)
					cell(_row, at) = " ";
				for (std::uint16_t below = static_cast<std::uint16_t>(_row + 1);
				     below < _rows; ++below)
					for (std::uint16_t at = 0; at < _columns; ++at)
						cell(below, at) = " ";
				break;
			default:
				break;  // SGR, visibility, bracketed paste: no cell moves
		}
	}

	void feed(std::string_view wire) {
		for (std::size_t at = 0; at < wire.size(); ++at) {
			const char byte = wire[at];
			if (byte == '\r') {
				_column = 0;
				_pending_wrap = false;
				continue;
			}
			if (byte == '\n') {
				down_or_scroll();
				_pending_wrap = false;
				continue;
			}
			if (byte == '\b') {
				if (_column > 0)
					--_column;
				_pending_wrap = false;
				continue;
			}
			if (byte == '\a' || byte == '\t')
				continue;
			if (byte != '\x1b') {
				const unsigned char lead = static_cast<unsigned char>(byte);
				if (lead >= 0x20) {
					// A UTF-8 sequence is ONE glyph in ONE cell: the lead byte
					// names its length, and splitting it across cells would put
					// a box-drawing character three columns wide.
					std::size_t length = 1;
					if ((lead & 0xE0) == 0xC0)
						length = 2;
					else if ((lead & 0xF0) == 0xE0)
						length = 3;
					else if ((lead & 0xF8) == 0xF0)
						length = 4;
					length = std::min(length, wire.size() - at);
					put(wire.substr(at, length));
					at += length - 1;
				}
				continue;
			}
			if (at + 1 >= wire.size())
				break;
			const char kind = wire[at + 1];
			if (kind == '[') {
				at += 2;
				const std::size_t parameters = at;
				unsigned count = 0;
				bool counted = false;
				while (at < wire.size() && !(wire[at] >= '@' && wire[at] <= '~')) {
					if (wire[at] >= '0' && wire[at] <= '9') {
						count = count * 10 + static_cast<unsigned>(wire[at] - '0');
						counted = true;
					}
					++at;
				}
				if (at < wire.size() && wire[at] == 'm')
					sgr(wire.substr(parameters, at - parameters));
				else if (at < wire.size())
					csi(wire[at], count, counted);
			} else if (kind == ']') {
				at += 2;
				const std::size_t body = at;
				while (at < wire.size() && wire[at] != '\a')
					++at;
				// A PROMPT START AWAY FROM COLUMN ZERO FRESH-LINES (#426), as
				// Ghostty and kitty do with shell integration on: the prompt
				// begins on a row of its own, below whatever the cursor was
				// after.
				if (wire.substr(body, at - body).starts_with("133;A")
				    && (_column != 0 || _pending_wrap)) {
					down_or_scroll();
					_column = 0;
					_pending_wrap = false;
				}
			} else {
				++at;
			}
		}
	}

	std::uint16_t _columns;
	std::uint16_t _rows;
	std::vector<std::string> _cells;
	std::vector<std::string> _pens;
	std::string _colour;
	bool _underlined = false;
	std::uint16_t _row = 0;
	std::uint16_t _column = 0;
	bool _pending_wrap = false;
};

// Replays the wire every drain until the screen satisfies `settled`, or the
// budget runs out. Predicate-shaped because a frame arrives in chunks: a
// needle can be on screen while the trailing cursor move is still in flight,
// and the assertions below are about geometry, cursor included.
template <typename Predicate>
[[nodiscard]] bool screen_reaches(shell_on_a_pty& shell, std::uint16_t columns,
                                  std::uint16_t rows, Predicate settled,
                                  std::chrono::milliseconds budget =
                                      std::chrono::seconds{10}) {
	const auto deadline = awake_clock::now() + budget;
	while (true) {
		if (settled(replayed_screen{shell.seen(), columns, rows}))
			return true;
		if (awake_clock::now() >= deadline)
			return false;
		shell.drain_for(std::chrono::milliseconds{25});
	}
}

} // namespace

TEST(UiPtyCompletion, AnAnswerSplitAcrossReadsWithTypeaheadAroundItIsOneAnswer) {
	const scratch_home home{kRc};
	home.write_config("init.lua",
	                  "lesh.complete{ menu = 'popup', popup = { placement = 'above' } }\n");
	with_al_files(home);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("cd \"$HOME\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	ASSERT_TRUE(asked_for_the_row(shell)) << "saw: " << shell.seen();
	// Keys before, between the halves of, and after the answer.
	shell.type("cat a");
	shell.type("\x1b[?2");
	shell.type("4;1R");
	shell.type("l");
	// On the screen: a frame may come between the writes, so the wire need not
	// hold `cat al` in one piece.
	ASSERT_TRUE(screen_reaches(shell, 500, 24, [](const replayed_screen& screen) {
		return screen.row_holding("lesh-test>cat al") >= 0;
	})) << "the typeahead was lost; saw: " << shell.seen();
	shell.type("\t");
	EXPECT_TRUE(shell.wait_for(kReserveOfTwo)) << "the answer was not read; saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("f album.txt")) << "saw: " << shell.seen();
	EXPECT_EQ(shell.seen().find("4;1R"), std::string::npos) << "the answer was typed";
}

TEST(UiPtyCompletion, AMenuOpeningOnTheScreensLastRowScrollsInsteadOfClimbing) {
	// The reproduction, exactly as reported: a 6x40 screen, filler output until
	// the prompt sits on the LAST row, then Tab over two candidates. The menu
	// needs a row the screen does not have below the prompt, so the paint must
	// scroll - one row, everything up together - and with the stale-origin
	// defect it did not: ESC[B clamped on the bottom row, the menu painted OVER
	// the input line, and the walk back up landed one row too high.
	const scratch_home home{kRc};
	make_al_files(home);
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 40, 6};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();

	shell.type("cd \"$HOME\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();

	// Seven lines on a six-row screen: wherever the prompt was, it is on the
	// last row afterwards.
	shell.type("printf 'f%s\\n' 1 2 3 4 5 6 7\r");
	ASSERT_TRUE(shell.wait_for_uncoloured("f7")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << "saw: " << shell.seen();

	shell.type("cat al");
	// The PRECONDITION, asserted rather than assumed: the input line is on the
	// screen's last row, or this test is not testing #231.
	ASSERT_TRUE(screen_reaches(shell, 40, 6, [](const replayed_screen& screen) {
		return screen.row_holding("lesh-test>cat al") == 5;
	})) << "the prompt never reached the last row; screen: "
	    << replayed_screen{shell.seen(), 40, 6}.dump();

	// Tab. The frame grows by one row at the bottom of the screen.
	shell.type("\t");
	const auto menu_below_the_line = [](const replayed_screen& screen) {
		return screen.row(4) == "lesh-test>cat album.txt"
		    && screen.row(5) == "album.txt  alpha.txt"
		    && screen.cursor_row() == 4 && screen.cursor_column() == 24;
	};
	EXPECT_TRUE(screen_reaches(shell, 40, 6, menu_below_the_line))
		<< "the input line did not survive the menu opening on the last row; screen: "
		<< replayed_screen{shell.seen(), 40, 6}.dump();
	// The scroll was exactly one row: the filler above moved up with the frame,
	// nothing above the prompt was painted over.
	EXPECT_EQ((replayed_screen{shell.seen(), 40, 6}.row_holding("f7")), 3)
		<< "screen: " << replayed_screen{shell.seen(), 40, 6}.dump();

	// THE FOLLOWING REPAINT TARGETS THE RIGHT ROW: swap the name, then close the
	// menu with a letter. The diff is computed against the scrolled frame, so the
	// edits land on the input line - a stale origin would put them a row too high.
	shell.type("\t");
	const auto swapped_in_place = [](const replayed_screen& screen) {
		return screen.row(4) == "lesh-test>cat alpha.txt"
		    && screen.row(5) == "album.txt  alpha.txt"
		    && screen.cursor_row() == 4 && screen.cursor_column() == 24;
	};
	EXPECT_TRUE(screen_reaches(shell, 40, 6, swapped_in_place))
		<< "screen: " << replayed_screen{shell.seen(), 40, 6}.dump();
	shell.type("p");
	const auto closed_in_place = [](const replayed_screen& screen) {
		return screen.row(4) == "lesh-test>cat alpha.txt p" && screen.row(5).empty()
		    && screen.cursor_row() == 4 && screen.cursor_column() == 25;
	};
	EXPECT_TRUE(screen_reaches(shell, 40, 6, closed_in_place))
		<< "the repaint after the scroll missed its row; screen: "
		<< replayed_screen{shell.seen(), 40, 6}.dump();
}

// An init.lua reactor that opens a six-row box while the whole line is `lesh`
// (#270). lesh draws no overlay of its own, so the tests bring one.
constexpr std::string_view kBoxLua =
	"lesh.reactor{ name = 'sample_box', events = { 'buffer_changed', 'cursor_moved' },\n"
	"  run = function(req)\n"
	"    if req:text() ~= 'lesh' then return end\n"
	"    req:overlay(1, 'one\\ntwo\\nthree\\nfour\\nlast-box-row\\nsix')\n"
	"  end }\n";

// The needle a replayed screen is asked about, on the box's fifth row. No run
// of two spaces, so the blitter never skips across it with a cursor move.
constexpr std::string_view kBoxRow = "last-box-row";

TEST(UiPty, TheOverlayOpeningOnTheScreensLastRowScrollsAndTheInputLineSurvives) {
	// THE OWNER'S #232 COMPLAINT, pinned at #231's geometry and with #270's
	// real box: at the bottom of the screen the box used to "hide the whole
	// line" - ESC[B clamped, the box painted over the input row. With #231's
	// fix the box's rows are brought into existence with `\n` each - a
	// deliberate scroll of the whole box height, frame and cursor together -
	// so the input line rides up and the box opens under it.
	const scratch_home home{kRc};
	home.write_config("init.lua", kBoxLua);
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 40, 10};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();

	// Nine lines on a ten-row screen: wherever the prompt was, it is on the
	// last row afterwards.
	shell.type("printf 'f%s\\n' 1 2 3 4 5 6 7 8 9\r");
	ASSERT_TRUE(shell.wait_for_uncoloured("f9")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
	ASSERT_TRUE(screen_reaches(shell, 40, 10, [](const replayed_screen& screen) {
		return screen.row_holding("lesh-test>") == 9;
	})) << "the prompt never reached the last row; screen: "
	    << replayed_screen{shell.seen(), 40, 10}.dump();

	// The text is six rows, so its box is eight: the paint scrolls
	// exactly eight - everything up together.
	shell.type("lesh");
	const auto box_below_the_line = [](const replayed_screen& screen) {
		return screen.row_holding("lesh-test>lesh") == 1
		    && screen.row_holding("╭") == 2
		    && screen.row_holding(kBoxRow) == 7
		    && screen.row_holding("╰") == 9
		    && screen.cursor_row() == 1 && screen.cursor_column() == 14;
	};
	EXPECT_TRUE(screen_reaches(shell, 40, 10, box_below_the_line))
		<< "the input line did not survive the box opening on the last row; screen: "
		<< replayed_screen{shell.seen(), 40, 10}.dump();
	EXPECT_EQ((replayed_screen{shell.seen(), 40, 10}.row_holding("f9")), 0)
		<< "screen: " << replayed_screen{shell.seen(), 40, 10}.dump();

	// THE FOLLOWING REPAINT TARGETS THE RIGHT ROW: one more keystroke, the box
	// leaves, and the shrink repaints against the scrolled frame - the edit
	// lands on the input line and the box rows are erased below it.
	shell.type("x");
	const auto box_gone_in_place = [](const replayed_screen& screen) {
		return screen.row(1).find("lesh-test>leshx") != std::string::npos
		    && screen.row_holding(kBoxRow) == -1 && screen.row_holding("╭") == -1
		    && screen.cursor_row() == 1 && screen.cursor_column() == 15;
	};
	EXPECT_TRUE(screen_reaches(shell, 40, 10, box_gone_in_place))
		<< "the repaint after the scroll missed its row; screen: "
		<< replayed_screen{shell.seen(), 40, 10}.dump();
}

// AN OVERLAY ON THE REAL BINARY, IN BOTH EXECUTION MODES (#270). The
// rc defines `lesh` as a function so Enter over the box has something to run
// whose output says it ran.
constexpr std::string_view kBoxRc =
	"PS1='lesh-test>'\nlesh() { echo ran-$((1 + 1)); }\n";

TEST(UiPtyExecution, AnOverlayShowsLeavesIsDismissedAndNeverEatsEnterInBothModes) {
	constexpr const char* kModes[] = {nullptr, "inline"};
	for (const char* execution : kModes) {
		const char* const mode = execution == nullptr ? "on_a_fiber" : execution;
		const scratch_home home{kBoxRc};
		home.write_config("init.lua", kBoxLua);
		shell_on_a_pty shell{home, "xterm-256color", execution, 80, 24};
		ASSERT_TRUE(shell.alive()) << mode;
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode << "; saw: " << shell.seen();

		const auto box_is = [&](bool shown, std::string_view line) {
			return screen_reaches(shell, 80, 24, [&](const replayed_screen& screen) {
				const int typed = screen.row_holding(std::string{"lesh-test>"}.append(line));
				if (typed < 0 || screen.row(static_cast<std::uint16_t>(typed))
				                     != std::string{"lesh-test>"}.append(line))
					return false;
				return (screen.row_holding(kBoxRow) >= 0) == shown;
			});
		};

		// Typing `lesh` shows the box.
		shell.type("lesh");
		EXPECT_TRUE(box_is(true, "lesh"))
			<< mode << ": the box never showed; screen: "
			<< replayed_screen{shell.seen(), 80, 24}.dump();

		// One more character clears it.
		shell.type("x");
		EXPECT_TRUE(box_is(false, "leshx"))
			<< mode << ": the box outlived the word; screen: "
			<< replayed_screen{shell.seen(), 80, 24}.dump();

		// Backspace is a new generation of `lesh`, and the box is back.
		shell.type("\x7f");
		EXPECT_TRUE(box_is(true, "lesh"))
			<< mode << ": the box did not come back; screen: "
			<< replayed_screen{shell.seen(), 80, 24}.dump();

		// Escape dismisses it and leaves the line alone.
		shell.type("\x1b");
		EXPECT_TRUE(box_is(false, "lesh"))
			<< mode << ": Escape did not dismiss the box; screen: "
			<< replayed_screen{shell.seen(), 80, 24}.dump();

		// Back again, and Enter over the box still runs the line.
		shell.type("x\x7f");
		EXPECT_TRUE(box_is(true, "lesh"))
			<< mode << ": the box did not come back; screen: "
			<< replayed_screen{shell.seen(), 80, 24}.dump();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("ran-2"))
			<< mode << ": Enter over the box did not run the line; saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, 2)) << mode << "; saw: " << shell.seen();
		EXPECT_TRUE(screen_reaches(shell, 80, 24, [](const replayed_screen& screen) {
			return screen.row_holding("ran-2") >= 0 && screen.row_holding(kBoxRow) == -1;
		})) << mode << ": the box outlived its line; screen: "
		    << replayed_screen{shell.seen(), 80, 24}.dump();
	}
}

// ===========================================================================
// `bind -x`, ON THE REAL BINARY, IN BOTH MODES (#186)
// ===========================================================================
//
// A key bound to a shell function runs it THE WAY AN ACCEPTED LINE RUNS - on the
// execution fiber by default, on the host's stack under `LESH_EXECUTION=inline`
// - so every case here runs in both, as the rest of this section does.
//
// THE KEYS have no meaning to the terminal driver: Ctrl-O (VDISCARD), Ctrl-R
// (VREPRINT) and Ctrl-Y (VDSUSP) are claimed by the line discipline on this
// platform in some of the modes the shell passes through, so a case bound to
// them measures the driver.
//
// THE FAKE TUI is atuin's shape (`atuin.zsh`) with nothing of atuin's in it: it
// draws on standard error, which is the terminal, and hands its answer back
// through a `$( )` that the function itself writes - the host captures nothing.

namespace {

const std::string kBindRc =
	"PS1='lesh-test>'\n"
	"pick() {\n"
	"  printf 'tui-%s\\n' drawn >&2\n"
	"  out=$(printf 'echo picked-%s' \"$((1 + 1))\")\n"
	"  RBUFFER=\n"
	"  LBUFFER=$out\n"
	"}\n"
	"show() { printf 'saw-[%s]-[%s]-%s\\n' \"$LBUFFER\" \"$RBUFFER\" \"$CURSOR\" >&2; }\n"
	"slow() { " + announced("sleep 30") + "; LBUFFER='echo never'; }\n"
	"slowsub() { out=$(" + announced("sleep 30") + "); echo \"went-on-$((1 + 1))\" >&2; LBUFFER='echo never'; }\n"
	"bind -x '<C-t>' pick\n"
	"bind -x '<C-]>' show\n"
	"bind -x '<C-g>' slow\n"
	"bind -x '<C-n>' slowsub\n"
	"bind -x '<C-p>' nosuch\n";

} // namespace

TEST(UiPtyExecution, ABoundFunctionDrawsAndItsLineRunsOnEnterInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kBindRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		// A status to keep: the key must not change it.
		shell.type("false\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);

		shell.type("draft words");
		ASSERT_TRUE(shell.wait_for_uncoloured("draft words")) << mode_name(execution);
		shell.type("\x14");   // Ctrl-T
		EXPECT_TRUE(shell.wait_for("tui-drawn"))
			<< mode_name(execution) << ": the function never drew; saw: " << shell.seen();
		// THE REPAINT: a fresh prompt, holding what the function left.
		EXPECT_TRUE(shell.wait_for(kPrompt, 3))
			<< mode_name(execution) << ": no repaint after the function; saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for_uncoloured("echo picked-2"))
			<< mode_name(execution) << ": LBUFFER did not land; saw: " << shell.seen();

		// And Enter runs THAT line - the draft is gone, replaced whole.
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("picked-2\r\n"))
			<< mode_name(execution) << ": the edited line did not run; saw: " << shell.seen();
		EXPECT_EQ(shell.count_of_uncoloured("draft words"), 1u) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << mode_name(execution);

		// `$?` before the key was `false`'s 1, and `echo picked-2` made it 0 -
		// so ask about it with a key BETWEEN two commands: `false`, the key,
		// then the status.
		shell.type("false\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 5)) << mode_name(execution);
		shell.type("echo st=$?");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo st=$?")) << mode_name(execution);
		shell.type("\x02\x02");   // two to the left, so the read sees both halves
		shell.type("\x1d");       // Ctrl-]: `show`
		EXPECT_TRUE(shell.wait_for("saw-[echo st=]-[$?]-8"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 6)) << mode_name(execution);
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("st=1"))
			<< mode_name(execution) << ": the key changed `$?`; saw: " << shell.seen();

		// Outside a bound function the four are unset and a write is refused.
		shell.type("echo out=${BUFFER-unset}; BUFFER=x\r");
		EXPECT_TRUE(shell.wait_for("out=unset")) << mode_name(execution);
		EXPECT_TRUE(shell.wait_for("BUFFER: not editing"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ControlCInsideABoundFunctionLeavesTheShellAliveInBothModes) {
	// The terminal is handed over exactly as for a foreground command, so Ctrl-C
	// reaches the child - and the shell, like after any interrupted command,
	// comes back to a prompt with the rest of the function abandoned.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kBindRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("kept");
		ASSERT_TRUE(shell.wait_for_uncoloured("kept")) << mode_name(execution);
		shell.type("\x07");   // Ctrl-G: `slow`, a `sleep 30` in the foreground
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": no prompt after Ctrl-C in a bound function; saw: "
			<< shell.seen();
		EXPECT_EQ(shell.count_of_uncoloured("echo never"), 0u)
			<< mode_name(execution) << ": the interrupt did not abandon the function; saw: "
			<< shell.seen();

		shell.type("\x15" "echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ControlCInABoundFunctionsCommandSubstitutionAbandonsTheFunctionInBothModes) {
	// atuin's shape: the child is inside `$( )`, in the shell's own process
	// group - the terminal's foreground group (#237) - so Ctrl-C reaches the
	// child AND the shell. zsh 5.9, measured with the same function as a zle
	// widget: the `sleep` dies at once, the rest of the widget does not run
	// (LBUFFER is never written), and the shell is back at a prompt. A real TUI
	// reads Ctrl-C as a key in raw mode and never sees the signal; this is the
	// canonical-mode child that does.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kBindRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("\x0e");   // Ctrl-N: `slowsub`, a `$(sleep 30)`
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x03");
		// WELL INSIDE THE THIRTY SECONDS: the child died rather than being waited out.
		ASSERT_TRUE(shell.wait_for(kPrompt, 2))
			<< mode_name(execution) << ": no prompt soon after Ctrl-C in a bound function; saw: "
			<< shell.seen();
		std::this_thread::sleep_for(std::chrono::milliseconds{300});
		EXPECT_EQ(shell.count_of("went-on-2"), 0u)
			<< mode_name(execution) << ": the function ran on past the interrupt; saw: "
			<< shell.seen();
		EXPECT_EQ(shell.count_of_uncoloured("echo never"), 0u)
			<< mode_name(execution) << ": the function wrote LBUFFER after the interrupt; saw: "
			<< shell.seen();

		shell.type("\x15" "echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// ===========================================================================
// A `$( )` child reads the terminal (#237)
// ===========================================================================
//
// zsh's behaviour everywhere, the owner's decision, reversing #160's "a command
// substitution that reads the tty fails cleanly". The child stays in the
// shell's process group, which at a prompt, in an rc file and in a bound
// function is the terminal's foreground group. Every outcome below was measured
// against zsh 5.9 (and bash, where it agrees) over a pty first.

namespace {

// atuin's widget shape around a TUI that READS A KEY LINE: it draws on its
// stdout, `head -1` reads the terminal (fd 0 is the tty, as it is for atuin),
// and the answer goes to its stderr - which `3>&1 1>&2 2>&3` turns into the
// substitution's pipe.
constexpr std::string_view kTuiRc =
	"PS1='lesh-test>'\n"
	"tui() { printf 'tui-%s\\n' drawn; head -1 >&2; }\n"
	"_pick() {\n"
	"  output=$(tui 3>&1 1>&2 2>&3)\n"
	"  leshper reset-prompt\n"
	"  RBUFFER=''\n"
	"  LBUFFER=$output\n"
	"  leshper accept-line\n"
	"}\n"
	"bind -x '<C-t>' _pick\n";

} // namespace

TEST(UiPtyExecution, ACommandSubstitutionReadsATypedLineAtThePromptInBothModes) {
	// `x=$(head -1)` was `head: -: Input/output error` while the child had a
	// group of its own; zsh and bash read the line.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("x=$(" + announced("head -1") + "); echo \"got-[$x]-$((1 + 1))\"\r");
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("typed-line\r");
		EXPECT_TRUE(shell.wait_for("got-[typed-line]-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("Input/output error"), 0u)
			<< mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);

		shell.type("echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ATuiInABoundFunctionsCommandSubstitutionReadsTheTerminalInBothModes) {
	// The ticket's own case: atuin's stock `output=$(... 3>&1 1>&2 2>&3)` in a
	// `bind -x` function hung on a stopped `stty`. Here the TUI reads the line
	// the user types, the function puts it on the line and accepts it.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kTuiRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("\x14");   // Ctrl-T: `_pick`
		ASSERT_TRUE(shell.wait_for("tui-drawn"))
			<< mode_name(execution) << ": the TUI never drew; saw: " << shell.seen();
		std::this_thread::sleep_for(std::chrono::milliseconds{200});
		shell.type("echo tui-$((2 + 5))\r");
		EXPECT_TRUE(shell.wait_for("tui-7\r\n"))
			<< mode_name(execution) << ": the line the TUI read did not run; saw: "
			<< shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, 3))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("Input/output error"), 0u)
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ControlCInACommandSubstitutionAbandonsTheLineInBothModes) {
	// zsh and bash over a pty, no INT trap: the `sleep` dies at once, the
	// command the substitution belongs to does NOT run, nor does anything after
	// it on the line, nor a later `$( )` in the same command; `$?` is 130 in
	// bash and in lesh's existing rule for an interrupted line (zsh says 2).
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;

		const auto interrupt = [&](const std::string& line) {
			shell.type(line + "\r");
			// One command per prompt so far, so this one's is the `prompts`th.
			EXPECT_TRUE(shell.wait_until_up(prompts))
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
			shell.type("\x03");
			++prompts;
			// Well inside the thirty seconds: the child died rather than being waited out.
			EXPECT_TRUE(shell.wait_for(kPrompt, prompts))
				<< mode_name(execution) << ": no prompt soon after Ctrl-C in `" << line
				<< "`; saw: " << shell.seen();
			// And no second prompt: the SIGINT the shell also received was the
			// command's, not the next prompt's (#241).
			shell.drain_for(std::chrono::milliseconds{300});
			EXPECT_EQ(shell.count_of(kPrompt), prompts)
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
		};

		const std::string sleeping = announced("sleep 30");
		interrupt("x=$(" + sleeping + "); echo $((1 + 1))-ran-anyway");
		// The forked fallback, whose `sleep` replaces the child (#289).
		interrupt("x=$(:; " + sleeping + "); echo $((1 + 1))-ran-anyway");
		interrupt("echo \"[$(" + sleeping + ")]-$((1 + 1))\" \"$(echo second-$((1 + 1)) >&2)\"");
		interrupt("f() { x=$(" + sleeping + "); echo in-f-$((1 + 1)); }; f; echo next-$((1 + 1))");
		EXPECT_EQ(shell.count_of("2-ran-anyway"), 0u)
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("]-2"), 0u)
			<< mode_name(execution) << ": the command around the `$( )` ran; saw: "
			<< shell.seen();
		EXPECT_EQ(shell.count_of("second-2"), 0u)
			<< mode_name(execution) << ": a later `$( )` ran; saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("in-f-2"), 0u) << mode_name(execution);
		EXPECT_EQ(shell.count_of("next-2"), 0u) << mode_name(execution);

		shell.type("echo status=$?\r");
		EXPECT_TRUE(shell.wait_for("status=130"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ControlCInACommandSubstitutionFiresTheIntTrapAndTheLineGoesOnInBothModes) {
	// zsh and bash alike: with a trap, the trap runs and the command goes on
	// with the substitution's status, 130.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("trap 'echo caught-$((1 + 1))' INT\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("x=$(" + announced("sleep 30") + "); echo after-st=$?-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x03");
		EXPECT_TRUE(shell.wait_for("caught-2")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("after-st=130-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #493: what has no end meets the memory limit. The line fails, its producer is
// ended and reaped, and the prompt goes on with the memory it had. The producers
// here write 40 MB against 8.
TEST(UiPtyExecution, AValuePastTheMemoryLimitFailsItsLineAndThePromptGoesOn) {
	for (const char* execution : kExecutionModes) {
		for (const char* subshell : {"", "fork"}) {
			SCOPED_TRACE(std::string{mode_name(execution)} + " LESH_SUBSHELL=" + subshell);
			const scratch_home home{kRc};
			::setenv("LESH_MEMORY_LIMIT", "8388608", 1);
			if (*subshell != '\0')
				::setenv("LESH_SUBSHELL", subshell, 1);
			shell_on_a_pty shell{home, "xterm-256color", execution};
			::unsetenv("LESH_SUBSHELL");
			::unsetenv("LESH_MEMORY_LIMIT");
			ASSERT_TRUE(shell.alive());
			ASSERT_TRUE(shell.wait_for(kPrompt));
			std::size_t prompts = 1;
			std::size_t said = 0;
			for (const char* line :
			     {"x=$(head -c 40000000 /dev/zero)", "x=$(echo a; head -c 40000000 /dev/zero)",
			      "x=aaaaaaaaaaaaaaaa; while :; do x+=$x; done"}) {
				SCOPED_TRACE(line);
				shell.type(std::string{line} + "; echo $((1 + 1))-ran-anyway\r");
				ASSERT_TRUE(shell.wait_for("too large: the shell may hold 8 MiB", ++said))
					<< shell.seen();
				ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << shell.seen();
			}
			// `read` in a pipeline is a child of the prompt's, and only it fails.
			shell.type("head -c 40000000 /dev/zero | tr '\\0' a | read x\r");
			ASSERT_TRUE(shell.wait_for("input: too large", 1)) << shell.seen();
			ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << shell.seen();
			// The editor is in order: a key in the middle of the line, and no child.
			shell.type("x=$(head -c 1000000 /dev/zero | tr '\\0' a); jobs; echo ${#}-fine\x1b[D");
			shell.type("\x1b[D\x1b[D\x1b[D\x1b[D\x1b[Dx\r");
			EXPECT_TRUE(shell.wait_for("1000000-fine")) << shell.seen();
			EXPECT_EQ(shell.count_of("2-ran-anyway"), 0u) << shell.seen();
		}
	}
}

TEST(UiPtyExecution, ControlCEndsALargeCapture) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{kRc};
		::setenv("LESH_MEMORY_LIMIT", "33554432", 1);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		::unsetenv("LESH_MEMORY_LIMIT");
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt));
		// Large blocks are held, and more is awaited.
		shell.type("x=$(/bin/sh -c 'head -c 5000000 /dev/zero; echo up-$((1 + 1)) >&2; "
		           "exec sleep 60'); echo $((1 + 1))-ran-anyway\r");
		ASSERT_TRUE(shell.wait_until_up()) << shell.seen();
		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
		shell.type("echo status=$?\r");
		EXPECT_TRUE(shell.wait_for("status=130")) << shell.seen();
		EXPECT_EQ(shell.count_of("2-ran-anyway"), 0u) << shell.seen();
	}
}

TEST(UiPtyExecution, ControlCInALayeredCommandSubstitutionActsAsInAForkedOneInBothModes) {
	// #331 phase 3: a body of shell code runs in a layer of the shell itself,
	// so no child is there to die of the SIGINT. The layer ends the body as
	// the child ended, and the shell does what it did after reaping one: with
	// no trap the line is abandoned and `$?` is 130; with a trap the trap runs
	// and the line goes on with 130. Each case twice, the second under
	// LESH_SUBSHELL=fork, whose answer is the reference.
	for (const char* execution : kExecutionModes) {
		for (const bool fork_lane : {false, true}) {
			const scratch_home home{kRc};
			// Read once at startup, from the environment the child inherits.
			if (fork_lane)
				::setenv("LESH_SUBSHELL", "fork", 1);
			else
				::unsetenv("LESH_SUBSHELL");
			shell_on_a_pty shell{home, "xterm-256color", execution};
			::unsetenv("LESH_SUBSHELL");
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
			std::size_t prompts = 1;
			const std::string lane = fork_lane ? " LESH_SUBSHELL=fork" : "";

			// The mark is printed inside the layer: writing to fd 2 does not fork it.
			const std::string busy = "x=$(" + std::string{kSayUp} + "while :; do :; done); ";
			shell.type(busy + "echo $((1 + 1))-ran-anyway\r");
			ASSERT_TRUE(shell.wait_until_up())
				<< mode_name(execution) << lane << ": saw: " << shell.seen();
			shell.type("\x03");
			++prompts;
			EXPECT_TRUE(shell.wait_for(kPrompt, prompts))
				<< mode_name(execution) << lane << ": saw: " << shell.seen();
			shell.drain_for(std::chrono::milliseconds{300});
			EXPECT_EQ(shell.count_of(kPrompt), prompts)
				<< mode_name(execution) << lane << ": saw: " << shell.seen();
			EXPECT_EQ(shell.count_of("2-ran-anyway"), 0u)
				<< mode_name(execution) << lane << ": saw: " << shell.seen();
			shell.type("echo status=$?\r");
			++prompts;
			EXPECT_TRUE(shell.wait_for("status=130"))
				<< mode_name(execution) << lane << ": saw: " << shell.seen();
			ASSERT_TRUE(shell.wait_for(kPrompt, prompts)) << shell.seen();

			shell.type("trap 'echo caught-$((1 + 1))' INT\r");
			++prompts;
			ASSERT_TRUE(shell.wait_for(kPrompt, prompts)) << shell.seen();
			shell.type(busy + "echo after-st=$?-$((1 + 1))\r");
			ASSERT_TRUE(shell.wait_until_up(2))
				<< mode_name(execution) << lane << ": saw: " << shell.seen();
			shell.type("\x03");
			EXPECT_TRUE(shell.wait_for("caught-2"))
				<< mode_name(execution) << lane << ": saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for("after-st=130-2"))
				<< mode_name(execution) << lane << ": saw: " << shell.seen();
		}
	}
}

TEST(UiPtyExecution, ControlCInACommandSubstitutionsRawModeTuiIsItsKeyInBothModes) {
	// A TUI in raw mode reads Ctrl-C as a byte and no signal is sent: it exits on
	// its own terms, and zsh and bash both carry the line on with its status.
	// The TUI here is `stty raw` and a one-byte `dd`, exiting 130 on ^C as fzf
	// and atuin do.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type(
			"x=$(sh -c 's=$(stty -g); stty raw -echo; echo ready-$((1 + 1)) >&2;"
			" c=$(dd bs=1 count=1 2>/dev/null); stty \"$s\";"
			" [ \"$c\" = \"$(printf \"\\003\")\" ] && exit 130; exit 0');"
			" echo after-st=$?-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("ready-2"))
			<< mode_name(execution) << ": the TUI never started; saw: " << shell.seen();
		std::this_thread::sleep_for(std::chrono::milliseconds{100});
		shell.type("\x03");
		EXPECT_TRUE(shell.wait_for("after-st=130-2", 1, std::chrono::seconds{3}))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ControlZInACommandSubstitutionStopsNothingInBothModes) {
	// zsh and bash: the child keeps the shell's ignored SIGTSTP through exec, so
	// `x=$(sleep 1)` finishes its second and the line goes on - nothing is
	// stopped and nothing is reported. What lesh owes at minimum is not to stop
	// itself or hang, and this is that and zsh's answer at once.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("x=$(" + announced("sleep 1") + " | cat); echo after-st=$?-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_until_up()) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x1a");   // Ctrl-Z
		EXPECT_TRUE(shell.wait_for("after-st=0-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		// And the forked fallback, whose `sleep` replaces the child (#289).
		shell.type("x=$(:; " + announced("sleep 1") + "); echo after-fb=$?-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_until_up(2)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x1a");   // Ctrl-Z
		EXPECT_TRUE(shell.wait_for("after-fb=0-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);
		EXPECT_EQ(shell.count_of("stopped"), 0u)
			<< mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo alive-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("alive-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ACommandSubstitutionInTheRcFileReadsTheTerminalInBothModes) {
	// zsh reads it from `.zshrc` the same way: the rc runs before the first
	// prompt with the shell in the terminal's foreground group.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{"PS1='lesh-test>'\n"
		                        "echo rc-up; x=$(head -1); echo \"rc-got-[$x]-$((1 + 1))\"\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("rc-up")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("from-rc\r");
		EXPECT_TRUE(shell.wait_for("rc-got-[from-rc]-2"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
	}
}

// ===========================================================================
// #374's two host actions: `edit-command-line` and `clear-screen`
// ===========================================================================

TEST(UiPty, EditCommandLineRunsTheEditorOnTheLineAndTakesBackWhatItWrote) {
	// The "editor" reads the line it was handed and writes a longer one back,
	// with arithmetic in it so the line on screen and what it prints differ.
	const scratch_home home{kRc};
	const std::string editor = home.path() + "/editor.sh";
	{
		std::ofstream script{editor};
		script << "#!/bin/sh\n"
		          "read line < \"$1\"\n"
		          "printf '%s; echo edited-$((40 + 2))\\n\\n' \"$line\" > \"$1\"\n";
	}
	ASSERT_EQ(::chmod(editor.c_str(), 0755), 0);
	{
		std::ofstream rc{home.path() + "/.leshrc", std::ios::app};
		rc << "unset VISUAL\nEDITOR='" << editor << "'\n";
	}
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("echo before-$((1 + 1))");
	ASSERT_TRUE(shell.wait_for_uncoloured("before-$((1 + 1))"));
	shell.type("\x18\x05");   // Ctrl-X Ctrl-E
	ASSERT_TRUE(shell.wait_for_uncoloured("echo edited-$((40 + 2))")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	// The trailing newlines went; the line runs once, as one line.
	shell.type("\r");
	EXPECT_TRUE(shell.wait_for("before-2")) << shell.seen();
	EXPECT_TRUE(shell.wait_for("edited-42")) << shell.seen();

	// Alt-e is the same action, and `$VISUAL` wins over `$EDITOR`.
	const std::string visual = home.path() + "/visual.sh";
	{
		std::ofstream script{visual};
		script << "#!/bin/sh\nprintf 'echo visual-$((5 + 5))\\n' > \"$1\"\n";
	}
	ASSERT_EQ(::chmod(visual.c_str(), 0755), 0);
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	shell.type("VISUAL='" + visual + "'\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << shell.seen();
	shell.type("dropped\x1b" "e");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo visual-$((5 + 5))")) << shell.seen();
	shell.type("\r");
	EXPECT_TRUE(shell.wait_for("visual-10")) << shell.seen();
}

// #418: the same from a .zshrc's lines, and the temporary file is private and
// gone on every way out: an editor that fails, one that removes it, a Ctrl-C
// and a SIGHUP to the shell. The editor does not feel a Ctrl-Z.
TEST(UiPty, EditCommandLineLeavesNoFileBehind) {
	const scratch_home home{kRc};
	const std::string files = home.path() + "/files";
	ASSERT_EQ(::mkdir(files.c_str(), 0700), 0);
	const std::string editor = home.path() + "/editor.sh";
	{
		std::ofstream script{editor};
		script << "#!/bin/sh\n"
		          "read line < \"$1\"\n"
		          "case $line in\n"
		          "*slow*) echo editing-$((40 + 2)); n=0; while [ $n -lt 600 ]; do sleep 0.05; n=$((n + 1)); done ;;\n"
		          "*fail*) echo 'echo failed-$((3 + 4))' > \"$1\"; exit 3 ;;\n"
		          "*stop*) echo stopping-$((40 + 2)); read go; echo 'echo went-$((2 + 3))' > \"$1\" ;;\n"
		          "*gone*) rm \"$1\" ;;\n"
		          "*) echo \"echo mode-$(ls -l \"$1\" | cut -c1-10)\" > \"$1\" ;;\n"
		          "esac\n";
	}
	ASSERT_EQ(::chmod(editor.c_str(), 0755), 0);
	{
		std::ofstream rc{home.path() + "/.leshrc", std::ios::app};
		rc << "unset VISUAL\nEDITOR='" << editor << "'\nTMPDIR='" << files
		   << "'\nautoload -Uz edit-command-line; zle -N edit-command-line; "
		      "bindkey '^X^E' edit-command-line\n";
	}
	const auto left = [&] {
		std::size_t count = 0;
		for ([[maybe_unused]] const auto& one : std::filesystem::directory_iterator{files})
			++count;
		return count;
	};
	const auto emptied = [&] {
		for (int tries = 0; tries < 600 && left() != 0; ++tries)
			std::this_thread::sleep_for(std::chrono::milliseconds{50});
		return left() == 0;
	};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	// Not Ctrl-Y: macOS makes a Ctrl-Z of it while a command runs.
	const std::string key = "\x18\x05";

	shell.type("line" + key);
	ASSERT_TRUE(shell.wait_for_uncoloured("echo mode--rw-------")) << shell.seen();
	EXPECT_EQ(left(), 0u);
	shell.type("\x15" "fail" + key);
	ASSERT_TRUE(shell.wait_for_uncoloured("echo failed-$((3 + 4))")) << shell.seen();
	EXPECT_EQ(left(), 0u);
	shell.type("\x15" "stop" + key);
	ASSERT_TRUE(shell.wait_for("stopping-42")) << shell.seen();
	shell.type("\x1a" "\r");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo went-$((2 + 3))")) << shell.seen();
	EXPECT_EQ(left(), 0u);
	shell.type("\x15" "gone" + key);
	// The fifth prompt: the shell has the terminal again, so the Ctrl-U is its key.
	ASSERT_TRUE(shell.wait_for(kPrompt, 5)) << shell.seen();
	shell.type("\x15" "echo after-$((4 + 4))\r");
	ASSERT_TRUE(shell.wait_for("after-8") && shell.wait_for(kPrompt, 6) && shell.wait_until_editing())
		<< shell.seen();
	EXPECT_EQ(left(), 0u);
	shell.type("slow" + key);
	ASSERT_TRUE(shell.wait_for("editing-42")) << shell.seen();
	EXPECT_EQ(left(), 1u);
	shell.type("\x03");
	ASSERT_TRUE(emptied());
	ASSERT_TRUE(shell.wait_for(kPrompt, 7) && shell.wait_until_editing()) << shell.seen();
	shell.type("\x15" "slow" + key);
	ASSERT_TRUE(shell.wait_for("editing-42", 2)) << shell.seen();
	ASSERT_EQ(::kill(shell.child(), SIGHUP), 0);
	EXPECT_TRUE(emptied());
}

// `$WORDCHARS` is pushed to the editor when the shell writes it (#374): Alt-b
// stops where the value says from the next line on, and unset is the default.
// The `$((7))` makes what the line prints differ from what was typed.
TEST(UiPty, WordcharsWrittenByTheShellMovesAltBsStop) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	// A digit per round, so each round's line and output are its own.
	const auto round = [&shell](char digit) {
		const std::string typed = std::string{"$(("} + digit + "))-ab/cd";
		shell.type("echo " + typed);
		EXPECT_TRUE(shell.wait_for_uncoloured(typed)) << shell.seen();
		shell.type("\x1b" "bX\r");
	};
	round('7');
	EXPECT_TRUE(shell.wait_for("X7-ab/cd"))
		<< "the default set holds $ ( ) - /: one word" << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();

	shell.type("WORDCHARS=''\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	round('8');
	EXPECT_TRUE(shell.wait_for("8-ab/Xcd")) << "empty: the slash separates" << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << shell.seen();

	shell.type("unset WORDCHARS\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 5)) << shell.seen();
	round('9');
	EXPECT_TRUE(shell.wait_for("X9-ab/cd")) << "unset is the default again" << shell.seen();
}

// `lesh.opt.wordchars` writes the same table (#375), and between it and
// `$WORDCHARS` the later write wins - in either order, within one command line.
// `setwc` is the Lua door at command time.
TEST(UiPty, WordcharsFromLuaAndFromTheVariableTheLaterWins) {
	const scratch_home home{""};
	home.write_config("init.lua",
	                  "lesh.var.PS1 = 'lesh-test>'\n"
	                  "lesh.opt.wordchars = ''\n"
	                  "lesh.builtin('setwc', function(argv)\n"
	                  "  lesh.opt.wordchars = argv[2] or ''\n"
	                  "  return 0\n"
	                  "end)\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();

	const auto round = [&shell](char digit) {
		const std::string typed = std::string{"$(("} + digit + "))-ab/cd";
		shell.type("echo " + typed);
		EXPECT_TRUE(shell.wait_for_uncoloured(typed)) << shell.seen();
		shell.type("\x1b" "bX\r");
	};
	round('6');
	EXPECT_TRUE(shell.wait_for("6-ab/Xcd")) << "init.lua's empty set: the slash separates"
	                                        << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();

	shell.type("WORDCHARS=''; setwc /\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	round('7');
	EXPECT_TRUE(shell.wait_for("7-Xab/cd")) << "Lua wrote last: the slash joins, the dash separates"
	                                        << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << shell.seen();

	shell.type("setwc /; WORDCHARS=''\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 5)) << shell.seen();
	round('8');
	EXPECT_TRUE(shell.wait_for("8-ab/Xcd")) << "the variable wrote last: empty" << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 6)) << shell.seen();

	shell.type("setwc /; unset WORDCHARS\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 7)) << shell.seen();
	round('9');
	EXPECT_TRUE(shell.wait_for("X9-ab/cd")) << "an unset is a write: the default" << shell.seen();
}

// TERM, COLORTERM and NO_COLOR are read again when the shell writes them
// (#377), at the command boundary: `export NO_COLOR=1` makes the next line
// monochrome and `unset NO_COLOR` gives the colour back; `TERM=dumb` does the
// same through the other variable. Each round counts the highlighter's
// runnable pen on the wire while one `echo` line is typed and run.
TEST(UiPty, ColourVariablesWrittenInTheSessionTurnColourOffAndBackOn) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	std::size_t prompts = 1;
	const auto run = [&shell, &prompts](std::string_view line) {
		shell.type(std::string{line} + "\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, ++prompts)) << shell.seen();
	};
	// How many runnable pens one typed-and-run `echo` line put on the wire.
	// `coloured` waits for the pen before the Enter, so what is counted is the
	// line's own painting and not only the frame at Enter (#462).
	const auto pens_for = [&shell, &prompts](int n, bool coloured) -> std::size_t {
		const std::size_t before = shell.count_of(kRunnable);
		const std::string typed = "echo $((" + std::to_string(n) + "))r";
		shell.type(typed);
		EXPECT_TRUE(shell.wait_for_uncoloured(typed)) << shell.seen();
		if (coloured)
			EXPECT_TRUE(shell.wait_for(kRunnable, before + 1)) << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for(std::to_string(n) + "r")) << shell.seen();
		EXPECT_TRUE(shell.wait_for(kPrompt, ++prompts)) << shell.seen();
		return shell.count_of(kRunnable) - before;
	};

	EXPECT_GT(pens_for(41, true), 0u) << "colour at startup" << shell.seen();
	run("export NO_COLOR=1");
	EXPECT_EQ(pens_for(42, false), 0u) << "NO_COLOR set: monochrome" << shell.seen();
	run("unset NO_COLOR");
	EXPECT_GT(pens_for(43, true), 0u) << "NO_COLOR unset: colour again" << shell.seen();
	run("TERM=dumb");
	EXPECT_EQ(pens_for(44, false), 0u) << "a dumb terminal: monochrome" << shell.seen();
	run("TERM=xterm-256color");
	EXPECT_GT(pens_for(45, true), 0u) << "TERM back: colour again" << shell.seen();
}

TEST(UiPty, ClearScreenClearsAndRepaintsThePromptAndTheLine) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("echo kept-$((1 + 1))");
	ASSERT_TRUE(shell.wait_for_uncoloured("kept-$((1 + 1))"));
	shell.type("\x0c");   // Ctrl-L
	EXPECT_TRUE(shell.wait_for("\x1b[H\x1b[2J")) << shell.seen();
	// The prompt and the line are painted again on the cleared screen.
	EXPECT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("kept-$((1 + 1))", 2)) << shell.seen();
	shell.type("\r");
	EXPECT_TRUE(shell.wait_for("kept-2")) << shell.seen();
}

TEST(UiPty, AFunctionThatDoesNotExistIsReportedWhenTheKeyIsPressed) {
	const scratch_home home{kBindRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("kept");
	ASSERT_TRUE(shell.wait_for_uncoloured("kept"));
	shell.type("\x10");   // Ctrl-P: `nosuch`
	EXPECT_TRUE(shell.wait_for("nosuch: no such function")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	// The line is still there, and still runs.
	shell.type("\x15" "echo still-$((1 + 1))\r");
	EXPECT_TRUE(shell.wait_for("still-2")) << shell.seen();
}

// ===========================================================================
// `leshper accept-line` and `reset-prompt`, ON THE REAL BINARY (#186 step 2)
// ===========================================================================
//
// atuin's zsh widget, adapted line for line: the fake TUI draws on what is its
// STDOUT and answers on its STDERR, and the function swaps the two round a
// `$( )` - `3>&1 1>&2 2>&3`, atuin's own redirection - so the drawing reaches
// the terminal and only the answer is captured. An answer with the
// `__atuin_accept__:` marker is put on the line AND run (Enter in atuin's TUI);
// one without is put on the line only (Tab). This TUI reads no keys, to keep
// these cases about the verbs; `ATuiInABoundFunctionsCommandSubstitution...`
// below is the one that reads the terminal from inside `$( )` (#237), and
// `tools/bind_x_e2e.py` runs the real TUIs in that same stock shape.
//
// THE COMMANDS ARE SINGLE-QUOTED ARITHMETIC, so the line on screen
// (`echo ran-$((2 + 3))`) and what running it prints (`ran-5`) are different
// strings, and a wait for one cannot be satisfied by the other.

namespace {

constexpr std::string_view kLeshperRc =
	"PS1='lesh-test>'\n"
	"fake_tui() { printf 'tui-%s\\n' drawn; printf '%s' \"$1\" >&2; }\n"
	"_search() {\n"
	"  output=$(fake_tui \"$answer\" 3>&1 1>&2 2>&3)\n"
	"  leshper reset-prompt\n"
	"  if [ -n \"$output\" ]; then\n"
	"    RBUFFER=''\n"
	"    LBUFFER=$output\n"
	"    case $LBUFFER in __atuin_accept__:*)\n"
	"      LBUFFER=${LBUFFER#__atuin_accept__:}\n"
	"      leshper accept-line;;\n"
	"    esac\n"
	"  fi\n"
	"}\n"
	"enter_pick() { answer='__atuin_accept__:echo ran-$((2 + 3))'; _search; }\n"
	"tab_pick() { answer='echo put-$((3 + 4))'; _search; }\n"
	"late() { leshper accept-line; LBUFFER='echo late-$((1 + 5))'; RBUFFER=; }\n"
	"twice() { BUFFER='echo twice-$((1 + 1))'; leshper accept-line; leshper accept-line; }\n"
	"empty() { BUFFER=; leshper accept-line; }\n"
	"bind -x '<C-t>' enter_pick\n"
	"bind -x '<C-n>' tab_pick\n"
	"bind -x '<C-g>' late\n"
	"bind -x '<C-]>' twice\n"
	"bind -x '<C-p>' empty\n";

} // namespace

TEST(UiPtyExecution, AcceptLineFromABoundFunctionRunsItsFinalBufferInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kLeshperRc};
		{
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

			// THE ATUIN SHAPE, WITH THE MARKER: drawn, put on the line, run.
			shell.type("draft words");
			ASSERT_TRUE(shell.wait_for_uncoloured("draft words")) << mode_name(execution);
			shell.type("\x14");   // Ctrl-T
			EXPECT_TRUE(shell.wait_for("tui-drawn"))
				<< mode_name(execution) << ": the TUI never drew; saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for("ran-5\r\n"))
				<< mode_name(execution) << ": the picked line did not run; saw: " << shell.seen();
			// AS ENTER WOULD HAVE IT: the prompt and the line that ran are in the
			// scrollback above its output.
			EXPECT_TRUE(shell.wait_for_uncoloured("lesh-test>echo ran-$((2 + 3))"))
				<< mode_name(execution) << ": the accepted line was never painted; saw: "
				<< shell.seen();
			ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);
			EXPECT_EQ(shell.count_of("ran-5\r\n"), 1u) << mode_name(execution);

			// WITHOUT THE MARKER: on the line, not run - until Enter.
			shell.type("\x0e");   // Ctrl-N
			ASSERT_TRUE(shell.wait_for("tui-drawn", 2)) << mode_name(execution);
			EXPECT_TRUE(shell.wait_for_uncoloured("echo put-$((3 + 4))"))
				<< mode_name(execution) << ": saw: " << shell.seen();
			std::this_thread::sleep_for(std::chrono::milliseconds{200});
			EXPECT_EQ(shell.count_of("put-7"), 0u)
				<< mode_name(execution) << ": ran without the marker; saw: " << shell.seen();
			shell.type("\r");
			EXPECT_TRUE(shell.wait_for("put-7\r\n")) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt, 5)) << mode_name(execution);

			// ACCEPT FIRST, WRITE AFTER: the final buffer runs (zsh 5.9, measured).
			shell.type("draft");
			ASSERT_TRUE(shell.wait_for_uncoloured("draft")) << mode_name(execution);
			shell.type("\x07");   // Ctrl-G
			EXPECT_TRUE(shell.wait_for("late-6\r\n"))
				<< mode_name(execution) << ": saw: " << shell.seen();
			ASSERT_TRUE(shell.wait_for(kPrompt, 6)) << mode_name(execution);

			// TWICE IS ONCE (zsh 5.9: accept-line is a flag). The second accept
			// would be of the empty line the first left, which leaves nothing on
			// screen to count; the history below counts the line, and
			// `UiEditorVariables` the queue.
			shell.type("\x1d");   // Ctrl-]
			EXPECT_TRUE(shell.wait_for("twice-2\r\n"))
				<< mode_name(execution) << ": saw: " << shell.seen();

			// AN EMPTY BUFFER ACCEPTS AS ENTER ON AN EMPTY LINE DOES: a fresh
			// prompt, the draft gone. The marker command proves both: it runs,
			// so the line was empty when it was typed.
			std::this_thread::sleep_for(std::chrono::milliseconds{200});
			shell.type("doomed");
			ASSERT_TRUE(shell.wait_for_uncoloured("doomed")) << mode_name(execution);
			const std::size_t prompts = shell.count_of(kPrompt);
			shell.type("\x10");   // Ctrl-P
			ASSERT_TRUE(shell.wait_for(kPrompt, prompts + 2)) << mode_name(execution);
			std::this_thread::sleep_for(std::chrono::milliseconds{200});
			shell.type("echo after-$((4 + 4))\r");
			EXPECT_TRUE(shell.wait_for("after-8\r\n"))
				<< mode_name(execution) << ": saw: " << shell.seen();
			EXPECT_EQ(shell.count_of("command not found"), 0u) << mode_name(execution);

			// And outside a bound function the builtin says so.
			shell.type("leshper accept-line\r");
			EXPECT_TRUE(shell.wait_for("leshper: accept-line: not editing"))
				<< mode_name(execution) << ": saw: " << shell.seen();
			std::this_thread::sleep_for(std::chrono::milliseconds{200});
			shell.type("\x04");
			EXPECT_TRUE(shell.reap().has_value()) << mode_name(execution);
		}

		// THE HISTORY HAS WHAT RAN, as for Enter: the accepted lines, final text.
		lesh::ui::history::store storage;
		(void)storage.open(home.history_dir());
		std::vector<std::string> entries;
		storage.for_each_merged_newest_first([&](const lesh::ui::history::merged_entry& one) {
			entries.emplace_back(reinterpret_cast<const char*>(one.what.cmd.data()),
			                     one.what.cmd.size());
			return true;
		});
		const auto has = [&](std::string_view line) {
			return std::find(entries.begin(), entries.end(), line) != entries.end();
		};
		EXPECT_TRUE(has("echo ran-$((2 + 3))")) << mode_name(execution);
		EXPECT_TRUE(has("echo late-$((1 + 5))")) << mode_name(execution);
		EXPECT_EQ(std::count(entries.begin(), entries.end(), "echo twice-$((1 + 1))"), 1)
			<< mode_name(execution);
		EXPECT_FALSE(has("draft")) << mode_name(execution);
	}
}

TEST(UiPtyExecution, ResetPromptAfterACdShowsTheNewDirectoryInBothModes) {
	// zoxide's widget: `cd` somewhere, then `zle reset-prompt`. The prompt the
	// function comes back to is re-evaluated whether or not it asks.
	constexpr std::string_view rc =
		"prompt '[{path}]>'\n"
		"hop() { cd \"$HOME/elsewhere\"; leshper reset-prompt; }\n"
		"bind -x '<C-t>' hop\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		std::filesystem::create_directory(home.path() + "/elsewhere");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("]>")) << mode_name(execution);

		shell.type("kept");
		ASSERT_TRUE(shell.wait_for_uncoloured("kept")) << mode_name(execution);
		shell.type("\x14");
		EXPECT_TRUE(shell.wait_for_uncoloured("[~/elsewhere]>kept"))
			<< mode_name(execution) << ": the prompt did not follow the cd; saw: "
			<< shell.seen();
	}
}

// ===========================================================================
// A FUNCTION OWNS ITS BODY, ACROSS INPUTS (#234)
// ===========================================================================
//
// The session used to keep every input's text alive, because a function's body
// was a view into the text it was parsed from. It keeps nothing now: each of
// these is defined by an input whose text is gone - the rc file's, an `eval`'s
// inside it, a dot script's, an earlier prompt line's - and called from a later
// line, with commands in between to reuse the memory.

TEST(UiPtyExecution, FunctionsDefinedByEarlierInputsRunFromALaterLineInBothModes) {
	constexpr std::string_view rc =
		"PS1='lesh-test>'\n"
		"eval 'fromeval() { echo eval-$((1 + 1))-ran; }'\n"
		". \"$HOME/defs.sh\"\n"
		"fromrc() { echo rc-$((3 + 1))-ran; }\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		std::ofstream{home.path() + "/defs.sh"} << "fromdot() { echo dot-$((2 + 1))-ran; }\n";
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("atprompt() { echo prompt-$((4 + 1))-ran; }\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("x=$(printf %s padding-padding-padding); y=$x$x\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);

		shell.type("fromeval; fromdot; fromrc; atprompt\r");
		EXPECT_TRUE(shell.wait_for("eval-2-ran")) << mode_name(execution) << ": " << shell.seen();
		EXPECT_TRUE(shell.wait_for("dot-3-ran")) << mode_name(execution) << ": " << shell.seen();
		EXPECT_TRUE(shell.wait_for("rc-4-ran")) << mode_name(execution) << ": " << shell.seen();
		EXPECT_TRUE(shell.wait_for("prompt-5-ran")) << mode_name(execution) << ": " << shell.seen();
	}
}

// ===========================================================================
// Shared history (#248): two real sessions, one data directory
// ===========================================================================

TEST(UiPtyExecution, ASiblingsCommandIsSuggestedOnlyWhenThisSessionHasNoMatchInBothModes) {
	// THE OWNER'S ORDER, end to end: B's command reaches A as it is written (the
	// log watch, no command on A's side), and A's autosuggestion offers it - but
	// only when A has no matching command of its own, however much newer B's is.
	//
	// THE ARITHMETIC IS THE ASSERTION, as in #144's test: every marker is
	// computed, so `shared-42` on A's wire is A RUNNING B's line - typed
	// nowhere in A, painted nowhere in A in that form - and `rank-6b` would be A
	// running B's line when its own should have won.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty a{home, "xterm-256color", execution};
		shell_on_a_pty b{home, "xterm-256color", execution};
		ASSERT_TRUE(a.alive() && b.alive()) << mode_name(execution);
		ASSERT_TRUE(a.wait_for(kPrompt)) << mode_name(execution);
		ASSERT_TRUE(b.wait_for(kPrompt)) << mode_name(execution);

		// --- A has no match: B's command is A's suggestion ------------------------
		b.type("echo shared-$((40+2))\r");
		ASSERT_TRUE(b.wait_for("shared-42")) << mode_name(execution) << ": " << b.seen();
		ASSERT_TRUE(b.wait_for(kPrompt, 2)) << mode_name(execution);
		// B's frame is on disk before its prompt; A's loop takes it on a wake.
		std::this_thread::sleep_for(std::chrono::milliseconds{100});

		a.type("echo shared-$((");
		ASSERT_TRUE(a.wait_for_uncoloured("echo shared-$((")) << mode_name(execution);
		// The ghost text: the rest of B's line, painted in A.
		EXPECT_TRUE(a.wait_for_uncoloured("40+2))"))
			<< mode_name(execution) << ": B's command was not suggested in A; saw: " << a.seen();
		a.type("\x1b[C\r");
		EXPECT_TRUE(a.wait_for("shared-42"))
			<< mode_name(execution) << ": the suggestion A accepted was not B's; saw: "
			<< a.seen();
		ASSERT_TRUE(a.wait_for(kPrompt, 2)) << mode_name(execution);

		// --- A has its own match: it outranks B's NEWER one ---------------------
		a.type("echo rank-$((2+2))a\r");
		ASSERT_TRUE(a.wait_for("rank-4a")) << mode_name(execution) << ": " << a.seen();
		ASSERT_TRUE(a.wait_for(kPrompt, 3)) << mode_name(execution);
		b.type("echo rank-$((3+3))b\r");
		ASSERT_TRUE(b.wait_for("rank-6b")) << mode_name(execution) << ": " << b.seen();
		ASSERT_TRUE(b.wait_for(kPrompt, 3)) << mode_name(execution);
		std::this_thread::sleep_for(std::chrono::milliseconds{100});

		const std::size_t ghosts = a.count_of(kSuggestion);
		a.type("echo rank-");
		ASSERT_TRUE(a.wait_for(kSuggestion, ghosts + 1)) << mode_name(execution);
		a.type("\x1b[C\r");
		EXPECT_TRUE(a.wait_for("rank-4a", 2))
			<< mode_name(execution) << ": A's own command was not the suggestion; saw: "
			<< a.seen();
		EXPECT_EQ(a.seen().find("rank-6b"), std::string::npos)
			<< mode_name(execution) << ": B's newer command outranked A's own";
	}
}

// ===========================================================================
// Up/Down history navigation, on the real binary (#253)
// ===========================================================================
//
// What is typed is a key and what is asserted is what RUNS: a recalled line is
// accepted with Enter and its computed marker - `$((1+1))` is only ever `2` by
// being executed - shows up again. A line the walk did not produce cannot pass.

TEST(UiPtyExecution, UpRecallsNewestFirstAndDownRestoresTheDraftInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("echo first-$((0+1))\r");
		ASSERT_TRUE(shell.wait_for("first-1")) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("echo second-$((1+1))\r");
		ASSERT_TRUE(shell.wait_for("second-2")) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);

		// Up once is the newest, Up twice the one before it.
		shell.type("\x1b[A\x1b[A\r");
		EXPECT_TRUE(shell.wait_for("first-1", 2))
			<< mode_name(execution) << ": Up Up did not recall the older line; saw: "
			<< shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << mode_name(execution);
		EXPECT_EQ(shell.count_of("second-2"), 1u) << mode_name(execution);

		// The draft survives a trip into the history and back.
		shell.type("echo dra");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo dra")) << mode_name(execution);
		shell.type("\x1b[A\x1b[A\x1b[B\x1b[B");
		shell.type("ft-$((2+2))\r");
		EXPECT_TRUE(shell.wait_for("draft-4"))
			<< mode_name(execution) << ": the draft did not come back; saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 5)) << mode_name(execution);
	}
}

TEST(UiPty, UpWithTextRecallsAPrefixMatchFirstAndThenASubstringMatch) {
	// #374, owner 2026-12-20: with text typed, Up walks the entries that begin
	// with it, then the ones that contain it. `beta` is the newer line, so a
	// plain Up would have recalled it.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("echo alpha-$((1+1))\r");
	ASSERT_TRUE(shell.wait_for("alpha-2"));
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	shell.type("echo beta-$((2+2))\r");
	ASSERT_TRUE(shell.wait_for("beta-4"));
	ASSERT_TRUE(shell.wait_for(kPrompt, 3));

	std::size_t shown = shell.count_of_uncoloured("echo al");
	shell.type("echo al");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo al", shown + 1));
	shell.type("\x1b[A\r");
	EXPECT_TRUE(shell.wait_for("alpha-2", 2)) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << shell.seen();
	EXPECT_EQ(shell.count_of("beta-4"), 1u) << shell.seen();

	// Nothing begins with `beta`; one line contains it.
	shown = shell.count_of_uncoloured("beta");
	shell.type("beta");
	ASSERT_TRUE(shell.wait_for_uncoloured("beta", shown + 1));
	shell.type("\x1b[A\r");
	EXPECT_TRUE(shell.wait_for("beta-4", 2)) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 5)) << shell.seen();
}

TEST(UiPty, UpWithTextRecallsAMatchRunInThisDirectoryBeforeANewerOneRunElsewhere) {
	// #378, owner 2026-12-20: within a tier, the lines run in the logical $PWD
	// come first. `mark-there` is the newer match, so without the directory
	// tier Up would have recalled it.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("mkdir -p \"$HOME/d1\" \"$HOME/d2\"; cd \"$HOME/d1\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	shell.type("echo mark-here-$((1+1))\r");
	ASSERT_TRUE(shell.wait_for("mark-here-2"));
	ASSERT_TRUE(shell.wait_for(kPrompt, 3));
	shell.type("cd \"$HOME/d2\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 4));
	shell.type("echo mark-there-$((3+3))\r");
	ASSERT_TRUE(shell.wait_for("mark-there-6"));
	ASSERT_TRUE(shell.wait_for(kPrompt, 5));
	shell.type("cd \"$HOME/d1\"\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 6));

	const std::size_t shown = shell.count_of_uncoloured("echo mark");
	shell.type("echo mark");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo mark", shown + 1));
	shell.type("\x1b[A\r");
	EXPECT_TRUE(shell.wait_for("mark-here-2", 2)) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 7)) << shell.seen();
	EXPECT_EQ(shell.count_of("mark-there-6"), 1u) << shell.seen();
}

TEST(UiPty, ControlDInTheMiddleOfALineDeletesTheCharacterUnderTheCursor) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("echo ab-$((1+1))-X");
	ASSERT_TRUE(shell.wait_for_uncoloured("-X"));
	shell.type("\x1b[D\x04Y\r");   // Left onto the X, Ctrl-D, then Y
	EXPECT_TRUE(shell.wait_for("ab-2-Y\r\n")) << shell.seen();
	EXPECT_EQ(shell.count_of("ab-2-YX"), 0u) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	// And on an empty line it is still end of file: the shell exits.
	shell.type("\x04");
	EXPECT_TRUE(shell.reap(std::chrono::seconds{5}).has_value())
		<< "Ctrl-D on an empty line did not exit; saw: " << shell.seen();
}

TEST(UiPty, ControlDOnAnEmptyLineUnderIgnoreeofSaysHowToLeave) {
	const scratch_home home{"PS1='lesh-test>'\nset -o ignoreeof\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("\x04");
	EXPECT_TRUE(shell.wait_for("use 'exit' to exit.")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	shell.type("echo still-$((1+1))\r");
	EXPECT_TRUE(shell.wait_for("still-2")) << shell.seen();
}

TEST(UiPtyExecution, InAMultiLineBufferUpMovesALineFirstInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		shell.type("echo history-$((1+1))\r");
		ASSERT_TRUE(shell.wait_for("history-2")) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);

		// Enter on an incomplete line inserts a newline (F-35): two lines, the
		// cursor at the end of the second.
		shell.type("if true; then\r");
		shell.type("echo inner-$((4+4)); fi");
		ASSERT_TRUE(shell.wait_for_uncoloured("; fi")) << mode_name(execution);
		// Up moves to the FIRST LINE - its end, the column clamped - so what is
		// typed next lands in this buffer. Had Up stepped into the history,
		// Enter would rerun `history-2` instead.
		shell.type("\x1b[A");
		shell.type(" :");
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("inner-8"))
			<< mode_name(execution) << ": the edit did not land on line one; saw: "
			<< shell.seen();
		EXPECT_FALSE(shell.wait_for("history-2", 2, std::chrono::milliseconds{200}))
			<< mode_name(execution) << ": Up left the multi-line buffer for the history";
	}
}

TEST(UiPtyExecution, ASiblingsNewerCommandComesAfterOwnOnesInTheWalkInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty a{home, "xterm-256color", execution};
		ASSERT_TRUE(a.alive()) << mode_name(execution);
		ASSERT_TRUE(a.wait_for(kPrompt)) << mode_name(execution);
		shell_on_a_pty b{home, "xterm-256color", execution};
		ASSERT_TRUE(b.alive()) << mode_name(execution);
		ASSERT_TRUE(b.wait_for(kPrompt)) << mode_name(execution);

		a.type("echo own-$((1+1))a\r");
		ASSERT_TRUE(a.wait_for("own-2a")) << mode_name(execution);
		ASSERT_TRUE(a.wait_for(kPrompt, 2)) << mode_name(execution);
		// B's command is NEWER than A's, and reaches A through the watch.
		b.type("echo sib-$((5+5))b\r");
		ASSERT_TRUE(b.wait_for("sib-10b")) << mode_name(execution);
		ASSERT_TRUE(b.wait_for(kPrompt, 2)) << mode_name(execution);
		std::this_thread::sleep_for(std::chrono::milliseconds{300});

		// Up, Up, Down, Enter runs entry ONE of a walk that HAS an entry two. By
		// recency entry one would be B's `sib`; own-first makes it A's `own`. And
		// had B's never arrived, the second Up would have gone nowhere and the
		// Down would have come back to the empty draft, running nothing.
		a.type("\x1b[A\x1b[A\x1b[B\r");
		EXPECT_TRUE(a.wait_for("own-2a", 2))
			<< mode_name(execution) << ": A's own command did not lead the walk; saw: "
			<< a.seen();
		ASSERT_TRUE(a.wait_for(kPrompt, 3)) << mode_name(execution);
		EXPECT_EQ(a.seen().find("sib-10b"), std::string::npos)
			<< mode_name(execution) << ": B's newer command outranked A's own";

		// And the sibling's is the walk's second entry.
		a.type("\x1b[A\x1b[A\r");
		EXPECT_TRUE(a.wait_for("sib-10b"))
			<< mode_name(execution) << ": the sibling's command was not after A's; saw: "
			<< a.seen();
	}
}

// ===========================================================================
// Ctrl-R's history picker, on the real binary (#251)
// ===========================================================================
//
// The same rule as Up's: what is asserted is what RUNS. A picked line shows its
// computed marker a second time only by being executed.

TEST(UiPtyExecution, CtrlRFindsByAnyWordAndEnterRunsItInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("echo alpha-$((1+1)) one\r");
		ASSERT_TRUE(shell.wait_for("alpha-2 one")) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("echo beta-$((2+2)) two\r");
		ASSERT_TRUE(shell.wait_for("beta-4 two")) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);

		// Words in the other order, the older entry: the header names the filter.
		shell.type("\x12one alp");
		EXPECT_TRUE(shell.wait_for("history · global"))
			<< mode_name(execution) << ": no picker header; saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("alpha-2 one", 2))
			<< mode_name(execution) << ": Enter did not run the pick; saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << mode_name(execution);
		EXPECT_EQ(shell.count_of("beta-4 two"), 1u) << mode_name(execution);
	}
}

TEST(UiPtyExecution, CtrlRTabPutsThePickOnTheLineAndCtrlGRestoresInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		shell.type("echo gamma-$((1+2))\r");
		ASSERT_TRUE(shell.wait_for("gamma-3")) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);

		// Tab: the pick lands on the line to be edited, not run.
		shell.type("\x12gam\t");
		shell.type(" edited-$((3+3))\r");
		EXPECT_TRUE(shell.wait_for("gamma-3 edited-6"))
			<< mode_name(execution) << ": Tab did not put the pick on the line; saw: "
			<< shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);

		// Ctrl-G: the line the picker opened over comes back as it was.
		shell.type("echo dra");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo dra")) << mode_name(execution);
		shell.type("\x12gamma\x07");
		shell.type("ft-$((2+2))\r");
		EXPECT_TRUE(shell.wait_for("draft-4"))
			<< mode_name(execution) << ": the draft did not come back; saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << mode_name(execution);
	}
}

// ADR-0023 step 5: init.lua binds Up to `history_up` and configures its set
// through `lesh.panels.history`; Up then opens the full history panel - the
// `Search | Inspect` strip, the `[ GLOBAL ]` query row typed from the line's
// prefix, a duration column - and Alt-2 takes the second-newest match onto the
// line, which Enter runs.
TEST(UiPtyExecution, UpBoundToHistoryUpFromInitLuaOpensTheFullPanelInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.keymap.set('emacs', 'up', 'history_up')\n"
		                  "lesh.panels.history{ actions = { history_up = { height = 6,"
		                  " columns = { 'duration', 'command' } } } }\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();

		shell.type("echo first-$((1+1))\r");
		ASSERT_TRUE(shell.wait_for("first-2")) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("sleep 0.2; echo second-$((2+2))\r");
		ASSERT_TRUE(shell.wait_for("second-4")) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);

		const std::size_t shown = shell.count_of_uncoloured("ech");
		shell.type("ech");
		ASSERT_TRUE(shell.wait_for_uncoloured("ech", shown + 1)) << mode_name(execution);
		shell.type("\x1b[A");
		EXPECT_TRUE(shell.wait_for("Search | Inspect"))
			<< mode_name(execution) << ": no history panel; saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for_uncoloured("[ GLOBAL ] ech"))
			<< mode_name(execution) << ": the query row is not the line's prefix; saw: "
			<< shell.seen();
		// `sleep 0.2` took a fifth of a second or more: its duration is drawn.
		EXPECT_TRUE(shell.wait_for_uncoloured("s sleep"))
			<< mode_name(execution) << ": no duration column; saw: " << shell.seen();

		// Alt-2: the second-newest match, onto the line; Enter runs it.
		shell.type("\x1b" "2");
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("first-2", 2))
			<< mode_name(execution) << ": Alt-2 did not take row 2; saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << mode_name(execution);
		EXPECT_EQ(shell.count_of("second-4"), 1u) << mode_name(execution);
	}
}

// ===========================================================================
// `z` and the visited directories, on the real binary (#251)
// ===========================================================================
//
// Every marker is COMPUTED (`$((1+1))`), so what is asserted is what ran: the
// echo of a typed line never contains `at=2/`.

TEST(UiPtyExecution, ACdIsAVisitAndZJumpsBackByKeywordInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string alpha = home.path() + "/work/alpha-proj";
		const std::string other = home.path() + "/other";
		std::filesystem::create_directories(alpha);
		std::filesystem::create_directories(other);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;
		const auto run = [&](const std::string& line) {
			shell.type(line + "\r");
			++prompts;
			ASSERT_TRUE(shell.wait_for(kPrompt, prompts))
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
		};

		run("cd \"$HOME/work/alpha-proj\"");
		run("cd \"$HOME/other\"");
		// The keyword is matched case-insensitively within the last component.
		run("z ALPHA");
		run("echo \"at=$((1+1))$PWD\"");
		EXPECT_TRUE(shell.wait_for("at=2" + alpha))
			<< mode_name(execution) << ": z did not jump; saw: " << shell.seen();

		// The current directory is never the answer, and a miss says so with 1.
		run("z alpha; echo \"st=$((0+0))$?\"");
		EXPECT_TRUE(shell.wait_for("you are already in the only match")) << mode_name(execution);
		EXPECT_TRUE(shell.wait_for("st=01")) << mode_name(execution);
		run("z nothing-like-it; echo \"miss=$((0+0))$?\"");
		EXPECT_TRUE(shell.wait_for("no match found")) << mode_name(execution);
		EXPECT_TRUE(shell.wait_for("miss=01")) << mode_name(execution);

		// `z -` is the previous directory, and `z -l` lists with scores.
		run("z -");
		run("echo \"back=$((1+1))$PWD\"");
		EXPECT_TRUE(shell.wait_for("back=2" + other)) << mode_name(execution);
		run("z -l");
		EXPECT_TRUE(shell.wait_for_uncoloured(alpha + "\r\n")) << mode_name(execution);
	}
}

TEST(UiPtyExecution, AVisitInOneTerminalIsAJumpTargetInAnotherInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string beta = home.path() + "/shared/beta-dir";
		std::filesystem::create_directories(beta);
		shell_on_a_pty a{home, "xterm-256color", execution};
		shell_on_a_pty b{home, "xterm-256color", execution};
		ASSERT_TRUE(a.alive() && b.alive()) << mode_name(execution);
		ASSERT_TRUE(a.wait_for(kPrompt)) << mode_name(execution);
		ASSERT_TRUE(b.wait_for(kPrompt)) << mode_name(execution);

		a.type("cd \"$HOME/shared/beta-dir\"\r");
		ASSERT_TRUE(a.wait_for(kPrompt, 2)) << mode_name(execution);

		// B never visited it: only A's visit, read from the shared log, can
		// make `z beta` go there.
		b.type("z beta; echo \"b-at=$((1+1))$PWD\"\r");
		EXPECT_TRUE(b.wait_for("b-at=2" + beta))
			<< mode_name(execution) << ": B did not see A's visit; saw: " << b.seen();
	}
}

// `zi`: the picker opened by a COMMAND (#251). The list is drawn by the editor
// mid-command, so the case runs in both execution modes - on the execution
// fiber the pick parks and the host's turns draw it; inline, the pick's own
// frame turns the loop.
TEST(UiPtyExecution, ZiOpensTheListNarrowsAndEnterCdsWhileEscStaysInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string alpha = home.path() + "/work/alpha-proj";
		const std::string beta = home.path() + "/work/beta-proj";
		const std::string other = home.path() + "/other";
		for (const std::string& one : {alpha, beta, other})
			std::filesystem::create_directories(one);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = 1;
		const auto run = [&](const std::string& line) {
			shell.type(line + "\r");
			++prompts;
			ASSERT_TRUE(shell.wait_for(kPrompt, prompts))
				<< mode_name(execution) << ": `" << line << "`; saw: " << shell.seen();
		};
		run("cd \"$HOME/work/alpha-proj\"");
		run("cd \"$HOME/work/beta-proj\"");
		run("cd \"$HOME/other\"");

		// Opens on every visited directory, the header naming the source.
		shell.type("zi\r");
		EXPECT_TRUE(shell.wait_for_uncoloured("dirs  1/3"))
			<< mode_name(execution) << ": no list; saw: " << shell.seen();
		// Typing narrows, by `z`'s keyword rule.
		shell.type("alp");
		EXPECT_TRUE(shell.wait_for_uncoloured("dirs  1/1"))
			<< mode_name(execution) << ": typing did not narrow; saw: " << shell.seen();
		shell.type("\r");
		++prompts;
		ASSERT_TRUE(shell.wait_for(kPrompt, prompts))
			<< mode_name(execution) << ": no prompt after the pick; saw: " << shell.seen();
		run("echo \"at=$((1+1))$PWD st=$?\"");
		EXPECT_TRUE(shell.wait_for("at=2" + alpha + " st=0"))
			<< mode_name(execution) << ": Enter did not cd; saw: " << shell.seen();

		// Words are the initial query; Esc leaves the directory and answers 1.
		shell.type("zi beta\r");
		EXPECT_TRUE(shell.wait_for_uncoloured("dirs  1/1", 2))
			<< mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x1b");
		++prompts;
		ASSERT_TRUE(shell.wait_for(kPrompt, prompts))
			<< mode_name(execution) << ": Esc did not close the list; saw: " << shell.seen();
		run("echo \"esc=$((1+1)) st=$? $PWD\"");
		EXPECT_TRUE(shell.wait_for("esc=2 st=1 " + alpha))
			<< mode_name(execution) << ": Esc moved or answered 0; saw: " << shell.seen();

		// Words that match nothing end it at once, as zoxide's `--exit-0` does.
		run("zi nothing-like-it; echo \"miss=$((0+0))$?\"");
		EXPECT_TRUE(shell.wait_for("zi: no match found")) << mode_name(execution);
		EXPECT_TRUE(shell.wait_for("miss=01")) << mode_name(execution);
	}
}

// The same list as a key: `directory_picker`, bound by the rc and by nothing
// by default. The line being typed survives it and runs in the new directory.
TEST(UiPtyExecution, TheDirectoryPickerKeyCdsAndKeepsTheLineInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{"PS1='lesh-test>'\nbind '<M-c>' directory_picker\n"};
		const std::string gamma = home.path() + "/proj/gamma-dir";
		std::filesystem::create_directories(gamma);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		// Two lines: a line that passes THROUGH a directory scores only where it
		// ends, and $HOME is never ranked.
		shell.type("cd \"$HOME/proj/gamma-dir\"\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("cd\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);

		shell.type("echo kept");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo kept")) << mode_name(execution);
		shell.type("\x1b" "c");
		EXPECT_TRUE(shell.wait_for_uncoloured("dirs  1/1"))
			<< mode_name(execution) << ": the key opened no list; saw: " << shell.seen();
		shell.type("\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 4))
			<< mode_name(execution) << ": no repaint after the pick; saw: " << shell.seen();
		shell.type(" at-$((1+1))$PWD\r");
		EXPECT_TRUE(shell.wait_for("kept at-2" + gamma))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// ---------------------------------------------------------------------------
// The pickers and the keys around them (#251's review)
// ---------------------------------------------------------------------------
//
// THE KERNEL'S TTY BUFFER IS THE MODEL. A key typed after `zi`'s Enter belongs
// to whatever reads the terminal next - with fzf in zoxide's own `zi`, that is
// the picker - and a key typed after the picker's closing key belongs to the
// prompt `zi` returns to. The type-ahead cases send their keys in ONE write, so
// they reach the shell in one read and the order is the shell's to keep.

namespace {

void make_three(const scratch_home& home) {
	for (const char* where : {"/work/alpha-proj", "/work/beta-proj", "/other"})
		std::filesystem::create_directories(home.path() + where);
}

// Visits the three, `other` last, so `zi` opens on `dirs  1/3` from
// `$HOME/other`. Answers the number of prompts painted so far.
std::size_t visit_three(shell_on_a_pty& shell, const char* execution) {
	std::size_t prompts = 1;
	for (const char* where : {"work/alpha-proj", "work/beta-proj", "other"}) {
		shell.type(std::string{"cd \"$HOME/"} + where + "\"\r");
		++prompts;
		EXPECT_TRUE(shell.wait_for(kPrompt, prompts))
			<< mode_name(execution) << ": cd " << where << "; saw: " << shell.seen();
	}
	return prompts;
}

} // namespace

TEST(UiPtyExecution, KeysTypedAheadOfZiGoToThePickerAndTheRestToThePromptInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		make_three(home);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		(void)visit_three(shell, execution);

		// `be` and Enter are the picker's; the echo is the prompt's, after.
		shell.type("zi\rbe\recho \"kept=$((1+1))$PWD\"\r");
		EXPECT_TRUE(shell.wait_for("kept=2" + home.path() + "/work/beta-proj"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("not found"), 0u)
			<< mode_name(execution) << ": a picker key ran at the prompt; saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, KeysAfterThePickersClosingKeyReachThePromptInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		make_three(home);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		(void)visit_three(shell, execution);

		shell.type("zi\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("dirs  1/3"))
			<< mode_name(execution) << ": no list; saw: " << shell.seen();
		shell.type("be\recho \"kept=$((1+1))$PWD\"\r");
		EXPECT_TRUE(shell.wait_for("kept=2" + home.path() + "/work/beta-proj"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		// Never painted onto the picker's query line either.
		EXPECT_EQ(shell.count_of_uncoloured("beta-projecho"), 0u)
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// And a Ctrl-C ends the pick with what was typed for it (#483); a Ctrl-Z in it
// is the picker's key, and stops nothing later.
TEST(UiPtyExecution, KeysBehindAControlCInThePickerReachThePromptInBothModes) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{kRc};
		make_three(home);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive() && shell.wait_for(kPrompt));
		(void)visit_three(shell, execution);
		shell.type("zi\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("dirs  1/3")) << shell.seen();
		ASSERT_TRUE(shell.type_while_held(
			{"be", "\x1a", "\x03", "/bin/sh -c 'echo out-$((1 + 1))'; echo at-$PWD-\r"}));
		EXPECT_TRUE(shell.wait_for("out-2") && shell.wait_for("at-" + home.path() + "/other-"))
			<< shell.seen();
		EXPECT_EQ(shell.count_of("suspended"), 0u) << shell.seen();
	}
}

// A key bound to a shell function (#186) is the same hazard: the keys after it
// in the same read are typed into the line the function's answer replaces.
TEST(UiPtyExecution, KeysTypedAheadOfABoundFunctionLandAfterItsAnswerInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kBindRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("\x14 more-$((2+3))\r");   // Ctrl-T, then the rest
		EXPECT_TRUE(shell.wait_for("picked-2 more-5\r\n"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("not found"), 0u) << mode_name(execution);
	}
}

TEST(UiPtyExecution, ControlCInsideZiAnswers130AndLeavesTheDirectoryInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		make_three(home);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = visit_three(shell, execution);

		shell.type("zi alp\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("dirs  1/1"))
			<< mode_name(execution) << ": no list; saw: " << shell.seen();
		shell.type("\x03");
		++prompts;
		ASSERT_TRUE(shell.wait_for(kPrompt, prompts))
			<< mode_name(execution) << ": Ctrl-C did not end the list; saw: " << shell.seen();

		shell.type("echo \"c=$((1+1)) st=$? $PWD\"\r");
		EXPECT_TRUE(shell.wait_for("c=2 st=130 " + home.path() + "/other\r\n"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		++prompts;
		ASSERT_TRUE(shell.wait_for(kPrompt, prompts)) << mode_name(execution);
		// The editor holds the terminal at the prompt, and a command gets it back
		// cooked.
		struct termios editing{};
		ASSERT_TRUE(shell.modes(editing)) << mode_name(execution);
		EXPECT_FALSE(is_cooked(editing)) << mode_name(execution);
		shell.type("stty -a | grep -q -- -icanon && echo \"raw=$((1+1))\" || echo \"cooked=$((1+1))\"\r");
		EXPECT_TRUE(shell.wait_for("cooked=2\r\n"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, AResizeWhileZiIsOpenRepaintsAndThePickStillCdsInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		make_three(home);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = visit_three(shell, execution);

		shell.type("zi\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("dirs  1/3"))
			<< mode_name(execution) << ": no list; saw: " << shell.seen();
		// A repaint at the new size: the header comes again.
		shell.resize(50, 15);
		EXPECT_TRUE(shell.wait_for_uncoloured("dirs  1/3", 2))
			<< mode_name(execution) << ": no repaint on resize; saw: " << shell.seen();
		shell.type("alp");
		EXPECT_TRUE(shell.wait_for_uncoloured("dirs  1/1"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		++prompts;
		ASSERT_TRUE(shell.wait_for(kPrompt, prompts)) << mode_name(execution);
		shell.type("echo \"at=$((1+1))$PWD\"\r");
		EXPECT_TRUE(shell.wait_for("at=2" + home.path() + "/work/alpha-proj"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, APasteIntoCtrlRIsTheQueryAndNeverTheLineInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		shell.type("echo alpha-$((1+1)) one\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("echo beta-$((2+2)) two\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);

		// A newline in the paste is a space in the query: two words, any order.
		shell.type("\x12");
		ASSERT_TRUE(shell.wait_for("history · global")) << mode_name(execution);
		shell.type("\x1b[200~one\nalp\x1b[201~");
		EXPECT_TRUE(shell.wait_for_uncoloured("one alp"))
			<< mode_name(execution) << ": the paste is not the query; saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("alpha-2 one", 2))
			<< mode_name(execution) << ": saw: " << shell.seen();
		// A FRESH prompt, counted by the bracketed-paste switch only a new prompt
		// writes and the OSC 133 D that follows a command (#405): the picker
		// repaints `kPrompt` while it is open, so counting `kPrompt` alone is
		// satisfied before the command has even run, and the next Ctrl-R would
		// reach a cooked terminal (VREPRINT on macOS). The first prompt follows
		// no command and has no D, so this is the third.
		const std::string fresh_prompt = "\x1b[?2004h\x1b]133;D;";
		ASSERT_TRUE(shell.wait_for(fresh_prompt, 3)) << mode_name(execution);

		// Esc leaves the line as it was - empty - whatever was pasted.
		shell.type("\x12");
		ASSERT_TRUE(shell.wait_for("history · global", 2)) << mode_name(execution);
		shell.type("\x1b[200~beta\x1b[201~");
		// The second `1/1`: the first picker already showed one.
		ASSERT_TRUE(shell.wait_for_uncoloured("1/1", 2)) << mode_name(execution);
		shell.type("\x1b");
		// Past the lone Esc's disambiguation, so the next key is not Alt-e.
		std::this_thread::sleep_for(std::chrono::milliseconds{300});
		shell.type("echo \"after=$((1+1))\"\r");
		EXPECT_TRUE(shell.wait_for("after=2\r\n"))
			<< mode_name(execution) << ": the paste reached the line; saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, APasteIntoZiNarrowsTheListInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		make_three(home);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);
		std::size_t prompts = visit_three(shell, execution);

		shell.type("zi\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("dirs  1/3"))
			<< mode_name(execution) << ": no list; saw: " << shell.seen();
		shell.type("\x1b[200~alp\x1b[201~");
		EXPECT_TRUE(shell.wait_for_uncoloured("dirs  1/1"))
			<< mode_name(execution) << ": the paste did not narrow; saw: " << shell.seen();
		shell.type("\r");
		++prompts;
		ASSERT_TRUE(shell.wait_for(kPrompt, prompts)) << mode_name(execution);
		shell.type("echo \"at=$((1+1))$PWD\"\r");
		EXPECT_TRUE(shell.wait_for("at=2" + home.path() + "/work/alpha-proj"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPty, LeshperImportZoxideMergesItsDatabaseOnceAndZUsesIt) {
	const scratch_home home{kRc};
	const std::string gamma = home.path() + "/proj/gamma";
	std::filesystem::create_directories(gamma);
	std::filesystem::create_directories(home.path() + "/zo");
	{
		std::ofstream db{home.path() + "/zo/db.txt"};
		db << "1797443498\t0000004.00\t" << gamma << "\n"
		   << "1797443498\t0000001.00\t/nonexistent/delta\n";
	}
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("_ZO_DATA_DIR=\"$HOME/zo\" leshper import zoxide\r");
	EXPECT_TRUE(shell.wait_for(": 2 new, 0 raised, 0 unchanged, 0 skipped")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	shell.type("leshper import zoxide \"$HOME/zo/db.txt\"\r");
	EXPECT_TRUE(shell.wait_for(": 0 new, 0 raised, 2 unchanged, 0 skipped")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3));
	shell.type("z gam; echo \"g-at=$((1+1))$PWD\"\r");
	EXPECT_TRUE(shell.wait_for("g-at=2" + gamma)) << shell.seen();
}

TEST(UiPtyExecution, BindMinusRUnbindsAKeyTheNextKeystrokeSeesInBothModes) {
	// #256: `bind -r` typed at the prompt, then the key pressed over the real
	// terminal. Ctrl-A no longer moves to the start of the line, and the
	// printable an rc file bound types itself again through the floor. That key
	// is named through $k, because typing it on the command line would run it.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{"PS1='lesh-test>'\nk=%\nbind % end_of_line\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution);

		shell.type("bind -r '<C-a>' \"$k\"\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution) << ": " << shell.seen();

		shell.type("echo ab");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo ab")) << mode_name(execution);
		shell.type("\x01");   // Ctrl-A: unbound now, so the cursor stays at the end
		shell.type("%-X\r");
		EXPECT_TRUE(shell.wait_for("ab%-X\r\n"))
			<< mode_name(execution) << ": the unbound keys still acted; saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << mode_name(execution);
	}
}

// ===========================================================================
// THE KITTY KEYBOARD PROTOCOL (#278)
// ===========================================================================
//
// The harness is the terminal, so it answers the query the way kitty does -
// `CSI ? flags u`, then the DA1 the shell sent as the sentinel - or the way a
// legacy terminal does, DA1 alone. The bytes are spelled out here rather than
// taken from tty.h, for this file's usual reason: the shell does not get to
// agree with itself.

namespace {

constexpr std::string_view kKittyQuery = "\x1b[?u\x1b[c";
constexpr std::string_view kKittyPush = "\x1b[>5u";
constexpr std::string_view kKittyPop = "\x1b[<u";
constexpr std::string_view kPasteOff = "\x1b[?2004l";
constexpr std::string_view kKittyAnswers = "\x1b[?0u\x1b[?62;22c";
constexpr std::string_view kLegacyAnswer = "\x1b[?62;22c";

// A session on a terminal that speaks the protocol, at its first prompt with the
// flags pushed.
[[nodiscard]] bool reach_a_kitty_prompt(shell_on_a_pty& shell) {
	if (!shell.wait_for(kKittyQuery) || !shell.wait_for(kPrompt))
		return false;
	shell.type(kKittyAnswers);
	return shell.wait_for(kKittyPush);
}

} // namespace

TEST(UiPtyExecution, TheKittyFlagsArePoppedForACommandAndPushedAfterItInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(reach_a_kitty_prompt(shell)) << mode_name(execution) << ": " << shell.seen();

		shell.type("echo kitty$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("kitty2")) << mode_name(execution) << ": " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kKittyPush, 2)) << mode_name(execution) << ": " << shell.seen();

		// THE ORDER: pushed at the prompt, popped before the paste toggle and
		// before the command wrote a byte, pushed again only after it finished.
		const std::string wire = shell.seen();
		const std::size_t pushed = wire.find(kKittyPush);
		const std::size_t popped = wire.find(kKittyPop, pushed);
		const std::size_t paste_off = wire.find(kPasteOff, pushed);
		const std::size_t output = wire.find("kitty2");
		const std::size_t again = wire.find(kKittyPush, pushed + 1);
		ASSERT_NE(popped, std::string::npos) << mode_name(execution) << ": never popped";
		EXPECT_LT(pushed, popped) << mode_name(execution);
		EXPECT_LT(popped, paste_off) << mode_name(execution);
		EXPECT_LT(popped, output) << mode_name(execution) << ": the command ran under the flags";
		EXPECT_LT(output, again) << mode_name(execution);
		EXPECT_EQ(shell.count_of(kKittyQuery), 1u) << mode_name(execution) << ": asked twice";
		EXPECT_EQ(shell.count_of(kKittyPop), 1u) << mode_name(execution);

		// And on the way out, the last push has its pop.
		shell.type("exit\r");
		ASSERT_TRUE(shell.reap().has_value()) << mode_name(execution);
		const std::string& last = shell.seen();
		EXPECT_LT(last.rfind(kKittyPush), last.rfind(kKittyPop))
			<< mode_name(execution) << ": exit left the flags pushed";
	}
}

TEST(UiPtyExecution, AKittyKeyReachesItsBindingInBothModes) {
	// `CSI 97;5u` is Ctrl-A under the protocol, and Ctrl-A is bound to
	// beginning_of_line: the `e` lands at the front and the line runs as `echo`.
	// The Enter is `CSI 13u`, the form a terminal MAY send for it.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(reach_a_kitty_prompt(shell)) << mode_name(execution) << ": " << shell.seen();

		shell.type("cho bound$((1 + 1))");
		ASSERT_TRUE(shell.wait_for_uncoloured("cho bound$((1 + 1))")) << mode_name(execution);
		shell.type("\x1b[97;5u");
		shell.type("e\x1b[13u");
		EXPECT_TRUE(shell.wait_for("bound2")) << mode_name(execution) << ": " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
	}
}

TEST(UiPty, KittyControlCIsStillAnInterruptAtThePrompt) {
	// Under the protocol Ctrl-C arrives as `CSI 99;5u` and the driver raises
	// nothing; the shell must still cancel the line with status 130.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(reach_a_kitty_prompt(shell)) << shell.seen();

	shell.type("echo never-run");
	ASSERT_TRUE(shell.wait_for("never-run"));
	shell.type("\x1b[99;5u");
	ASSERT_TRUE(shell.wait_for("^C")) << "no cancel indicator; saw: " << shell.seen();
	shell.type("echo status=$?\r");
	EXPECT_TRUE(shell.wait_for("status=130")) << "saw: " << shell.seen();
}

TEST(UiPty, ALegacyTerminalIsAskedOnceAndNeverPushed) {
	// DA1 with no flags answer before it: the protocol is never turned on, and
	// so never off either.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kKittyQuery));
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type(kLegacyAnswer);
	shell.type("echo legacy$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("legacy2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));
	shell.type("exit\r");
	ASSERT_TRUE(shell.reap().has_value());
	EXPECT_EQ(shell.count_of(kKittyQuery), 1u);
	EXPECT_EQ(shell.count_of(kKittyPush), 0u) << shell.seen();
	EXPECT_EQ(shell.count_of(kKittyPop), 0u) << shell.seen();
}

// ===========================================================================
// SYNCHRONIZED OUTPUT (#411)
// ===========================================================================
//
// DECRQM `CSI ? 2026 $ p` rides in front of the kitty query, in the same write;
// the harness answers DECRPM the way a terminal would. From the answer on,
// every frame is `CSI ? 2026 h` ... `CSI ? 2026 l`, and a command is never
// handed the terminal with a bracket open.

namespace {

constexpr std::string_view kSyncQuery = "\x1b[?2026$p";
constexpr std::string_view kSyncBegin = "\x1b[?2026h";
constexpr std::string_view kSyncEnd = "\x1b[?2026l";

// Every begin in `wire` from `from` on has its end before the next begin.
[[nodiscard]] ::testing::AssertionResult brackets_pair(std::string_view wire, std::size_t from) {
	std::size_t at = from;
	for (std::size_t begin = wire.find(kSyncBegin, at); begin != std::string_view::npos;
	     begin = wire.find(kSyncBegin, at)) {
		const std::size_t end = wire.find(kSyncEnd, begin);
		if (end == std::string_view::npos)
			return ::testing::AssertionFailure() << "a bracket left open at " << begin;
		const std::size_t next = wire.find(kSyncBegin, begin + 1);
		if (next != std::string_view::npos && next < end)
			return ::testing::AssertionFailure() << "brackets nested at " << next;
		at = end;
	}
	return ::testing::AssertionSuccess();
}

// A prompt on a terminal that answered DECRPM 2026 with `answer` - or, with
// null, a terminal that answered DA1 alone.
[[nodiscard]] bool reach_a_prompt_answering(shell_on_a_pty& shell, const char* answer) {
	if (!shell.wait_for(kSyncQuery) || !shell.wait_for(kKittyQuery) || !shell.wait_for(kPrompt))
		return false;
	// In the order asked: the DECRPM, then DA1.
	shell.type(std::string{answer != nullptr ? answer : ""} + std::string{kLegacyAnswer});
	return true;
}

} // namespace

TEST(UiPty, TheSynchronizedOutputQueryRidesTheStartupBatch) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kKittyQuery));
	// One write, DECRQM first, so DA1 still closes the batch.
	EXPECT_EQ(shell.count_of(std::string{kSyncQuery} + std::string{kKittyQuery}), 1u)
		<< shell.seen();
}

TEST(UiPty, FramesAreBracketedOnceTheTerminalAnswersTwo) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(reach_a_prompt_answering(shell, "\x1b[?2026;2$y")) << shell.seen();
	// The answer is in once a keystroke's frame comes back bracketed.
	shell.type("e");
	ASSERT_TRUE(shell.wait_for(kSyncBegin)) << "never bracketed: " << shell.seen();
	const std::size_t from = shell.seen().find(kSyncBegin);
	shell.type("cho sync$((1 + 1))");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo sync$((1 + 1))")) << shell.seen();

	// The accept, typed while frames are still going out: none is left open when
	// the command writes, and the hand-off itself ends the mode with paste off.
	shell.type("\r");
	ASSERT_TRUE(shell.wait_for("sync2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	const std::string wire = shell.seen();
	const std::size_t output = wire.find("sync2");
	EXPECT_TRUE(brackets_pair(std::string_view{wire}.substr(0, output), from)) << wire;
	EXPECT_LT(wire.rfind(kSyncEnd, output), output);
	const std::size_t handed = wire.rfind("\x1b[?2026l\x1b[?2004l", output);
	EXPECT_NE(handed, std::string::npos) << "leave_raw did not end the mode: " << wire;
	EXPECT_EQ(wire.find(kSyncBegin, handed), wire.find(kSyncBegin, output))
		<< "a frame opened between the hand-off and the command's output";

	// And on the way out.
	shell.type("exit\r");
	ASSERT_TRUE(shell.reap().has_value());
	const std::string& last = shell.seen();
	EXPECT_TRUE(brackets_pair(last, from)) << last;
	EXPECT_EQ(shell.count_of(kSyncQuery), 1u) << "asked twice";
}

TEST(UiPty, NoBracketWhenTheTerminalAnswersZeroOrNothing) {
	for (const char* answer : {"\x1b[?2026;0$y", static_cast<const char*>(nullptr)}) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(reach_a_prompt_answering(shell, answer)) << shell.seen();
		shell.type("echo plain$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("plain2")) << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		shell.type("exit\r");
		ASSERT_TRUE(shell.reap().has_value());
		EXPECT_EQ(shell.count_of(kSyncBegin), 0u) << (answer ? "0" : "none") << shell.seen();
		EXPECT_EQ(shell.count_of(kSyncEnd), 0u) << (answer ? "0" : "none") << shell.seen();
	}
}

TEST(UiPty, DashCAsksNothingAndBracketsNothing) {
	// A `lesh -c` on the same terminal: not interactive, so no query and no
	// frame - only the parent's own prompt is bracketed.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(reach_a_prompt_answering(shell, "\x1b[?2026;2$y")) << shell.seen();
	shell.type("'" + std::string{LESH_BINARY} + "' -c 'echo dashc$((1 + 1))'\r");
	ASSERT_TRUE(shell.wait_for("dashc2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	const std::string wire = shell.seen();
	const std::size_t accepted = wire.rfind("\x1b[?2004l", wire.find("dashc2"));
	ASSERT_NE(accepted, std::string::npos) << wire;
	const std::string_view child =
		std::string_view{wire}.substr(accepted, wire.find("dashc2") - accepted);
	EXPECT_EQ(child.find("\x1b[?2026"), std::string_view::npos)
		<< "the -c child wrote a mode or a query: " << wire;
	EXPECT_EQ(shell.count_of(kSyncQuery), 1u) << "the -c child asked: " << wire;
}

// ===========================================================================
// THE MODE STACK, END TO END (#410)
// ===========================================================================
//
// The harness answers the whole probe the way Ghostty does (its
// stream_handler.zig: XTVERSION `ghostty <version>`, DA2 `1;10;0`, DA1
// `62;22;52`) with kitty keys and synchronized output. From then on every
// hand-off is ONE write of the stack's restore, in its order, and every prompt
// gets the modes back in ONE write, in entry order.

namespace {

// 2027 answers 1, set: Ghostty's default `grapheme-width-method = unicode`
// sets the mode at startup, so the stack has nothing to set or reset (#410).
constexpr std::string_view kGhosttyAnswers =
	"\x1bP>|ghostty 1.2.0\x1b\\\x1b[>1;10;0c\x1b[?2027;1$y\x1b[?2031;2$y\x1b[?1004;2$y"
	"\x1b[?1006;2$y\x1b[?2026;2$y\x1b[?0u\x1b[?62;22;52c";
// Ghostty answers 2031 with 2 and the default theme is made from the
// terminal's colours, so the stack owns the scheme reports too (#409).
// The kitty flags are off by then: that goes out as the Enter is read (#500).
constexpr std::string_view kRestore = "\x1b[?2031l\x1b[?2026l\x1b[?2004l";
constexpr std::string_view kModesBack = "\x1b[>5u\x1b[?2031h\x1b[?2004h";

[[nodiscard]] bool reach_a_probed_prompt(shell_on_a_pty& shell) {
	if (!shell.wait_for("\x1b[?u\x1b[c") || !shell.wait_for(kPrompt))
		return false;
	shell.type(kGhosttyAnswers);
	return shell.wait_for(kKittyPush);
}

// No set sequence of any mode the stack owns in `wire` between `from` and `to`.
[[nodiscard]] ::testing::AssertionResult no_mode_set(std::string_view wire, std::size_t from,
                                                     std::size_t to) {
	const std::string_view span = wire.substr(from, to - from);
	for (const std::string_view set : {"\x1b[>5u", "\x1b[?2004h", "\x1b[?2026h", "\x1b[?1004h",
	                                   "\x1b[?1000h", "\x1b[?2027h"})
		if (span.find(set) != std::string_view::npos)
			return ::testing::AssertionFailure() << "a mode was on for the command";
	return ::testing::AssertionSuccess();
}

} // namespace

TEST(UiPtyExecution, ACommandGetsTheOriginalModesAndThePromptGetsThemBackInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(reach_a_probed_prompt(shell)) << mode_name(execution) << ": " << shell.seen();

		shell.type("echo modes$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("modes2\r\n")) << mode_name(execution) << ": " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kModesBack)) << mode_name(execution) << ": " << shell.seen();

		const std::string wire = shell.seen();
		const std::size_t output = wire.find("modes2\r\n");
		const std::size_t handed = wire.rfind(kRestore, output);
		ASSERT_NE(handed, std::string::npos)
			<< mode_name(execution) << ": the restore was not one write in its order: " << wire;
		EXPECT_TRUE(no_mode_set(wire, handed, output)) << mode_name(execution) << ": " << wire;
		const std::size_t popped = wire.rfind(kKittyPop, handed);
		ASSERT_NE(popped, std::string::npos) << mode_name(execution) << ": " << wire;
		EXPECT_GT(popped, wire.rfind(kKittyPush, handed)) << mode_name(execution) << ": " << wire;
		EXPECT_LT(popped, wire.find("\r\n", popped)) << mode_name(execution);
		const std::size_t back = wire.find(kModesBack, output);
		ASSERT_NE(back, std::string::npos) << mode_name(execution) << ": " << wire;
		EXPECT_EQ(wire.find("\x1b[?2004h", output), back + kModesBack.size() - 8)
			<< mode_name(execution) << ": the modes came back in more than one piece";
		EXPECT_EQ(shell.count_of("\x1b[>0q"), 1u) << mode_name(execution) << ": probed twice";

		shell.type("exit\r");
		ASSERT_TRUE(shell.reap().has_value()) << mode_name(execution);
		const std::string& last = shell.seen();
		EXPECT_GT(last.rfind(kRestore), last.rfind(kKittyPush)) << mode_name(execution);
	}
}

TEST(UiPty, AStoppedCommandHandsThePromptItsModesBack) {
	// Ctrl-Z stops the command, not the shell (which ignores SIGTSTP): the
	// command had the terminal's own modes, and the prompt that comes back gets
	// the editor's in one write.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(reach_a_probed_prompt(shell)) << shell.seen();
	shell.type(announced_to_stop("sleep 30") + "\r");
	ASSERT_TRUE(shell.wait_for(kRestore)) << shell.seen();
	ASSERT_TRUE(shell.wait_until_up()) << shell.seen();
	const std::size_t before_stop = shell.seen().size();
	shell.type("\x1a");
	ASSERT_TRUE(shell.wait_for(kStopReport)) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kModesBack)) << shell.seen();
	const std::string wire = shell.seen();
	EXPECT_NE(wire.find(kModesBack, before_stop), std::string::npos) << wire;
	shell.type("jobs -l; echo listed-$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("listed-2")) << shell.seen();
	const std::vector<pid_t> listed = suspended_pids(shell.seen());
	ASSERT_EQ(listed.size(), 1u) << shell.seen();
	const pid_t stopped = listed[0];
	ASSERT_GT(stopped, 0) << wire;
	::kill(stopped, SIGKILL);
	shell.type("echo after$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("after2\r\n")) << shell.seen();
	const std::string again = shell.seen();
	const std::size_t output = again.find("after2\r\n");
	EXPECT_NE(again.rfind(kRestore, output), std::string::npos) << again;
}

TEST(UiPty, ExecFromThePromptReplacesAShellThatAlreadyGaveTheModesBack) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(reach_a_probed_prompt(shell)) << shell.seen();
	shell.type("exec /bin/sh -c 'echo execd$((1 + 1))'\r");
	ASSERT_TRUE(shell.wait_for("execd2")) << shell.seen();
	ASSERT_TRUE(shell.reap().has_value());
	const std::string& wire = shell.seen();
	const std::size_t output = wire.find("execd2");
	const std::size_t handed = wire.rfind(kRestore, output);
	ASSERT_NE(handed, std::string::npos) << wire;
	EXPECT_TRUE(no_mode_set(wire, handed, wire.size())) << "a mode outlived the exec: " << wire;
}

// MODE 2027 END TO END (#410). The harness answers the probe as a terminal
// already clustering (1, Ghostty's default), as one whose 2027 is settable
// (2) and as one that never clusters (4), types a ZWJ
// family (man, woman, girl) and a flag, then `x`, and moves the cursor one
// left, onto the `x`. The column the editor sends it to is the width model:
// after the 10-column prompt, a clustering terminal drew the family and the
// flag in two cells each (column 14); one that does not drew every pictograph
// and every regional indicator in two (column 20).
namespace {

constexpr std::string_view kFamilyFlag =
	"\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7"   // family
	"\xF0\x9F\x87\xA9\xF0\x9F\x87\xAA";                                            // DE

std::string answers_with_2027(char reply) {
	std::string out{kGhosttyAnswers};
	const std::size_t at = out.find("\x1b[?2027;");
	out[at + 8] = reply;
	return out;
}

} // namespace

TEST(UiPty, Mode2027SetsTheModeAndTheCursorFollowsTheWidthModel) {
	struct one_case {
		char reply;
		std::string_view onto_x;
	};
	for (const one_case c : {one_case{'1', "\r\x1b[14C"}, one_case{'2', "\r\x1b[14C"},
	                         one_case{'4', "\r\x1b[20C"}}) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for("\x1b[?u\x1b[c") && shell.wait_for(kPrompt)) << shell.seen();
		shell.type(answers_with_2027(c.reply));
		ASSERT_TRUE(shell.wait_for(kKittyPush)) << c.reply << ": " << shell.seen();
		if (c.reply == '2')
			ASSERT_TRUE(shell.wait_for("\x1b[?2027h")) << "settable, so set: " << shell.seen();
		shell.type(kFamilyFlag);
		shell.type("x");
		ASSERT_TRUE(shell.wait_for("x")) << shell.seen();
		const std::size_t before_left = shell.seen().size();
		shell.type("\x1b[D");
		ASSERT_TRUE(shell.wait_for("\x1b[?2026l", shell.count_of("\x1b[?2026l") + 1))
			<< c.reply << ": " << shell.seen();
		const std::string wire = shell.seen();
		EXPECT_NE(wire.find(c.onto_x, before_left), std::string::npos)
			<< c.reply << ": " << ::testing::PrintToString(wire.substr(before_left));

		// Ctrl-C under the kitty protocol. Prompts are counted: the 4 answer
		// repainted the first one in its new geometry.
		const std::size_t prompts = shell.count_of(kPrompt);
		shell.type("\x1b[99;5u");
		ASSERT_TRUE(shell.wait_for(kPrompt, prompts + 1)) << c.reply << ": " << shell.seen();
		shell.type("exit\r");
		ASSERT_TRUE(shell.reap().has_value()) << c.reply << ": " << ::testing::PrintToString(shell.seen().substr(shell.seen().size() > 600 ? shell.seen().size() - 600 : 0));
		const std::string& last = shell.seen();
		if (c.reply == '2') {
			EXPECT_GT(last.rfind("\x1b[<u\x1b[?2027l\x1b[?2026l\x1b[?2004l"), last.rfind("\x1b[?2027h"))
				<< "the mode reset on exit, in the restore's order: " << last;
		} else {
			EXPECT_EQ(shell.count_of("\x1b[?2027"), 1u) << "only asked, never set or reset: " << last;
		}
	}
}

TEST(UiPty, TheFirstPromptDoesNotWaitForTheProbe) {
	// Nothing answers: the prompt is painted all the same, after the probe's
	// one write and in a write of its own.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	const std::string wire = shell.seen();
	const std::size_t probe = wire.find("\x1b[>0q");
	ASSERT_NE(probe, std::string::npos) << wire;
	EXPECT_LT(probe, wire.find(kPrompt));
	EXPECT_EQ(shell.count_of("\x1b[>0q"), 1u);
}

// ===========================================================================
// TYPE-AHEAD AFTER THE ENTER THAT STARTS A COMMAND (#264)
// ===========================================================================
//
// `cat -n⏎hello⏎` in ONE write, as `tmux send-keys` delivers it: bash, zsh and
// fish all give `hello` to cat, and so must lesh, which never reads past the Enter. `cat -n` because its `1<TAB>` is a mark only the
// command can write: the terminal's own echo of the line is
// `hello` too.

namespace {

void expect_typeahead_reaches_the_command(const char* execution) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home, "xterm-256color", execution};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kKittyQuery));
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type(kLegacyAnswer);

	shell.type(std::string{kSayUp} + "cat -n\rhello\r");
	// macOS's cat writes at end of input, so the Ctrl-D comes first - once the
	// line is running, so that it is typed to cat rather than ahead with the rest.
	ASSERT_TRUE(shell.wait_until_up()) << shell.seen();
	shell.type("\x04");
	EXPECT_TRUE(shell.wait_for("1\thello")) << "cat never read it; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();

	// AND THE NEXT PROMPT IS EMPTY: nothing typed for cat ran as a command.
	shell.type("echo next$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("next2")) << shell.seen();
	EXPECT_EQ(shell.count_of("not found"), 0u) << "hello ran at the prompt: " << shell.seen();
}

} // namespace

TEST(UiPtyExecution, TypeAheadAfterEnterReachesTheCommandInBothModes) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		expect_typeahead_reaches_the_command(execution);
	}
}

TEST(UiPtyExecution, KittyTypeAheadIsLegacyOnceTheTerminalHasTheSwitchOffInBothModes) {
	// Text, Enter and the arrows are the same bytes either way. A Ctrl-A typed
	// before the terminal heard is `CSI 97;5u` to cat, as in any shell (#500).
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(reach_a_kitty_prompt(shell)) << shell.seen();

		shell.type(std::string{kSayUp} + "cat -n\r\x1b[97;5ux\r");
		ASSERT_TRUE(shell.wait_until_up()) << shell.seen();
		shell.type("\x01y\r\x04");
		EXPECT_TRUE(shell.wait_for("1\t\x1b[97;5ux")) << "saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("2\t\x01y")) << "saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
		shell.type("echo next$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("next2")) << shell.seen();
		EXPECT_EQ(shell.count_of("not found"), 0u) << shell.seen();
	}
}

// #281: init.lua runs before the first prompt asks, so a Ctrl+Shift+letter
// binding it makes waits for the answer - a warning on a legacy one, nothing on
// kitty, and nothing before either.
TEST(UiPty, ACtrlShiftBindingWarnsOnlyWhenTheAnswerIsLegacy) {
	constexpr std::string_view kWarning = "needs the kitty keyboard protocol";
	for (const bool kitty : {false, true}) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "local K = lesh.keys\n"
		                  "lesh.keymap.set('emacs', K(K.ctrl, K.shift, K.x), 'kill_line')\n");
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kKittyQuery));
		ASSERT_TRUE(shell.wait_for(kPrompt));
		EXPECT_EQ(shell.count_of(kWarning), 0u) << "warned before the answer: " << shell.seen();
		shell.type(kitty ? kKittyAnswers : kLegacyAnswer);
		shell.type("echo answered$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("answered2")) << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		EXPECT_EQ(shell.count_of(kWarning), kitty ? 0u : 1u)
			<< (kitty ? "kitty" : "legacy") << ": " << shell.seen();
	}
}

TEST(UiPty, DyingOnTheAssertPathPopsTheKittyFlags) {
	// #98 decision 5's restore, with the protocol pushed: the async-signal-safe
	// path writes the pop too, or the user's terminal keeps sending CSI u to
	// whatever shell is under this one.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(reach_a_kitty_prompt(shell)) << shell.seen();

	ASSERT_EQ(::kill(shell.child(), SIGABRT), 0);
	ASSERT_TRUE(shell.reap().has_value()) << "the child outlived SIGABRT";
	const std::string& wire = shell.seen();
	EXPECT_LT(wire.rfind(kKittyPush), wire.rfind(kKittyPop)) << "saw: " << wire;
}

// ---------------------------------------------------------------------------
// #259: Lua key bindings over the real binary, in both execution modes. The
// binding's coroutine, its suspension in `lesh.run`, the keys typed while the
// program runs, Ctrl-C and a `tty = true` child are all on the loop's path,
// which only a pty reaches.
// ---------------------------------------------------------------------------

TEST(UiPtyExecution, ALuaBoundKeyEditsTheLineInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
		                  "  buf:insert('echo from-lua-$((40 + 2))')\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x07");
		ASSERT_TRUE(shell.wait_for_uncoloured("from-lua-$((40 + 2))"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("from-lua-42")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, LeshRunInABindingDoesNotBlockTypingInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
		                  "  local r = lesh.run{ 'sh', '-c', 'until [ -e ~/go ]; do sleep 0.02; done; echo hi' }\n"
		                  "  buf:insert(' ran-' .. r.stdout:sub(1, -2))\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo a");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo a")) << mode_name(execution);
		shell.type("\x07");
		shell.type("bc");
		// THE KEYS TYPED DURING THE RUN ARE ON SCREEN BEFORE IT ENDS. Raw
		// bytes: the repaint moves the cursor over the coloured command word.
		ASSERT_TRUE(shell.wait_for("bc")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("ran-hi"), 0u) << mode_name(execution);
		std::ofstream{home.path() + "/go"}.put('\n');
		// And the result is applied afterwards, at the cursor the typing left.
		ASSERT_TRUE(shell.wait_for("ran-hi")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("abc ran-hi")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #261: a timer and a sleeping `lesh.async` task, driven by the real loop: the
// timer ticks at the prompt and NOT while a command runs (ADR-0011), and the
// task wakes on its own.
TEST(UiPtyExecution, ATimerTicksAtThePromptButNotDuringACommandInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "TICKS = 0\n"
		                  "lesh.timer(20, function(ev) TICKS = TICKS + 1; lesh.var.TICKS = TICKS end)\n"
		                  "lesh.async(function() lesh.sleep(50); lesh.var.SLEPT = 'yes' end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		std::this_thread::sleep_for(std::chrono::milliseconds{200});
		shell.type("echo \"slept=$SLEPT ticked=$((TICKS > 2))\"\r");
		EXPECT_TRUE(shell.wait_for("slept=yes ticked=1"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		shell.type("a=$TICKS; sleep 0.3; echo \"during=$((TICKS - a))\"\r");
		EXPECT_TRUE(shell.wait_for("during=0")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #261: a job started by init.lua, driven by the real loop: its output is read
// while a command runs, and its callback runs only once the prompt is back.
TEST(UiPtyExecution, AJobsCallbackRunsAtThePromptNotDuringACommandInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.job({ 'sh', '-c', 'sleep 0.3; echo late' }, { lines = true,\n"
		                  "  stdout = function(l) lesh.var.LATE = l end })\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("sleep 0.6; echo \"during=[$LATE]\"\r");
		EXPECT_TRUE(shell.wait_for("during=[]")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo \"after=[$LATE]\"\r");
		EXPECT_TRUE(shell.wait_for("after=[late]")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #316 point 8: `lesh.cmd` from a key binding ran the shell under the frame,
// with the terminal raw. It is handed the terminal as `bind -x` is now: the
// command sees a cooked tty, and the binding resumes on a repainted line.
TEST(UiPtyExecution, LeshCmdFromABindingGetsTheTerminalInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
		                  "  local status = lesh.cmd(\"stty -a | grep -o -- '-\\\\?icanon' | head -1; (exit 3)\")\n"
		                  "  buf:insert('st' .. status)\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo x");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo x")) << mode_name(execution);
		shell.type("\x07");
		ASSERT_TRUE(shell.wait_for("icanon")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("-icanon"), 0u) << mode_name(execution) << ": the command ran raw";
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("xst3")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #486: `lesh.source` from a key binding suspends as `lesh.cmd` does.
TEST(UiPtyExecution, LeshSourceFromABindingAnswersInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		std::ofstream{home.path() + "/a file"} << "SOURCED=in-$((1 + 1))\necho ran-$((2 + 1))\n";
		home.write_config("init.lua",
		                  "lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
		                  "  local a, b = lesh.source('~/a file')\n"
		                  "  local c, d = lesh.source('~/nosuch')\n"
		                  "  buf:insert(tostring(a) .. tostring(b) .. tostring(c) .. #d)\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo $SOURCED-");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo $SOURCED-")) << mode_name(execution);
		shell.type("\x07");
		ASSERT_TRUE(shell.wait_for("ran-3")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("in-2-truenilfalse")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ControlCCancelsALeshRunAndKillsTheChildInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string pidfile = home.path() + "/run.pid";
		home.write_config("init.lua",
		                  "lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
		                  "  lesh.run{ 'sh', '-c', 'echo $$ > " + pidfile + "; exec sleep 5' }\n"
		                  "  buf:insert('resumed')\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo x");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo x")) << mode_name(execution);
		shell.type("\x07");
		pid_t child = 0;
		for (int i = 0; i < 200 && child <= 0; ++i) {
			std::ifstream in{pidfile};
			in >> child;
			if (child <= 0)
				std::this_thread::sleep_for(std::chrono::milliseconds{10});
		}
		ASSERT_GT(child, 0) << mode_name(execution) << ": the program never started";
		shell.type("\x03");
		bool gone = false;
		for (int i = 0; i < 2000 && !gone; ++i) {
			gone = ::kill(child, 0) != 0 && errno == ESRCH;
			if (!gone)
				std::this_thread::sleep_for(std::chrono::milliseconds{10});
		}
		EXPECT_TRUE(gone) << mode_name(execution) << ": the child outlived Ctrl-C";
		// The line stays, the binding does not resume, and the next command is
		// not abandoned by the interrupt the program took.
		shell.type("y\r");
		EXPECT_TRUE(shell.wait_for("xy")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("resumed"), 0u) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo status=$?\r");
		EXPECT_TRUE(shell.wait_for("status=0")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #314: a BLOCKING `lesh.run` - here a Lua builtin's, as in a hook or at
// config time - has its child in a group of its own, so the terminal's SIGINT
// reaches only the shell. The run sees it pending and interrupts the child; it
// answers the result, and the Ctrl-C the child died of abandons the rest of the
// line as a foreground command's does.
TEST(UiPtyExecution, ControlCInterruptsABlockingLeshRunInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string pidfile = home.path() + "/run.pid";
		home.write_config("init.lua",
		                  "lesh.builtin('slowrun', function(argv)\n"
		                  "  local r = lesh.run{ 'sh', '-c', 'echo $$ > " + pidfile + "; exec sleep 30' }\n"
		                  "  lesh.var.RUNSIG = tostring(r.signal)\n"
		                  "  return r.ok and 0 or 130\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("slowrun; echo not-$((1 + 1))-abandoned\r");
		pid_t child = 0;
		for (int i = 0; i < 2000 && child <= 0; ++i) {
			std::ifstream in{pidfile};
			in >> child;
			if (child <= 0)
				std::this_thread::sleep_for(std::chrono::milliseconds{10});
		}
		ASSERT_GT(child, 0) << mode_name(execution) << ": the program never started";
		const auto pressed = awake_clock::now();
		shell.type("\x03");
		bool gone = false;
		for (int i = 0; i < 2000 && !gone; ++i) {
			gone = ::kill(child, 0) != 0 && errno == ESRCH;
			if (!gone)
				std::this_thread::sleep_for(std::chrono::milliseconds{10});
		}
		EXPECT_TRUE(gone) << mode_name(execution) << ": the child outlived Ctrl-C";
		if (!gone)
			(void)::kill(child, SIGKILL);
		EXPECT_LT(awake_clock::now() - pressed, std::chrono::seconds{25})
			<< mode_name(execution);
		shell.type("echo \"sig=$RUNSIG\"\r");
		EXPECT_TRUE(shell.wait_for("sig=SIGINT")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("not-2-abandoned"), 0u) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #317: the same blocking run inside a child the prompt forked. A pipeline
// stage, a `$( )` and a `( )` take SIGINT's default action, so nothing in them
// forwards the Ctrl-C; with the program in a group of its own the child died and
// the program ran on as an orphan. It stays in the child's group now, which the
// terminal's Ctrl-C reaches.
TEST(UiPtyExecution, ControlCReachesALeshRunInAForkedChildInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string pidfile = home.path() + "/run.pid";
		home.write_config("init.lua",
		                  "lesh.builtin('slowrun', function(argv)\n"
		                  "  lesh.run{ 'sh', '-c', 'echo $$ > " + pidfile + "; exec sleep 30' }\n"
		                  "  return 0\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		std::size_t prompts = 1;
		for (const char* shape : {"slowrun | cat", "x=$(slowrun)", "(slowrun; :)"}) {
			std::filesystem::remove(pidfile);
			shell.type(std::string{shape} + "\r");
			pid_t child = 0;
			for (int i = 0; i < 300 && child <= 0; ++i) {
				std::ifstream in{pidfile};
				in >> child;
				if (child <= 0)
					std::this_thread::sleep_for(std::chrono::milliseconds{10});
			}
			ASSERT_GT(child, 0) << mode_name(execution) << " " << shape << ": never started";
			shell.type("\x03");
			bool gone = false;
			for (int i = 0; i < 300 && !gone; ++i) {
				gone = ::kill(child, 0) != 0 && errno == ESRCH;
				if (!gone)
					std::this_thread::sleep_for(std::chrono::milliseconds{10});
			}
			EXPECT_TRUE(gone) << mode_name(execution) << " " << shape << ": the program outlived Ctrl-C";
			if (!gone)
				(void)::kill(child, SIGKILL);
			EXPECT_TRUE(shell.wait_for(kPrompt, ++prompts))
				<< mode_name(execution) << " " << shape << ": saw: " << shell.seen();
		}
	}
}

TEST(UiPtyExecution, ATtyRunGetsTheTerminalAndTheEditorComesBackInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
		                  "  local r = lesh.run({ 'sh', '-c', 'printf \"name? \" >&2; read x; printf %s \"$x\"' },\n"
		                  "                     { tty = true })\n"
		                  "  buf:insert('echo tty-' .. r.stdout)\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x07");
		ASSERT_TRUE(shell.wait_for("name? ")) << mode_name(execution) << ": saw: " << shell.seen();
		// A newline, not Enter: the terminal is back in the mode lesh found it
		// in, and the harness's pty does not map CR.
		shell.type("bob\n");
		ASSERT_TRUE(shell.wait_for("tty-bob"))
			<< mode_name(execution) << ": the editor did not come back; saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("tty-bob", 2)) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, BufChangedSaysWhetherTheLineMovedDuringTheRunInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.keymap.set('emacs', 'ctrl+g', function(buf)\n"
		                  "  buf:insert('[')\n"
		                  "  lesh.run{ 'sleep', '0.3' }\n"
		                  "  buf:insert(buf:changed() and 'C]' or 'S]')\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo ");
		shell.type("\x07");
		shell.type("z");
		ASSERT_TRUE(shell.wait_for("C]")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		ASSERT_TRUE(shell.wait_for("[zC]")) << mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution);
		shell.type("echo ");
		shell.type("\x07");
		ASSERT_TRUE(shell.wait_for("S]")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("[S]")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("[C]"), 0u) << mode_name(execution);
	}
}

// --- #260: hooks, Lua builtins and a typed prompt, over a pty ---------------------
//
// Each event fires from the session, on the command lane - the execution fiber
// by default, the host's stack inline - so each is proven once per mode.

constexpr const char* kHookInit =
	"lesh.var.PS1 = 'lesh-test>'\n"
	"local function say(s) io.write(s, '\\n'); io.flush() end\n"
	"lesh.on('preexec', function(e) say('PRE[' .. e.line .. ']') end)\n"
	"lesh.on('precmd', function(e) say('POST[' .. e.status .. ']') end)\n"
	"lesh.on('chpwd', function(e) say('CD[' .. e.old .. '>' .. e.new .. ']') end)\n"
	"lesh.on('exit', function(e) say('BYE[' .. e.status .. ']') end)\n"
	"lesh.on('precmd', function() lesh.var.RAN = lesh.run{'printf', 'r%s', 'un'}.stdout end)\n";

TEST(UiPtyExecution, EveryLuaHookFiresFromTheSessionInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{""};
		home.write_config("init.lua", kHookInit);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		// precmd before the first prompt, as zsh runs it.
		EXPECT_TRUE(shell.wait_for("POST[0]")) << mode_name(execution) << ": saw: " << shell.seen();

		shell.type("(exit 3)\r");
		EXPECT_TRUE(shell.wait_for("PRE[(exit 3)]")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("POST[3]")) << mode_name(execution) << ": saw: " << shell.seen();

		shell.type("cd / && cd /tmp\r");
		EXPECT_TRUE(shell.wait_for(">/tmp]")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("CD["), 1u) << mode_name(execution) << ": one change per line";

		// lesh.run in a hook blocks the lane and answers.
		shell.type("echo \"got-$RAN\"\r");
		EXPECT_TRUE(shell.wait_for("got-run")) << mode_name(execution) << ": saw: " << shell.seen();

		shell.type("exit 5\r");
		EXPECT_TRUE(shell.wait_for("BYE[5]")) << mode_name(execution) << ": saw: " << shell.seen();
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value()) << mode_name(execution);
		EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == 5) << mode_name(execution);
	}
}

TEST(UiPtyExecution, ZshStyleHookFunctionsRunInBothModes) {
	const std::string rc = std::string{kRc}
	                       + "precmd() { echo \"FNPOST-$?\"; }\n"
	                         "preexec() { echo \"FNPRE-$1\"; }\n"
	                         "chpwd() { echo \"FNCD-$PWD\"; }\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();

		shell.type("cd /; (exit 4)\r");
		EXPECT_TRUE(shell.wait_for("FNPRE-cd /; (exit 4)"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("FNCD-/")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("FNPOST-4")) << mode_name(execution) << ": saw: " << shell.seen();
		// The hook functions leave `$?` as the line left it.
		shell.type("echo \"status-$?\"\r");
		EXPECT_TRUE(shell.wait_for("status-4")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #486: an error that ends the line ends the hook it happens in, not the shell.
// oh-my-zsh's git prompt had one before the first prompt, and lesh was gone.
TEST(UiPtyExecution, AFailingHookNeverEndsTheSessionInBothModes) {
	const std::string rc = std::string{kRc}
	                       + "typeset -r fixed=1\n"
	                         "precmd() { echo \"PRE-$((1 + 1))\"; fixed=2; echo not-here; }\n"
	                         "preexec() { fixed=2; echo not-here; }\n"
	                         "chpwd() { fixed=2; echo not-here; }\n"
	                         "PERIOD=1; periodic() { fixed=2; echo not-here; }\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("PRE-2")) << mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("cd /\r");
		shell.type("echo \"still-$((2 + 2))\"\r");
		EXPECT_TRUE(shell.wait_for("still-4")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("trap 'fixed=2' USR1; kill -USR1 $$; true\r");
		shell.type("echo \"after-$((3 + 3))\"\r");
		EXPECT_TRUE(shell.wait_for("after-6")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.seen().find("\nnot-here"), std::string::npos) << mode_name(execution);
		shell.type("exit 5\r");
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value()) << mode_name(execution);
		EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == 5) << mode_name(execution);
	}
}

// #486: `zle -F`, which oh-my-zsh's git prompt waits with. The handler runs while
// a line is being typed, the prompt is made again and the line stays.
TEST(UiPtyExecution, ZleDashFRunsItsHandlerWhileALineIsTypedInBothModes) {
	const std::string rc = std::string{kRc}
	                       + "W=wait; setopt promptsubst; PS1='$W-lesh-test> '\n"
	                         "cb() { local l; IFS= read -r -u $1 l; W=\"got:$l\"; ZF=$#; zle -F $1; exec {zfd}<&-;"
	                         " zle .reset-prompt; zle -R; }\n"
	                         "go() { mkfifo $HOME/ff; exec {zfd}<>$HOME/ff; zle -F $zfd cb; }\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("wait-lesh-test>")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("go; echo \"w=$(zle -FL | grep -c 'cb$')\"\r");
		ASSERT_TRUE(shell.wait_for("w=1")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo ty");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo ty")) << mode_name(execution) << ": saw: " << shell.seen();
		{
			std::ofstream into{home.path() + "/ff"};
			into << "news\n";
		}
		ASSERT_TRUE(shell.wait_for("got:news-lesh-test>")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("ped-$ZF-$((1 + 1))\r");
		EXPECT_TRUE(shell.wait_for("typed-1-2")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("zle -FL; zle -F 77; echo \"none-$?\"\r");
		EXPECT_TRUE(shell.wait_for("No handler installed for fd 77")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("none-1")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// #347: `sched` runs its command while a line is being typed; the line stays, and
// what is due while a command runs comes after it.
TEST(UiPtyExecution, SchedRunsItsCommandAtThePromptInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("lesh-test>")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("later() { print due-$1-$#; W=$1 }; sched +1 'later one; false'; sched +1 false\r");
		shell.type("echo ty");
		ASSERT_TRUE(shell.wait_for("due-one-1")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("ped-$W-$((1 + 1))-$?\r");
		EXPECT_TRUE(shell.wait_for("typed-one-2-0")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("sched +1 'print mark$(( 40 + 2 ))'; sleep 2; echo slept-$#zsh_scheduled_events-$((3 + 3))\r");
		ASSERT_TRUE(shell.wait_for("slept-1-6")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("mark42")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_GT(shell.seen().find("mark42"), shell.seen().find("slept-1-6")) << mode_name(execution);
		shell.type("echo left-$#zsh_scheduled_events-$((3 + 4)); sched +0 exit 7\r");
		EXPECT_TRUE(shell.wait_for("left-0-7")) << mode_name(execution) << ": saw: " << shell.seen();
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value()) << mode_name(execution);
		EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == 7) << mode_name(execution);
	}
}

// #488. What the hooks of the line write into $HOME/log, once `last` is in it.
// The terminal is read meanwhile: a shell that changes its modes waits for that.
std::string log_until(shell_on_a_pty& shell, const scratch_home& home, std::string_view last,
                      int most = 1000) {
	std::string text;
	for (int tries = 0; tries < most; ++tries) {
		std::ifstream from{home.path() + "/log"};
		text.assign(std::istreambuf_iterator<char>{from}, {});
		if (text.find(last) != std::string::npos)
			break;
		(void)shell.wait_for("\x01not shown\x01", 1, std::chrono::milliseconds{10});
	}
	return text;
}

// `parts` one after the other in `text`.
::testing::AssertionResult in_order(const std::string& text, std::initializer_list<const char*> parts) {
	std::size_t at = 0;
	for (const char* part : parts) {
		const std::size_t found = text.find(part, at);
		if (found == std::string::npos)
			return ::testing::AssertionFailure() << "`" << part << "` is not next in:\n" << text;
		at = found + 1;
	}
	return ::testing::AssertionSuccess();
}

const std::string kLogTo = "lg() { print -r -- \"$*\" >>$HOME/log; }\n";

TEST(UiPtyExecution, TheHooksOfTheLineRunInZshsOrderInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "precmd() { lg precmd; }; preexec() { lg \"preexec $1\"; }\n"
	                       "zle-line-init() { lg \"init <$BUFFER> $KEYMAP n=$#\"; }; zle -N zle-line-init\n"
	                       "zle-line-pre-redraw() { lg \"redraw <$BUFFER>\"; return 1; }; zle -N zle-line-pre-redraw\n"
	                       "zle-line-finish() { lg \"finish <$BUFFER>\"; }; zle -N zle-line-finish\n"
	                       "zle-keymap-select() { lg \"select $1-$KEYMAP\"; }; zle -N zle-keymap-select\n"
	                       "zle-history-line-set() { lg \"history <$BUFFER>\"; }; zle -N zle-history-line-set\n"
	                       "bindkey -v; bindkey -M vicmd k up-line-or-history\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo a-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("a-2")) << mode_name(execution) << ": saw: " << shell.seen();
		(void)log_until(shell, home, "preexec echo a-$((1 + 1))");
		shell.type("\x1b");
		(void)log_until(shell, home, "select");
		shell.type("k");
		const std::string log = log_until(shell, home, "history <");
		EXPECT_TRUE(in_order(log, {"precmd\n", "init <> main n=0\n", "redraw <", "finish <echo a-$((1 + 1))>\n",
		                           "preexec echo a-$((1 + 1))\n", "precmd\n", "init <> main n=0\n",
		                           "select main-vicmd\n", "history <echo a-$((1 + 1))>\n"}))
			<< mode_name(execution);
		// A hook that fails every time leaves the prompt working.
		shell.type("A; echo b-$((2 + 2))\r");
		EXPECT_TRUE(shell.wait_for("b-4")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// A command a hook starts: Ctrl-C ends it, the hook and the line, as in zsh, and
// Ctrl-Z is no signal there.
TEST(UiPtyExecution, TheKeysReachACommandOfAHookAsInZshInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "N=0; zle-line-init() { (( ++N == 1 )) && return; lg \"init $N\"; (( N < 4 )) && /bin/sleep 1.5; lg \"slept $N $?\"; }\n"
	                       "zle -N zle-line-init\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		(void)log_until(shell, home, "init 2\n");
		::usleep(300'000);
		shell.type("\x1a");
		EXPECT_TRUE(in_order(log_until(shell, home, "slept 2"), {"init 2\n", "slept 2 0\n"})) << mode_name(execution);
		shell.type("\r");
		(void)log_until(shell, home, "init 3\n");
		::usleep(300'000);
		shell.type("\x03");
		const std::string log = log_until(shell, home, "slept 4");
		EXPECT_EQ(log.find("slept 3"), std::string::npos) << mode_name(execution) << log;
		shell.type("echo c-$((1 + 2))\r");
		EXPECT_TRUE(shell.wait_for("c-3")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// add-zle-hook-widget, over a widget the .zshrc had for the hook already: that
// one first, then the others by number, and one that fails ends the turn.
TEST(UiPtyExecution, AddZleHookWidgetRunsTheWidgetsInTurnInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "fpath=(); autoload -Uz add-zle-hook-widget\n"
	                       "zle-line-init() { lg user; }; zle -N zle-line-init\n"
	                       "a() { lg \"a $WIDGET\"; }; b() { lg b; return 1; }; c() { lg c; }; d() { lg d; }\n"
	                       "add-zle-hook-widget line-init a; add-zle-hook-widget line-init d\n"
	                       "add-zle-hook-widget -d line-init d\n"
	                       "add-zle-hook-widget zle-line-init b; add-zle-hook-widget line-init c\n"
	                       "precmd() { lg precmd; }\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo x-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("x-2")) << mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution) << ": saw: " << shell.seen();
		const std::string log = log_until(shell, home, "b\nprecmd");
		EXPECT_EQ(log.substr(0, 18), "precmd\nuser\na a\nb\n") << mode_name(execution);
		EXPECT_EQ(log.find("c\n"), std::string::npos) << mode_name(execution) << log;
	}
}

TEST(UiPtyExecution, AWidgetCallsAWidgetOnTheSameLineInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "FUNCNEST=12\n"
	                       "in2() { lg \"in $* $WIDGET $CURSOR ${NUMERIC-none}\"; LBUFFER+=X; return 3; }; zle -N in2\n"
	                       "out() { BUFFER=abc; CURSOR=1; zle in2 a 'b c'; lg \"st $? $BUFFER $CURSOR $WIDGET\"\n"
	                       "  zle in2 -w -n 4 -- z; zle .kill-line; lg \"cut $CUTBUFFER\"; zle .yank; zle .yank\n"
	                       "  lg \"line $BUFFER\"; zle nope 2>/dev/null; lg \"nope $?\"; zle; lg \"active $?\"; }\n"
	                       "zle -N out; bindkey '^T' out\n"
	                       "rec() { zle rec; }; zle -N rec; bindkey '^R' rec\n"
	                       "type-it() { BUFFER=; zle -U 'cho typed-$((3 + 4))'; zle -U e; }; zle -N type-it; bindkey '^G' type-it\n"
	                       "two() { local k r; read -k 1 k; r=$k; read -k 1 k; lg \"read $r$k $PENDING\"; }; zle -N two; bindkey '^F' two\n"
	                       "say() { zle -M \"message-$((40 + 2))\"; }; zle -N say; bindkey '^N' say\n"
	                       "sel() { MARK=1; REGION_ACTIVE=1; CURSOR=3; }; zle -N sel; bindkey '^B' sel\n"
	                       "ask() { lg \"region $MARK $CURSOR $REGION_ACTIVE\"; }; zle -N ask; bindkey '^P' ask\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x14");
		EXPECT_TRUE(in_order(log_until(shell, home, "active"),
		                     {"in a b c out 1 none\n", "st 3 aXbc 2 out\n", "in z in2 2 4\n", "cut bc\n",
		                      "line aXXbcbc\n", "nope 1\n", "active 0\n"}))
			<< mode_name(execution);
		shell.type("\x02\x10");
		EXPECT_TRUE(in_order(log_until(shell, home, "region"), {"region 1 3 1\n"})) << mode_name(execution);
		shell.type("\x06qz");
		EXPECT_TRUE(in_order(log_until(shell, home, "read"), {"read qz 0\n"})) << mode_name(execution);
		EXPECT_TRUE(shell.wait_until_editing()) << mode_name(execution);
		shell.type("\x0e");
		EXPECT_TRUE(shell.wait_for_uncoloured("message-42")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x12");
		EXPECT_TRUE(shell.wait_for("maximum nested function level reached")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x07");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo typed-")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("typed-7")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// A sequence that stops fitting runs the longest binding it began with, and
// what is left is typed again.
TEST(UiPtyExecution, ASequenceThatGoesNowhereRunsItsLongestStartInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "k() { lg \"${WIDGET}:$KEYS\"; }\n"
	                       "zle -N one k; zle -N three k; zle -N end k\n"
	                       "bindkey c one; bindkey ciw three; bindkey z end\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("ciwcizz");
		EXPECT_TRUE(in_order(log_until(shell, home, "end:z\nend:z"), {"three:ciw\n", "one:c\n", "end:z\n", "end:z\n"}))
			<< mode_name(execution);
	}
}

// vi's command mode has no place behind the last character, and the region a
// function opens is still there for the next key.
TEST(UiPtyExecution, AWidgetInViCommandModeLeavesCursorAndRegionAsInZshInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "bindkey -v\n"
	                       "ask() { lg \"at $CURSOR $MARK $REGION_ACTIVE $KEYMAP\"; }; zle -N ask; bindkey -M vicmd Q ask; bindkey -M visual Q ask\n"
	                       "far() { CURSOR=$#BUFFER; }; zle -N far; bindkey -M vicmd Z far\n"
	                       "sel() { zle visual-mode; }; zle -N sel; bindkey -M vicmd S sel\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("aa bb cc");
		ASSERT_TRUE(shell.wait_for_uncoloured("aa bb cc")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x1b");
		::usleep(600'000);
		shell.type("0QZQSQbQ");
		EXPECT_TRUE(in_order(log_until(shell, home, "at 6 "), {"at 0 0 0 vicmd\n", "at 7 0 0 vicmd\n",
		                                                       "at 7 7 1 vicmd\n", "at 6 7 1 vicmd\n"}))
			<< mode_name(execution);
	}
}

TEST(UiPtyExecution, VaredEditsAVariableInBothModes) {
	const std::string rc = std::string{kRc} + "v='one two'; a=('p q' r); typeset -A h; h=(k1 v1)\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("vared -p 'edit> ' v; echo \"$? <$v>\"\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("edit> one two")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("-three\r");
		EXPECT_TRUE(shell.wait_for("0 <one two-three>")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("vared -p 'list> ' a; echo \"$? ${#a} <${a[3]}>\"\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("list> p\\ q r")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type(" s\\ t\r");
		EXPECT_TRUE(shell.wait_for("0 3 <s t>")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("vared -p 'hash> ' h; echo \"$? <${h[k2]}>\"\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("hash> k1 v1")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type(" k2 v2\r");
		EXPECT_TRUE(shell.wait_for("0 <v2>")) << mode_name(execution) << ": saw: " << shell.seen();
		// Ctrl-C leaves the value and the line it was called from.
		shell.type("vared -p 'stop> ' v; echo after\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("stop> one")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("xx\x03");
		shell.type("echo \"kept <$v>\"\r");
		EXPECT_TRUE(shell.wait_for("kept <one two-three>")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("vared nosuch; echo \"none-$?\"\r");
		EXPECT_TRUE(shell.wait_for("none-1")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// A function under the name of a widget of zsh's is what that widget's keys run,
// and `.name` in it stays the editor's own (#488).
TEST(UiPtyExecution, AWidgetRedefinedByNameRunsFromItsKeysInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "self-insert() { zle .self-insert; (( c++ )); lg \"si $KEYS $WIDGET ${NUMERIC-none} $LASTWIDGET\"; }; zle -N self-insert\n"
	                       "fc() { zle .forward-char; lg \"fc $CURSOR\"; }; zle -N forward-char fc\n"
	                       "bp() { local t; zle .bracketed-paste t; LBUFFER+=\"<$t>\"; lg \"paste $LBUFFER\"; }; zle -N bracketed-paste bp\n"
	                       "gone() { :; }; zle -N backward-char gone; unfunction gone\n"
	                       "lone() { lg \"c=$c b=$BUFFER l=$LASTWIDGET\"; }; zle -N lone; bindkey '^T' lone\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		// All in one read, and in order.
		shell.type("abc\x01\x06\x05\x1b\x33z\x1b[200~p q\x1b[201~\x14");
		EXPECT_TRUE(in_order(log_until(shell, home, "c=4"),
		                     {"si a self-insert none", "si b self-insert none self-insert\n",
		                      "si c self-insert none self-insert\n", "fc 1\n",
		                      "si z self-insert 3 digit-argument\n", "paste abczzz<p q>\n",
		                      "c=4 b=abczzz<p q> l=bracketed-paste\n"}))
			<< mode_name(execution);
		shell.type("\x02");
		EXPECT_TRUE(shell.wait_for_uncoloured("No such shell function `gone'")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// `zle .vi-delete` in the function reads the motion, as oh-my-zsh's vi-mode
// counts on: $CUTBUFFER is there behind it.
TEST(UiPtyExecution, ARedefinedViOperatorReadsItsMotionInTheFunctionInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "bindkey -v; KEYTIMEOUT=1\n"
	                       "copy() { zle .$WIDGET; lg \"$WIDGET $? <$CUTBUFFER>\"; }\n"
	                       "zle -N vi-yank copy; zle -N vi-delete copy; zle -N vi-put-after put\n"
	                       "put() { CUTBUFFER=XY; zle .vi-put-after; }\n"
	                       "ask() { lg \"line <$BUFFER> $CURSOR $KEYMAP\"; }; zle -N ask; bindkey -M vicmd Q ask\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("aa bb cc dd");
		ASSERT_TRUE(shell.wait_for_uncoloured("aa bb cc dd")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x1b");
		::usleep(300'000);
		shell.type("0y");
		::usleep(100'000);
		shell.type("wdw.Q");
		EXPECT_TRUE(in_order(log_until(shell, home, "line"),
		                     {"vi-yank 0 <aa >\n", "vi-delete 0 <aa >\n", "vi-delete 0 <bb >\n",
		                      "line <cc dd> 0 vicmd\n"}))
			<< mode_name(execution);
		shell.type("d\x1b");
		EXPECT_TRUE(in_order(log_until(shell, home, "vi-delete 1"), {"vi-delete 1 "})) << mode_name(execution);
		shell.type("pQ");
		EXPECT_TRUE(in_order(log_until(shell, home, "XY"), {"line <cXYc dd> 2 vicmd\n"})) << mode_name(execution);
		// Ctrl-C while it reads gives the line up.
		shell.type("d");
		::usleep(100'000);
		shell.type("\x03");
		::usleep(300'000);
		shell.type("lg back-$((1 + 2))\r");
		EXPECT_NE(log_until(shell, home, "back-3").find("back-3"), std::string::npos) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// `.` does the last change again and nothing else, whoever ran the keys before
// it: an alias, a widget whose function is gone, a function, a function that took
// the terminal. And the cursor stays on a character behind each command.
TEST(UiPtyExecution, DotAfterARedefinedKeyRepeatsTheLastChangeInBothModes) {
	const struct {
		const char* rc;
		const char* keys;
		const char* line;
	} cases[] = {
		{"zle -A vi-backward-char vi-forward-char", "lxl.", "line <abcf> 3 "},
		{"zle -N vi-forward-char gone", "0lxl.", "line <acef> 2 "},
		{"zle -A vi-delete-char vi-forward-char", "0l.", "line <cdef> 0 "},
		{"vi-forward-char() { zle .vi-forward-char; }; zle -N vi-forward-char", "0lxl.", "line <acef> 2 "},
		{"vi-delete-char() { zle .vi-delete-char; }; zle -N vi-delete-char", "0lxl.", "line <acef> 2 "},
		{"w() { :; }; zle -N w; bindkey -M vicmd l w", "0xl.", "line <cdef> 0 "},
		{":", "x", "line <abcde> 4 "},
		{":", "0wlD", "line <abcde> 4 "},
	};
	for (const auto& one : cases)
		for (const char* execution : kExecutionModes) {
			const scratch_home home{std::string{kRc} + kLogTo + "bindkey -v; KEYTIMEOUT=1\n" + one.rc +
			                        "\nask() { lg \"line <$BUFFER> $CURSOR $KEYMAP\"; }; zle -N ask; bindkey -M vicmd Q ask\n"};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type("abcdef");
			ASSERT_TRUE(shell.wait_for_uncoloured("abcdef")) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type("\x1b");
			::usleep(300'000);
			shell.type(std::string{one.keys} + "Q");
			EXPECT_TRUE(in_order(log_until(shell, home, "line"), {one.line})) << mode_name(execution) << one.rc;
		}
}

// Esc and the next key in one read are two keys where the pair is not bound and Esc
// is (#490), as zle has it; and an unknown key under an operator or behind `vi`
// ends that and no more.
TEST(UiPtyExecution, EscAndAKeyInOneReadAreTwoKeysInViInBothModes) {
	const struct {
		const char* rc;
		const char* first;  // typed behind the line in insert mode, in one write
		const char* then;
		const char* line;
	} cases[] = {
		{"", "\x1bx", "", "<abc de> 5 vicmd"},
		{"", "\x1b" "db", "", "<abc f> 4 vicmd"},
		{"", "\x1b" "0x", "", "<bc def> 0 vicmd"},
		{"", "\x1b", "f\x1bx", "<abc de> 5 vicmd"},
		{"", "\x1b", "d\x1bx", "<abc de> 5 vicmd"},
		{"", "\x1b", "di\x1bx", "<abc de> 5 vicmd"},
		{"", "\x1b", "dizx", "<abc de> 5 vicmd"},
		{"", "\x1b", "dqx", "<abc de> 5 vicmd"},
		{"", "\x1b", "vizd", "<abc de> 5 vicmd"},
		{"", "\x1b", "0viwd", "< def> 0 vicmd"},
		{"", "\x1b", "2X", "<abc f> 4 vicmd"},
		{"", "\x1b", "9Xp", "<fabc de> 6 vicmd"},
		{"", "\x1b", "X.u", "<abc df> 5 vicmd"},
		{"w() { CURSOR=0; }; zle -N w; bindkey '^[x' w; bindkey -M vicmd '^[x' w\n", "\x1bx", "\x1b", "<abc def> 0 vicmd"},
	};
	for (const auto& one : cases)
		for (const char* execution : kExecutionModes) {
			const scratch_home home{std::string{kRc} + kLogTo + "bindkey -v; KEYTIMEOUT=1\n" + one.rc +
			                        "ask() { lg \"<$BUFFER> $CURSOR $KEYMAP\"; }; zle -N ask; bindkey -M vicmd Q ask\n"};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type("abc def");
			ASSERT_TRUE(shell.wait_for_uncoloured("abc def")) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type(one.first);
			::usleep(300'000);
			if (*one.then != '\0')
				shell.type(one.then);
			::usleep(300'000);
			shell.type("Q");
			EXPECT_EQ(log_until(shell, home, "\n"), std::string{one.line} + "\n")
				<< mode_name(execution) << one.rc << one.first << one.then;
		}
	// Emacs mode's pairs stay pairs, and one that is not bound types nothing.
	for (const char* execution : kExecutionModes) {
		const scratch_home home{std::string{kRc} + kLogTo + "ask() { lg \"<$BUFFER>\"; }; zle -N ask; bindkey '^T' ask\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("abc def\x1b" "b\x1b" "d\x1b" "j!\x14");
		EXPECT_EQ(log_until(shell, home, "\n"), "<abc !>\n") << mode_name(execution);
	}
}

// Esc instead of a motion leaves no region, and the next command's cursor is on a
// character.
TEST(UiPtyExecution, AnOperatorGivenUpLeavesNoRegionInBothModes) {
	for (const char* rc : {"", "vi-delete() { zle .vi-delete; }; zle -N vi-delete\n"})
		for (const char* execution : kExecutionModes) {
			const scratch_home home{std::string{kRc} + kLogTo + "bindkey -v; KEYTIMEOUT=1\n" + rc +
			                        "ask() { lg \"<$BUFFER> $CURSOR $REGION_ACTIVE\"; }; zle -N ask; bindkey -M vicmd Q ask\n"};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type("one two");
			ASSERT_TRUE(shell.wait_for_uncoloured("one two")) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type("\x1b");
			::usleep(300'000);
			shell.type("d");
			::usleep(100'000);
			shell.type("\x1b");
			::usleep(300'000);
			shell.type("QxQ");
			EXPECT_TRUE(in_order(log_until(shell, home, "tw>"), {"<one two> 6 0\n", "<one tw> 5 0\n"}))
				<< mode_name(execution) << rc;
		}
}

// A trap runs while the prompt waits, sees the line and has the terminal, behind a
// hook too; a TRAPxxx that returns non-zero gives the line up, as in zsh.
TEST(UiPtyExecution, ATrapRunsWhileThePromptWaitsAndHasTheTerminalInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "tty() { [[ -t 0 ]] && lg \"$1 tty\" || lg \"$1 none\"; }\n"
	                       "r() { [[ -t 0 ]] || HOOK=none; lg \"hook <$BUFFER>\"; }; zle -N zle-line-pre-redraw r\n"
	                       "TRAPUSR1() { tty \"usr1 $HOOK <$BUFFER> $KEYMAP\"; BUFFER=no; false; }\n"
	                       "trap 'tty usr2; /bin/sh -c \"[ -t 0 ] && echo sh tty\" >>$HOME/log' USR2\n"
	                       "TRAPWINCH() { lg winch; return 3; }\n"
	                       "TRAPCHLD() { /usr/bin/true; lg \"chld <$BUFFER>\"; }\n"
	                       "ask() { lg \"line <$BUFFER>\"; }; zle -N ask; bindkey '^T' ask\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		const pid_t pid = shell.child();
		shell.type("ab");
		// A trap that finds a hook running belongs to the hook: it has no terminal
		// and what it returns ends the hook and not the line, as in zsh. So each
		// signal here waits until the hook is over.
		(void)log_until(shell, home, "hook <ab>");
		::usleep(200'000);
		::kill(pid, SIGUSR1);
		EXPECT_TRUE(in_order(log_until(shell, home, "usr1"), {"usr1 none <ab> main tty\n"})) << mode_name(execution);
		::kill(pid, SIGUSR2);
		EXPECT_TRUE(in_order(log_until(shell, home, "sh tty"), {"usr2 tty\n", "sh tty\n"})) << mode_name(execution);
		// A trap runs with the terminal as a command has it, where macOS takes Ctrl-T
		// for itself: the key waits until the last one, for that `sh`, is over.
		(void)log_until(shell, home, "chld <ab>");
		::usleep(300'000);
		EXPECT_TRUE(shell.wait_until_editing()) << mode_name(execution);
		shell.type("c\x14");
		EXPECT_TRUE(in_order(log_until(shell, home, "line"), {"line <abc>\n"})) << mode_name(execution);
		(void)log_until(shell, home, "line <abc>\nhook <abc>\n");
		::usleep(200'000);
		::kill(pid, SIGWINCH);
		(void)log_until(shell, home, "winch");
		::usleep(200'000);
		EXPECT_TRUE(shell.wait_until_editing()) << mode_name(execution);
		shell.type("d\x14");
		EXPECT_TRUE(in_order(log_until(shell, home, "line <d>"), {"winch\n", "line <d>\n"})) << mode_name(execution);
		EXPECT_EQ(shell.seen().find("^C"), std::string::npos) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x15lg given-$?\r");
		EXPECT_NE(log_until(shell, home, "\ngiven-").find("\ngiven-3\n"), std::string::npos) << mode_name(execution);
		// `sched` is the same.
		shell.type("\x15sched +2 'tty sched'\r");
		shell.type("gh");
		EXPECT_TRUE(in_order(log_until(shell, home, "\nsched tty"), {"hook <gh>\n", "sched tty\n"})) << mode_name(execution);
		// It logs while it has the terminal, where a Ctrl-U is the kernel's: `gh`
		// stayed, and `gh/bin/sleep` ran, when the key came before the editor was back.
		EXPECT_TRUE(shell.wait_until_editing()) << mode_name(execution);
		// A CHLD trap at the end of a job, and its own programs do not start it again.
		shell.type("\x15/bin/sleep 0.5 &\r");
		::usleep(100'000);
		shell.type("ef");
		std::string all = log_until(shell, home, "chld <ef>");
		EXPECT_NE(all.find("chld <ef>"), std::string::npos) << mode_name(execution) << ": saw: " << shell.seen();
		all = log_until(shell, home, "never", 50);
		const std::size_t was = all.size();
		all = log_until(shell, home, "never", 50);
		EXPECT_EQ(all.size(), was) << mode_name(execution);
	}
}

// What gives a line up, and the status it leaves (#347): as in zsh, but for a
// Ctrl-C's own, which is 130 in a widget too. The line typed next says both.
TEST(UiPtyExecution, ATrapOrAnInterruptGivesTheLineUpWithItsStatusInBothModes) {
	const std::string widget = "w() { BUFFER='lg kept-'; CURSOR=99; kill -SIG $$; }; zle -N w; bindkey '^T' w\n";
	const auto with = [&widget](const char* signal) {
		std::string text = widget;
		return text.replace(text.find("SIG"), 3, signal);
	};
	const struct {
		std::string rc;
		const char* keys;  // up to what sends the signal
		int signal;        // from here, once the keys are on the screen
		const char* next;
		const char* line;
	} cases[] = {
		{"TRAPUSR1() { return 3; }\n" + with("USR1"), "\x14", 0, "lg st-$?\r", "st-1\n"},
		{"TRAPINT() { return 3; }\n" + with("INT"), "\x14", 0, "lg st-$?\r", "st-1\n"},
		{with("INT"), "\x14", 0, "lg st-$?\r", "st-130\n"},
		{"TRAPUSR1() { false; }\n" + with("USR1"), "\x14", 0, "a\r", "kept-a\n"},
		{"trap 'return 3' USR1\n" + with("USR1"), "\x14", 0, "a\r", "kept-a\n"},
		{"w() { BUFFER='lg kept-'; CURSOR=99; return 130; }; zle -N w; bindkey '^T' w\n", "\x14", 0, "a\r", "kept-a\n"},
		{"TRAPUSR1() { lg T; return 3; }\n", "true", SIGUSR1, "lg st-$?\r", "T\nst-3\n"},
		{"trap 'lg T; return 3' USR1\n", "true", SIGUSR1, "lg st-$?\r", "T\nst-3\n"},
		{"trap 'lg T; return 0' USR1\n", "true", SIGUSR1, "lg st-$?\r", "T\nst-1\n"},
		{"TRAPINT() { lg T; return 3; }\n", "true", SIGINT, "lg st-$?\r", "T\nst-3\n"},
		{"trap 'lg T; return 3' INT\n", "true", SIGINT, "lg st-$?\r", "T\nst-3\n"},
		// A Ctrl-C in `precmd` ends that and not the next line's first command.
		{"precmd() { precmd() { :; }; kill -INT $$; }\n", "", 0, "lg a; lg b\r", "a\nb\n"},
	};
	for (const auto& one : cases)
		for (const char* execution : kExecutionModes) {
			const scratch_home home{std::string{kRc} + kLogTo + one.rc};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type(one.keys);
			if (one.signal != 0) {
				ASSERT_TRUE(shell.wait_for_uncoloured(one.keys)) << mode_name(execution) << ": saw: " << shell.seen();
				::kill(shell.child(), one.signal);
				(void)log_until(shell, home, "T\n");
			}
			shell.type(one.next);
			const std::string_view last = std::string_view{one.line}.substr(std::string_view{one.line}.rfind('\n', std::string_view{one.line}.size() - 2) + 1);
			EXPECT_EQ(log_until(shell, home, std::string{last}.c_str()), one.line)
				<< mode_name(execution) << one.rc << ": saw: " << shell.seen();
		}
}

// What a Lua callback runs has the terminal, behind a hook of the line as well.
TEST(UiPtyExecution, ALuaCallbackHasTheTerminalBehindAHookInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "r() { [[ -t 0 ]] || lg \"hook <$BUFFER>\"; }; zle -N zle-line-pre-redraw r\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		home.write_config("init.lua", "lesh.keymap.set('emacs', 'ctrl+t', function()\n"
		                              "  lesh.cmd('[[ -t 0 ]] && lg tty || lg none')\n"
		                              "  lesh.cmd(\"/bin/sh -c '[ -t 0 ] && echo sh tty || echo sh none' >>$HOME/log\")\n"
		                              "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("ab");
		(void)log_until(shell, home, "hook <ab>");
		shell.type("\x14");
		EXPECT_TRUE(in_order(log_until(shell, home, "sh "), {"hook <ab>\n", "tty\n", "sh tty\n"})) << mode_name(execution);
	}
}

// Up is `up-line-or-history` in zsh, and lesh's own search: a function under the
// zsh name takes the key, unless the user bound it to something.
TEST(UiPtyExecution, UpRunsTheFunctionOfUpLineOrHistoryUnlessItIsBoundInBothModes) {
	const std::string f = "f() { lg \"up $WIDGET\"; zle .up-line-or-history; }; zle -N up-line-or-history f\n"
	                      "g() { lg \"down $WIDGET\"; zle .down-line-or-history; }; zle -N down-line-or-history g\n"
	                      "ask() { lg \"line <$BUFFER>\"; }; zle -N ask; bindkey '^T' ask\n";
	const struct {
		std::string rc;
		const char* log;
	} cases[] = {
		{f, "up up-line-or-history\nup up-line-or-history\ndown down-line-or-history\nline <true two>\n"},
		{f + "bindkey '^[[A' up-line-or-search; bindkey '^[[B' down-line-or-search\n", "line <true two>\n"},
		{"bindkey '^[[A' up-line-or-search; bindkey '^[[B' down-line-or-search\n" + f, "line <true two>\n"},
		{f + "bindkey '^[[A' beginning-of-line; bindkey '^[[B' end-of-line\n", "line <>\n"},
	};
	for (const auto& one : cases)
		for (const char* execution : kExecutionModes) {
			const scratch_home home{std::string{kRc} + kLogTo + one.rc};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type("true one\r");
			ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << mode_name(execution) << ": saw: " << shell.seen();
			shell.type("true two\r");
			ASSERT_TRUE(shell.wait_for(kPrompt, 3) && shell.wait_until_editing())
				<< mode_name(execution) << ": saw: " << shell.seen();
			shell.type("\x1b[A\x1b[A\x1b[B\x14");
			// `line` alone is in `up-line-or-history` too.
			EXPECT_EQ(log_until(shell, home, "line <"), one.log) << mode_name(execution) << one.rc;
		}
}

TEST(UiPtyExecution, ExitInAHookOrAWidgetIsTheSessionsStatusInBothModes) {
	for (const char* what : {"zle-line-init() { exit 3; }; zle -N zle-line-init\n",
	                         "w() { exit 3; }; zle -N w; bindkey q w\n",
	                         "self-insert() { exit 3; }; zle -N self-insert\n"}) {
		for (const char* execution : kExecutionModes) {
			const scratch_home home{std::string{kRc} + what};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			shell.type("q");
			const std::optional<int> status = shell.reap();
			ASSERT_TRUE(status.has_value()) << mode_name(execution) << what << ": saw: " << shell.seen();
			EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == 3) << mode_name(execution) << what;
		}
	}
}

// Counts, $LASTWIDGET behind a key of the editor's, $KEYS for Enter, and a hook
// that reads its standard input: the typed keys are not there.
TEST(UiPtyExecution, AHookSeesTheKeysCountsAndNoTerminalAsInZshInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "w() { lg \"n=${NUMERIC-none} l=$LASTWIDGET\"; }; zle -N w; bindkey '^T' w\n"
	                       "two() { zle backward-char -n 2; lg \"at $CURSOR\"; }; zle -N two; bindkey '^O' two\n"
	                       "zle-line-init() { local x=none; /bin/cat; read -r x; lg \"init $? <$x>\"; [[ -t 0 ]] || lg notty; }; zle -N zle-line-init\n"
	                       "zle-line-finish() { lg \"finish ${(V)KEYS} $LASTWIDGET\"; }; zle -N zle-line-finish\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		(void)log_until(shell, home, "notty");
		EXPECT_TRUE(shell.wait_until_editing()) << mode_name(execution);
		shell.type("true abc\x0f\x05\x14\x1b\x33\x14\r");
		EXPECT_TRUE(in_order(log_until(shell, home, "finish"),
		                     {"init 1 <>\nnotty\n", "at 6\n", "n=none l=end-of-line\n", "n=3 l=digit-argument\n",
		                      "finish ^M accept-line\n"}))
			<< mode_name(execution);
		// A command still has the terminal.
		shell.type("read -r y; lg \"got $y\"\r");
		::usleep(200'000);
		shell.type("typed\r");
		EXPECT_NE(log_until(shell, home, "got typed").find("got typed"), std::string::npos) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// `vared` is a line of its own to the hooks and to the keys' functions.
TEST(UiPtyExecution, VaredRunsTheHooksAndTheWidgetsInBothModes) {
	const std::string rc = std::string{kRc} + kLogTo +
	                       "zle-line-init() { [[ -n $BUFFER ]] && { lg \"init <$BUFFER>\"; BUFFER+=1; CURSOR=$#BUFFER; }; }; zle -N zle-line-init\n"
	                       "zle-line-finish() { lg \"finish <$BUFFER>\"; }; zle -N zle-line-finish\n"
	                       "self-insert() { zle .self-insert; [[ $KEYS == z ]] && LBUFFER+=$(/bin/echo Z); }; zle -N self-insert\n"
	                       "slow() { lg slow; /bin/sleep 5; lg NOT; }; zle -N slow; bindkey '^T' slow\n"
	                       "bye() { exit 7; }; zle -N bye; bindkey '^O' bye\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("v=a; vared -p 'edit> ' v; lg \"v=$v\"\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("edit> a1")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("bz\r");
		EXPECT_TRUE(in_order(log_until(shell, home, "v=a1"), {"init <a>\n", "finish <a1bzZ>\n", "v=a1bzZ\n"}))
			<< mode_name(execution);
		// Ctrl-C in a function there ends the command as well.
		shell.type("vared -p 'stop> ' v; lg NOT\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("stop> a1")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x14");
		(void)log_until(shell, home, "slow");
		::usleep(300'000);
		shell.type("\x03");
		::usleep(300'000);
		shell.type("lg ok-$((1 + 2))\r");
		EXPECT_EQ(log_until(shell, home, "ok-3\n").find("NOT\n"), std::string::npos) << mode_name(execution);
		shell.type("vared -p 'exit> ' v\r");
		ASSERT_TRUE(shell.wait_for_uncoloured("exit> a1")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x0f");
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value()) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == 7) << mode_name(execution);
	}
}

// A descriptor closed behind the editor's back costs one call, not a spin.
TEST(UiPtyExecution, AClosedDescriptorOfZleDashFIsCalledOnceInBothModes) {
	const std::string rc = std::string{kRc} + "N=0; cb() { (( ++N )); echo \"call-$N-$2\"; }\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("zle -F 77 cb\r");
		EXPECT_TRUE(shell.wait_for("call-1-nval")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo \"calls=$N\"\r");
		EXPECT_TRUE(shell.wait_for("calls=1")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// Shift-Tab as a terminal without the kitty protocol sends it.
TEST(UiPtyExecution, ShiftTabInItsLegacyFormRunsWhatItIsBoundTo) {
	const std::string rc = std::string{kRc} + "back() { BUFFER='echo back-$((3 + 4))'; }; zle -N back; bindkey '^[[Z' back\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x1b[Z");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo back-")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("back-7")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// A key bound by itself and as the start of a longer binding runs after zsh's
// KEYTIMEOUT, with no other key typed (#486).
TEST(UiPtyExecution, AKeyThatAlsoStartsALongerBindingRunsWhenNothingFollows) {
	const std::string rc = std::string{kRc} +
	                       "one() { BUFFER='echo one-$((3 + 4))'; }; zle -N one; bindkey '^[' one; bindkey '^[^[[D' undo\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\x1b");
		ASSERT_TRUE(shell.wait_for_uncoloured("echo one-")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("one-7")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

// bash's $PROMPT_COMMAND (#469): before every prompt, the first one included,
// each element a command of its own, with the line's `$?` and leaving it. One
// that fails or will not parse costs its own output; one that exits ends the
// session. The lesh preset has no such variable.
TEST(UiPtyExecution, PromptCommandRunsBeforeEachPromptInTheBashPreset) {
	const std::string rc = std::string{kRc} +
	                       "emulate bash\nPROMPT_COMMAND=('echo \"PC-$?\"' 'echo ${x?}' 'if' false 'echo last')\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for("PC-0")) << mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for("last")) << mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("(exit 4)\r");
		EXPECT_TRUE(shell.wait_for("PC-4")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo \"status-$?\"\r");
		EXPECT_TRUE(shell.wait_for("status-4")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("emulate zsh; echo gone-$?\r");
		EXPECT_TRUE(shell.wait_for("gone-0")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("(exit 6)\r");
		shell.type("emulate bash; PROMPT_COMMAND='exit 5'\r");
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value()) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == 5) << mode_name(execution);
		EXPECT_EQ(shell.seen().find("PC-6"), std::string::npos) << mode_name(execution);
	}
}

// bash's `suspend` (#469): the shell stops, and reads on after SIGCONT.
// The functions lesh brings, in a .zshrc's usual lines and on a typed one.
TEST(UiPty, ItsOwnFunctionsRunFromAZshrcAndATypedLine) {
	const scratch_home home{std::string{kRc} +
	                        "fpath=()\n"
	                        "autoload -Uz compinit is-at-least colors add-zsh-hook add-zle-hook-widget\n"
	                        "compinit -C; colors; compdef _git g=git\n"
	                        "is-at-least 5.1 && print -r -- \"rc-${(V)fg[red]}\"\n"
	                        "w() { :; }; zle -N w; add-zle-hook-widget line-init w\n"
	                        "h() { print hook-$?; }; add-zsh-hook precmd h\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	EXPECT_TRUE(shell.wait_for("rc-^[[31m")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for("hook-0")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();
	shell.type("autoload -Uz zargs; zargs -n2 -- 1 2 -- print z; print $(is-at-least 9 5 || print old)-$_comps[g]; (exit 7)\r");
	EXPECT_TRUE(shell.wait_for("z 2")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for("old-_git")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for("hook-7")) << "saw: " << shell.seen();
}

TEST(UiPty, SuspendStopsTheShellUntilItIsContinued) {
	const scratch_home home{std::string{kRc} + "emulate bash\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();
	shell.type("suspend; echo back-$?\r");
	int status = 0;
	ASSERT_EQ(::waitpid(shell.child(), &status, WUNTRACED), shell.child());
	ASSERT_TRUE(WIFSTOPPED(status)) << status;
	ASSERT_EQ(::kill(shell.child(), SIGCONT), 0);
	EXPECT_TRUE(shell.wait_for("back-0")) << "saw: " << shell.seen();
}

const std::string kBashLogTo = "lg() { printf '%s\\n' \"$*\" >>$HOME/log; }\n";

// Tab and bash's completion functions (#487). bash 5.3 gives each of these lines,
// but where a list opens: readline leaves the line and prints it.
TEST(UiPtyExecution, TabRunsBashsCompletionFunctionsInBothModes) {
	const struct {
		const char* rc;
		const char* typed;
		const char* log;
	} cases[] = {
		// What a function is told.
		{"complete -F told t\n", "t --color=al", "1=t 2=al 3== W=t~--color~=~al C=3 L=<t --color=al> P=12 K=9\n"},
		{"complete -F told t\n", "A=1 t 'x y", "1=t 2=x y 3=t W=t~'x y C=1 L=<t 'x y> P=6 K=9\n"},
		{"complete -F told t\n", "echo; t a::b  c\x02", "1=t 2= 3=b W=t~a~::~b~c C=4 L=<t a::b  c> P=8 K=9\n"},
		{"complete -F told t\n", "t a@\xC3\xBC", "1=t 2=@\xC3\xBC 3=@ W=t~a~@~\xC3\xBC C=3 L=<t a@\xC3\xBC> P=5 K=9\n"},
		// What becomes of the answer.
		{"f() { COMPREPLY=(alpha); }; complete -F f t\n", "t al", "<t alpha > 8\n"},
		{"f() { COMPREPLY=(alpha); }; complete -o nospace -F f t\n", "t al", "<t alpha> 7\n"},
		{"f() { COMPREPLY=(alpha); compopt -o nospace; }; complete -F f t\n", "t al", "<t alpha> 7\n"},
		{"f() { COMPREPLY=('a b'); }; complete -F f t\n", "t a", "<t a b > 6\n"},
		{"f() { COMPREPLY=('a b'); }; complete -o filenames -F f t\n", "t a", "<t a\\ b > 7\n"},
		{"f() { COMPREPLY=('a b'); }; complete -o filenames -F f t\n", "t \"a", "<t \"a b\" > 8\n"},
		{"f() { COMPREPLY=(xyz); }; complete -F f t\n", "t a", "<t xyz > 6\n"},
		{"f() { COMPREPLY=(always); }; complete -F f t\n", "t --color=al", "<t --color=always > 17\n"},
		{"mkdir ~/dir; f() { COMPREPLY=('~/dir'); }; complete -o filenames -F f t\n", "t ~/", "<t ~/dir/> 8\n"},
		{"f() { :; }; complete -F f t\n", "t al", "<t al> 4\n"},
		{"touch ~/alone; cd; f() { :; }; complete -o default -F f t\n", "t alo", "<t alone > 8\n"},
		{"f() { X=5; echo \"$1 $2 $3\"; COMPREPLY=(b$X); }; complete -F f t\n", "t b", "<t b5 > 5\n"},
		// The others.
		{"complete -W 'alpha beta' t\n", "t be", "<t beta > 7\n"},
		{"complete -P x- -S y -W 'alpha beta' t\n", "t al", "<t x-alphay > 11\n"},
		{"complete -A shopt t\n", "t extgl", "<t extglob > 10\n"},
		{"complete -C 'echo c$COMP_POINT; :' t\n", "t c", "<t c3 > 5\n"},
		{"g() { COMPREPLY=(loaded); }; f() { complete -F g $1; return 124; }; complete -D -F f\n", "t l", "<t loaded > 9\n"},
		{"f() { let n++; return 124; }; complete -D -F f\n", "t l", "<t l> 3\n"},
		{"f() { COMPREPLY=($1); }; complete -E -F f\n", "", "<_EmptycmD_ > 11\n"},
	};
	const std::string told =
		"told() { local IFS='~'; lg \"1=$1 2=$2 3=$3 W=${COMP_WORDS[*]} C=$COMP_CWORD L=<$COMP_LINE> P=$COMP_POINT K=$COMP_KEY\"; }\n";
	for (const auto& one : cases)
		for (const char* execution : kExecutionModes) {
			const scratch_home home{std::string{kRc} + kBashLogTo + "emulate bash\n" + told + one.rc +
			                        "ask() { lg \"<$READLINE_LINE> $READLINE_POINT\"; }; bind -x '\"\\C-g\": ask'\n"};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << mode_name(execution);
			ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
			// The keys behind the Tab come after the answer.
			shell.type(std::string{one.typed} + "\t\x07");
			const std::string log = log_until(shell, home, "> ");
			EXPECT_TRUE(log.starts_with(one.log)) << mode_name(execution) << ": " << one.rc << one.typed << ": " << log;
		}
}

// What such a function writes stands above the line, and Ctrl-C ends it and
// leaves the line; what it assigned stays and $? does not change. A list it made
// is filtered by the next letters without another call.
TEST(UiPtyExecution, ACompletionFunctionLeavesTheLineAndTheScreenAloneInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{std::string{kRc} + kBashLogTo +
			"emulate bash\n"
			"p() { N=$((N + 1)); printf 'one\\033[31m\\ntwo'; /bin/sh -c 'echo err >&2'; COMPREPLY=(alpha); return 9; }; complete -F p p\n"
			"s() { lg waits; sleep 20; COMPREPLY=(alpha); }; complete -F s s\n"
			"m() { lg asked; COMPREPLY=($(compgen -W 'red1 red2 rows' -- \"$2\")); }; complete -F m m\n"
			"ask() { lg \"<$READLINE_LINE> $READLINE_POINT\"; }; bind -x '\"\\C-g\": ask'\n"};
		home.write_config("init.lua", "lesh.complete{ menu = 'popup', preselect = false }\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("(exit 3)\r");
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("p al\t\x07");
		EXPECT_NE(log_until(shell, home, "> 8\n").find("<p alpha > 8\n"), std::string::npos) << mode_name(execution);
		EXPECT_TRUE(shell.wait_for("one\r\r\ntwoerr\r\r\n")) << mode_name(execution) << ": saw: " << shell.seen();
		// `ask` had the terminal in its usual modes, where Ctrl-U is the terminal's.
		ASSERT_TRUE(shell.wait_until_editing()) << mode_name(execution);
		shell.type("\x15lg \"$? $N ${COMP_LINE-u}\"\r");
		EXPECT_NE(log_until(shell, home, " u\n").find("3 1 u\n"), std::string::npos) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("s al\t");
		EXPECT_NE(log_until(shell, home, "waits\n").find("waits"), std::string::npos) << mode_name(execution);
		shell.type("\x03");
		::usleep(200'000);
		shell.type("\x07");
		EXPECT_NE(log_until(shell, home, "<s al> 4\n").find("<s al> 4\n"), std::string::npos) << mode_name(execution);
		// `ask` had the terminal in its usual modes, where Ctrl-U is the terminal's.
		ASSERT_TRUE(shell.wait_until_editing()) << mode_name(execution);
		shell.type("\x15m r\t");
		EXPECT_TRUE(shell.wait_for_uncoloured("rows")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("o\t\x07");
		const std::string log = log_until(shell, home, "<m ro");
		EXPECT_NE(log.find("asked\n<m rows > 7\n"), std::string::npos) << mode_name(execution) << ": " << log;
	}
}

// `exit` in one ends the shell then, with its status.
TEST(UiPtyExecution, ExitInACompletionFunctionEndsTheShellInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{std::string{kRc} + "emulate bash\nf() { exit 3; }; complete -F f t\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("t a\t");
		const std::optional<int> status = shell.reap();
		ASSERT_TRUE(status.has_value()) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(WIFEXITED(*status) && WEXITSTATUS(*status) == 3) << mode_name(execution) << *status;
	}
}

// The directory zsh's own add-zsh-hook lives in, from the zsh on $PATH, or
// empty when there is none (#368).
std::string zsh_add_zsh_hook_directory() {
	FILE* const pipe =
		::popen("zsh -fc 'print -r -- ${^fpath}/add-zsh-hook(N[1]:h)' 2>/dev/null", "r");
	if (pipe == nullptr)
		return {};
	std::string out;
	char chunk[256];
	while (std::fgets(chunk, sizeof chunk, pipe) != nullptr)
		out += chunk;
	(void)::pclose(pipe);
	while (!out.empty() && (out.back() == '\n' || out.back() == ' '))
		out.pop_back();
	return out;
}

// zsh's add-zsh-hook, unmodified, from zsh's own $fpath (#368): it adds to the
// hook Arrays, precmd_functions and preexec_functions run at the prompt after
// the plain functions with preexec's three arguments, and -d takes one away. And
// `periodic` runs once $PERIOD allows.
void hook_arrays_are_driven(const std::string& dir) {
	const std::string rc = std::string{kRc}
	                       + "fpath=('" + dir + "')\n"
	                         "autoload -Uz add-zsh-hook\n"
	                         "precmd() { echo \"FNPOST-$?\"; }\n"
	                         "foo() { echo \"ARRPOST-$?\"; }\n"
	                         "pre() { echo \"ARRPRE-${#}-$1-$3\"; }\n"
	                         "add-zsh-hook precmd foo\n"
	                         "add-zsh-hook preexec pre\n"
	                         "PERIOD=1000; periodic() { echo PERIODIC; }\n";
	for (const char* execution : kExecutionModes) {
		const scratch_home home{rc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("ARRPOST-0")) << mode_name(execution) << ": saw: " << shell.seen();

		shell.type("(exit 4)\r");
		EXPECT_TRUE(shell.wait_for("ARRPRE-3-(exit 4)-(exit 4)"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("FNPOST-4")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_TRUE(shell.wait_for("ARRPOST-4")) << mode_name(execution) << ": saw: " << shell.seen();

		shell.type("add-zsh-hook -d precmd foo; echo \"left-${#precmd_functions}-${+precmd_functions}\"\r");
		EXPECT_TRUE(shell.wait_for("left-0-0")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo marker\r");
		EXPECT_TRUE(shell.wait_for("FNPOST-0")) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("ARRPOST-"), 2u)
			<< mode_name(execution) << ": foo ran at the first two prompts and no more";
		// periodic: at the first prompt, then not again within $PERIOD.
		EXPECT_EQ(shell.count_of("PERIODIC"), 1u) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ZshsAddZshHookDrivesTheHookArraysInBothModes) {
	const std::string dir = zsh_add_zsh_hook_directory();
	if (dir.empty())
		GTEST_SKIP() << "no zsh with add-zsh-hook on $PATH";
	hook_arrays_are_driven(dir);
}

// lesh's own, with nothing in $fpath.
TEST(UiPtyExecution, ItsOwnAddZshHookDrivesTheHookArraysInBothModes) {
	hook_arrays_are_driven("/nonexistent");
}

TEST(UiPtyExecution, ALuaBuiltinRunsInAPipelineAndASubstitutionInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{""};
		home.write_config("init.lua",
		                  "lesh.var.PS1 = 'lesh-test>'\n"
		                  "lesh.builtin('shout', function(argv)\n"
		                  "  io.write(string.upper(argv[2] or ''), '\\n')\n"
		                  "  return 0\n"
		                  "end)\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kPrompt)) << mode_name(execution) << ": saw: " << shell.seen();

		shell.type("shout piped | tr I i\r");
		EXPECT_TRUE(shell.wait_for("PiPED")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("echo \"x$(shout sub)x\"\r");
		EXPECT_TRUE(shell.wait_for("xSUBx")) << mode_name(execution) << ": saw: " << shell.seen();
		shell.type("shout plain\r");
		EXPECT_TRUE(shell.wait_for("PLAIN")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, ATypedLuaPromptIsThePromptInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{""};
		home.write_config("init.lua",
		                  "local P, S = lesh.prompt, lesh.styles\n"
		                  "local tag = P.module('tag', function(ctx) return 'tag' .. ctx.status end)\n"
		                  "P.set(P('typed', P.group('<', tag(S(S.cyan, S.bold)), '>'),\n"
		                  "        P.char('%', '#'), ' '))\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for_uncoloured("typed<tag0>%"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		shell.type("(exit 2)\r");
		EXPECT_TRUE(shell.wait_for_uncoloured("typed<tag2>%"))
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

// --- The editor's settings (#262) -------------------------------------------
//
// `set -o vi`, `emacs`, `autosuggest` and `highlight` are rows of the option
// table; the session brings the editor in line at every command boundary. These
// drive both doors on a real terminal: the rc's `set` and init.lua's `lesh.opt`.

TEST(UiPty, SetOViSwitchesTheKeymapAndSetOEmacsSwitchesItBack) {
	const scratch_home home{std::string{kRc} + "set -o vi\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	// Escape to command mode, `0` to the start, `x` deletes the X: only vi
	// turns this line into one that prints 42.
	shell.type("Xecho $((6*7))");
	std::this_thread::sleep_for(std::chrono::milliseconds{150});
	shell.type("\x1b");
	std::this_thread::sleep_for(std::chrono::milliseconds{300});
	shell.type("0x\r");
	ASSERT_TRUE(shell.wait_for("42")) << "vi did not edit the line; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();

	// Accepted from command mode, and the next line still starts in insert.
	shell.type("echo $((6*8))\r");
	ASSERT_TRUE(shell.wait_for("48")) << "the fresh line was not in insert; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << "saw: " << shell.seen();

	// Back to emacs: Ctrl-A goes to the start of the line.
	shell.type("set -o emacs\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << "saw: " << shell.seen();
	shell.type("cho $((6*9))\x01" "e\r");
	EXPECT_TRUE(shell.wait_for("54")) << "emacs did not come back; saw: " << shell.seen();
}

TEST(UiPty, LeshOptViFromInitLuaSelectsVi) {
	const scratch_home home{std::string{kRc}};
	home.write_config("init.lua", "lesh.opt.vi = true\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("Xecho $((6*7))");
	std::this_thread::sleep_for(std::chrono::milliseconds{150});
	shell.type("\x1b");
	std::this_thread::sleep_for(std::chrono::milliseconds{300});
	shell.type("0x\r");
	EXPECT_TRUE(shell.wait_for("42")) << "lesh.opt.vi did not select vi; saw: " << shell.seen();
}

TEST(UiPty, HighlightOffPaintsNothingAndOnPaintsAgain) {
	const scratch_home home{std::string{kRc} + "set +o highlight\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("exit");
	EXPECT_FALSE(shell.wait_for(kRunnable, 1, std::chrono::milliseconds{600}))
		<< "painted with highlight off; saw: " << shell.seen();
	shell.type("\x03");
	ASSERT_TRUE(shell.wait_for("^C"));

	shell.type("set -o highlight\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << "saw: " << shell.seen();
	shell.type("bind");
	EXPECT_TRUE(shell.wait_for(kRunnable)) << "highlight did not come back; saw: " << shell.seen();
}

TEST(UiPty, TheHighlighterFollowsThePresetTheLineWillRunUnder) {
	// #452: `repeat` is a keyword to the lesh preset and a command name to sh's.
	constexpr std::string_view keyword = "38;5;5m";
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));
	shell.type("repeat 3 echo x");
	EXPECT_TRUE(shell.wait_for(keyword)) << "saw: " << shell.seen();
	shell.type("\x03");
	ASSERT_TRUE(shell.wait_for("^C"));

	shell.type("emulate sh; echo now-$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("now-2")) << "saw: " << shell.seen();
	const std::size_t keywords = shell.count_of(keyword);
	const std::size_t unknown = shell.count_of(kUnknown);
	shell.type("repeat 3 echo x");
	EXPECT_TRUE(shell.wait_for(kUnknown, unknown + 1)) << "saw: " << shell.seen();
	EXPECT_EQ(shell.count_of(keyword), keywords) << "saw: " << shell.seen();
}

TEST(UiPty, AutosuggestOffFromInitLuaShowsNoGhostAndOnShowsItAgain) {
	const scratch_home home{std::string{kRc}};
	home.write_config("init.lua", "lesh.opt.autosuggest = false\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt));

	shell.type("echo $((6*7))\r");
	ASSERT_TRUE(shell.wait_for("42")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
	const std::size_t ghosts = shell.count_of(kSuggestion);
	shell.type("echo $((6*");
	EXPECT_FALSE(shell.wait_for(kSuggestion, ghosts + 1, std::chrono::milliseconds{600}))
		<< "a suggestion showed with autosuggest off; saw: " << shell.seen();
	shell.type("\x03");
	ASSERT_TRUE(shell.wait_for("^C"));

	shell.type("set -o autosuggest\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << "saw: " << shell.seen();
	shell.type("echo $((6*");
	EXPECT_TRUE(shell.wait_for(kSuggestion, ghosts + 1))
		<< "autosuggest did not come back; saw: " << shell.seen();
}

// --- The history's settings (#262) -------------------------------------------
//
// The store opens after init.lua and the rc, so either can say where it lives
// (`$LESH_HISTDIR`) and how much reaches the disk (`$SAVEHIST`).

namespace {

// Every command a fresh store over `dir` reads back, newest first.
std::vector<std::string> history_in(const std::string& dir) {
	lesh::ui::history::store storage;
	std::vector<std::string> entries;
	if (storage.open(dir).directory_unusable)
		return entries;
	storage.for_each_newest_first([&](std::string_view entry) {
		entries.emplace_back(entry);
		return true;
	});
	return entries;
}

} // namespace

TEST(UiPty, LeshHistDirFromTheRcIsWhereTheHistoryGoesAndAChangeRetargetsIt) {
	const lesh::testing::temp_path elsewhere;
	const std::string first = elsewhere.file("first");
	const std::string second = elsewhere.file("second");
	const scratch_home home{std::string{kRc} + "LESH_HISTDIR=" + first + "\n"};
	{
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt));
		shell.type("echo $((20+1))\r");
		ASSERT_TRUE(shell.wait_for("21"));
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		shell.type("LESH_HISTDIR=" + second + "\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 3));
		shell.type("echo $((20+2))\r");
		ASSERT_TRUE(shell.wait_for("22"));
		ASSERT_TRUE(shell.wait_for(kPrompt, 4));
		shell.type("\x04");
		EXPECT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";
	}
	const std::vector<std::string> in_first = history_in(first);
	const std::vector<std::string> in_second = history_in(second);
	EXPECT_NE(std::find(in_first.begin(), in_first.end(), "echo $((20+1))"), in_first.end());
	EXPECT_EQ(std::find(in_first.begin(), in_first.end(), "echo $((20+2))"), in_first.end())
		<< "a command after the change went to the old directory";
	EXPECT_NE(std::find(in_second.begin(), in_second.end(), "echo $((20+2))"), in_second.end());
	EXPECT_TRUE(history_in(home.history_dir()).empty()) << "the default directory was written";
}

TEST(UiPty, SaveHistZeroFromInitLuaKeepsTheHistoryOffTheDiskButInTheSession) {
	const scratch_home home{std::string{kRc}};
	home.write_config("init.lua", "lesh.var.SAVEHIST = 0\n");
	{
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt));
		shell.type("echo $((30+1))\r");
		ASSERT_TRUE(shell.wait_for("31"));
		ASSERT_TRUE(shell.wait_for(kPrompt, 2));
		// Up recalls it: remembered for the session.
		shell.type("\x1b[A\r");
		ASSERT_TRUE(shell.wait_for("31", 2)) << "saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3));
		shell.type("\x04");
		EXPECT_TRUE(shell.reap().has_value()) << "Ctrl-D did not end the session";
	}
	EXPECT_TRUE(history_in(home.history_dir()).empty()) << "SAVEHIST=0 still wrote the disk";
}

// #330 FROM THE PROMPT: a script the interactive shell runs in a forked child
// without exec'ing lesh sees exactly what the re-exec'd one did. The same
// driver, sourced at the prompt of two shells - one started with
// `LESH_SCRIPT=exec`, the old path - leaves the shell's traps, an unexported
// variable, a function, an alias, an option, an ignore, a umask, a logical
// directory and a descriptor without close-on-exec behind it, and runs a
// script without a shebang and one with `#!/usr/bin/env lesh`, each in the
// foreground and inside a `$( )`. The two reports must be identical; the
// interactive shell's own descriptors (the saved tty, the log) are among what
// the reports would show if the fresh child kept one.
TEST(UiPty, AScriptRunInPlaceSeesWhatAReExecedOneDid) {
	const scratch_home home{kRc};
	const std::string dir = home.path();
	std::filesystem::create_directories(dir + "/bin");
	std::filesystem::create_directories(dir + "/real");
	std::filesystem::create_directory_symlink("real", dir + "/link");
	std::filesystem::create_symlink(LESH_BINARY, dir + "/bin/lesh");
	const std::string probe =
		"echo \"argv0=$0 argc=$#\"\n"
		"[ \"$PPID\" = \"$1\" ] && echo ppid=parent\n"
		"echo \"secret=${secret-unset} E=${E-unset}\"\n"
		"command -v f >/dev/null 2>&1 && echo function-leaked\n"
		"alias; trap; set -o; umask; pwd; echo \"$PWD ${OLDPWD-unset}\"; emulate\n"
		"env | grep -v '^LESH_SCRIPT=' | LC_ALL=C sort\n"
		"n=0; while [ $n -lt 64 ]; do [ -e /dev/fd/$n ] && printf '%s ' $n; n=$((n+1)); done; echo\n"
		"kill -HUP $$; echo survived-hup\n";
	for (const char* name : {"p_nb", "p_env"}) {
		const std::string path = dir + "/" + name;
		std::ofstream{path} << (std::string_view{name} == "p_env" ? "#!/usr/bin/env lesh\n" : "")
		                    << probe;
		::chmod(path.c_str(), 0755);
	}
	std::ofstream{dir + "/driver"}
		<< "secret=1; export E=1; f() { :; }; alias al=echo; trap 'echo usr1' USR1; trap '' HUP\n"
		   "umask 027; set -f; cd ~/link; exec 7>/dev/null; PATH=~/bin:$PATH\n"
		   "for p in p_nb p_env; do echo \"== $p\"; ../$p $$; echo \"status=$?\"; "
		   "echo \"$(../$p $$)\"; done\n";

	// Both execution modes (#208): the fork happens on the execution fiber's
	// stack by default and on the host's under `inline`.
	const char* execution = nullptr;
	const auto report = [&](bool exec_lane, const char* out) {
		if (exec_lane)
			::setenv("LESH_SCRIPT", "exec", 1);
		else
			::unsetenv("LESH_SCRIPT");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		::unsetenv("LESH_SCRIPT");
		EXPECT_TRUE(shell.alive());
		EXPECT_TRUE(shell.wait_for(kPrompt)) << "no prompt; saw: " << shell.seen();
		shell.type(std::string{"{ . ~/driver; } >~/"} + out + " 2>&1; echo done-$((300 + 30))\r");
		EXPECT_TRUE(shell.wait_for("done-330")) << "saw: " << shell.seen();
		std::ifstream in{dir + "/" + out};
		return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
	};
	for (const char* mode : {static_cast<const char*>(nullptr), "inline"}) {
		execution = mode;
		const std::string exec = report(true, "exec.out");
		const std::string in_place = report(false, "place.out");
		EXPECT_EQ(exec, in_place);
		EXPECT_EQ(in_place.find("function-leaked"), std::string::npos) << in_place;
		EXPECT_NE(in_place.find("secret=unset E=1"), std::string::npos) << in_place;
		EXPECT_NE(in_place.find("survived-hup"), std::string::npos) << in_place;
		EXPECT_NE(in_place.find("== p_env\nargv0=../p_env argc=1\nppid=parent\n"),
		          std::string::npos)
			<< in_place;
	}
}

// ===========================================================================
// zsh's `bindkey` and `zle -N`, from a startup file, on the real binary (#369)
// ===========================================================================
//
// What a `.zshrc` does with them: bind a zsh widget name to a key, bind a
// string, make a widget out of a shell function, switch to vi. Each key is
// pressed and what it did is read off the screen. The keys avoid the ones the
// line discipline claims (see the `bind -x` section above).

namespace {

constexpr std::string_view kBindkeyRc =
	"PS1='lesh-test>'\n"
	"bindkey -e\n"
	"bindkey '^G' backward-kill-word\n"
	"bindkey -s '^Xh' 'echo hel''lo-$((40 + 2))\\n'\n"
	"wrap() { BUFFER=\"echo widget:$BUFFER\"; CURSOR=${#BUFFER}; }\n"
	"zle -N wrap-line wrap\n"
	"bindkey '^T' wrap-line\n";

} // namespace

TEST(UiPtyBindkey, ZshWidgetNamesStringsAndUserWidgetsBoundInTheRc) {
	const scratch_home home{kBindkeyRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();

	// `backward-kill-word` is lesh's `delete_backward_word`.
	shell.type("echo kept gone");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo kept gone"));
	shell.type("\x07\r");
	EXPECT_TRUE(shell.wait_for("kept\r\n")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));

	// `bindkey -s`: the string is typed, its `\n` included.
	shell.type("\x18h");
	EXPECT_TRUE(shell.wait_for("hello-42\r\n")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3));

	// `zle -N`: the function sees the line in `$BUFFER` and rewrites it.
	shell.type("seen");
	ASSERT_TRUE(shell.wait_for_uncoloured("seen"));
	shell.type("\x14");
	EXPECT_TRUE(shell.wait_for_uncoloured("echo widget:seen")) << "saw: " << shell.seen();
	shell.type("\r");
	EXPECT_TRUE(shell.wait_for("widget:seen\r\n")) << "saw: " << shell.seen();
}

TEST(UiPtyBindkey, BindkeyMinusVIsViModeAndTheListingSaysSo) {
	const scratch_home home{"PS1='lesh-test>'\nbindkey -v\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();

	// Esc, `b` back a word, `D` deletes to the end: vi's command mode.
	shell.type("echo one two");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo one two"));
	shell.type("\x1b");
	std::this_thread::sleep_for(std::chrono::milliseconds{100});
	shell.type("bD\r");
	EXPECT_TRUE(shell.wait_for("one\r\n")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2));

	shell.type("bindkey -lL main\r");
	EXPECT_TRUE(shell.wait_for("bindkey -A viins main\r\n")) << "saw: " << shell.seen();
}

// ====================================================================// THE TERMINAL'S SHELL INTEGRATION (#405)
// ===========================================================================
//
// OSC 133 A/P/B around every prompt and C/D round every command, OSC 7 at
// every prompt and on `cd`, OSC 2 for the title and DECSCUSR for the cursor -
// asserted as bytes on the wire, because the wire is the contract a terminal
// reads.

namespace {

// A prompt start up to its `aid`, which is the shell's pid.
constexpr std::string_view kMarkA = "\x1b]133;P;k=i\a\x1b]133;A;redraw=last;cl=line;aid=";
constexpr std::string_view kMarkP = "\x1b]133;P;k=s\a";
constexpr std::string_view kMarkB = "\x1b]133;B\a";
constexpr std::string_view kMarkC = "\x1b]133;C;\a";

// Whether `needles` appear in `wire` in this order, each after the last, from
// `from` on; the answer is where the last one ends, or npos.
[[nodiscard]] std::size_t in_order(std::string_view wire,
                                   std::initializer_list<std::string_view> needles,
                                   std::size_t from = 0) {
	std::size_t at = from;
	for (const std::string_view needle : needles) {
		at = wire.find(needle, at);
		if (at == std::string_view::npos)
			return at;
		at += needle.size();
	}
	return at;
}

[[nodiscard]] std::string this_host() {
	char name[256] = {};
	if (::gethostname(name, sizeof name - 1) != 0 || name[0] == '\0')
		return "localhost";
	return name;
}

// `path` as OSC 7 spells it: everything outside RFC 3986's path set as %XX.
[[nodiscard]] std::string url_path(std::string_view path) {
	std::string out;
	for (const char c : path) {
		const auto byte = static_cast<unsigned char>(c);
		if (std::isalnum(byte) != 0
		    || std::string_view{"-._~/!$&'()*+,;=:@"}.find(c) != std::string_view::npos) {
			out.push_back(c);
			continue;
		}
		char escaped[4];
		std::snprintf(escaped, sizeof escaped, "%%%02X", byte);
		out += escaped;
	}
	return out;
}

} // namespace

// ---------------------------------------------------------------------------
// THE POPUP'S CHROME THROUGH BOTH DOORS (#381 follow-up): `.leshrc` sets the
// variable, `init.lua` sets it through `lesh.complete`, and the real binary
// draws the box each one names. A bad value is refused at the assignment with
// a message, and the box stays the default.
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] bool popup_box(shell_on_a_pty& shell) {
	if (!shell.wait_for(kPrompt))
		return false;
	shell.type("cd \"$HOME\"\r");
	if (!shell.wait_for(kPrompt, 2) || !asked_for_the_row(shell))
		return false;
	shell.type("\x1b[?5;1R");
	shell.type("cat al\t");
	return shell.wait_for_uncoloured("f alpha.txt");
}

} // namespace

TEST(UiPtyExecution, TheMarksWrapEachPromptAndEachCommandInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kMarkB)) << mode_name(execution) << ": saw: " << shell.seen();
		// A where the prompt starts, B where it ends - and no D before the
		// first prompt, which follows no command.
		EXPECT_NE(in_order(shell.seen(), {kMarkA, kPrompt, kMarkB}), std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_EQ(shell.count_of("\x1b]133;D"), 0u) << mode_name(execution);
		// A's and D's `aid` is the shell's own pid.
		const std::string aid = std::to_string(shell.child());
		const std::string mark_a = std::string{kMarkA} + aid + "\a";
		EXPECT_NE(shell.seen().find(mark_a), std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();

		// C after the Enter's newline and before the output; D with the status
		// before the next prompt's A.
		const std::size_t before = shell.seen().size();
		shell.type("echo ran-$((40 + 2))\r");
		ASSERT_TRUE(shell.wait_for(kMarkB, 2)) << mode_name(execution) << ": saw: " << shell.seen();
		const std::string newline_c = std::string{"\r\n"} + std::string{kMarkC};
		EXPECT_NE(in_order(shell.seen(),
		                   {newline_c, "ran-42", "\x1b]133;D;0;aid=" + aid + "\a", mark_a, kPrompt, kMarkB},
		                   before),
		          std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();

		// A failing command's D carries its status.
		shell.type("false\r");
		ASSERT_TRUE(shell.wait_for("\x1b]133;D;1;aid=" + aid + "\a"))
			<< mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kMarkB, 3)) << mode_name(execution);

		// An empty line runs nothing: no C, and a bare D.
		const std::size_t blank = shell.seen().size();
		shell.type("\r");
		ASSERT_TRUE(shell.wait_for(kMarkB, 4)) << mode_name(execution) << ": saw: " << shell.seen();
		const std::string_view after = std::string_view{shell.seen()}.substr(blank);
		EXPECT_EQ(after.find(kMarkC), std::string_view::npos) << mode_name(execution);
		EXPECT_NE(after.find("\x1b]133;D\a"), std::string_view::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, AMultiLinePromptAndTheContinuationPromptAreMarkedInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{"PS1='top-line\nlesh-test>'\nPS2='more>'\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kMarkB)) << mode_name(execution) << ": saw: " << shell.seen();
		// A before the first line, P before the second, B after it.
		EXPECT_NE(in_order(shell.seen(), {kMarkA, "top-line", kMarkP, kPrompt, kMarkB}),
		          std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();

		// An incomplete line grows a PS2 line: the frame is painted again with
		// P before `more>` and B after it.
		const std::size_t before = shell.seen().size();
		shell.type("echo \"one\r");
		ASSERT_TRUE(shell.wait_for("more>")) << mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kMarkB, 3)) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_NE(in_order(shell.seen(),
		                   {kMarkA, "top-line", kMarkP, kPrompt, kMarkB, "one", kMarkP, "more>",
		                    kMarkB},
		                   before),
		          std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();
		shell.type("two\"\r");
		EXPECT_TRUE(shell.wait_for("one\r\ntwo")) << mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPty, AResizeRepaintsThePromptWithItsMarks) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kMarkB)) << "saw: " << shell.seen();
	shell.type("typed");
	ASSERT_TRUE(shell.wait_for_uncoloured("typed")) << "saw: " << shell.seen();
	// A keystroke is a diff and writes no mark.
	EXPECT_EQ(shell.count_of(kMarkA), 1u) << "saw: " << shell.seen();

	const std::size_t before = shell.seen().size();
	shell.resize(100);
	ASSERT_TRUE(shell.wait_for(kMarkA, 2)) << "no repaint with marks; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kMarkB, 2)) << "saw: " << shell.seen();
	EXPECT_NE(in_order(shell.seen(), {kMarkA, kPrompt, kMarkB, "typed"}, before), std::string::npos)
		<< "saw: " << shell.seen();
}

TEST(UiPty, APromptThatChangesUnderTheLineIsRepaintedWithItsMarks) {
	// An async prompt update: the clock module wakes every second and moves
	// the prompt while a line is being edited. The new prompt is painted
	// whole, A to B with the line after it, not diffed in.
	const scratch_home home{"prompt '{time::24hs}>'\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kMarkB)) << "saw: " << shell.seen();
	// Taken before the keys: the tick may come with their echo, in one read.
	const std::size_t typed = shell.seen().size();
	shell.type("kept");
	ASSERT_TRUE(shell.wait_for_uncoloured("kept")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kMarkA, 2, std::chrono::seconds{3}))
		<< "the tick did not repaint with marks; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kMarkB, 2)) << "saw: " << shell.seen();
	const auto repainted = [&] {
		return in_order(shell.seen(), {kMarkA, ">", kMarkB, "kept"}, typed) != std::string::npos;
	};
	// The line follows its B, maybe a read later.
	for (int i = 0; i < 100 && !repainted(); ++i)
		shell.drain_for(std::chrono::milliseconds{20});
	EXPECT_TRUE(repainted()) << "saw: " << shell.seen();
}

// ---------------------------------------------------------------------------
// THE STARTUP REPLIES REPAINT IN PLACE (#426). The terminal's colours arrive
// with the first frame already on the screen and the cursor at its input
// cell; the theme they change repaints that frame, and the repaint must walk
// back to the frame's top before its marks. Painted from where the cursor
// was, the A landed mid-row and a terminal with shell integration (Ghostty,
// kitty) fresh-lined it: a second prompt on every start. `replayed_screen`
// fresh-lines an A away from column zero the same way.
// ---------------------------------------------------------------------------

namespace {

constexpr std::string_view kColourReplies =
	"\x1b]10;rgb:cdcd/d6d6/f4f4\a\x1b]11;rgb:1e1e/1e1e/2e2e\a";
constexpr std::string_view kOtherReplies = "\x1b[?2026;2$y\x1b[?0u\x1b[?62;22c";

// The bytes from `from` up to the first prompt start after it: what the
// repaint wrote before its marks. Npos-safe: empty when no A came.
[[nodiscard]] std::string before_the_mark(const shell_on_a_pty& shell, std::size_t from) {
	const std::string& wire = shell.seen();
	const std::size_t mark = wire.find(kMarkA, from);
	return mark == std::string::npos ? std::string{} : wire.substr(from, mark - from);
}

[[nodiscard]] int rows_holding(const replayed_screen& screen, std::string_view needle,
                               std::uint16_t rows) {
	int found = 0;
	for (std::uint16_t at = 0; at < rows; ++at)
		found += screen.row(at).find(needle) != std::string::npos ? 1 : 0;
	return found;
}

} // namespace

TEST(UiPty, TheStartupRepliesRepaintTheFrameFromItsOrigin) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 80, 24};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kMarkB)) << "saw: " << shell.seen();
	const std::size_t before = shell.seen().size();
	shell.type(std::string{kColourReplies} + std::string{kOtherReplies});
	ASSERT_TRUE(shell.wait_for(kMarkA, 2)) << "no repaint; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kMarkB, 2)) << "saw: " << shell.seen();

	const std::string moves = before_the_mark(shell, before);
	EXPECT_NE(moves.find('\r'), std::string::npos)
		<< "the repaint's A was written where the cursor was: " << shell.seen().substr(before);
	ASSERT_TRUE(screen_reaches(shell, 80, 24, [](const replayed_screen& screen) {
		return screen.cursor_column() == kPrompt.size();
	})) << replayed_screen{shell.seen(), 80, 24}.dump();
	const replayed_screen screen{shell.seen(), 80, 24};
	EXPECT_EQ(rows_holding(screen, kPrompt, 24), 1) << screen.dump();
	EXPECT_EQ(screen.row_holding(kPrompt), 0) << screen.dump();
	EXPECT_EQ(screen.cursor_row(), 0) << screen.dump();
}

TEST(UiPty, LateAndSplitStartupRepliesRepaintTheLineInPlace) {
	// The replies after a key, one at a time, and the DA1 cut in two across
	// the escape timeout (#396's report wait): the theme lands under a line
	// being edited, with no synchronized output known yet.
	const scratch_home home{kRc};
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 80, 24};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kMarkB)) << "saw: " << shell.seen();
	shell.type("typed");
	ASSERT_TRUE(shell.wait_for_uncoloured("typed")) << "saw: " << shell.seen();
	shell.drain_for(std::chrono::milliseconds{150});
	const std::size_t before = shell.seen().size();
	shell.type(kColourReplies);
	ASSERT_TRUE(shell.wait_for(kMarkA, 2)) << "no repaint; saw: " << shell.seen();
	shell.drain_for(std::chrono::milliseconds{150});
	shell.type("\x1b[?2026;2$y\x1b[?0u\x1b[?6");
	shell.drain_for(std::chrono::milliseconds{150});
	shell.type("2;22c");
	shell.drain_for(std::chrono::milliseconds{150});

	EXPECT_NE(before_the_mark(shell, before).find('\r'), std::string::npos)
		<< "saw: " << shell.seen().substr(before);
	ASSERT_TRUE(screen_reaches(shell, 80, 24, [](const replayed_screen& screen) {
		return screen.cursor_column() == kPrompt.size() + 5;
	})) << replayed_screen{shell.seen(), 80, 24}.dump();
	const replayed_screen screen{shell.seen(), 80, 24};
	EXPECT_EQ(rows_holding(screen, kPrompt, 24), 1) << screen.dump();
	EXPECT_EQ(screen.row(0), std::string{kPrompt} + "typed") << screen.dump();
	EXPECT_EQ(shell.seen().find("2;22c", before), std::string::npos) << "the answer was typed";
}

TEST(UiPty, TheStartupRepliesRepaintATwoLinePromptWithARightPromptInPlace) {
	// The cursor sits on the frame's SECOND row: a `\r` alone would paint the
	// first line over the second. The repaint climbs to the top row.
	const scratch_home home{"PROMPT='top-line\nlesh-test>'\nRPROMPT='<rp>'\n"};
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 80, 24};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kMarkB)) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for_uncoloured("<rp>")) << "saw: " << shell.seen();
	const std::size_t before = shell.seen().size();
	shell.type(std::string{kColourReplies} + std::string{kOtherReplies});
	ASSERT_TRUE(shell.wait_for(kMarkA, 2)) << "no repaint; saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kMarkB, 2)) << "saw: " << shell.seen();

	const std::string moves = before_the_mark(shell, before);
	EXPECT_NE(moves.find("\r\x1b[1A"), std::string::npos)
		<< "saw: " << shell.seen().substr(before);
	ASSERT_TRUE(screen_reaches(shell, 80, 24, [](const replayed_screen& screen) {
		return screen.cursor_row() == 1 && screen.cursor_column() == kPrompt.size();
	})) << replayed_screen{shell.seen(), 80, 24}.dump();
	const replayed_screen screen{shell.seen(), 80, 24};
	EXPECT_EQ(rows_holding(screen, "top-line", 24), 1) << screen.dump();
	EXPECT_EQ(rows_holding(screen, kPrompt, 24), 1) << screen.dump();
	EXPECT_EQ(rows_holding(screen, "<rp>", 24), 1) << screen.dump();
	EXPECT_EQ(screen.row_holding("top-line"), 0) << screen.dump();
	EXPECT_EQ(screen.row_holding(kPrompt), 1) << screen.dump();
}

// --- the right prompt (#516) -------------------------------------------------------
// `tools/right_prompt_diff.py` has the comparison with zsh, in hundreds of cases.

namespace {

constexpr std::uint16_t kRightColumns = 40;
constexpr std::uint16_t kRightRows = 12;

// A row with `right` one column short of the edge.
[[nodiscard]] std::string to_the_edge(std::string_view left, std::string_view right) {
	std::string row{left};
	row.append(kRightColumns - 1 - left.size() - right.size(), ' ');
	return row.append(right);
}

[[nodiscard]] ::testing::AssertionResult right_row(shell_on_a_pty& shell, std::uint16_t row,
                                                   const std::string& expected) {
	if (screen_reaches(shell, kRightColumns, kRightRows,
	                   [&](const replayed_screen& screen) { return screen.row(row) == expected; }))
		return ::testing::AssertionSuccess();
	return ::testing::AssertionFailure()
	       << "row " << row << " is not [" << expected << "]: "
	       << replayed_screen{shell.seen(), kRightColumns, kRightRows}.dump();
}

} // namespace

TEST(UiPtyExecution, ARightPromptComesAndGoesWithTheTextInBothModes) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{"set +o autosuggest\n"};
		home.write_config("init.lua", "local P = lesh.prompt\n"
		                              "P.set(P('lesh-test>', P.right(), P.text('[r]'), P.status('red')),\n"
		                              "      P('more>', P.right(), P.text('[2]')))\n");
		shell_on_a_pty shell{home, "xterm-256color", execution, kRightColumns, kRightRows};
		ASSERT_TRUE(shell.wait_until_editing());
		EXPECT_TRUE(right_row(shell, 0, to_the_edge(kPrompt, "[r]")));
		// It needs a blank column before it.
		const std::string text(25, 'x');
		shell.type(text);
		EXPECT_TRUE(right_row(shell, 0, to_the_edge(std::string{kPrompt} + text, "[r]")));
		shell.type("y");
		EXPECT_TRUE(right_row(shell, 0, std::string{kPrompt} + text + "y"));
		shell.type("\x7f");
		EXPECT_TRUE(right_row(shell, 0, to_the_edge(std::string{kPrompt} + text, "[r]")));
		// It stays on an accepted line, and the next one has what is true then.
		shell.type("\x01\x0b(exit 3)\r");
		EXPECT_TRUE(right_row(shell, 0, to_the_edge(std::string{kPrompt} + "(exit 3)", "[r]")));
		EXPECT_TRUE(right_row(shell, 1, to_the_edge(kPrompt, "[r]3")));
		shell.type("echo 'a\rb'\r");
		EXPECT_TRUE(right_row(shell, 1, to_the_edge(std::string{kPrompt} + "echo 'a", "[r]3")));
		EXPECT_TRUE(right_row(shell, 2, to_the_edge("more>b'", "[2]")));
		EXPECT_TRUE(right_row(shell, 3, "a"));
		EXPECT_TRUE(right_row(shell, 5, to_the_edge(kPrompt, "[r]")));
		// A prompt without one has none.
		shell.type("prompt 'lesh-test>'\r");
		EXPECT_TRUE(right_row(shell, 6, std::string{kPrompt}));
	}
}

TEST(UiPtyExecution, ATransientRightPromptGoesWithTheLineInBothModes) {
	for (const char* execution : kExecutionModes) {
		for (const bool zsh : {false, true}) {
			SCOPED_TRACE(std::string{mode_name(execution)} + (zsh ? " zsh" : " lesh"));
			const scratch_home home{zsh ? "PROMPT='lesh-test>'\nRPROMPT='[r]'\nsetopt transientrprompt\n"
			                            : "prompt 'lesh-test>{right::transient}[r]'\n"};
			shell_on_a_pty shell{home, "xterm-256color", execution, kRightColumns, kRightRows};
			ASSERT_TRUE(shell.wait_until_editing());
			EXPECT_TRUE(right_row(shell, 0, to_the_edge(kPrompt, "[r]")));
			shell.type("echo a\r");
			EXPECT_TRUE(right_row(shell, 0, std::string{kPrompt} + "echo a"));
			EXPECT_TRUE(right_row(shell, 2, to_the_edge(kPrompt, "[r]")));
			shell.type("b");
			EXPECT_TRUE(right_row(shell, 2, to_the_edge(std::string{kPrompt} + "b", "[r]")));
			shell.type("\x03");
			EXPECT_TRUE(right_row(shell, 2, std::string{kPrompt} + "b^C"));
			EXPECT_TRUE(right_row(shell, 3, to_the_edge(kPrompt, "[r]")));
		}
	}
}

// ADR-0021: a prompt that was set in lesh's language is the whole prompt.
TEST(UiPtyExecution, TheRightPromptIsRPROMPTsUntilOneIsSetInBothModes) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{"RPS1='[z]'\ncd\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution, kRightColumns, kRightRows};
		ASSERT_TRUE(shell.wait_until_editing());
		EXPECT_TRUE(right_row(shell, 0, to_the_edge("~>", "[z]")));
		shell.type("prompt 'mine>'\r");
		EXPECT_TRUE(right_row(shell, 1, "mine>"));
		shell.type("prompt 'mine>{right}[m]'\r");
		EXPECT_TRUE(right_row(shell, 2, to_the_edge("mine>", "[m]")));
	}
}

TEST(UiPtyExecution, ARightPromptStandsBesideAListAndUnderAClockInBothModes) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{"set +o autosuggest\nprompt 'lesh-test>{right}{time::24hs}'\n"};
		with_al_files(home);
		shell_on_a_pty shell{home, "xterm-256color", execution, kRightColumns, kRightRows};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd\rcat al\t\t");
		// The list is open and the clock goes on behind the text.
		std::string first;
		ASSERT_TRUE(screen_reaches(shell, kRightColumns, kRightRows, [&](const replayed_screen& screen) {
			const std::string row = screen.row(1);
			const bool there = row.starts_with("lesh-test>cat al") && row.size() == kRightColumns - 1u
			                   && row[row.size() - 3] == ':' && !screen.row(2).empty();
			if (there)
				first = row;
			return there;
		})) << replayed_screen{shell.seen(), kRightColumns, kRightRows}.dump();
		EXPECT_TRUE(screen_reaches(shell, kRightColumns, kRightRows, [&](const replayed_screen& screen) {
			const std::string row = screen.row(1);
			return row.size() == kRightColumns - 1u && row != first && row[row.size() - 3] == ':'
			       && row.starts_with("lesh-test>cat al") && !screen.row(2).empty();
		})) << replayed_screen{shell.seen(), kRightColumns, kRightRows}.dump();
	}
}

TEST(UiPtyGitMarks, ALateMarkOnTheRight) {
	const lesh::testing::working_directory_guard back;
	for (const char* execution : kGitMarkModes) {
		SCOPED_TRACE(mode_name(execution));
		const marked_repository in;
		in.home.write_config("init.lua", "lesh.prompt.set('lesh-test>{right}{git_dirty::MARK}{git_clean::CLEAN}')\n");
		shell_on_a_pty shell{in.home, "xterm-256color", execution, kRightColumns, kRightRows};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("cd ~/repo\r");
		ASSERT_TRUE(in.wait_until_asked(shell, 1)) << shell.seen();
		shell.type("typed");
		EXPECT_TRUE(right_row(shell, 1, std::string{kPrompt} + "typed"));
		in.open_the_gate();
		EXPECT_TRUE(right_row(shell, 1, to_the_edge(std::string{kPrompt} + "typed", "CLEAN")));
	}
}

// Nothing else is on that side, so the settings for it are first wanted with the mark.
TEST(UiPtyGitMarks, ALateMarkOnTheRightStandsAsFarInAsTheUserSays) {
	const lesh::testing::working_directory_guard back;
	const marked_repository in{"ZLE_RPROMPT_INDENT=3\n"};
	in.home.write_config("init.lua", "lesh.prompt.set('lesh-test>{right}{git_dirty::MARK}{git_clean::CLEAN}')\n");
	shell_on_a_pty shell{in.home, "xterm-256color", nullptr, kRightColumns, kRightRows};
	ASSERT_TRUE(shell.wait_until_editing());
	shell.type("cd ~/repo\r");
	ASSERT_TRUE(in.wait_until_asked(shell, 1)) << shell.seen();
	in.open_the_gate();
	const std::string one_in = to_the_edge(kPrompt, "CLEAN");
	EXPECT_TRUE(right_row(shell, 1, std::string{one_in}.erase(kPrompt.size(), 2)));
}

// A prompt of two lines on the screen's last row: the second line has a row of its own.
TEST(UiPtyExecution, ATwoLinePromptAtTheBottomKeepsItsFirstLineInBothModes) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{"prompt 'top-line\\nlesh-test>{right}[r]'\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution, kRightColumns, 5};
		ASSERT_TRUE(shell.wait_until_editing());
		shell.type("echo a\recho b\recho c\r");
		EXPECT_TRUE(screen_reaches(shell, kRightColumns, 5, [](const replayed_screen& screen) {
			return screen.row(2) == "c" && screen.row(3) == "top-line"
			       && screen.row(4) == to_the_edge(kPrompt, "[r]");
		})) << replayed_screen{shell.seen(), kRightColumns, 5}.dump();
	}
}

TEST(UiPtyExecution, TheWorkingDirectoryIsReportedAtThePromptAndOnCdInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		const std::string spaced = home.path() + "/with space";
		std::filesystem::create_directory(spaced);
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kMarkB)) << mode_name(execution) << ": saw: " << shell.seen();
		const std::string start = "\x1b]7;file://" + url_path(this_host())
		                          + url_path(std::filesystem::current_path().string()) + "\a";
		EXPECT_TRUE(shell.wait_for(start)) << mode_name(execution) << ": saw: " << shell.seen();

		// `cd` reports at once - before the command after it runs - and the
		// next prompt again.
		const std::string moved = "\x1b]7;file://" + url_path(this_host()) + url_path(spaced) + "\a";
		const std::size_t before = shell.seen().size();
		shell.type("cd \"$HOME/with space\"; echo after-cd\r");
		ASSERT_TRUE(shell.wait_for(kMarkB, 2)) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_NE(in_order(shell.seen(), {moved, "after-cd", moved, kMarkA}, before),
		          std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();
		// The title is the directory, `~` for $HOME.
		EXPECT_NE(shell.seen().find("\x1b]2;~/with space\a", before), std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPtyExecution, TheTitleIsTheCommandWhileItRunsInBothModes) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << mode_name(execution);
		ASSERT_TRUE(shell.wait_for(kMarkB)) << mode_name(execution) << ": saw: " << shell.seen();
		const std::size_t before = shell.seen().size();
		// A control byte typed into the line (Ctrl-V Ctrl-G inserts a BEL) is
		// not let into the title, where it would end the sequence.
		shell.type("echo title-\x16\x07$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("title-")) << mode_name(execution) << ": saw: " << shell.seen();
		ASSERT_TRUE(shell.wait_for(kMarkB, 2)) << mode_name(execution) << ": saw: " << shell.seen();
		EXPECT_NE(in_order(shell.seen(), {kMarkC, "\x1b]2;echo title-$((1 + 1))\a"}, before),
		          std::string::npos)
			<< mode_name(execution) << ": saw: " << shell.seen();
	}
}

TEST(UiPty, TheCursorIsABlockInViCommandModeAndABarToType) {
	const scratch_home home{std::string{kRc} + "set -o vi\n"};
	home.write_config("init.lua", "lesh.terminal{ cursor = true }\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kMarkB)) << "saw: " << shell.seen();
	// Insert mode: a blinking bar.
	ASSERT_TRUE(shell.wait_for("\x1b[5 q")) << "saw: " << shell.seen();
	shell.type("echo shaped");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo shaped"));
	EXPECT_EQ(shell.count_of("\x1b[5 q"), 1u)
		<< "a keystroke repeated the shape; saw: " << shell.seen();
	// Escape: a block.
	shell.type("\x1b");
	ASSERT_TRUE(shell.wait_for("\x1b[1 q")) << "saw: " << shell.seen();
	// `i`: the bar again.
	shell.type("i");
	ASSERT_TRUE(shell.wait_for("\x1b[5 q", 2)) << "saw: " << shell.seen();
	// The command runs with the terminal's own shape, after the C.
	shell.type("\r");
	ASSERT_TRUE(shell.wait_for("shaped\r\n")) << "saw: " << shell.seen();
	EXPECT_NE(in_order(shell.seen(), {kMarkC, "\x1b[0 q", "shaped\r\n"}), std::string::npos)
		<< "saw: " << shell.seen();
	// And the next prompt has its bar back.
	ASSERT_TRUE(shell.wait_for("\x1b[5 q", 3)) << "saw: " << shell.seen();
}

TEST(UiPty, LeshTerminalTurnsEachPartOff) {
	const scratch_home home{kRc};
	home.write_config("init.lua",
	                  "lesh.terminal{ marks = false, cwd = false }\n"
	                  "lesh.terminal.title = false\n"
	                  "lesh.var.SEEN = tostring(lesh.terminal.marks) .. tostring(lesh.terminal.cursor)\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();
	shell.type("echo seen-$SEEN\r");
	ASSERT_TRUE(shell.wait_for("seen-falsefalse")) << "saw: " << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << "saw: " << shell.seen();
	// No OSC of the integration. The startup batch's colour query (#381
	// follow-up, OSC 10 and 11) is a question, not a mark, and is asked
	// whatever `lesh.terminal` says, so it is taken out first.
	std::string wire = shell.seen();
	constexpr std::string_view color_query = "\x1b]10;?\a\x1b]11;?\a";
	if (const std::size_t at = wire.find(color_query); at != std::string::npos)
		wire.erase(at, color_query.size());
	EXPECT_EQ(wire.find("\x1b]"), std::string::npos) << "saw: " << shell.seen();
}

// `lesh -c` and a script, on a terminal: no line editor, so nothing of the
// integration - not even the `cd`'s OSC 7.
TEST(UiPty, NeitherDashCNorAScriptWritesAnyOfTheIntegration) {
	const lesh::testing::temp_path dir;
	const std::string script = dir.file("script.sh");
	std::ofstream{script} << "cd /tmp\necho script-ran\n";
	const auto run_on_a_pty = [](std::vector<const char*> argv) {
		int master = -1;
		struct winsize size{};
		size.ws_col = 80;
		size.ws_row = 24;
		const pid_t child = ::forkpty(&master, nullptr, nullptr, &size);
		if (child == 0) {
			::setenv("TERM", "xterm-256color", 1);
			argv.push_back(nullptr);
			::execv(LESH_BINARY, const_cast<char* const*>(argv.data()));
			::_exit(121);
		}
		std::string seen;
		char chunk[512];
		for (;;) {
			const ssize_t n = ::read(master, chunk, sizeof chunk);
			if (n <= 0)
				break;
			seen.append(chunk, static_cast<std::size_t>(n));
		}
		int status = 0;
		::waitpid(child, &status, 0);
		::close(master);
		return seen;
	};
	const std::string dash_c = run_on_a_pty({"lesh", "-c", "cd /tmp; echo dash-c-ran"});
	EXPECT_NE(dash_c.find("dash-c-ran"), std::string::npos) << dash_c;
	EXPECT_EQ(dash_c.find('\x1b'), std::string::npos) << dash_c;
	const std::string from_script = run_on_a_pty({"lesh", script.c_str()});
	EXPECT_NE(from_script.find("script-ran"), std::string::npos) << from_script;
	EXPECT_EQ(from_script.find('\x1b'), std::string::npos) << from_script;
}

TEST(UiPtyCompletion, TheChromeVariableFromLeshrcDrawsItsBorder) {
	const scratch_home home{"PS1='lesh-test>'\nLESH_POPUP_CHROME='border=double'\n"};
	home.write_config("init.lua", "lesh.complete{ menu = 'popup' }\n");
	with_al_files(home);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(popup_box(shell)) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("╔═")) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("║ f alpha.txt ║")) << "saw: " << shell.seen();
}

TEST(UiPtyCompletion, TheChromeFromInitLuaWritesTheSameVariable) {
	const scratch_home home{kRc};
	home.write_config("init.lua",
	                  "lesh.complete{ menu = 'popup', popup = { chrome = { border = 'heavy' } } }\n"
	                  "assert(lesh.var.LESH_POPUP_CHROME == 'border=heavy', lesh.var.LESH_POPUP_CHROME)\n");
	with_al_files(home);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(popup_box(shell)) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("┏━")) << "saw: " << shell.seen();
	EXPECT_EQ(shell.seen().find("assert"), std::string::npos) << "saw: " << shell.seen();
}

TEST(UiPtyCompletion, ABadUiValueIsRefusedWithAMessage) {
	const scratch_home home{"PS1='lesh-test>'\nLESH_POPUP_CHROME='border=dotted'\n"
	                        "LESH_COLOR_UI_FLOAT='lighten(bg'\n"};
	home.write_config("init.lua", "lesh.complete{ menu = 'popup' }\n");
	with_al_files(home);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(popup_box(shell)) << "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("LESH_POPUP_CHROME: 'border=dotted': at byte 1: border:"))
		<< "saw: " << shell.seen();
	EXPECT_TRUE(shell.wait_for_uncoloured("LESH_COLOR_UI_FLOAT: 'lighten(bg': not a style (at byte 1)"))
		<< "saw: " << shell.seen();
	// Refused, so the default card: no border.
	EXPECT_EQ(shell.uncoloured().find("╭"), std::string::npos) << "saw: " << shell.seen();
	shell.type("\x1b");
	shell.type("\x15" "echo \"[${LESH_POPUP_CHROME-unset}]\"\r");
	EXPECT_TRUE(shell.wait_for_uncoloured("[unset]")) << "saw: " << shell.seen();
}

// ---------------------------------------------------------------------------
// THE TERMINAL'S COLOURS (#381 follow-up, owner 2026-12-21): OSC 10 and 11 in
// the startup query's own write, once a session whatever the theme; the
// palette's OSC 4 only when the theme derives from a slot. Spelled out here,
// as the keyboard query's bytes are above.
// ---------------------------------------------------------------------------

namespace {

// The whole probe (#410): the colours, XTVERSION, DA2, DECRQM for 2027, 2031,
// 1004 and 1006, then #411's DECRQM, the kitty query and DA1.
constexpr std::string_view kStartupBatch =
	"\x1b]10;?\a\x1b]11;?\a\x1b[>0q\x1b[>c\x1b[?2027$p\x1b[?2031$p\x1b[?1004$p\x1b[?1006$p"
	"\x1b[?2026$p\x1b[?u\x1b[c";
constexpr std::string_view kPaletteSlotOne = "\x1b]4;1;?\a";

} // namespace

TEST(UiPtyColors, OneColourQueryASessionInTheStartupWriteWhateverTheTheme) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	for (int i = 0; i < 4; ++i) {
		shell.type("echo round$((" + std::to_string(i) + " + 1))\r");
		ASSERT_TRUE(shell.wait_for("round" + std::to_string(i + 1))) << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, static_cast<std::size_t>(i) + 2)) << shell.seen();
	}
	EXPECT_EQ(shell.count_of(kStartupBatch), 1u) << "five prompts, one query: " << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]10;?"), 1u);
	EXPECT_EQ(shell.count_of(kPaletteSlotOne), 0u) << "a plain theme asks no palette";
}

TEST(UiPtyColors, ATerminalThatAnswersFeedsADerivedColour) {
	// `bg` lightened, at a truecolor terminal that says its background.
	const scratch_home home{"PS1='lesh-test>'\nLESH_COLOR_COMMAND_BUILTIN='lighten(bg,0.12)'\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kKittyQuery)) << shell.seen();
	shell.type("\x1b]11;rgb:1e1e/1e1e/2e2e\a\x1b[?62;22c");
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("true");
	EXPECT_TRUE(shell.wait_for("38;2;60;60;78")) << "the derived pen: " << shell.seen();
	EXPECT_EQ(shell.count_of(kPaletteSlotOne), 0u);
}

// THE ADAPTIVE DEFAULT on the real binary (owner, 2026-12-21): a terminal
// that answers its colours gets the popup as a card a shade off its own
// background - lighter on a dark scheme, darker on a light one - and the
// selected row as a tinted band in bold rather than reverse video.
TEST(UiPtyColors, TheDefaultPopupIsACardOffTheTerminalsOwnBackground) {
	struct scheme {
		std::string_view name;
		std::string_view reply;
		std::string_view card;
	};
	for (const scheme& one :
	     {scheme{"dark", "\x1b]10;rgb:cdcd/d6d6/f4f4\a\x1b]11;rgb:1e1e/1e1e/2e2e\a", "48;2;44;44;61"},
	      scheme{"light", "\x1b]10;rgb:3838/3a3a/4242\a\x1b]11;rgb:fafa/fafa/fafa\a", "48;2;233;233;233"}}) {
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.complete{ menu = 'popup' }\n");
		with_al_files(home);
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.wait_for(kKittyQuery)) << one.name << ": " << shell.seen();
		shell.type(std::string{one.reply} + "\x1b[?62;22c");
		ASSERT_TRUE(shell.wait_for(kPrompt)) << one.name << ": " << shell.seen();
		shell.type("cd \"$HOME\"\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << one.name;
		ASSERT_TRUE(asked_for_the_row(shell)) << one.name << ": " << shell.seen();
		shell.type("\x1b[?5;1R");
		shell.type("cat al\t");
		EXPECT_TRUE(shell.wait_for_uncoloured("f alpha.txt")) << one.name << ": " << shell.seen();
		EXPECT_TRUE(shell.wait_for(one.card)) << one.name << ": the card: " << shell.seen();
		EXPECT_EQ(shell.seen().find("48;5;8"), std::string::npos) << one.name << ": palette 8: " << shell.seen();
		EXPECT_EQ(shell.count_of(kPaletteSlotOne), 0u) << one.name << ": the default asks no palette";
	}
}

TEST(UiPtyColors, AThemeDerivedFromASlotAsksThePaletteOnce) {
	// The palette is asked when a pen in use derives from a slot: here the
	// builtin's, known once the first line has highlighted one, so the ask
	// comes at the next prompt with a DA1 of its own - and never again.
	const scratch_home home{"PS1='lesh-test>'\nLESH_COLOR_COMMAND_BUILTIN='lighten(1,0.1)'\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	for (int i = 0; i < 3; ++i) {
		shell.type("true\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, static_cast<std::size_t>(i) + 2)) << shell.seen();
	}
	EXPECT_EQ(shell.count_of(kPaletteSlotOne), 1u) << shell.seen();
	const std::string wire = shell.seen();
	const std::size_t palette = wire.find("\x1b]4;0;?\a");
	ASSERT_NE(palette, std::string::npos) << wire;
	EXPECT_NE(wire.find("\x1b]4;15;?\a\x1b[", palette), std::string::npos)
		<< "the sixteen slots, then a DA1 (alone, or the keyboard query's): " << wire;
	EXPECT_EQ(shell.count_of(kStartupBatch) + shell.count_of("\x1b]11;?\a\x1b]4;0;?"), 1u)
		<< "OSC 10 and 11 still once: " << wire;
}

// --- lesh.term (#410) ------------------------------------------------------------
//
// The two events through the real binary: init.lua's handlers answer with an
// `lesh.term.osc` of their own, so the wire shows each one firing and what it
// was handed. The answers are typed back as a terminal would send them. The
// host is not asserted: a probe's answer cannot move a Rex host off Rex, and
// these may run inside one.

namespace {

constexpr std::string_view kTermInit =
	"lesh.on('term_caps', function(c)\n"
	"  lesh.term.osc(7770, 'caps=' .. c.version .. ',' .. c.clipboard .. ',' .. tostring(c.answered))\n"
	"end)\n"
	"lesh.on('color_scheme', function(ev) lesh.term.osc(7771, 'scheme=' .. ev.scheme) end)\n"
	"local precmds = 0\n"
	"lesh.on('precmd', function()\n"
	"  precmds = precmds + 1\n"
	"  if precmds == 2 then\n"
	"    lesh.on('term_caps', function(c) lesh.term.osc(7772, 'late=' .. c.version) end)\n"
	"  end\n"
	"end)\n";

constexpr std::string_view kGhosttyAnswer = "\x1bP>|ghostty 1.2.0\x1b\\\x1b[?62;22;52c";

} // namespace

TEST(UiPty, TermCapsFiresOnceWhenTheProbeAnswersAndALateHandlerGetsItToo) {
	const scratch_home home{kRc};
	home.write_config("init.lua", kTermInit);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for("\x1b[?u\x1b[c")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]7770;"), 0u) << "fired before the answer";

	shell.type(kGhosttyAnswer);
	ASSERT_TRUE(shell.wait_for("\x1b]7770;caps=ghostty 1.2.0,yes,true\x1b\\")) << shell.seen();

	// A command, then its precmd subscribes another: the answer is in, so it
	// is delivered at the prompt - to it alone.
	shell.type("echo ran$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("ran2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for("\x1b]7772;late=ghostty 1.2.0\x1b\\")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	shell.type("echo again$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("again2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]7770;"), 1u) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]7772;"), 1u) << shell.seen();
}

TEST(UiPty, ColorSchemeTurnsOn2031AndFiresOnEachSwitch) {
	const scratch_home home{kRc};
	home.write_config("init.lua", kTermInit);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	ASSERT_TRUE(shell.wait_for("\x1b[?2031h")) << "a handler listens: " << shell.seen();

	shell.type("\x1b[?997;2n");
	ASSERT_TRUE(shell.wait_for("\x1b]7771;scheme=light\x1b\\")) << shell.seen();
	// The same scheme again is no switch.
	shell.type("\x1b[?997;2n\x1b[?997;1n");
	ASSERT_TRUE(shell.wait_for("\x1b]7771;scheme=dark\x1b\\")) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]7771;"), 2u) << shell.seen();

	// Never typed into the line; and 2031 is off while a command runs.
	shell.type("echo line$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("line2")) << shell.seen();
	const std::string wire = shell.seen();
	EXPECT_EQ(wire.find("997;"), std::string::npos) << "a report was echoed: " << wire;
	const std::size_t off = wire.find("\x1b[?2031l");
	ASSERT_NE(off, std::string::npos) << wire;
	EXPECT_LT(off, wire.find("line2")) << wire;
}

TEST(UiPty, NoColorSchemeHandlerNo2031) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.on('term_caps', function() end)\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("echo x$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("x2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b[?2031h"), 0u) << shell.seen();
}

TEST(UiPty, AnOscInACommandGoesAtOnceAndABadOneFailsTheBuiltin) {
	const scratch_home home{kRc};
	home.write_config("init.lua",
	                  "lesh.builtin('osc', function(argv)\n"
	                  "  return lesh.term.osc(tonumber(argv[2]), argv[3]) and 0 or 1\n"
	                  "end)\n"
	                  "lesh.on('precmd', function() lesh.term.osc(7773, 'precmd') end)\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	EXPECT_TRUE(shell.wait_for("\x1b]7773;precmd\x1b\\")) << shell.seen();
	shell.type("osc 7774 from-a-command; echo status=$?\r");
	ASSERT_TRUE(shell.wait_for("status=0")) << shell.seen();
	const std::string wire = shell.seen();
	const std::size_t command = wire.find("\x1b]7774;from-a-command\x1b\\");
	ASSERT_NE(command, std::string::npos) << wire;
	EXPECT_LT(command, wire.find("status=0")) << "written before the command went on: " << wire;
	shell.type("osc -1 x; echo status=$?\r");
	ASSERT_TRUE(shell.wait_for("status=1")) << shell.seen();
	EXPECT_NE(shell.seen().find("non-negative integer"), std::string::npos) << shell.seen();
}

// --- focus and the clipboard (#410) ---------------------------------------------
//
// The test is the terminal: it reads what lesh writes on the pty's master and
// types the reports back. No OSC 52 reaches a real terminal.

namespace {

constexpr std::string_view kFocusInit =
	"lesh.on('focus', function(ev) lesh.term.osc(7775, 'focus=' .. tostring(ev.focused)) end)\n";

} // namespace

TEST(UiPty, FocusTurnsOn1004AndFiresOnEachChange) {
	const scratch_home home{kRc};
	home.write_config("init.lua", kFocusInit);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	ASSERT_TRUE(shell.wait_for("\x1b[?1004h")) << "a handler listens: " << shell.seen();

	shell.type("\x1b[O");
	ASSERT_TRUE(shell.wait_for("\x1b]7775;focus=false\x1b\\")) << shell.seen();
	// The same state again is no change.
	shell.type("\x1b[O\x1b[I");
	ASSERT_TRUE(shell.wait_for("\x1b]7775;focus=true\x1b\\")) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]7775;"), 2u) << shell.seen();

	// Never typed into the line; and 1004 is off while a command runs.
	shell.type("echo line$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("line2")) << shell.seen();
	const std::string wire = shell.seen();
	EXPECT_EQ(wire.find("echo line$((1 + 1))\x1b"), std::string::npos) << wire;
	const std::size_t off = wire.find("\x1b[?1004l");
	ASSERT_NE(off, std::string::npos) << wire;
	EXPECT_LT(off, wire.find("line2")) << wire;
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	ASSERT_TRUE(shell.wait_for("\x1b[?1004h", 2)) << "back at the prompt: " << shell.seen();
}

TEST(UiPty, NoFocusHandlerNo1004AndAReportIsStillNeverTyped) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("\x1b[O\x1b[Iecho x$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("x2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b[?1004h"), 0u) << shell.seen();
	EXPECT_EQ(shell.count_of("command not found"), 0u) << shell.seen();
}

TEST(UiPty, TheClipboardIsOsc52FramedAtThePromptAndAtOnceFromACommand) {
	const scratch_home home{kRc};
	home.write_config("init.lua",
	                  "lesh.builtin('copy', function(argv)\n"
	                  "  local text = argv[2] == 'big' and string.rep('x', 75001) or argv[2]\n"
	                  "  local ok, why = lesh.term.clipboard(text)\n"
	                  "  if not ok then lesh.var.WHY = why end\n"
	                  "  return ok and 0 or 1\n"
	                  "end)\n"
	                  "lesh.on('precmd', function() lesh.term.clipboard('from precmd') end)\n"
	                  "lesh.on('focus', function() lesh.term.clipboard('at the prompt') end)\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	// base64('from precmd')
	ASSERT_TRUE(shell.wait_for("\x1b]52;c;ZnJvbSBwcmVjbWQ=\x1b\\")) << shell.seen();
	shell.type("copy hello; echo status=$?\r");
	ASSERT_TRUE(shell.wait_for("status=0")) << shell.seen();
	const std::string wire = shell.seen();
	const std::size_t copied = wire.find("\x1b]52;c;aGVsbG8=\x1b\\");
	ASSERT_NE(copied, std::string::npos) << wire;
	EXPECT_LT(copied, wire.find("status=0")) << "written before the command went on: " << wire;
	shell.type("copy big; echo status=$? \"why=$WHY\"\r");
	ASSERT_TRUE(shell.wait_for("status=1 why=too large")) << "over the cap: " << shell.seen();
	EXPECT_EQ(shell.count_of("eHh4eHh4eHh4eHh4"), 0u) << "nothing of it written";
	// From a handler at the prompt: with the frame its run asked for.
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	shell.type("\x1b[O");
	ASSERT_TRUE(shell.wait_for("\x1b]52;c;YXQgdGhlIHByb21wdA==\x1b\\")) << shell.seen();
}

// #410's opt-in actions: bound by the rc, they copy the buffer and the last
// kill. The kill itself copies nothing.
TEST(UiPty, CopyToClipboardCopiesTheBufferAndCopyKillTheLastKill) {
	const scratch_home home{std::string{kRc}
	                        + "bind '<C-t>' copy_to_clipboard\n"
	                          "bind '<C-o>' copy_kill_to_clipboard\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("\x0f");   // nothing killed yet: nothing written
	shell.type("echo hi");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo hi")) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]52;"), 0u) << shell.seen();
	shell.type("\x14");
	// base64('echo hi')
	ASSERT_TRUE(shell.wait_for("\x1b]52;c;ZWNobyBoaQ==\x1b\\")) << shell.seen();
	// Ctrl-A, Ctrl-K: killed, and not copied.
	shell.type("\x01\x0bxyzzy");
	ASSERT_TRUE(shell.wait_for("xyzzy")) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]52;"), 1u) << "a kill copied: " << shell.seen();
	shell.type("\x0f");
	ASSERT_TRUE(shell.wait_for("\x1b]52;c;ZWNobyBoaQ==\x1b\\", 2)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]52;"), 2u) << shell.seen();
}

TEST(UiPty, CopyToClipboardInViVisualCopiesTheRegionInclusively) {
	const scratch_home home{std::string{kRc} + "set -o vi\n"
	                        + "bind -m vi_command '<C-t>' copy_to_clipboard\n"};
	home.write_config("init.lua", "lesh.terminal{ cursor = true }\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("echo hello");
	ASSERT_TRUE(shell.wait_for_uncoloured("echo hello")) << shell.seen();
	shell.type("\x1b");
	ASSERT_TRUE(shell.wait_for("\x1b[1 q")) << shell.seen();
	// `0v e`: `echo` selected, its last letter under the cursor.
	shell.type("0ve\x14");
	// base64('echo')
	ASSERT_TRUE(shell.wait_for("\x1b]52;c;ZWNobw==\x1b\\")) << shell.seen();
}

TEST(UiPty, ATerminalWithNo1004IsNotAskedAgain) {
	const scratch_home home{kRc};
	home.write_config("init.lua", kFocusInit);
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for("\x1b[?u\x1b[c")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	ASSERT_TRUE(shell.wait_for("\x1b[?1004h")) << "unknown until it answers: " << shell.seen();
	shell.type("\x1b[?1004;0$y\x1b[?62;22c");
	shell.type("echo x$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("x2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	shell.type("echo y$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("y2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b[?1004h"), 1u) << shell.seen();
}

TEST(UiPty, TheLastFocusHandlerGoneTurns1004OffAtTheNextPrompt) {
	const scratch_home home{kRc};
	home.write_config("init.lua",
	                  "local h = lesh.on('focus', function() end)\n"
	                  "lesh.builtin('unfocus', function() h:close(); return 0 end)\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("echo x$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("x2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b[?1004h"), 2u) << "on at each prompt: " << shell.seen();
	shell.type("unfocus; echo y$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("y2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	shell.type("echo z$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("z2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b[?1004h"), 2u) << "never again: " << shell.seen();
}

// --- #409: Rex's program status, program resume, progress, notifications ------
//
// The test is the terminal, as above: the host is named by the environment
// (`REX_SERVER` to an absent socket, so nothing ever connects; TERM_PROGRAM
// otherwise) and every byte asserted is read off the pty's master. Nothing
// here reaches a real Rex.

namespace {

[[nodiscard]] std::string base64_of(std::string_view in) {
	std::string out((in.size() + 2) / 3 * 4, '\0');
	lesh::ui::encode_base64(in, out.data());
	return out;
}

[[nodiscard]] std::string decode_base64(std::string_view in) {
	constexpr std::string_view alphabet =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	unsigned value = 0;
	int bits = 0;
	for (const char c : in) {
		const std::size_t at = alphabet.find(c);
		if (at == std::string_view::npos)
			break;
		value = value << 6 | static_cast<unsigned>(at);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out.push_back(static_cast<char>(value >> bits & 0xFF));
		}
	}
	return out;
}

[[nodiscard]] std::string status_of(std::string_view state, std::string_view msg = {}) {
	std::string out = "\x1b]7501;state=" + std::string{state} + ":id=lesh:app=lesh";
	if (!msg.empty())
		out += ":msg=" + base64_of(msg);
	return out + "\x1b\\";
}

constexpr std::string_view kResumeToken = "tok_EN-0123456789abcdefXYZ";

// Every OSC 7577 body on the wire, in order, each with its mac checked
// against the token: a body whose mac is wrong comes back as "BAD MAC".
[[nodiscard]] std::vector<std::string> resume_reports(std::string_view wire) {
	std::vector<std::string> bodies;
	constexpr std::string_view start = "\x1b]7577;";
	for (std::size_t at = wire.find(start); at != std::string_view::npos;
	     at = wire.find(start, at + 1)) {
		const std::size_t from = at + start.size();
		const std::size_t end = wire.find("\x1b\\", from);
		if (end == std::string_view::npos)
			break;
		const std::string_view report = wire.substr(from, end - from);
		const std::size_t mac = report.rfind(":mac=");
		if (mac == std::string_view::npos) {
			bodies.emplace_back("NO MAC");
			continue;
		}
		const std::string_view body = report.substr(0, mac);
		char hex[64];
		lesh::ui::terminal_signals::sha256_hex(body, ":", kResumeToken, hex);
		bodies.emplace_back(report.substr(mac + 5) == std::string_view{hex, 64} ? std::string{body}
		                                                                          : "BAD MAC");
	}
	return bodies;
}

// The value of `key` in a 7577 body, or empty.
[[nodiscard]] std::string resume_field(std::string_view body, std::string_view key) {
	const std::string needle = std::string{key} + "=";
	std::size_t at = 0;
	while (at < body.size()) {
		const std::size_t end = std::min(body.find(':', at), body.size());
		const std::string_view pair = body.substr(at, end - at);
		if (pair.starts_with(needle))
			return std::string{pair.substr(needle.size())};
		at = end + 1;
	}
	return {};
}

[[nodiscard]] std::string absent_rex(const scratch_home& home) {
	return "unix://" + home.path() + "/absent.sock";
}

} // namespace

TEST(UiPtySignals, RexHearsIdleWorkingAndErrorAndClearOnExit) {
	const scratch_home home{kRc};
	const terminal_env_scope env{{{"REX_SERVER", absent_rex(home)}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	ASSERT_TRUE(shell.wait_for(status_of("idle"))) << shell.seen();

	// Working, with the command, in the accept's write before the output; idle
	// again before the next prompt.
	const std::size_t before = shell.seen().size();
	shell.type("echo ran$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_NE(in_order(shell.seen(),
	                   {"\r\n", status_of("working", "echo ran$((1 + 1))"), "ran2", status_of("idle"),
	                    kPrompt},
	                   before),
	          std::string::npos)
		<< shell.seen();

	// A failure is error, with the status; Ctrl-C's 130 is not.
	shell.type("(exit 3)\r");
	ASSERT_TRUE(shell.wait_for(status_of("error", "(exit 3) (exit 3)"))) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	shell.type("(exit 130)\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << shell.seen();
	EXPECT_EQ(shell.count_of(":msg=" + base64_of("(exit 130) (exit 130)")), 0u) << shell.seen();
	EXPECT_EQ(shell.count_of(status_of("idle")), 3u) << shell.seen();

	// A blank line runs nothing and repeats no idle.
	shell.type("\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 5)) << shell.seen();
	EXPECT_EQ(shell.count_of(status_of("idle")), 3u) << shell.seen();

	shell.type("exit\r");
	EXPECT_TRUE(shell.wait_for("\x1b]7501;state=clear:id=lesh\x1b\\")) << shell.seen();
	// Every record is lesh's own, the clear included: never the root record,
	// never every record on the terminal.
	const std::size_t records = shell.count_of("\x1b]7501;");
	EXPECT_GE(records, 6u) << shell.seen();
	EXPECT_EQ(shell.count_of(":id=lesh:app=lesh") + shell.count_of("state=clear:id=lesh\x1b\\"),
	          records)
		<< shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]7501;state=clear\x1b\\"), 0u) << shell.seen();
}

TEST(UiPtySignals, NoProgramStatusOffRexOrWhenTurnedOff) {
	{
		const scratch_home home{kRc};
		const terminal_env_scope env{{{"TERM_PROGRAM", "ghostty"}}};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("false\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
		shell.type("exit\r");
		(void)shell.wait_for("never", 1, std::chrono::milliseconds{300});
		EXPECT_EQ(shell.count_of("]7501;"), 0u) << shell.seen();
	}
	{
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.terminal{ status = false }\n");
		const terminal_env_scope env{{{"REX_SERVER", absent_rex(home)}}};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("false\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
		EXPECT_EQ(shell.count_of("]7501;"), 0u) << shell.seen();
	}
}

TEST(UiPtySignals, NothingForDashCEvenInARexPaneWithAToken) {
	const scratch_home home{kRc};
	int out[2];
	ASSERT_EQ(::pipe(out), 0);
	const pid_t child = ::fork();
	if (child == 0) {
		::dup2(out[1], 1);
		::dup2(out[1], 2);
		::close(out[0]);
		const int null = ::open("/dev/null", O_RDONLY);
		::dup2(null, 0);
		::setenv("HOME", home.path().c_str(), 1);
		::setenv("REX_SERVER", absent_rex(home).c_str(), 1);
		::setenv("TERM_PROGRAM", "ghostty", 1);
		::setenv("OSC7577_TOKEN", std::string{kResumeToken}.c_str(), 1);
		::execl(LESH_BINARY, "lesh", "-c", "echo ok; false; echo done", static_cast<char*>(nullptr));
		::_exit(121);
	}
	::close(out[1]);
	std::string got;
	char chunk[256];
	for (ssize_t n; (n = ::read(out[0], chunk, sizeof chunk)) > 0;)
		got.append(chunk, static_cast<std::size_t>(n));
	::close(out[0]);
	int status = 0;
	::waitpid(child, &status, 0);
	EXPECT_EQ(got, "ok\ndone\n");
}

TEST(UiPtySignals, ResumeIsReportedSignedAtEachPromptAndClearedOnExit) {
	const scratch_home home{kRc};
	const terminal_env_scope env{
		{{"TERM_PROGRAM", "ghostty"}, {"OSC7577_TOKEN", std::string{kResumeToken}}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	ASSERT_TRUE(shell.wait_for("\x1b]7577;")) << shell.seen();
	std::vector<std::string> reports = resume_reports(shell.seen());
	ASSERT_EQ(reports.size(), 1u) << shell.seen();
	const std::string& first = reports[0];
	EXPECT_EQ(resume_field(first, "pid"), std::to_string(shell.child())) << first;
	EXPECT_FALSE(resume_field(first, "time").empty()) << first;
	const std::string program = decode_base64(resume_field(first, "argv"));
	EXPECT_TRUE(program.starts_with("/") && program.ends_with("/lesh")) << program;
	EXPECT_TRUE(decode_base64(resume_field(first, "cwd")).starts_with("/")) << first;
	// The token itself never reaches the wire.
	EXPECT_EQ(shell.count_of(kResumeToken), 0u);

	// After a command, again - with the directory it left.
	shell.type("cd /\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	ASSERT_TRUE(shell.wait_for("\x1b]7577;", 2)) << shell.seen();
	reports = resume_reports(shell.seen());
	ASSERT_EQ(reports.size(), 2u) << shell.seen();
	EXPECT_EQ(resume_field(reports[1], "cwd"), "Lw==") << reports[1];

	// A blank line is no return from a command.
	shell.type("\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]7577;"), 2u) << shell.seen();

	shell.type("exit\r");
	ASSERT_TRUE(shell.wait_for(":clear=1:mac=")) << shell.seen();
	(void)shell.wait_for("never", 1, std::chrono::milliseconds{200});
	reports = resume_reports(shell.seen());
	ASSERT_EQ(reports.size(), 3u) << shell.seen();
	EXPECT_EQ(resume_field(reports[2], "clear"), "1") << reports[2];
	EXPECT_EQ(resume_field(reports[2], "argv"), "") << reports[2];
}

TEST(UiPtySignals, NoResumeWithoutAValidToken) {
	for (const char* token : {static_cast<const char*>(nullptr), "short"}) {
		const scratch_home home{kRc};
		std::vector<std::pair<std::string, std::string>> vars{{"TERM_PROGRAM", "ghostty"}};
		if (token != nullptr)
			vars.emplace_back("OSC7577_TOKEN", token);
		const terminal_env_scope env{std::move(vars)};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("echo x$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
		// Not the digits alone, here and below: they may be in the shell's pid.
		EXPECT_EQ(shell.count_of("]7577;"), 0u) << shell.seen();
	}
}

TEST(UiPtySignals, ProgressIsBusyWhileACommandRunsWhenTurnedOn) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.terminal{ progress = true }\n");
	const terminal_env_scope env{{{"TERM_PROGRAM", "ghostty"}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]9;4;"), 0u) << "nothing at the first prompt: " << shell.seen();
	const std::size_t before = shell.seen().size();
	shell.type("echo ran$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_NE(in_order(shell.seen(), {"\x1b]9;4;3\x1b\\", "ran2", "\x1b]9;4;0\x1b\\", kPrompt}, before),
	          std::string::npos)
		<< shell.seen();
	// A blank line: no bar.
	shell.type("\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]9;4;"), 2u) << shell.seen();
}

TEST(UiPtySignals, NoProgressByDefaultOrOnAHostThatMightReadItAsText) {
	{
		const scratch_home home{kRc};
		const terminal_env_scope env{{{"TERM_PROGRAM", "ghostty"}}};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("echo x$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
		EXPECT_EQ(shell.count_of("\x1b]9;"), 0u) << shell.seen();
	}
	{
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.terminal{ progress = true }\n");
		const terminal_env_scope env{{{"TERM_PROGRAM", "iTerm.app"}}};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("echo x$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
		EXPECT_EQ(shell.count_of("\x1b]9;"), 0u) << shell.seen();
	}
}

namespace {

constexpr std::string_view kSignalsInit =
	"lesh.builtin('note', function(argv)\n"
	"  return lesh.term.notify(argv[2], argv[3]) and 0 or 1\n"
	"end)\n"
	"lesh.builtin('bar', function(argv)\n"
	"  local v = argv[2]\n"
	"  if v == 'on' then v = true elseif v == 'off' then v = nil\n"
	"  elseif tonumber(v) then v = tonumber(v) end\n"
	"  return lesh.term.progress(v, tonumber(argv[3])) and 0 or 1\n"
	"end)\n";

} // namespace

TEST(UiPtySignals, NotifyTakesEachHostsFormAndIsRefusedElsewhere) {
	struct host_case {
		const char* term_program;
		std::string_view expected;
	};
	const host_case cases[] = {
		{"ghostty", "\x1b]777;notify;build;done here\x1b\\"},
		{"WezTerm", "\x1b]777;notify;build;done here\x1b\\"},
		{"iTerm.app", "\x1b]9;build: done here\x1b\\"},
		{"kitty", "\x1b]99;i=1:d=0;build\x1b\\\x1b]99;i=1:p=body;done here\x1b\\"},
	};
	for (const host_case& one : cases) {
		const scratch_home home{kRc};
		home.write_config("init.lua", kSignalsInit);
		// kitty names itself by KITTY_WINDOW_ID, not TERM_PROGRAM.
		const bool kitty = std::string_view{one.term_program} == "kitty";
		const terminal_env_scope env{{{"TERM_PROGRAM", kitty ? "" : one.term_program},
		                              {"KITTY_WINDOW_ID", kitty ? "1" : ""}}};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive()) << one.term_program;
		ASSERT_TRUE(shell.wait_for(kPrompt)) << one.term_program << ": " << shell.seen();
		shell.type("note build 'done here'; echo status=$?\r");
		ASSERT_TRUE(shell.wait_for("status=0")) << one.term_program << ": " << shell.seen();
		const std::size_t at = shell.seen().find(one.expected);
		ASSERT_NE(at, std::string::npos) << one.term_program << ": " << shell.seen();
		EXPECT_LT(at, shell.seen().find("status=0")) << one.term_program;
	}
	const scratch_home home{kRc};
	home.write_config("init.lua", kSignalsInit);
	const terminal_env_scope env{{{"TERM_PROGRAM", "Apple_Terminal"}, {"KITTY_WINDOW_ID", ""}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("note build done; echo status=$?\r");
	ASSERT_TRUE(shell.wait_for("status=1")) << shell.seen();
	EXPECT_EQ(shell.count_of("notify;"), 0u) << shell.seen();
}

// #409 decision 1: `lesh.terminal{ notify = N }`. The test is the terminal: it
// types the focus reports and reads the notification off the master. A
// one-second threshold and `sleep 1.1` keep each case short.

namespace {

// Lets the loop take a typed report before the next keys arrive.
void settle(shell_on_a_pty& shell) {
	(void)shell.wait_for("never", 1, std::chrono::milliseconds{200});
}

} // namespace

TEST(UiPtySignals, NotifyIsOffByDefaultNo1004AndNoBytes) {
	const scratch_home home{kRc};
	const terminal_env_scope env{{{"TERM_PROGRAM", "ghostty"}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("\x1b[O");
	settle(shell);
	shell.type("sleep 1.1; echo x$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("x2", 1, std::chrono::seconds{10})) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b[?1004h"), 0u) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]777;"), 0u) << shell.seen();
}

TEST(UiPtySignals, NotifyOnGhosttyWatchesTheFocusAndNotifiesOnlyWhenAway) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.terminal{ notify = 1 }\n");
	const terminal_env_scope env{{{"TERM_PROGRAM", "ghostty"}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	ASSERT_TRUE(shell.wait_for("\x1b[?1004h")) << "1004 while editing: " << shell.seen();

	// Away as it started: notified, before the next prompt.
	shell.type("\x1b[O");
	settle(shell);
	std::size_t before = shell.seen().size();
	const std::string done = shell.notified("sleep 1.1\r", "\x1b]777;notify;sleep 1.1;finished in ", "s\x1b\\");
	ASSERT_FALSE(done.empty()) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_NE(in_order(shell.seen(), {"\x1b[?1004l", done, kPrompt}, before), std::string::npos)
		<< "1004 off for the command, the notification with the prompt: " << shell.seen();
	ASSERT_TRUE(shell.wait_for("\x1b[?1004h", 2)) << shell.seen();

	// A failure, still away. (A `;` in the title is a comma in this form.)
	ASSERT_NE(shell.notified("(sleep 1.1; exit 3)\r",
	                         "\x1b]777;notify;(sleep 1.1, exit 3);failed (exit 3) after ", "s\x1b\\"), "")
		<< shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();

	// Under the threshold, and a Ctrl-C's 130: nothing.
	shell.type("true\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 4)) << shell.seen();
	shell.type("(sleep 1.1; exit 130)\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 5, std::chrono::seconds{10})) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]777;"), 2u) << shell.seen();

	// Back: nothing.
	shell.type("\x1b[I");
	settle(shell);
	before = shell.seen().size();
	shell.type("sleep 1.1\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 6, std::chrono::seconds{10})) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]777;"), 2u) << shell.seen();
}

TEST(UiPtySignals, NotifyOnKittyLetsTheTerminalDecideAndAsksNoFocus) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.terminal{ notify = 1 }\n");
	const terminal_env_scope env{{{"TERM_PROGRAM", ""}, {"KITTY_WINDOW_ID", "1"}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	ASSERT_NE(shell.notified("sleep 1.1\r",
	                         "\x1b]99;i=1:d=0:o=unfocused;sleep 1.1\x1b\\"
	                         "\x1b]99;i=1:p=body;finished in ", "s\x1b\\"), "")
		<< shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b[?1004h"), 0u) << shell.seen();
}

TEST(UiPtySignals, NotifyOnAHostWithNoNotificationAsksNoFocus) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.terminal{ notify = 1 }\n");
	const terminal_env_scope env{{{"TERM_PROGRAM", "Apple_Terminal"}, {"KITTY_WINDOW_ID", ""}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("\x1b[O");
	settle(shell);
	shell.type("sleep 1.1\r");
	ASSERT_TRUE(shell.wait_for(kPrompt, 2, std::chrono::seconds{10})) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b[?1004h"), 0u) << shell.seen();
	EXPECT_EQ(shell.count_of("notify;"), 0u) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]9;"), 0u) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]99;"), 0u) << shell.seen();
}

TEST(UiPtySignals, LuaProgressWritesNineFourOnGhosttyAndRaisesOnNonsense) {
	const scratch_home home{kRc};
	home.write_config("init.lua", kSignalsInit);
	const terminal_env_scope env{{{"TERM_PROGRAM", "ghostty"}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("bar 42; bar on; bar error 7; bar paused; bar off; echo status=$?\r");
	ASSERT_TRUE(shell.wait_for("status=0")) << shell.seen();
	EXPECT_NE(in_order(shell.seen(), {"\x1b]9;4;1;42\x1b\\", "\x1b]9;4;3\x1b\\", "\x1b]9;4;2;7\x1b\\",
	                                  "\x1b]9;4;4\x1b\\", "\x1b]9;4;0\x1b\\", "status=0"}),
	          std::string::npos)
		<< shell.seen();
	shell.type("bar 101; echo status=$?\r");
	ASSERT_TRUE(shell.wait_for("status=1")) << shell.seen();
	EXPECT_NE(shell.seen().find("percent must be 0..100"), std::string::npos) << shell.seen();
}

TEST(UiPtySignals, ATerminalThatReportsSchemesKeepsTheThemeInStep) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for("\x1b[?u\x1b[c")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b[?2031h"), 0u) << "unknown until it answers: " << shell.seen();
	// The terminal says it has mode 2031 (reset, settable), then DA1.
	shell.type("\x1b[?2031;2$y\x1b[?62;22c");
	ASSERT_TRUE(shell.wait_for("\x1b[?2031h"))
		<< "no handler, but the theme reads the terminal: " << shell.seen();
	const std::size_t queries = shell.count_of("\x1b]11;?");
	shell.type("\x1b[?997;2n");
	ASSERT_TRUE(shell.wait_for("\x1b]11;?", queries + 1)) << "asked again: " << shell.seen();
	// Answered: a light background, then the DA1 that closes the window. A
	// switch to the same scheme asks nothing.
	shell.type("\x1b]11;rgb:ffff/ffff/ffff\a\x1b[?62;22c");
	shell.type("\x1b[?997;2n");
	shell.type("echo x$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("x2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]11;?"), queries + 1) << shell.seen();
	EXPECT_EQ(shell.seen().find("997;"), std::string::npos) << "a report was echoed: " << shell.seen();
	EXPECT_EQ(shell.count_of("rgb:ffff"), 0u) << "an answer was echoed: " << shell.seen();
}

// --- OSC 8 hyperlinks and the protocol layer's off switch (#410) -------------

namespace {

constexpr std::string_view kReadEntry = "\x1b[?2004h";

// `cd $HOME`, then the popup over `cat al`, from the `entries`-th prompt.
// False when no popup came.
[[nodiscard]] bool open_a_path_popup(shell_on_a_pty& shell, std::size_t entries) {
	if (!shell.wait_for(kPrompt) || !shell.wait_for(kReadEntry, entries))
		return false;
	shell.type("cd \"$HOME\"\r");
	if (!shell.wait_for(kReadEntry, entries + 1))
		return false;
	shell.type("cat al\t");
	// The names alone: a linked label has its link between the kind and it.
	return shell.wait_for_uncoloured("album.txt") && shell.wait_for_uncoloured("alpha.txt");
}

// Ctrl-U closes the popup, and `cat al` runs.
[[nodiscard]] bool run_past_the_popup(shell_on_a_pty& shell, std::size_t entries) {
	shell.type("\x15" "cat al\r");
	return shell.wait_for("No such file") && shell.wait_for(kReadEntry, entries);
}

void two_files(const scratch_home& home) {
	std::ofstream{home.path() + "/album.txt"} << "a\n";
	std::ofstream{home.path() + "/alpha.txt"} << "b\n";
}

} // namespace

TEST(UiPtyCompletion, ThePopupLinksItsPathsOnATerminalThatReadsLinks) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.complete{ menu = 'popup' }\n");
	two_files(home);
	const terminal_env_scope env{{{"TERM_PROGRAM", "ghostty"}}};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(open_a_path_popup(shell, 1)) << shell.seen();
	const std::string open = "\x1b]8;;file://" + url_path(this_host()) + url_path(home.path());
	ASSERT_TRUE(shell.wait_for(open + "/alpha.txt\x1b\\")) << shell.seen();
	const std::string wire = shell.seen();
	const std::size_t album = wire.find(open + "/album.txt\x1b\\");
	ASSERT_NE(album, std::string::npos) << wire;
	// The label inside it, closed before anything else is drawn: the link's
	// cells and no more.
	const std::size_t close = wire.find("\x1b]8;;\x1b\\", album + 1);
	ASSERT_NE(close, std::string::npos) << wire;
	const std::string inside = wire.substr(album, close - album);
	EXPECT_EQ(std::count(inside.begin(), inside.end(), ' '), 0) << ::testing::PrintToString(inside);
	EXPECT_NE(inside.find("bum.txt"), std::string::npos) << ::testing::PrintToString(inside);
	// Every one opened is closed.
	EXPECT_EQ(shell.count_of("\x1b]8;;file://"), shell.count_of("\x1b]8;;\x1b\\")) << wire;
	// The popup gone, nothing is linked any more: the line is not.
	ASSERT_TRUE(run_past_the_popup(shell, 3)) << shell.seen();
	const std::size_t links = shell.count_of("\x1b]8;;file://");
	shell.type("echo done$((1 + 1))\r");
	ASSERT_TRUE(shell.wait_for("done2")) << shell.seen();
	ASSERT_TRUE(shell.wait_for(kReadEntry, 4)) << shell.seen();
	EXPECT_EQ(shell.count_of("\x1b]8;;file://"), links) << shell.seen();
}

TEST(UiPtyCompletion, NoLinkOnAnUnknownTerminalOrWithTheProtocolsOff) {
	struct one_case {
		const char* program;
		const char* init;
	};
	for (const one_case c : {one_case{"vt100-ish", "lesh.complete{ menu = 'popup' }\n"},
	                         one_case{"ghostty", "lesh.complete{ menu = 'popup' }\n"
	                                             "lesh.terminal{ protocols = false }\n"}}) {
		const scratch_home home{kRc};
		home.write_config("init.lua", c.init);
		two_files(home);
		const terminal_env_scope env{{{"TERM_PROGRAM", c.program}}};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(open_a_path_popup(shell, 1)) << c.program << ": " << shell.seen();
		ASSERT_TRUE(run_past_the_popup(shell, 3)) << c.program << ": " << shell.seen();
		EXPECT_EQ(shell.count_of("\x1b]8;"), 0u) << c.program << ": " << shell.seen();
	}
}

namespace {

// What the layer writes and nothing else does: the probe's own questions,
// the modes it sets and the two OSCs.
constexpr std::string_view kLayerBytes[] = {
	"\x1b[>0q", "\x1b[>c", "$p", "\x1b[?2026h", "\x1b[?2027h", "\x1b[?1004h", "\x1b[?1006h",
	"\x1b[?2031h", "\x1b]52;", "\x1b]8;",
};

} // namespace

TEST(UiPty, TheProtocolsSwitchOffWritesNoneOfTheLayersBytes) {
	for (const bool on : {true, false}) {
		const scratch_home home{kRc};
		two_files(home);
		home.write_config("init.lua",
		                  std::string{on ? "" : "lesh.terminal{ protocols = false }\n"}
		                      + "lesh.complete{ menu = 'popup' }\n"
		                        "lesh.builtin('copy', function(argv)\n"
		                        "  local ok, why = lesh.term.clipboard(argv[2])\n"
		                        "  if not ok then lesh.var.WHY = why end\n"
		                        "  return ok and 0 or 1\n"
		                        "end)\n"
		                      + std::string{kFocusInit});
		const terminal_env_scope env{{{"TERM_PROGRAM", "ghostty"}}};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kKittyQuery) && shell.wait_for(kPrompt)) << shell.seen();
		// Ghostty's whole answer, 2027 settable: what it volunteers is not
		// believed with the layer off.
		shell.type(answers_with_2027('2'));
		ASSERT_TRUE(shell.wait_for(kKittyPush)) << on << ": " << shell.seen();
		if (on)
			ASSERT_TRUE(shell.wait_for("\x1b[?2027h")) << shell.seen();
		shell.type("copy hi; echo status=$? \"why=$WHY\"\r");
		ASSERT_TRUE(shell.wait_for(on ? "status=0 why=" : "status=1 why=turned off"))
			<< on << ": " << shell.seen();
		ASSERT_TRUE(open_a_path_popup(shell, 2)) << on << ": " << shell.seen();
		ASSERT_TRUE(run_past_the_popup(shell, 4)) << on << ": " << shell.seen();
		shell.type("exit\r");
		ASSERT_TRUE(shell.reap().has_value()) << shell.seen();
		const std::string& wire = shell.seen();
		if (on) {
			// Not a vacuous pass: the same session with the layer on writes them.
			for (const std::string_view bytes :
			     {std::string_view{"\x1b[>0q"}, std::string_view{"\x1b[?2026h"},
			      std::string_view{"\x1b[?2027h"}, std::string_view{"\x1b[?1004h"},
			      std::string_view{"\x1b]52;"}, std::string_view{"\x1b]8;"}})
				EXPECT_NE(wire.find(bytes), std::string::npos) << ::testing::PrintToString(bytes);
			continue;
		}
		for (const std::string_view bytes : kLayerBytes)
			EXPECT_EQ(wire.find(bytes), std::string::npos)
				<< ::testing::PrintToString(bytes) << " in " << ::testing::PrintToString(wire);
		// What a shell before the layer wrote is still there: the kitty
		// question and push, bracketed paste.
		EXPECT_EQ(shell.count_of(kKittyQuery), 1u) << wire;
		EXPECT_NE(wire.find(kReadEntry), std::string::npos) << wire;
	}
}

// ---------------------------------------------------------------------------
// #453: the completion popup that opens by itself. Each wait is for a fact on
// the model screen, except the ones for NOTHING happening, which are given
// several times the pause.
// ---------------------------------------------------------------------------

namespace {

constexpr std::chrono::milliseconds kNoPopupWait{600};

// A shell with `lesh.complete{ auto = true }`, in a home with `album.txt` and
// `alpha.txt`, and the screen it is on. Answers the frame's row when asked, as
// a terminal does.
class auto_popup_shell {
public:
	explicit auto_popup_shell(std::string_view init, const char* execution = nullptr,
	                          std::uint16_t columns = 80, std::uint16_t rows = 24)
		: home{kRc}, shell{(home.write_config("init.lua", init), with_al_files(home), home),
		                   "xterm-256color", execution, columns, rows},
		  _columns(columns), _rows(rows) {
		EXPECT_TRUE(until([](const replayed_screen& s) { return s.row_holding(kPrompt) >= 0; }));
		run("cd \"$HOME\"; clear");
	}

	[[nodiscard]] replayed_screen screen() const {
		// `clear` homes and erases, which the model does not read: what is on the
		// screen is what came after it.
		std::string_view wire = shell.seen();
		if (const std::size_t at = wire.rfind("\x1b[2J"); at != std::string_view::npos)
			wire.remove_prefix(at + 4);
		return replayed_screen{wire, _columns, _rows};
	}
	template <typename Holds>
	[[nodiscard]] bool until(Holds holds, std::chrono::milliseconds budget = std::chrono::seconds{10}) {
		const auto deadline = std::chrono::steady_clock::now() + budget;
		for (;;) {
			shell.drain_for(std::chrono::milliseconds{10});
			const replayed_screen now = screen();
			if (const std::size_t asked = shell.count_of(kPositionQuery); asked > _answered) {
				_answered = asked;
				shell.type("\x1b[?" + std::to_string(now.cursor_row() + 1) + ";1R");
			}
			if (holds(now))
				return true;
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
		}
	}
	// The popup's rows: a kind letter before each name.
	[[nodiscard]] static int popup_rows(const replayed_screen& s, std::uint16_t rows) {
		int found = 0;
		for (std::uint16_t at = 0; at < rows; ++at)
			for (const std::string_view name : {"f album.txt", "f alpha.txt"})
				found += s.row(at).find(name) != std::string::npos ? 1 : 0;
		return found;
	}
	[[nodiscard]] bool popup(int with) {
		return until([&](const replayed_screen& s) { return popup_rows(s, _rows) == with; });
	}
	[[nodiscard]] bool never_a_popup() {
		return !until([&](const replayed_screen& s) { return popup_rows(s, _rows) != 0; }, kNoPopupWait);
	}
	[[nodiscard]] bool line(std::string_view text) {
		const std::string whole = std::string{kPrompt} + std::string{text};
		return until([&](const replayed_screen& s) { return s.row(s.cursor_row()) == whole; });
	}
	// One more read entry than before: the command is over and the prompt is up.
	void run(std::string_view text) {
		const std::size_t entries = shell.count_of(kEntry);
		shell.type(std::string{text} + "\r");
		EXPECT_TRUE(until([&](const replayed_screen&) { return shell.count_of(kEntry) > entries; }))
			<< text << ": " << screen().dump();
	}
	[[nodiscard]] std::string dump() const { return screen().dump(); }

	static constexpr std::string_view kEntry = "\x1b[?2004h";
	static constexpr const char* kAuto = "lesh.complete{ auto = true }\n";
	scratch_home home;
	shell_on_a_pty shell;

private:
	std::uint16_t _columns;
	std::uint16_t _rows;
	std::size_t _answered = 0;
};

} // namespace

TEST(UiPtyAutoPopup, ItOpensWhileTypingAndEnterRunsTheLineAsTyped) {
	for (const char* execution : kExecutionModes) {
		auto_popup_shell t{auto_popup_shell::kAuto, execution};
		t.shell.type("cat al");
		ASSERT_TRUE(t.popup(2)) << mode_name(execution) << ": " << t.dump();
		t.run("");
		EXPECT_TRUE(t.shell.wait_for("al: No such file")) << mode_name(execution) << ": " << t.dump();
		EXPECT_EQ(t.shell.seen().find("content-of"), std::string::npos) << mode_name(execution);
		// The rows it covered went back before the command wrote there.
		EXPECT_TRUE(t.popup(0)) << mode_name(execution) << ": " << t.dump();
	}
}

TEST(UiPtyAutoPopup, WithEveryMenuTabMovesIntoTheOneThatIsOpen) {
	for (const std::string_view menu : {"select", "below", "cycle", "list", "popup"}) {
		auto_popup_shell t{"lesh.complete{ auto = true, menu = '" + std::string{menu} + "' }\n"};
		t.shell.type("cat al");
		ASSERT_TRUE(t.popup(2)) << menu << ": " << t.dump();
		t.shell.type("\t\t");
		// Nothing else opened: the popup's two rows are all there is of either name.
		EXPECT_FALSE(t.until([](const replayed_screen& s) {
			int names = 0;
			for (std::uint16_t at = 0; at < 24; ++at)
				names += s.row(at).find("al") != std::string::npos ? 1 : 0;
			return names != 3;   // the line and the two rows
		}, kNoPopupWait)) << menu << ": " << t.dump();
		t.shell.type("\r");
		EXPECT_TRUE(t.line("cat alpha.txt")) << menu << ": " << t.dump();
		t.run("");
		EXPECT_TRUE(t.shell.wait_for("content-of-alpha")) << menu << ": " << t.dump();
	}
}

TEST(UiPtyAutoPopup, UpIsHistoryUntilThePopupIsEntered) {
	auto_popup_shell t{auto_popup_shell::kAuto};
	t.run("cat album.txt");
	t.run("clear");
	t.shell.type("cat al");
	ASSERT_TRUE(t.popup(2)) << t.dump();
	t.shell.type("\x1b[A");
	EXPECT_TRUE(t.line("cat album.txt")) << t.dump();
	EXPECT_TRUE(t.popup(0)) << t.dump();
	t.shell.type("\x05\x15");
	t.shell.type("cat al");
	ASSERT_TRUE(t.popup(2)) << t.dump();
	t.shell.type("\x1b[B\x1b[A\r");   // in, around to the last row, take it
	EXPECT_TRUE(t.line("cat alpha.txt")) << t.dump();
}

// Ctrl-E ends the list and takes the suggestion, but not one the popup lies on:
// then the first Ctrl-E only closes it, and the second takes what is now to see.
// Behind a name the next Tab swaps no suggestion is drawn, so it is the same there.
TEST(UiPtyAutoPopup, CtrlETakesTheSuggestionOnlyWhenTheListLeftItOnTheScreen) {
	struct look {
		const char* init;
		const char* opens;
		bool hides;
	};
	constexpr const char* kPopup = "lesh.complete{ menu = 'popup' }\n";
	for (const look& one : std::initializer_list<look>{{"", "\t", true},
	                                                   {kPopup, "\t", true},
	                                                   {auto_popup_shell::kAuto, "", true},
	                                                   {auto_popup_shell::kAuto, "\t", true}}) {
		for (const std::uint16_t columns : {std::uint16_t{80}, std::uint16_t{30}}) {
			auto_popup_shell t{one.init, nullptr, columns};
			t.run("cat album.txt alpha.txt other.txt");
			t.run("clear");
			const std::string tail = columns == 80 ? "cat album.txt alpha.txt other.txt" : "txt other.txt";
			const bool written = !std::string_view{one.opens}.empty();
			const bool hides = one.hides && (written || columns == 30);
			// The row the suggestion ends on, and the names' rows are gone.
			const auto plain = [&](std::string_view after) {
				return t.until([&](const replayed_screen& s) {
					const int row = columns == 80 ? 0 : 1;
					const std::string text = s.row(static_cast<std::uint16_t>(row));
					return text.ends_with(tail + std::string{after})
					       && s.row(static_cast<std::uint16_t>(row + 1)).empty();
				});
			};
			t.shell.type("cat al");
			if (std::string_view{one.opens}.empty())
				ASSERT_TRUE(t.popup(2)) << t.dump();
			else {
				if (one.init == auto_popup_shell::kAuto)
					ASSERT_TRUE(t.popup(2)) << t.dump();
				else
					ASSERT_TRUE(plain("")) << t.dump();
				t.shell.type(one.opens);
				ASSERT_TRUE(t.until([&](const replayed_screen& s) {
					return s.row(0) == "lesh-test>cat album.txt" && !s.row(1).empty();
				})) << t.dump();
				t.shell.drain_for(std::chrono::milliseconds{50});
			}
			t.shell.type("\x05");
			ASSERT_TRUE(plain("")) << one.init << one.opens << columns << t.dump();
			const replayed_screen now = t.screen();
			const auto at_the_end = [&](const replayed_screen& s) {
				return s.row(s.cursor_row()).size() == s.cursor_column() && s.row(s.cursor_row()).ends_with("other.txt");
			};
			if (hides) {
				EXPECT_FALSE(at_the_end(now)) << "it took what nobody could read: " << now.dump();
				t.shell.type("\x05");
			}
			EXPECT_TRUE(t.until(at_the_end)) << one.init << one.opens << columns << t.dump();
		}
	}
}

TEST(UiPtyAutoPopup, EscapeClosesItUntilTheNextWord) {
	auto_popup_shell t{auto_popup_shell::kAuto};
	t.shell.type("cat al");
	ASSERT_TRUE(t.popup(2)) << t.dump();
	t.shell.type("\x1b");
	ASSERT_TRUE(t.popup(0)) << t.dump();
	t.shell.type("p");
	EXPECT_TRUE(t.never_a_popup()) << t.dump();
	t.shell.type(" al");
	EXPECT_TRUE(t.popup(2)) << t.dump();
}

TEST(UiPtyAutoPopup, ALineTypedFastRunsWithNoPopupInTheWay) {
	auto_popup_shell t{auto_popup_shell::kAuto};
	t.run("cat alpha.txt");
	EXPECT_TRUE(t.shell.wait_for("content-of-alpha")) << t.dump();
	EXPECT_EQ(t.shell.uncoloured().find("f alpha.txt"), std::string::npos) << t.dump();
}

TEST(UiPtyAutoPopup, ASlowLuaProviderHoldsNoKeyBackAndTabStillAsksIt) {
	auto_popup_shell t{R"(
lesh.complete{ auto = true }
lesh.complete.provider('echo', function()
	local stop = os.clock() + 0.3
	while os.clock() < stop do end
	return { 'album.txt', 'alpha.txt' }
end)
)"};
	t.shell.type("echo al");
	EXPECT_TRUE(t.never_a_popup()) << t.dump();
	t.shell.type("p");
	EXPECT_TRUE(t.line("echo alp")) << t.dump();
	t.shell.type("\t");
	EXPECT_TRUE(t.line("echo alpha.txt")) << t.dump();
}

// THE ORDER, FORCED (owner, 2026-12-23): the provider holds the shell on a fifo,
// so the keys are typed after the popup was asked for and before it is drawn,
// however loaded the machine is. They are the line's.
TEST(UiPtyAutoPopup, KeysTypedWhileAProviderIsHeldAreTheLines) {
	for (const std::string_view keys : {"\r", "\x1b[B\r"}) {
		auto_popup_shell t{R"(
lesh.complete{ auto = true }
lesh.complete.provider('echo', function()
	local out = io.open(os.getenv('HOME') .. '/asked', 'w')
	out:close()
	local gate = io.open(os.getenv('HOME') .. '/gate')
	gate:read('*a')
	gate:close()
	return { 'album.txt', 'alpha.txt' }
end)
)"};
		const std::string gate = t.home.path() + "/gate";
		ASSERT_EQ(::mkfifo(gate.c_str(), 0600), 0);
		t.shell.type("echo al");
		ASSERT_TRUE(t.until([&](const replayed_screen&) {
			return ::access((t.home.path() + "/asked").c_str(), F_OK) == 0;
		})) << t.dump();
		t.shell.type(keys);
		const int fd = ::open(gate.c_str(), O_WRONLY);   // waits for the reader
		ASSERT_GE(fd, 0);
		::close(fd);
		EXPECT_TRUE(t.until([](const replayed_screen& s) { return s.row_holding("al") == 0 && s.row(1) == "al"; }))
			<< t.dump();
		EXPECT_EQ(t.shell.uncoloured().find("echo album"), std::string::npos) << t.dump();
	}
}

TEST(UiPtyAutoPopup, APasteOpensNothing) {
	auto_popup_shell t{auto_popup_shell::kAuto};
	t.shell.type("\x1b[200~cat al\x1b[201~");
	EXPECT_TRUE(t.line("cat al")) << t.dump();
	EXPECT_TRUE(t.never_a_popup()) << t.dump();
	t.shell.type("b");
	EXPECT_TRUE(t.popup(1)) << t.dump();
}

TEST(UiPtyAutoPopup, AResizeKeepsOnePopupAndOnePrompt) {
	auto_popup_shell t{auto_popup_shell::kAuto};
	t.shell.type("cat al");
	ASSERT_TRUE(t.popup(2)) << t.dump();
	const std::size_t erases = t.shell.count_of("\x1b[J");
	t.shell.resize(60);
	ASSERT_TRUE(t.until([&](const replayed_screen&) { return t.shell.count_of("\x1b[J") > erases; }))
		<< t.dump();
	EXPECT_TRUE(t.popup(2)) << t.dump();
	int prompts = 0;
	for (std::uint16_t at = 0; at < 24; ++at)
		prompts += t.screen().row(at).find(kPrompt) != std::string::npos ? 1 : 0;
	EXPECT_EQ(prompts, 1) << t.dump();
	t.shell.type("\t\r");
	EXPECT_TRUE(t.line("cat album.txt")) << t.dump();
}

TEST(UiPtyAutoPopup, TheKeyFromTheDocsTurnsItOnAndOff) {
	auto_popup_shell t{
		"lesh.keymap.set(\"emacs\", \"alt+p\", function()\n"
		"  lesh.complete.auto = not lesh.complete.auto\n"
		"end)\n"};
	t.shell.type("cat a");
	EXPECT_TRUE(t.never_a_popup()) << t.dump();
	EXPECT_EQ(t.shell.count_of(kPositionQuery), 0u) << "off, and the terminal was asked";
	t.shell.type("\x1bp");
	t.shell.type("l");
	ASSERT_TRUE(t.popup(2)) << t.dump();
	t.shell.type("\x1bp");
	EXPECT_TRUE(t.popup(0)) << t.dump();
	t.shell.type("b");
	EXPECT_TRUE(t.never_a_popup()) << t.dump();
	EXPECT_TRUE(t.line("cat alb")) << t.dump();
}

// #457: one Tab opens the popup and writes its first name. The keys after it come as fast as they like.
TEST(UiPtyAutoPopup, OneTabFillsInAndOpensThePopup) {
	const auto names_up = [](const replayed_screen& s) {
		return s.row_holding("f leshper.txt") >= 0 && s.row_holding("f leshnici.txt") >= 0;
	};
	for (const char* init : {"lesh.complete{ auto = true }\n", "lesh.complete{ menu = 'popup' }\n"}) {
		auto_popup_shell t{init};
		t.run("echo in-leshper > leshper.txt; echo in-leshnici > leshnici.txt; clear");
		t.shell.type("cat le\t");
		ASSERT_TRUE(t.line("cat leshnici.txt")) << init << t.dump();
		ASSERT_TRUE(t.until(names_up)) << init << t.dump();
		t.shell.type("\r");   // keeps the name and closes the list
		ASSERT_TRUE(t.until([&](const replayed_screen& s) { return !names_up(s); })) << init << t.dump();
		ASSERT_TRUE(t.line("cat leshnici.txt")) << init << t.dump();
		t.run("");
		EXPECT_TRUE(t.shell.wait_for("in-leshnici")) << init << t.dump();
		// Closed for the word by Escape, and Tab all the same. Another command, so
		// that no suggestion draws the letters Backspace takes.
		t.run("clear");
		t.shell.type("wc lesh");
		if (std::string_view{init}.find("auto") != std::string_view::npos) {
			ASSERT_TRUE(t.until(names_up)) << init << t.dump();
			t.shell.type("\x1b");
			ASSERT_TRUE(t.until([&](const replayed_screen& s) { return !names_up(s); })) << t.dump();
		}
		t.shell.type("\x7f");
		ASSERT_TRUE(t.line("wc les")) << init << t.dump();
		t.shell.type("\t");
		ASSERT_TRUE(t.until(names_up)) << init << t.dump();
		t.shell.type("\r");
		EXPECT_TRUE(t.line("wc leshnici.txt")) << init << t.dump();
		t.shell.type("\x05\x15");
		// All in one write: the same, however the machine slices it.
		t.shell.type("wc le\t\t\r");
		EXPECT_TRUE(t.line("wc leshper.txt")) << init << t.dump();
	}
	// zsh's two steps, where the popup is not what Tab opens.
	auto_popup_shell t{""};
	t.run("echo > leshper.txt; echo > leshnici.txt; clear");
	t.shell.type("cat le\t");
	ASSERT_TRUE(t.line("cat lesh")) << t.dump();
	EXPECT_FALSE(t.until([](const replayed_screen& s) { return s.row_holding("leshper") >= 0; },
	                     kNoPopupWait)) << t.dump();
	t.shell.type("\t");
	EXPECT_TRUE(t.until([](const replayed_screen& s) { return s.row_holding("leshper.txt") >= 0; }))
		<< t.dump();
}

// The name the list is on stands in the line, and every key does with it what it
// does in zsh's menu and in fish.
TEST(UiPtyAutoPopup, TheNameTheListIsOnStandsInTheLine) {
	const auto grey = [](const replayed_screen& s) { return s.row_holding("GREY") >= 0; };
	for (const char* execution : kExecutionModes)
		for (const char* init : {"lesh.complete{ auto = true }\n", "lesh.complete{ menu = 'popup' }\n"}) {
			SCOPED_TRACE(std::string{mode_name(execution)} + init);
			auto_popup_shell t{init, execution};
			t.run("mkdir dir; : > dir/inner; : > dir/outer; : > 'al pine.txt'; clear");
			t.run("echo album.txt GREY-ONE");
			t.run("clear");
			const bool automatic = std::string_view{init}.find("auto") != std::string_view::npos;
			const auto typed = [&](std::string_view what) {
				t.shell.type(what);
				if (automatic)
					ASSERT_TRUE(t.popup(2)) << t.dump();
				else
					ASSERT_TRUE(t.until([&](const replayed_screen& s) {
						return s.row(s.cursor_row()).starts_with(std::string{kPrompt} + std::string{what});
					})) << t.dump();
			};
			typed("echo al");
			t.shell.type("\t");
			EXPECT_TRUE(t.line("echo al\\ pine.txt")) << t.dump();
			EXPECT_TRUE(t.popup(2)) << t.dump();
			t.shell.type("\t");
			EXPECT_TRUE(t.line("echo album.txt")) << "with nothing offered behind it: " << t.dump();
			EXPECT_FALSE(t.until(grey, std::chrono::milliseconds{150})) << t.dump();
			t.shell.type("\t");
			EXPECT_TRUE(t.line("echo alpha.txt")) << t.dump();
			t.shell.type("\x1b[Z");
			EXPECT_TRUE(t.line("echo album.txt")) << t.dump();
			// Enter keeps the name and closes the list, and the suggestion is back.
			t.shell.type("\r");
			EXPECT_TRUE(t.line("echo album.txt GREY-ONE")) << t.dump();
			EXPECT_TRUE(t.popup(0)) << t.dump();
			// One undo takes back the whole of it.
			t.shell.type("\x1f");
			ASSERT_TRUE(t.until([](const replayed_screen& s) {
				return s.cursor_column() == kPrompt.size() + 7;
			})) << t.dump();
			t.shell.type("\x05\x15");
			// Escape gives back what was typed.
			typed("cat al");
			t.shell.type("\t\t");
			ASSERT_TRUE(t.line("cat album.txt")) << t.dump();
			t.shell.type("\x1b");
			EXPECT_TRUE(t.line("cat al")) << t.dump();
			EXPECT_TRUE(t.popup(0)) << t.dump();
			t.shell.type("\x15");
			// The slash of a folder is there once, and what it holds is listed.
			t.shell.type("ls di\t/");
			ASSERT_TRUE(t.line("ls dir/")) << t.dump();
			EXPECT_TRUE(t.until([](const replayed_screen& s) { return s.row_holding("inner") > 0; })) << t.dump();
			t.shell.type("\t");
			EXPECT_TRUE(t.line("ls dir/inner")) << t.dump();
		}
}

// The names of a bash function and of a Lua provider go into the line the same
// way, and neither is asked again for a swap; vi's insert mode and a line of
// two rows are the same too.
TEST(UiPtyAutoPopup, TheNamesOfACompleterAreSwappedWithoutAskingItAgain) {
	for (const char* execution : kExecutionModes)
		for (const char* keymap : {"-e", "-v"}) {
			SCOPED_TRACE(std::string{mode_name(execution)} + keymap);
			auto_popup_shell t{"lesh.complete{ menu = 'popup' }\n"
			                   "local asked = 0\n"
			                   "lesh.complete.provider('lu', function() asked = asked + 1\n"
			                   "  return { 'red' .. asked, 'row' .. asked, 'rum' .. asked } end)\n",
			                   execution};
			t.run("emulate bash");
			t.run("f() { let N+=1; COMPREPLY=(red$N row$N rum$N); }; complete -F f ba");
			t.run(std::string{keymap} == "-v" ? "set -o vi" : "set -o emacs");
			t.run("clear");
			for (const std::string_view command : {"ba", "lu"}) {
				t.shell.type("echo 'one\r'; " + std::string{command} + " r\t");
				ASSERT_TRUE(t.until([&](const replayed_screen& s) {
					return s.row(s.cursor_row()).ends_with(std::string{command} + " red1");
				})) << t.dump();
				t.shell.type("\t\t\x1b[Z");
				EXPECT_TRUE(t.until([&](const replayed_screen& s) {
					return s.row(s.cursor_row()).ends_with(std::string{command} + " row1");
				})) << t.dump();
				t.run("\x03");
				t.run("clear");
			}
		}
}

// #457: the popup stands still while the word is typed - the same column and the
// same width with the longest row gone - and Backspace over a closed one opens
// nothing.
TEST(UiPtyAutoPopup, ItStandsStillWhileItsListFollowsTheWord) {
	auto_popup_shell t{auto_popup_shell::kAuto};
	t.run("echo x > alongest-of-the-names.txt; clear");
	t.shell.type("cat al");
	const auto row_and_edges = [&] {
		const replayed_screen s = t.screen();
		for (std::uint16_t at = 0; at < 24; ++at)
			if (const std::size_t left = s.row(at).find("f alpha.txt"); left != std::string::npos)
				return std::pair{left, s.row(at).size()};
		return std::pair{std::string::npos, std::size_t{0}};
	};
	ASSERT_TRUE(t.until([](const replayed_screen& s) {
		return s.row_holding("f alongest") >= 0 && s.row_holding("f alpha.txt") >= 0;
	})) << t.dump();
	const auto opened = row_and_edges();
	t.shell.type("p");
	ASSERT_TRUE(t.until([](const replayed_screen& s) { return s.row_holding("f alongest") < 0; })) << t.dump();
	EXPECT_EQ(row_and_edges(), opened) << t.dump();
	EXPECT_TRUE(t.popup(1)) << t.dump();
	t.shell.type("\x1b");
	ASSERT_TRUE(t.popup(0)) << t.dump();
	t.shell.type("\x7f");
	EXPECT_TRUE(t.line("cat al")) << t.dump();
	EXPECT_TRUE(t.never_a_popup()) << t.dump();
}

TEST(UiPtyAutoPopup, AtTheBottomThePromptMovesUpOnceAndNeverBack) {
	auto_popup_shell t{auto_popup_shell::kAuto, nullptr, 80, 10};
	t.run("clear; for i in 1 2 3 4 5 6 7 8 9 10 11 12; do echo row$i; done");
	const auto prompt_row = [&] { return static_cast<int>(t.screen().cursor_row()); };
	ASSERT_EQ(prompt_row(), 9) << t.dump();
	t.shell.type("cat al");
	ASSERT_TRUE(t.popup(2)) << t.dump();
	const int settled = prompt_row();
	EXPECT_LT(settled, 9);
	for (int round = 0; round < 3; ++round) {
		t.shell.type("p");
		ASSERT_TRUE(t.popup(1)) << t.dump();
		EXPECT_EQ(prompt_row(), settled) << t.dump();
		t.shell.type("q");
		ASSERT_TRUE(t.popup(0)) << t.dump();
		EXPECT_EQ(prompt_row(), settled) << t.dump();
		t.shell.type("\x7f\x7f");
		ASSERT_TRUE(t.popup(2)) << t.dump();
		EXPECT_EQ(prompt_row(), settled) << t.dump();
	}
	EXPECT_GE(t.screen().row_holding("row12"), 0) << t.dump();
}

// ---------------------------------------------------------------------------
// #462: what an accepted line leaves on the screen. The text and its Enter go to
// the terminal in ONE write, so the shell reads them together and no frame and
// no slice of the highlighter's comes between them. The highlighter caught half
// way is `UiReactorFiber.AnAcceptedLineIsNotLeftToAHeldBackHighlighter`.
// ---------------------------------------------------------------------------

TEST(UiPty, AnAcceptedLineIsWholeAndColouredHoweverFastItWasTyped) {
	const scratch_home home{"PS1='lesh-test>'\nalias ll=echo\nff() { :; }\n"};
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 120, 60};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();

	// Every row the lines so far have left, the next prompt under them.
	std::vector<std::string> expected;
	const auto leaves = [&](std::string_view keys, std::initializer_list<const char*> rows) {
		shell.type(keys);
		expected.insert(expected.end(), rows.begin(), rows.end());
		std::string seen;
		const bool settled = screen_reaches(shell, 120, 60, [&](const replayed_screen& screen) {
			seen.clear();
			for (std::uint16_t at = 0; at < screen.cursor_row(); ++at)
				seen += screen.painted_row(at) + "\n";
			std::string all;
			for (const std::string& row : expected)
				all += row + "\n";
			return seen == all && screen.row(screen.cursor_row()) == kPrompt;
		});
		EXPECT_TRUE(settled) << "after " << keys << "\n" << seen;
		return settled;
	};

	ASSERT_TRUE(leaves("echo \"a\" # b\r", {"lesh-test>{2}echo {3}\"a\" {8}# b", "a"}));
	ASSERT_TRUE(leaves("ll c; ff; cat </dev/null\r",
	                   {"lesh-test>{2}ll {}c; {2}ff{}; {2}cat {}<{4}/dev/null", "c"}));
	ASSERT_TRUE(leaves("no-such-command x\r",
	                   {"lesh-test>{1}no-such-command {}x", "lesh: command not found: no-such-command"}));
	ASSERT_TRUE(leaves("echo; )\r", {"lesh-test>{2}echo{}; {u1})", "lesh: parse error near `)'"}));
	// Several lines: one paste, one command typed over three, two commands.
	ASSERT_TRUE(leaves("\x1b[200~echo 1\necho 2\x1b[201~\r",
	                   {"lesh-test>{2}echo {}1", "> {2}echo {}2", "1", "2"}));
	ASSERT_TRUE(leaves("if :\rthen echo 3\rfi\r",
	                   {"lesh-test>{5}if {2}:", "> {5}then {2}echo {}3", "> {5}fi", "3"}));
	ASSERT_TRUE(leaves("echo 4\recho 5\r",
	                   {"lesh-test>{2}echo {}4", "4", "lesh-test>{2}echo {}5", "5"}));
	// From the history.
	ASSERT_TRUE(leaves("\x1b[A\r", {"lesh-test>{2}echo {}5", "5"}));

	// A suggestion shown for half the line is not left in the middle of it, and
	// one taken is the line.
	const auto suggested = [&] {
		return screen_reaches(shell, 120, 60, [](const replayed_screen& screen) {
			return screen.painted_row(screen.cursor_row()) == "lesh-test>{1}ec{8}ho 5";
		});
	};
	shell.type("ec");
	ASSERT_TRUE(suggested());
	ASSERT_TRUE(leaves("ho 6\r", {"lesh-test>{2}echo {}6", "6"}));
	ASSERT_TRUE(leaves("echo 5\r", {"lesh-test>{2}echo {}5", "5"}));
	shell.type("ec");
	ASSERT_TRUE(suggested());
	ASSERT_TRUE(leaves("\x1b[C\r", {"lesh-test>{2}echo {}5", "5"}));
}

// A suggestion that wraps, taken: the line is on the screen once. The frame that
// shows it is as high as the one before or lower, and is painted over it.
TEST(UiPty, ASuggestionThatWrapsLeavesNoCopyOfTheLineWhenItIsTaken) {
	for (const char* taken : {"\x1b[C", "\x05"}) {
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", nullptr, 30, 24};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();
		const auto shows = [&](std::initializer_list<std::string_view> rows) {
			const bool settled = screen_reaches(shell, 30, 24, [&](const replayed_screen& screen) {
				std::uint16_t at = 0;
				for (const std::string_view row : rows)
					if (screen.row(at++) != row)
						return false;
				return screen.row(at).empty();
			});
			EXPECT_TRUE(settled) << replayed_screen{shell.seen(), 30, 24}.dump();
			return settled;
		};
		shell.type(": one two three four five six\r");
		ASSERT_TRUE(shows({"lesh-test>: one two three four", " five six", "lesh-test>"}));
		shell.type(": on");
		ASSERT_TRUE(shows({"lesh-test>: one two three four", " five six",
		                   "lesh-test>: one two three four", " five six"}));
		shell.type(std::string{taken} + "!");
		ASSERT_TRUE(shows({"lesh-test>: one two three four", " five six",
		                   "lesh-test>: one two three four", " five six!"}));
	}
}

// A suggestion nobody took is not part of the line, at Enter or at Ctrl-C.
TEST(UiPty, ASuggestionThatWasNotTakenLeavesWithTheLine) {
	const scratch_home home{kRc};
	shell_on_a_pty shell{home, "xterm-256color", nullptr, 80, 24};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();
	const auto shows = [&](std::uint16_t row, std::string_view text) {
		const bool settled = screen_reaches(shell, 80, 24, [&](const replayed_screen& screen) {
			return screen.row(row) == text && screen.cursor_row() >= row;
		});
		EXPECT_TRUE(settled) << replayed_screen{shell.seen(), 80, 24}.dump();
		return settled;
	};
	shell.type("echo seen\r");
	ASSERT_TRUE(shows(2, "lesh-test>"));
	shell.type("echo s");
	ASSERT_TRUE(shows(2, "lesh-test>echo seen"));
	shell.type("\r");
	ASSERT_TRUE(shows(4, "lesh-test>"));
	EXPECT_TRUE(shows(2, "lesh-test>echo s"));
	EXPECT_TRUE(shows(3, "s"));
	shell.type("echo se");
	ASSERT_TRUE(shows(4, "lesh-test>echo seen"));
	shell.type("\x03");
	ASSERT_TRUE(shows(5, "lesh-test>"));
	EXPECT_TRUE(shows(4, "lesh-test>echo se^C"));
}

// What comes after a line starts below ALL of it, wherever the cursor was, and
// the line stands there without what was only offered.
TEST(UiPty, WhatFollowsALineStartsBelowAllOfItAndNothingElseOfItsFrameStays) {
	const scratch_home home{kRc};
	home.write_config("init.lua", "lesh.complete{ menu = 'popup' }\n");
	std::ofstream{home.path() + "/album.txt"};
	std::ofstream{home.path() + "/alpha.txt"};
	// Twelve rows: the later lines are typed on the screen's last ones.
	constexpr std::uint16_t kColumns = 40;
	constexpr std::uint16_t kRows = 12;
	shell_on_a_pty shell{home, "xterm-256color", nullptr, kColumns, kRows};
	ASSERT_TRUE(shell.alive());
	ASSERT_TRUE(shell.wait_for(kPrompt)) << "saw: " << shell.seen();

	// The rows above the cursor's end with `rows`, and its own is `last`.
	const auto stands = [&](std::initializer_list<std::string_view> rows, std::string_view last) {
		const bool settled = screen_reaches(shell, kColumns, kRows, [&](const replayed_screen& screen) {
			std::size_t at = screen.cursor_row();
			if (at < rows.size() || screen.row(screen.cursor_row()) != last)
				return false;
			at -= rows.size();
			for (const std::string_view row : rows)
				if (screen.row(static_cast<std::uint16_t>(at++)) != row)
					return false;
			// Nothing of the old frame under the new prompt.
			for (++at; at < kRows; ++at)
				if (!screen.row(static_cast<std::uint16_t>(at)).empty())
					return false;
			return true;
		});
		EXPECT_TRUE(settled) << replayed_screen{shell.seen(), kColumns, kRows}.dump();
		return settled;
	};
	const auto shows = [&](std::string_view text) {
		return screen_reaches(shell, kColumns, kRows, [&](const replayed_screen& screen) {
			return screen.row_holding(text) >= 0;
		});
	};
	const std::string wrapped = "echo " + std::string(30, 'x') + " tail";
	const std::string first = "lesh-test>echo " + std::string(25, 'x');

	shell.type("cd\r");
	ASSERT_TRUE(stands({"lesh-test>cd"}, "lesh-test>"));

	// Twice: near the top of the screen, and scrolling at its bottom.
	for (int round = 0; round < 2; ++round) {
		SCOPED_TRACE(round);
		constexpr std::string_view kThree = "\x1b[200~echo 1\necho 2\necho 3\x1b[201~\x1b[A\x1b[A";
		shell.type(std::string{kThree} + "\r");
		ASSERT_TRUE(stands({"lesh-test>echo 1", "> echo 2", "> echo 3", "1", "2", "3"}, "lesh-test>"));
		shell.type(kThree);
		// The rows are on the screen from the command before; the cursor's is not.
		ASSERT_TRUE(screen_reaches(shell, kColumns, kRows, [](const replayed_screen& screen) {
			return screen.row(screen.cursor_row()) == "lesh-test>echo 1";
		}));
		shell.type("\x03");
		ASSERT_TRUE(stands({"lesh-test>echo 1", "> echo 2", "> echo 3^C"}, "lesh-test>"));
		shell.type(wrapped + "\x01\r");
		ASSERT_TRUE(stands({first, "xxxxx tail", std::string(30, 'x') + " tail"}, "lesh-test>"));
	}

	// An open popup goes too, and does not come back under the next prompt.
	shell.type("cat al\t");
	ASSERT_TRUE(shows("alpha.txt"));
	shell.type("\x03");
	ASSERT_TRUE(stands({"lesh-test>cat album.txt ^C"}, "lesh-test>"));

	shell.type("\x04");
	EXPECT_TRUE(shell.reap().has_value());
	EXPECT_TRUE(stands({"lesh-test>cat album.txt ^C", "lesh-test>"}, ""));

	// The command starts, mark C, directly after the newline under it.
	std::size_t starts = 0;
	const std::string& wire = shell.seen();
	for (std::size_t at = wire.find("\r\n\x1b]133;C;\a"); at != std::string::npos;
	     at = wire.find("\r\n\x1b]133;C;\a", at + 1))
		++starts;
	EXPECT_EQ(starts, shell.count_of("\x1b]133;C;\a")) << shell.seen();
}

// #417: a startup file's and a hook's command is spawned with the terminal, and
// must not be told from one that is forked: it has the terminal before it looks,
// its signals are at their defaults, and the shell has the terminal after it.
TEST(UiPtyExecution, ARcFilesAndAHooksCommandHaveTheTerminalInBothLanes) {
	const std::string rc = std::string{kRc} + owns_terminal_probe("rc") + "\n" +
		owns_terminal_probe("null") + " 2>/dev/null\n"
		"/usr/bin/perl -e '$SIG{TTOU} eq \"IGNORE\" || $SIG{TSTP} eq \"IGNORE\" || $SIG{TTIN} eq \"IGNORE\" "
		"or print \"sig\", 1 + 1, \"=default\\n\"'\n"
		"/bin/sh -c 'exit 7'; echo status-$?\n"
		"nosuch417; echo missing-$?\n"
		"/bin/sh -c 'kill -TERM $$'; echo killed-$?\n"
		"/bin/sh -c 'read x; echo got-$x-$((1 + 1))' <<< here\n"
		"echo 'echo inplace-$((1 + 1))' >\"$HOME/s\"; chmod +x \"$HOME/s\"; \"$HOME/s\"\n"
		"mkfifo \"$HOME/p\"; (echo through >\"$HOME/p\" &); /bin/cat <\"$HOME/p\"\n"
		"precmd() { " + owns_terminal_probe("hook") + "; }\n";
	for (const char* lane : {static_cast<const char*>(nullptr), "fork"}) {
		const spawn_scope spawn{lane};
		for (const char* execution : kExecutionModes) {
			const std::string where = std::string{lane == nullptr ? "spawn " : "fork "} + mode_name(execution);
			const scratch_home home{rc};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive()) << where;
			ASSERT_TRUE(shell.wait_for(kPrompt)) << where << ": saw: " << shell.seen();
			// Or the first Enter waits for it, and keeps what is typed meanwhile.
			shell.type(kLegacyAnswer);
			for (const char* expected : {"rc2=owns", "null2=owns", "sig2=default", "status-7", "missing-127",
			                             "killed-143", "got-here-2", "inplace-2", "through", "hook2=owns"})
				EXPECT_NE(shell.seen().find(expected), std::string::npos)
					<< where << " " << expected << ": saw: " << shell.seen();
			shell.type("/bin/sh -c 'read x; echo typed-$x-$((1 + 1))'\r");
			shell.type("word\r");
			EXPECT_TRUE(shell.wait_for("typed-word-2")) << where << ": saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for("hook2=owns", 2)) << where << ": saw: " << shell.seen();
		}
	}
}

// The command reads the keyboard and takes a Ctrl-C itself; the file goes on as
// it does after a forked one.
TEST(UiPtyExecution, ARcFilesCommandReadsTheKeyboardAndTakesControlC) {
	const std::string rc = std::string{kRc} +
		"/bin/sh -c 'echo ask-$((1 + 1)); read x; echo answer-$x-$((1 + 1))'\n"
		"/bin/sh -c 'trap \"echo took-\\$((1 + 1)); exit 4\" INT; echo up-$((1 + 1)); while :; do sleep 0.05; done'\n"
		"echo after-$?\n";
	for (const char* lane : {static_cast<const char*>(nullptr), "fork"}) {
		const spawn_scope spawn{lane};
		for (const char* execution : kExecutionModes) {
			const std::string where = std::string{lane == nullptr ? "spawn " : "fork "} + mode_name(execution);
			const scratch_home home{rc};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.wait_for("ask-2")) << where << ": saw: " << shell.seen();
			shell.type("me\r");
			ASSERT_TRUE(shell.wait_for("answer-me-2")) << where << ": saw: " << shell.seen();
			ASSERT_TRUE(shell.wait_for("up-2")) << where << ": saw: " << shell.seen();
			shell.type("\x03");
			EXPECT_TRUE(shell.wait_for("took-2")) << where << ": saw: " << shell.seen();
			EXPECT_TRUE(shell.wait_for("after-4")) << where << ": saw: " << shell.seen();
			ASSERT_TRUE(shell.wait_for(kPrompt)) << where << ": saw: " << shell.seen();
		}
	}
}

// Asking bindkey inside a `$( )` runs in the layer; binding there still leaves
// the shell's keymaps alone.
TEST(UiPty, BindkeyInACommandSubstitution) {
	const scratch_home home{std::string{kRc} +
		"echo \"one:$(bindkey -M main '^I')\"; echo \"two:$(bindkey '^I')\"\n"
		"x=$(bindkey '^I' undo; bindkey '^I'); echo \"three:$x\"; echo \"four:$(bindkey '^I')\"\n"
		"y=$(bindkey -lL main; bindkey -l | wc -l); echo \"five:${y%%$'\\n'*}\"; echo six:$(bindkey -M nope '^I' 2>&1)$?\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	for (const char* expected : {"one:\"^I\" expand-or-complete", "two:\"^I\" expand-or-complete", "three:\"^I\" undo",
	                             "four:\"^I\" expand-or-complete", "five:bindkey -A emacs main", "no such keymap"})
		EXPECT_NE(shell.seen().find(expected), std::string::npos) << expected << ": saw: " << shell.seen();
}

// #418: the keys oh-my-zsh's lib/key-bindings gives, as a terminal sends them.
TEST(UiPtyExecution, TheWordKeysAndTheLastWordOfTheCommandBefore) {
	for (const char* execution : kExecutionModes) {
		const std::string where = mode_name(execution);
		const scratch_home home{kRc};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive()) << where;
		ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
		shell.type("true first 'second word'; echo ran-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("ran-2")) << where << shell.seen();
		shell.type("echo a 'b c' >/dev/null; true 'last one'; echo $((1 + 2))-ran\r");
		ASSERT_TRUE(shell.wait_for("3-ran")) << where << shell.seen();
		shell.type("true x 'y z'\r");
		// Once, twice, and with a count.
		shell.type("echo \"[\"\x1b.\"]\"\r");
		ASSERT_TRUE(shell.wait_for("[y z]")) << where << shell.seen();
		shell.type("echo two \x1b.\x1b.\x1b.\r");
		ASSERT_TRUE(shell.wait_for("two 3-ran")) << where << shell.seen();
		// The key after something else was typed starts from the newest again.
		shell.type("echo at \x1b.- \x1b.\r");
		ASSERT_TRUE(shell.wait_for("at 3-ran- 3-ran"))
			<< where << shell.seen();
		// But not after something typed and deleted, the word itself killed and put
		// back, or the cursor gone and come again: zsh 5.9 goes on from there.
		shell.type("true w1\rtrue w2\rtrue w3\rtrue w4\r");
		// At the prompt after the tenth command: while one runs the terminal edits
		// lines itself, and its own Ctrl-W takes both words of the next line away.
		ASSERT_TRUE(shell.wait_for("\x1b]133;D", 10)) << where << shell.seen();
		ASSERT_TRUE(shell.wait_until_editing()) << where << shell.seen();
		shell.type("echo go \x1b.q\x7f\x1b.\x17\x19\x1b.\x02\x06\x1b.-on\r");
		ASSERT_TRUE(shell.wait_for("go w1-on")) << where << shell.seen();
		// The next line starts anew, with the same word in the same place too.
		shell.type("true u1\recho no \x1b.\recho no u1\x1b.-new\r");
		ASSERT_TRUE(shell.wait_for("no u1u1-new")) << where << shell.seen();
		// A shell word again, and Ctrl-Left over it, Ctrl-Delete, Ctrl-Right.
		shell.type("echo 'p q'\x1bm\r");
		ASSERT_TRUE(shell.wait_for("p qp q")) << where << shell.seen();
		shell.type("echo k1 k2 k3\x1b[1;5D\x1b[1;5DX\x1b[1;5CY\x1b[3;5~\r");
		ASSERT_TRUE(shell.wait_for("k1 Xk2Y")) << where << shell.seen();
		EXPECT_EQ(shell.count_of("Xk2Y k3"), 0u) << where << shell.seen();
		shell.type("zzz\x15\x1b[5~\x1b[5~\r");   // PageUp twice: the echo of 'p q'
		ASSERT_TRUE(shell.wait_for("p qp q", 2)) << where << shell.seen();
	}
}

// What the user binds or defines wins over these, a key and a widget alike.
TEST(UiPty, AConfigsOwnKeyWinsOverTheLastWordKey) {
	const scratch_home home{std::string{kRc}
	                        + "mine() { LBUFFER+=mine; }; zle -N mine; bindkey '^[.' mine\n"
	                          "twice() { zle insert-last-word; zle insert-last-word; }\n"
	                          "zle -N twice; bindkey '^Xt' twice\n"
	                          "bindkey '^Xw' insert-last-word; bindkey '^[m' copy-prev-shell-word\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	EXPECT_EQ(shell.count_of("no lesh equivalent"), 0u) << shell.seen();
	shell.type("true older\r");
	shell.type("true newer\r");
	shell.type("echo is-\x1b.\r");
	ASSERT_TRUE(shell.wait_for("is-mine")) << shell.seen();
	shell.type("true newest\r");
	shell.type("echo w-\x18w\r");
	ASSERT_TRUE(shell.wait_for("w-newest")) << shell.seen();
	shell.type("echo t-\x18t\r");
	ASSERT_TRUE(shell.wait_for("t-newest")) << shell.seen();
}

// #418: `take` and `extract` at a prompt: the directory is the shell's, a Ctrl-C
// ends the program under `extract` and leaves the shell where it was.
TEST(UiPtyExecution, TakeAndExtractAreTheShellsOwn) {
	for (const char* execution : kExecutionModes) {
		const std::string where = mode_name(execution);
		const scratch_home home{std::string{kRc}
		                        + "cd \"$HOME\"; mkdir -p bin; echo x >slow.tar; echo ${#functions}-functions\n"
		                          "print '#!/bin/sh\\n[ \"$1\" = --version ] && exit\\necho up-$((1 + 1))\\nexec sleep 30' >bin/tar\n"
		                          "chmod +x bin/tar; path=($HOME/bin $path)\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
		EXPECT_NE(shell.seen().find("0-functions"), std::string::npos) << where << shell.seen();
		shell.type("take new/deep; echo in-${PWD#$HOME/}\r");
		ASSERT_TRUE(shell.wait_for("in-new/deep")) << where << shell.seen();
		shell.type("cd ~; extract slow.tar; echo not-reached\r");
		ASSERT_TRUE(shell.wait_for("up-2")) << where << shell.seen();
		shell.type("\x03");
		shell.type("echo st=$? at-${PWD#$HOME}-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("st=130 at--2")) << where << shell.seen();
	}
}

// #418: oh-my-zsh's sudo key, bound to its own widget name without the plugin.
// `sudo` is a program of the test's, which says what it was asked to run.
TEST(UiPtyExecution, TheSudoKeyTakesTheLineOrTheCommandBefore) {
	for (const char* execution : kExecutionModes) {
		const std::string where = mode_name(execution);
		const scratch_home home{std::string{kRc}
		                        + "mkdir -p \"$HOME/bin\"; path=($HOME/bin $path)\n"
		                          "print '#!/bin/sh\\necho \"root:$*:\"' >$HOME/bin/sudo; chmod +x $HOME/bin/sudo\n"
		                          "EDITOR='ed -s'; bindkey '\\e\\e' sudo-command-line\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
		shell.type("echo hi\x1b\x1b there\r");
		ASSERT_TRUE(shell.wait_for("root:echo hi there:")) << where << shell.seen();
		shell.type("echo plain-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("plain-2")) << where << shell.seen();
		shell.type("\x1b\x1b\r");
		ASSERT_TRUE(shell.wait_for("root:echo plain-2:")) << where << shell.seen();
		shell.type("ed /x\x1b\x1b\r");
		ASSERT_TRUE(shell.wait_for("root:-e /x:")) << where << shell.seen();
	}
}

// #539: the names of `lesh.plugins` that are keys.
constexpr const char* kPluginBin =
	"mkdir -p \"$HOME/bin\"; path=($HOME/bin $path)\n"
	"print '#!/bin/sh\\necho \"root:$*:\"' >$HOME/bin/sudo; chmod +x $HOME/bin/sudo\n";

TEST(UiPtyExecution, ThePluginSudoHasItsKeyInEveryMode) {
	for (const char* execution : kExecutionModes) {
		const std::string where = mode_name(execution);
		const scratch_home home{std::string{kRc} + kPluginBin};
		home.write_config("init.lua", "lesh.plugins{ 'sudo' }\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
		shell.type("echo hi\x1b\x1b there\r");
		ASSERT_TRUE(shell.wait_for("root:echo hi there:")) << where << shell.seen();
		// vi: from insert mode it ends in insert mode, the cursor where it was.
		shell.type("set -o vi; echo vi-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("vi-2")) << where << shell.seen();
		shell.type("echo one\x1b\x1b two\r");
		ASSERT_TRUE(shell.wait_for("root:echo one two:")) << where << shell.seen();
		// One Esc leaves insert mode, and what comes behind it is a command at once.
		shell.type("echo threee\x1bx\r");
		ASSERT_TRUE(shell.wait_for("lthree\r")) << where << shell.seen();
		// And in command mode.
		shell.type("echo four");
		shell.type("\x1b");
		shell.drain_for(std::chrono::milliseconds{600});
		shell.type("\x1b\x1b\r");
		ASSERT_TRUE(shell.wait_for("root:echo four:")) << where << shell.seen();
	}
}

// The second Esc over a list closes nothing and toggles nothing: the first closed it.
TEST(UiPty, AnEscThatClosesAListIsNotHalfOfThePluginSudosKey) {
	const scratch_home home{std::string{kRc} + kPluginBin};
	home.write_config("init.lua", "lesh.plugins{ 'sudo' }\n");
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	// At the prompt: while a command runs, Ctrl-R is the terminal's own key.
	const auto runs = [&](const std::string& line, const std::string& says) {
		shell.type(line);
		if (!shell.wait_for(says))
			return false;
		const std::size_t from = shell.seen().rfind(says);
		for (int i = 0; i < 250 && shell.seen().find(kPrompt, from) == std::string::npos; ++i)
			shell.drain_for(std::chrono::milliseconds{20});
		return shell.seen().find(kPrompt, from) != std::string::npos;
	};
	ASSERT_TRUE(runs("echo old-$((7 + 0))\r", "old-7")) << shell.seen();
	int n = 0;
	for (const char* opens : {"ls /usr/\t\t", "\x12old"}) {
		shell.type(opens);
		shell.drain_for(std::chrono::milliseconds{400});
		shell.type("\x1b");
		shell.drain_for(std::chrono::milliseconds{100});
		shell.type("\x1b");
		shell.drain_for(std::chrono::milliseconds{600});
		++n;
		ASSERT_TRUE(runs("\x05\x15" "echo on-$((" + std::to_string(n) + " + 0))\r", "on-" + std::to_string(n)))
			<< shell.seen();
	}
	EXPECT_EQ(shell.seen().find("sudo"), std::string::npos) << shell.seen();
	EXPECT_EQ(shell.seen().find("root:"), std::string::npos) << shell.seen();
}

// #539, #544: a Ctrl-C ends the wait for the second Esc. A toggle on the new, empty line
// would be the command before with sudo in front.
TEST(UiPtyExecution, ACtrlCBetweenTwoEscsLeavesThePluginSudoNothing) {
	for (const char* execution : kExecutionModes) {
		for (const bool vi : {false, true}) {
			const std::string where = std::string{mode_name(execution)} + (vi ? " vi" : " emacs");
			const scratch_home home{std::string{kRc} + kPluginBin + (vi ? "set -o vi\n" : "")};
			home.write_config("init.lua", "lesh.plugins{ 'sudo' }\n");
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
			shell.type("echo before-$((1 + 1))\r");
			ASSERT_TRUE(shell.wait_for("before-2")) << where << shell.seen();
			for (const int pause : {0, 100}) {
				const auto esc_then_interrupt = [&] {
					shell.type("echo lost\x1b");
					shell.drain_for(std::chrono::milliseconds{pause});
					shell.type("\x03");
				};
				const std::string round = std::to_string(pause + 1);
				const std::size_t before = shell.seen().size();
				esc_then_interrupt();
				for (int i = 0; i < 250 && shell.seen().find(kPrompt, before) == std::string::npos; ++i)
					shell.drain_for(std::chrono::milliseconds{20});
				shell.type("\x1b");
				// Longer than an Esc waits for what may be behind it.
				shell.drain_for(std::chrono::milliseconds{600});
				shell.type(std::string{vi ? "i" : ""} + "echo kept-$((0 + " + round + "))\r");
				ASSERT_TRUE(shell.wait_for("kept-" + round)) << where << shell.seen();
				esc_then_interrupt();
				shell.type("echo then-$((0 + " + round + "))\r");
				ASSERT_TRUE(shell.wait_for("then-" + round)) << where << shell.seen();
			}
			EXPECT_EQ(shell.seen().find("root:"), std::string::npos) << where << shell.seen();
		}
	}
}

// #546: Ctrl-C and Esc at once, in vi mode. The `i` behind them is a command and no text.
TEST(UiPtyExecution, AnEscTypedRightBehindACtrlCIsTheNextLines) {
	for (const char* execution : kExecutionModes) {
		const std::string where = mode_name(execution);
		const scratch_home home{std::string{kRc} + "set -o vi\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
		for (int round = 1; round <= 8; ++round) {
			shell.type("echo lost");
			ASSERT_TRUE(shell.wait_for("lost")) << where << shell.seen();
			shell.type("\x03\x1b");
			// Longer than an Esc waits for what may be behind it.
			shell.drain_for(std::chrono::milliseconds{600});
			shell.type("iecho kept-$((0 + " + std::to_string(round) + "))\r");
			ASSERT_TRUE(shell.wait_for("kept-" + std::to_string(round))) << where << shell.seen();
		}
	}
}

TEST(UiPtyExecution, ThePluginDirhistoryGoesBackForwardUpAndDown) {
	for (const char* execution : kExecutionModes) {
		const std::string where = mode_name(execution);
		const scratch_home home{std::string{kRc} + "mkdir -p \"$HOME/a/b's\" $HOME/c; cd $HOME\n"};
		home.write_config("init.lua", "lesh.plugins{ 'dirhistory' }\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
		int asked = 0;
		const auto at = [&](const std::string& keys, const std::string& there) {
			shell.type(keys);
			shell.type("echo \"at$((" + std::to_string(++asked) + " + 0)):${PWD#$HOME}:\"\r");
			return shell.wait_for("at" + std::to_string(asked) + ":" + there + ":");
		};
		ASSERT_TRUE(at("cd a\rcd b*\r", "/a/b's")) << where << shell.seen();
		ASSERT_TRUE(at("\x1b[1;3D", "/a")) << where << shell.seen();
		ASSERT_TRUE(at("dropped\x1b[1;3D", "")) << where << shell.seen();
		ASSERT_TRUE(at("\x1b[1;3C\x1b[1;3C", "/a/b's")) << where << shell.seen();
		ASSERT_TRUE(at("\x1b[1;3A", "/a")) << where << shell.seen();
		ASSERT_TRUE(at("\x1b[1;3B", "/a/b's")) << where << shell.seen();
		// A new move forgets what was ahead, and Alt-b is a word back here.
		ASSERT_TRUE(at("\x1b[1;3Dcd ../c\r\x1b[1;3C", "/c")) << where << shell.seen();
		shell.type("echo onetwo-$((1 + 1))\x1b" "b\x1b" "b\x1b" "bX\r");
		EXPECT_TRUE(shell.wait_for("2")) << where << shell.seen();
		EXPECT_TRUE(at("", "/c")) << where << shell.seen();
	}
}

// A name with `!`, a quote or a newline in it is taken as it is, in every preset.
TEST(UiPtyExecution, ThePluginDirhistoryTakesAnyName) {
	for (const char* preset : {"zsh", "bash", "sh"}) {
		for (const char* execution : kExecutionModes) {
			const std::string where = std::string{mode_name(execution)} + " " + preset;
			const scratch_home home{std::string{kRc} + "emulate " + preset + "\n"};
			for (const char* name : {"/a'!!b", "/new\nline", "/c"})
				std::filesystem::create_directory(home.path() + name);
			home.write_config("init.lua", "lesh.plugins{ 'dirhistory' }\n");
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
			int asked = 0;
			const auto at = [&](const std::string& keys, const std::string& there) {
				const std::string n = std::to_string(++asked);
				shell.type(keys);
				shell.type("case $PWD in */" + there + ") echo at-$((" + n + " + 0)):;; esac\r");
				return shell.wait_for("at-" + n + ":");
			};
			ASSERT_TRUE(at("cd ~/a*b\r", "a*b")) << where << shell.seen();
			ASSERT_TRUE(at("cd ~/new*\r", "new*line")) << where << shell.seen();
			ASSERT_TRUE(at("cd ~/c\r", "c")) << where << shell.seen();
			ASSERT_TRUE(at("\x1b[1;3D", "new*line")) << where << shell.seen();
			ASSERT_TRUE(at("\x1b[1;3D", "a*b")) << where << shell.seen();
			ASSERT_TRUE(at("\x1b[1;3C", "new*line")) << where << shell.seen();
		}
	}
}

// And a `cd` of the user's may ask, and may fail: the line is empty behind it, and a
// step that did not move is no move.
TEST(UiPtyExecution, ThePluginDirhistoryRunsTheUsersCd) {
	for (const char* execution : kExecutionModes) {
		const std::string where = mode_name(execution);
		const scratch_home home{std::string{kRc} + "mkdir -p $HOME/a $HOME/b $HOME/c; cd $HOME\n"
		                        "asking() { cd() { echo ask-$((n += 1)):; read x; [ $x = go ] && builtin cd \"$@\"; }; }\n"};
		home.write_config("init.lua", "lesh.plugins{ 'dirhistory' }\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
		shell.type("cd ~/a\rcd ~/b\rcd ~/c\rasking\r");
		int asked = 0;
		const auto step = [&](const std::string& keys, const char* answer, const std::string& there) {
			const std::string n = std::to_string(++asked);
			shell.type(keys);
			if (!shell.wait_for("ask-" + n + ":"))
				return false;
			shell.type(std::string{answer} + "\r");
			shell.type("echo \"at-$((" + n + " + 0)):${PWD#$HOME}:\"\r");
			return shell.wait_for("at-" + n + ":" + there + ":");
		};
		ASSERT_TRUE(step("dropped\x1b[1;3D", "no", "/c")) << where << shell.seen();
		ASSERT_TRUE(step("\x1b[1;3D", "go", "/a")) << where << shell.seen();
		ASSERT_TRUE(step("\x1b[1;3C", "go", "/c")) << where << shell.seen();
	}
}

// Terminal.app sends Option-Left as `ESC b`. A key the user bound stays his, before the
// call or behind it, and one he took away stays away.
TEST(UiPty, ThePluginKeysLeaveTheUsersAlone) {
	const std::string rc = std::string{kRc} + "mkdir -p $HOME/a; cd $HOME; TERM_PROGRAM=Apple_Terminal\n";
	{
		const scratch_home home{rc};
		home.write_config("init.lua", "lesh.plugins{ 'dirhistory' }\n");
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("cd a\r");
		shell.type("\x1b" "becho \"at:${PWD#$HOME}:\"\r");
		EXPECT_TRUE(shell.wait_for("at::")) << shell.seen();
		shell.type("\x1b" "fecho \"at:${PWD#$HOME}:\"\r");
		EXPECT_TRUE(shell.wait_for("at:/a:")) << shell.seen();
	}
	for (const std::string& config :
	     {std::string{"lesh.keymap.set('emacs', 'alt+b', 'beginning_of_line')\n"
	                  "lesh.keymap.set('emacs', 'alt+Left', false)\nlesh.plugins{ 'dirhistory' }\n"},
	      std::string{"lesh.plugins{ 'dirhistory' }\nlesh.keymap.set('emacs', 'alt+b', 'beginning_of_line')\n"
	                  "lesh.keymap.set('emacs', 'alt+Left', false)\n"}}) {
		const scratch_home home{rc + "bindkey '^[[1;3A' end-of-line\n"};
		home.write_config("init.lua", config);
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("cd a\r");
		shell.type(" \"at:${PWD#$HOME}:\"\x1b" "becho\x1b[1;3A\x1b[1;3D\r");
		EXPECT_TRUE(shell.wait_for("at:/a:")) << config << shell.seen();
	}
}

// The plugin itself, or any widget of that name, is the one the key runs.
TEST(UiPty, AConfigsOwnSudoWidgetWins) {
	const scratch_home home{std::string{kRc}
	                        + "sudo-command-line() { LBUFFER=\"echo own $LBUFFER\"; }\n"
	                          "zle -N sudo-command-line; bindkey '\\e\\e' sudo-command-line\n"};
	shell_on_a_pty shell{home};
	ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
	shell.type("word\x1b\x1b\r");
	ASSERT_TRUE(shell.wait_for("own word")) << shell.seen();
}

// An error of Lua's at the prompt stands on a line of its own, and the prompt and what is
// typed are drawn again below it. It was written over them.
TEST(UiPtyExecution, AnErrorOfLuasStandsAboveTheLineBeingTyped) {
	struct one {
		const char* what;
		const char* init;
		const char* key;
	};
	for (const one& each : {
	         one{"a key", "lesh.keymap.set('emacs', 'ctrl+g', function() error('kaput') end)", "\x07"},
	         one{"a key's task", "lesh.keymap.set('emacs', 'ctrl+g', function() lesh.sleep(1) error('kaput') end)", "\x07"},
	         one{"a slow key",
	             "lesh.var.LESH_KEY_BLOCK_WARN_MS = '1'\nlesh.keymap.set('emacs', 'ctrl+g', function()\n"
	             "  local until_then = lesh.now() + 20 while lesh.now() < until_then do end end)",
	             "\x07"},
	         one{"a completion", "lesh.complete.provider('echo', function() error('kaput') end)", " a\t"},
	         one{"a reactor",
	             "lesh.reactor{ name = 'r', events = { 'buffer_changed' },\n"
	             "  run = function(req) if req:text():find('Z') then error('kaput') end end }",
	             "Z"},
	     })
		for (const char* execution : kExecutionModes) {
			SCOPED_TRACE(std::string{each.what} + " " + mode_name(execution));
			const scratch_home home{kRc};
			home.write_config("init.lua", std::string{each.init} + "\n");
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.alive());
			ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
			shell.type("echo $((20 + 3))");
			ASSERT_TRUE(shell.wait_for("$((20 + 3))")) << shell.seen();
			shell.type(each.key);
			const char* const said = std::string_view{each.what} == "a slow key" ? "blocked the line" : "kaput\r\n";
			ASSERT_TRUE(shell.wait_for(said)) << shell.seen();
			ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
			const std::string seen = shell.seen();
			const std::size_t report = seen.rfind("lesh: ", seen.find(said));
			ASSERT_NE(report, std::string::npos) << seen;
			// The frame was erased right before it.
			EXPECT_LT(seen.rfind("\x1b[J", report), report) << seen;
			EXPECT_LT(report - seen.rfind("\x1b[J", report), 16u) << seen;
			EXPECT_GT(seen.rfind(kPrompt), report) << seen;
			shell.type(" | /usr/bin/tr 2 x\r");
			EXPECT_TRUE(shell.wait_for("x3")) << shell.seen();
		}
}

// --- the user's own plugins (#540) ---------------------------------------------------

// A key, a command and an event whose file is broken, then corrected: the prompt always
// comes back, and what stood on the line stays. Enter is a plugin's too: while its file
// is broken the line still runs.
TEST(UiPtyExecution, APluginsBrokenFileCostsThePromptNothing) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.plugins{ key = { keys = { 'ctrl+t' } }, enter = { keys = { 'enter', 'ctrl+j' } },\n"
		                  "  cmd = { commands = { 'cmd' } }, event = { events = { 'chpwd' } } }\n");
		for (const char* name : {"key", "cmd", "event", "enter"})
			home.write_config("lua/plugins/" + std::string{name} + ".lua",
			                  "lesh.alias.left = 'behind'\nerror('broken ' .. 'file of " + std::string{name} + "')\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();

		// Twice: the line `echo a-` is typed round the key. Each report stands above the
		// line, and the prompt is drawn again below it.
		shell.type("echo a-\x14");
		ASSERT_TRUE(shell.wait_for("lua/plugins/key.lua:2: broken file of key")) << shell.seen();
		shell.type("\x14");
		ASSERT_TRUE(shell.wait_for("lua/plugins/key.lua:2: broken file of key", 2)) << shell.seen();
		ASSERT_TRUE(shell.wait_for(kPrompt, 3)) << shell.seen();
		EXPECT_LT(shell.seen().rfind("broken file of key"), shell.seen().rfind(kPrompt)) << shell.seen();
		shell.type("$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for("lua/plugins/enter.lua:2: broken file of enter")) << shell.seen();
		ASSERT_TRUE(shell.wait_for("a-2")) << shell.seen();
		ASSERT_TRUE(shell.wait_for("]133;D;", 1)) << shell.seen();

		shell.type("cmd; echo st$?-$((2 + 2))\r");
		ASSERT_TRUE(shell.wait_for("lua/plugins/cmd.lua:2: broken file of cmd")) << shell.seen();
		ASSERT_TRUE(shell.wait_for("st1-4")) << shell.seen();
		shell.type("cd /; echo went-$((3 + 3)) $+aliases[left]\r");
		ASSERT_TRUE(shell.wait_for("went-6 0")) << shell.seen();
		// Once, and at the next prompt; a second `cd` says nothing.
		ASSERT_TRUE(shell.wait_for("lua/plugins/event.lua:2: broken file of event")) << shell.seen();
		shell.type("cd /tmp; echo went-$((3 + 4))\r");
		ASSERT_TRUE(shell.wait_for("went-7")) << shell.seen();
		ASSERT_TRUE(shell.wait_for("]133;D;", 4)) << shell.seen();
		EXPECT_EQ(shell.count_of("broken file of event"), 1u) << shell.seen();

		home.write_config("lua/plugins/key.lua",
		                  "lesh.keymap.set('emacs', 'ctrl+t', function(buf) buf:insert('$((4 + 4))') end)\n");
		home.write_config("lua/plugins/cmd.lua",
		                  "lesh.builtin('cmd', function(argv) print('cmd got ' .. argv[2]:upper()) end)\n");
		home.write_config("lua/plugins/enter.lua", "lesh.var.ENTERED = 'yes'\n"
		                  "lesh.keymap.set('emacs', 'enter', 'accept_line')\nlesh.keymap.set('emacs', 'ctrl+j', 'accept_line')\n");
		shell.type("echo b-\x14\r");
		ASSERT_TRUE(shell.wait_for("b-8")) << shell.seen();
		shell.type("cmd word; echo $ENTERED | /usr/bin/tr y Y\r");
		ASSERT_TRUE(shell.wait_for("cmd got WORD")) << shell.seen();
		ASSERT_TRUE(shell.wait_for("Yes")) << shell.seen();
	}
}

// In vi a letter that no keymap binds is typed as well, and one of vi's commands runs.
TEST(UiPtyExecution, APluginsBrokenFileLeavesViItsLetters) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.opt.vi = true\n"
		                  "lesh.plugins{ m = { keys = { { 'vi_insert', 'q' }, { 'vi_command', 'x' } } } }\n");
		home.write_config("lua/plugins/m.lua", "error('broken ' .. 'file')\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("echo A$((1 + 1))qZ");
		ASSERT_TRUE(shell.wait_for("broken file")) << shell.seen();
		shell.type("\x1b");
		std::this_thread::sleep_for(std::chrono::milliseconds(100));   // a bare Escape
		shell.type("x");
		ASSERT_TRUE(shell.wait_for("broken file", 2)) << shell.seen();
		shell.type("\r");
		EXPECT_TRUE(shell.wait_for("2004lA2q\r")) << shell.seen();
	}
}

// Ctrl-C ends a load that never would, and that is an error like any other.
TEST(UiPtyExecution, ControlCEndsAPluginsLoad) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.plugins{ slow = { commands = { 'slow' } } }\n");
		home.write_config("lua/plugins/slow.lua",
		                  "lesh.alias.left = 'behind'\nprint('load' .. 'ing')\nio.stdout:flush()\nwhile true do end\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("slow\r");
		ASSERT_TRUE(shell.wait_for("loading")) << shell.seen();
		shell.type("\x03");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << shell.seen();
		EXPECT_NE(shell.seen().find("plugin 'slow' (init.lua:1): "), std::string::npos) << shell.seen();
		shell.type("echo now-$((5 + 5)) $+aliases[left]\r");
		EXPECT_TRUE(shell.wait_for("now-10 0")) << shell.seen();
	}
}

// A plugin that reloads the config at its first use, from below its own trigger.
TEST(UiPtyExecution, APluginReloadsTheConfigFromItsFirstUse) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{kRc};
		home.write_config("init.lua",
		                  "lesh.plugins{ c = { commands = { 'recmd' } }, k = { keys = { 'ctrl+t' } },\n"
		                  "  e = { events = { 'chpwd' } } }\n");
		const auto write = [&](const std::string& generation) {
			home.write_config("lua/plugins/c.lua", "lesh.builtin('recmd', function() lesh.cmd('leshper lua reload')\n"
			                                       "  print('cmd-' .. 'g" + generation + "') return 0 end)\n");
			home.write_config("lua/plugins/k.lua", "lesh.keymap.set('emacs', 'ctrl+t', function(buf)\n"
			                                       "  assert(lesh.reload()) buf:insert('key-' .. 'g" + generation + "') end)\n");
			home.write_config("lua/plugins/e.lua", "lesh.on('chpwd', function() assert(lesh.reload())\n"
			                                       "  print('event-' .. 'g" + generation + "') end)\n");
		};
		write("1");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		int ended = 0;
		for (const char* const generation : {"1", "2"}) {
			write(generation);
			const std::string g = std::string{"g"} + generation;
			shell.type("recmd\r");
			ASSERT_TRUE(shell.wait_for("cmd-" + g)) << shell.seen();
			ASSERT_TRUE(shell.wait_for("]133;D;", ++ended)) << shell.seen();
			shell.type(std::string{"cd "} + (generation[0] == '1' ? "/" : "/usr") + "\r");
			ASSERT_TRUE(shell.wait_for("event-" + g)) << shell.seen();
			ASSERT_TRUE(shell.wait_for("]133;D;", ++ended)) << shell.seen();
			shell.type("echo \x14 | /usr/bin/tr k K\r");
			ASSERT_TRUE(shell.wait_for("Key-" + g)) << shell.seen();
			ASSERT_TRUE(shell.wait_for("]133;D;", ++ended)) << shell.seen();
		}
	}
}

// `leshper plugins` shows them below lesh's, and its Tab knows their names.
TEST(UiPtyExecution, LeshperPluginsShowsTheUsersOwn) {
	for (const char* execution : kExecutionModes) {
		SCOPED_TRACE(mode_name(execution));
		const scratch_home home{kRc};
		home.write_config("init.lua", "lesh.plugins{ 'git', zjump = { commands = { 'zj' } } }\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.alive());
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("leshper plugins\r");
		ASSERT_TRUE(shell.wait_for("yours:")) << shell.seen();
		ASSERT_TRUE(shell.wait_for("zjump  waits   command zj")) << shell.seen();
		shell.type("leshper plugins zju\t\r");
		ASSERT_TRUE(shell.wait_for("waits: command zj")) << shell.seen();
		ASSERT_TRUE(shell.wait_for("lua/plugins/zjump.lua (it is not there)")) << shell.seen();
	}
}

// --- abbreviations (#383) -----------------------------------------------------------

// Asks for the line after some keys, and empties it.
class line_probe {
public:
	static constexpr const char* rc =
		"seen() { print -rn -- \"$LBUFFER@$RBUFFER\"$'\\x02' >$HOME/line; BUFFER=''; }\n"
		"zle -N seen; for m in emacs viins; do bindkey -M $m '^G' seen; done\n";

	line_probe(const scratch_home& home, shell_on_a_pty& shell) : _file(home.path() + "/line"), _shell(shell) {}

	[[nodiscard]] std::string after(std::string_view keys) {
		std::filesystem::remove(_file);
		_shell.type(keys);
		_shell.type("\x07");
		for (int i = 0; i < 1000; ++i) {
			std::ifstream in{_file, std::ios::binary};
			const std::string line{std::istreambuf_iterator<char>{in}, {}};
			if (line.ends_with('\x02'))
				return line.substr(0, line.size() - 1);
			_shell.drain_for(std::chrono::milliseconds{5});
		}
		return "<nothing>";
	}

private:
	std::string _file;
	shell_on_a_pty& _shell;
};

[[nodiscard]] std::string unescaped(std::string_view text) {
	std::string out;
	for (std::size_t i = 0; i < text.size(); ++i) {
		if (text[i] != '\\' || i + 1 == text.size()) {
			out += text[i];
			continue;
		}
		const char c = text[++i];
		if (c == 'x' && i + 2 < text.size()) {
			out += static_cast<char>(std::stoi(std::string{text.substr(i + 1, 2)}, nullptr, 16));
			i += 2;
		} else {
			out += c == 'r' ? '\r' : c == 'n' ? '\n' : c == 't' ? '\t' : c;
		}
	}
	return out;
}

// The cases are fish 4.9.3's own answers; tools/fish_abbreviations.py asks it again.
TEST(UiPtyExecution, AnAbbreviationExpandsWhereFishsDoes) {
	std::ifstream file{LESH_FIXTURE_DIR "/abbreviations/cases.txt"};
	std::string defined;
	std::vector<std::pair<std::string, std::string>> cases;
	bool head = true;
	for (std::string line; std::getline(file, line);) {
		if (head && line != "-----")
			defined += line + "\n";
		else if (!head)
			cases.emplace_back(line.substr(0, line.find('\t')), line.substr(line.find('\t') + 1));
		head = head && line != "-----";
	}
	ASSERT_GT(cases.size(), 40u);
	for (const auto& one : std::initializer_list<std::pair<std::string, std::string>>{
			 // And where lesh's grammar is another one than fish's.
			 {"(gco)", "(git checkout)@"},
			 {"echo \"$(gco\\x20", "echo \"$(git checkout @"},
			 {"echo `gco\\x20", "echo `gco @"},
			 {"! gco\\x20", "! git checkout @"},
			 {"{ gco\\x20", "{ git checkout @"},
			 {"noglob - gco\\x20", "noglob - git checkout @"},
			 // What was typed at one go is one step to undo.
			 {"gco\\x20\\x1f\\x1f", "@"},
			 {"while :; do gco\\x20", "while :; do git checkout @"},
			 {"A=gco\\x20", "A=gco @"},
			 {"for x in L\\x20", "for x in L @"},
			 {"case L\\x20", "case L @"},
			 {"echo ${L\\x20", "echo ${L @"},
			 {"echo $(( L\\x20", "echo $(( L @"},
			 {"a=(L\\x20", "a=(L @"},
			 {"ls 2>L\\x20", "ls 2>@ | less "},
			 {"gco\\\\ x\\x20", "gco\\\\ x @"},
			 {"nl\\x20", "a\\nb @"},
			 {"nl;x", "a\\nb;x@"},
			 {"cb\\x20", "x\\x1b[Ay\\x7f @"}})
		cases.push_back(one);
	defined += "abbr nl $'a\\nb'; abbr cb $'x\\e[Ay\\x7f'\n";
	for (const char* execution : kExecutionModes) {
		for (const bool vi : {false, true}) {
			const std::string where = std::string{mode_name(execution)} + (vi ? " vi " : " emacs ");
			const scratch_home home{std::string{kRc} + "PATH=/bin\n" + line_probe::rc + defined + (vi ? "set -o vi\n" : "")};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
			line_probe line{home, shell};
			for (const auto& [keys, becomes] : cases) {
				// Keys of emacs.
				if (vi && (keys.contains("\\x1f") || keys.contains("\\x01") || keys.contains("\\x02")))
					continue;
				EXPECT_EQ(line.after(unescaped(keys)), unescaped(becomes)) << where << keys;
			}
		}
	}
}

// Enter takes the whole word at the cursor. The command, `preexec` and the history get
// the long form, and a text of two lines is one line to Enter.
TEST(UiPtyExecution, EnterExpandsAnAbbreviationAndRunsAllOfIt) {
	for (const char* execution : kExecutionModes) {
		for (const bool vi : {false, true}) {
			const std::string where = std::string{mode_name(execution)} + (vi ? " vi" : " emacs");
			const scratch_home home{std::string{kRc} + (vi ? "set -o vi\n" : "") +
			                        "say() { print -r -- \"said$((1 + 1)) $*:\"; }\n"
			                        "preexec() { print -r -- \"pre$((1 + 1)) $1:\"; }\n"
			                        "abbr sy say long; abbr -p anywhere AL all; abbr nl $'say one\\nsay two'\n"};
			shell_on_a_pty shell{home, "xterm-256color", execution};
			ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
			shell.type("sy\r");
			ASSERT_TRUE(shell.wait_for("said2 long:")) << where << shell.seen();
			EXPECT_EQ(shell.count_of("pre2 say long:"), 1u) << where << shell.seen();
			// A blank behind the word: it is typed, and nothing is at the cursor.
			shell.type("say x AL\x1b[D\r");
			ASSERT_TRUE(shell.wait_for("said2 x all:")) << where << shell.seen();
			shell.type("nl\r");
			ASSERT_TRUE(shell.wait_for("said2 two:")) << where << shell.seen();
			EXPECT_EQ(shell.count_of("said2 one:"), 1u) << where << shell.seen();
			EXPECT_EQ(shell.count_of("pre2 say one\r\nsay two:"), 1u) << where << shell.seen();
			shell.type("fc -ln -3\r");
			ASSERT_TRUE(shell.wait_for("say x all\r\nsay one")) << where << shell.seen();
			// Out of `vared` it stays out, and one that was taken away is a word again.
			shell.type("v=; vared v; say \"$v\"\r");
			shell.drain_for(std::chrono::milliseconds{300});
			shell.type("sy AL\r");
			ASSERT_TRUE(shell.wait_for("said2 sy AL:")) << where << shell.seen();
			shell.type("abbr -e 'AL' sy nl; echo off-$((1 + 1))\r");
			ASSERT_TRUE(shell.wait_for("off-2")) << where << shell.seen();
			shell.type("say AL x\r");
			ASSERT_TRUE(shell.wait_for("said2 AL x:")) << where << shell.seen();
		}
	}
}

// The user's keys go before: his Ctrl-Space, and a Space of his own, whose widget can
// expand by name.
TEST(UiPty, AnAbbreviationLeavesTheUsersKeysAlone) {
	const std::string head = std::string{kRc} + line_probe::rc;
	const std::string own = "mine() { zle expand_abbreviation; LBUFFER+=_; }; zle -N mine\n"
	                        "none() { LBUFFER+=+; }; zle -N none\n";
	for (const std::string& rc : {own + "bindkey ' ' mine; bindkey '^@' none\nabbr gco git checkout\n",
	                              own + "abbr gco git checkout\nbindkey ' ' mine; bindkey '^@' none\n",
	                              own + "abbr gco git checkout; abbr -e gco; bindkey '^@' none; bindkey ' ' mine\n"
	                                    "abbr gco git checkout\n"}) {
		const scratch_home home{head + rc};
		shell_on_a_pty shell{home};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		line_probe line{home, shell};
		EXPECT_EQ(line.after("gco "), "git checkout_@") << rc;
		EXPECT_EQ(line.after(std::string_view{"gco\0", 4}), "gco+@") << rc;
		EXPECT_EQ(line.after("gco;"), "git checkout;@") << rc;
	}
}

// No frame has the text in the colour that the short word had: `zz` is a command here
// and `nosuch` is none.
TEST(UiPtyExecution, AnExpansionIsNeverInTheShortWordsColour) {
	for (const char* execution : kExecutionModes) {
		const scratch_home home{std::string{kRc} + "zz() { :; }\nabbr zz nosuch --flag\n"};
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << shell.seen();
		shell.type("zz");
		ASSERT_TRUE(shell.wait_for("\x1b[38;5;2mzz")) << shell.seen();
		const std::size_t from = shell.seen().size();
		shell.type(" ");
		ASSERT_TRUE(shell.wait_for("\x1b[38;5;1mnosuch")) << shell.seen();
		EXPECT_EQ(shell.seen().substr(from).find("\x1b[38;5;2m"), std::string::npos) << shell.seen().substr(from);
	}
}

// The popup is on and a suggestion stands behind the word, and both would take it
// elsewhere. The blank takes the abbreviation; nothing painted after it has either.
TEST(UiPtyExecution, AnAbbreviationGoesBeforeThePopupAndTheSuggestion) {
	for (const char* execution : kExecutionModes) {
		const std::string where = mode_name(execution);
		const scratch_home home{std::string{kRc} + line_probe::rc + "gconfirm() { :; }; gcolumn() { :; }\n"};
		home.write_config("init.lua", "lesh.complete{ menu = 'popup', auto = true }\n"
		                              "lesh.abbr{ gco = 'git checkout', zqab = 'git status' }\n");
		shell_on_a_pty shell{home, "xterm-256color", execution};
		ASSERT_TRUE(shell.wait_for(kPrompt)) << where << shell.seen();
		shell.type("gconfirm suggested-$((1 + 1))\r");
		ASSERT_TRUE(shell.wait_for(kPrompt, 2)) << where << shell.seen();
		shell.type("gco");
		ASSERT_TRUE(shell.wait_for("lumn")) << where << shell.seen();
		shell.drain_for(std::chrono::milliseconds{300});
		const std::size_t from = shell.seen().size();
		shell.type(" ");
		shell.drain_for(std::chrono::milliseconds{500});
		const std::string painted = shell.seen().substr(from);
		EXPECT_NE(painted.find("checkout"), std::string::npos) << where << painted;
		EXPECT_EQ(painted.find("suggested"), std::string::npos) << where << painted;
		EXPECT_EQ(painted.find("lumn"), std::string::npos) << where << painted;
		line_probe line{home, shell};
		EXPECT_EQ(line.after(""), "git checkout @") << where;
		// The row that is the abbreviation is taken as it is, and the blank expands it.
		EXPECT_EQ(line.after("zqa\t"), "zqab@") << where;
		EXPECT_EQ(line.after("zqa\t "), "git status @") << where;
	}
}
