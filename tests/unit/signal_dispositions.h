#pragma once

// The process's signal dispositions, for the tests that change them (#480).
//
// An in-process shell that sets a trap, or takes the interactive defaults,
// changes the whole test binary, and every child a later case starts inherits
// what it ignores. A SIGTERM left ignored made a case that ends its child with
// one wait sixty seconds for a `sleep 60`, a thousand cases later.
//
// The listener test_main.cpp installs fails the case that ends with a signal
// handled differently, or blocked where it was not, and puts it back.

#include <gtest/gtest.h>

#include <csignal>
#include <string>

namespace lesh::testing {

class signal_disposition_listener : public ::testing::EmptyTestEventListener {
public:
	void OnTestStart(const ::testing::TestInfo&) override {
		for (int signo = 1; signo < NSIG; ++signo)
			_known[signo] = ::sigaction(signo, nullptr, &_before[signo]) == 0;
		::sigprocmask(SIG_SETMASK, nullptr, &_mask);
	}

	void OnTestEnd(const ::testing::TestInfo& info) override {
		std::string changed;
		for (int signo = 1; signo < NSIG; ++signo) {
			struct sigaction now {};
			// Every shell_state catches SIGPIPE for good (#233), and a caught
			// signal is at its default again in what the process execs.
			if (signo == SIGPIPE && _before[signo].sa_handler == SIG_DFL &&
			    ::sigaction(signo, nullptr, &now) == 0 && now.sa_handler != SIG_IGN)
				continue;
			if (!_known[signo] || ::sigaction(signo, nullptr, &now) != 0 ||
			    now.sa_handler == _before[signo].sa_handler)
				continue;
			changed += " signal " + std::to_string(signo) + " was " +
			           named(_before[signo].sa_handler) + " and is " + named(now.sa_handler) + ";";
			::sigaction(signo, &_before[signo], nullptr);
		}
		sigset_t mask;
		::sigprocmask(SIG_SETMASK, nullptr, &mask);
		for (int signo = 1; signo < NSIG; ++signo) {
			const bool blocked = sigismember(&mask, signo) == 1;
			if (blocked != (sigismember(&_mask, signo) == 1))
				changed += " signal " + std::to_string(signo) +
				           (blocked ? " is left blocked;" : " is left unblocked;");
		}
		if (changed.empty())
			return;
		::sigprocmask(SIG_SETMASK, &_mask, nullptr);
		ADD_FAILURE() << info.test_suite_name() << "." << info.name()
		              << " did not restore the signals it changed:" << changed << " (#480)";
	}

private:
	static const char* named(void (*handler)(int)) {
		return handler == SIG_DFL ? "at its default" : handler == SIG_IGN ? "ignored" : "caught";
	}

	struct sigaction _before[NSIG] = {};
	bool _known[NSIG] = {};
	sigset_t _mask = {};
};

} // namespace lesh::testing
