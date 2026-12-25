#pragma once

// A shell the tests start gets a session of its own, and nothing of that
// session outlives the test (#484). A script that makes a fifo and starts its
// reader leaves the reader behind when the shell between them dies, or when
// ctest's time limit kills the test process: a `cat done` was found days later.
//
// So a `session_leash` kills the whole session when it goes, and one watcher per
// test process does it when that process is killed: it holds the read end of a
// pipe, and the end of the pipe is the end of the tests.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <spawn.h>
#include <string>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>
#if defined(__APPLE__)
#include <libproc.h>
#endif

extern char** environ;

namespace lesh::testing {

// Every process of the session `leader` began, dead ones not yet reaped aside.
[[nodiscard]] inline std::vector<pid_t> session_members(pid_t leader) {
	std::vector<pid_t> all;
#if defined(__APPLE__)
	all.resize(static_cast<std::size_t>(std::max(::proc_listallpids(nullptr, 0), 0)) + 256);
	const int count = ::proc_listallpids(all.data(), static_cast<int>(all.size() * sizeof(pid_t)));
	all.resize(static_cast<std::size_t>(std::max(count, 0)));
#else
	std::error_code ignored;
	for (const auto& entry : std::filesystem::directory_iterator{"/proc", ignored})
		if (const int pid = std::atoi(entry.path().filename().c_str()); pid > 0)
			all.push_back(pid);
#endif
	std::erase_if(all, [&](pid_t pid) { return pid <= 0 || ::getsid(pid) != leader; });
	return all;
}

// SIGKILL until nobody is left, so what forks in between goes too. False when
// somebody is still there after ten seconds.
inline bool end_session(pid_t leader) {
	const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{10};
	for (;;) {
		const std::vector<pid_t> left = session_members(leader);
		if (left.empty())
			return true;
		for (const pid_t pid : left)
			(void)::kill(pid, SIGKILL);
		if (std::chrono::steady_clock::now() > limit)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}
}

class session_watcher {
public:
	// `leader` is alive, or no longer is.
	static void note(pid_t leader, bool alive) {
		static const int to = start();
		const pid_t word = alive ? leader : -leader;
		if (to >= 0)
			(void)!::write(to, &word, sizeof word);
	}

private:
	static int start() {
		int ends[2];
		if (::pipe(ends) != 0)
			return -1;
		(void)::fcntl(ends[1], F_SETFD, FD_CLOEXEC);
		const pid_t pid = ::fork();
		if (pid == 0) {
			// Out of the group that ctest or a Ctrl-C kills, and holding nothing
			// of the test's: neither its output nor another pipe's end.
			(void)::setsid();
			// And no child of the test's: with SIGCHLD ignored any waitpid waits
			// until no child is left.
			if (::fork() != 0)
				::_exit(0);
			const int from = ::dup2(ends[0], 0);
			for (int fd = 1; fd < 256; ++fd)
				(void)::close(fd);
			std::vector<pid_t> alive;
			pid_t word = 0;
			for (;;) {
				const ssize_t got = ::read(from, &word, sizeof word);
				if (got < 0 && errno == EINTR)
					continue;
				if (got != sizeof word)
					break;
				if (word > 0)
					alive.push_back(word);
				else
					std::erase(alive, -word);
			}
			for (const pid_t leader : alive)
				(void)end_session(leader);
			::_exit(0);
		}
		::close(ends[0]);
		while (pid > 0 && ::waitpid(pid, nullptr, 0) == -1 && errno == EINTR) {
		}
		return ends[1];
	}
};

// For a child that has called setsid, or is about to. It reaps nothing.
class session_leash {
public:
	explicit session_leash(pid_t leader) : _leader(leader) {
		if (_leader > 0)
			session_watcher::note(_leader, true);
	}
	~session_leash() {
		if (_leader <= 0)
			return;
		(void)end_session(_leader);
		session_watcher::note(_leader, false);
	}
	session_leash(const session_leash&) = delete;
	session_leash& operator=(const session_leash&) = delete;

private:
	pid_t _leader;
};

struct session_output {
	std::string out;
	int status = -1;  // as `$?` has it
};

// popen, its output and its status, with the command on a leash.
[[nodiscard]] inline session_output run_in_session(const std::string& command) {
	session_output result;
	int ends[2];
	if (::pipe(ends) != 0)
		return result;
	(void)::fcntl(ends[0], F_SETFD, FD_CLOEXEC);
	(void)::fcntl(ends[1], F_SETFD, FD_CLOEXEC);
	posix_spawn_file_actions_t actions;
	posix_spawnattr_t attributes;
	::posix_spawn_file_actions_init(&actions);
	::posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO);
	::posix_spawnattr_init(&attributes);
	::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);
	std::string text = command;
	char sh[] = "sh";
	char dash_c[] = "-c";
	char* const argv[] = {sh, dash_c, text.data(), nullptr};
	pid_t pid = -1;
	const int error = ::posix_spawn(&pid, "/bin/sh", &actions, &attributes, argv, environ);
	::posix_spawn_file_actions_destroy(&actions);
	::posix_spawnattr_destroy(&attributes);
	::close(ends[1]);
	if (error != 0) {
		::close(ends[0]);
		return result;
	}
	const session_leash leash{pid};
	char chunk[4096];
	for (;;) {
		const ssize_t got = ::read(ends[0], chunk, sizeof chunk);
		if (got > 0)
			result.out.append(chunk, static_cast<std::size_t>(got));
		else if (got == 0 || errno != EINTR)
			break;
	}
	::close(ends[0]);
	int raw = 0;
	while (::waitpid(pid, &raw, 0) == -1 && errno == EINTR) {
	}
	result.status = WIFEXITED(raw) ? WEXITSTATUS(raw) : 128 + WTERMSIG(raw);
	return result;
}

} // namespace lesh::testing
