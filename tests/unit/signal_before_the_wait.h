#pragma once

// A signal raised between a wait's last look at the flags and its system call
// (#472): exactly there, through g_before_blocking, which debug builds have.

#ifndef NDEBUG

#include "runtime/signals.h"

#include <csignal>
#include <fcntl.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace lesh::testing {

// Raises `signo` once, at the `at`-th wait after its trap is set; it must be at its
// default action before that. At the wait after
// that it gives `fifo` a writer, so that a second open of it succeeds. A
// watchdog kills the process if a wait goes on for good: a failure, not a hang.
class signal_before_the_wait {
public:
	explicit signal_before_the_wait(int signo, std::string fifo = {}, int at = 1) {
		_signo = signo;
		_waits = at;
		_fifo = std::move(fifo);
		const pid_t parent = ::getpid();
		_watchdog = ::fork();
		if (_watchdog == 0) {
			::sleep(30);
			(void)::kill(parent, SIGKILL);
			::_exit(0);
		}
		runtime::g_before_blocking = &here;
	}
	~signal_before_the_wait() {
		runtime::g_before_blocking = nullptr;
		if (_writer >= 0)
			::close(std::exchange(_writer, -1));
		if (_watchdog <= 0)  // -1 would be every process of the user
			return;
		(void)::kill(_watchdog, SIGKILL);
		int status = 0;
		(void)::waitpid(_watchdog, &status, 0);
	}
	signal_before_the_wait(const signal_before_the_wait&) = delete;
	signal_before_the_wait& operator=(const signal_before_the_wait&) = delete;
	[[nodiscard]] static bool raised() { return _signo == 0; }

private:
	static void here() {
		// The kernel is asked: g_caught may hold a bit of an earlier test, whose
		// guard put the disposition back behind the shell's back.
		struct sigaction now {};
		if (_signo != 0) {
			if (::sigaction(_signo, nullptr, &now) == 0 && now.sa_handler != SIG_DFL &&
			    --_waits == 0)
				(void)::raise(std::exchange(_signo, 0));
		} else if (_writer < 0 && !_fifo.empty())
			_writer = ::open(_fifo.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
	}
	static inline int _signo = 0;
	static inline int _waits = 0;
	static inline int _writer = -1;
	static inline std::string _fifo;
	pid_t _watchdog = -1;
};

} // namespace lesh::testing

#endif
