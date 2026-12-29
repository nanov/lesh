// The release binary's stubs over libSystem (#435, src/lazy_libsystem.c). Each
// case empties the slots it is about and calls through them again. Debug has no
// stubs - the sanitizers need dyld's binding - so the suite is release only.
#if defined(LESH_LAZY_TABLE) && defined(__APPLE__) && defined(__aarch64__)

#include "runtime/signals.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string_view>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern "C" {
struct lazy_row {
	const char* name;
	void** slot;
};
extern const lazy_row lesh_lazy_table[];
}

namespace {

void** slot_of(std::string_view name) {
	for (const lazy_row* r = lesh_lazy_table; r->name != nullptr; ++r)
		if (name == r->name)
			return r->slot;
	return nullptr;
}

void empty(std::string_view name) {
	void** const slot = slot_of(name);
	ASSERT_NE(slot, nullptr) << name;
	*slot = nullptr;
}

bool filled(std::string_view name) {
	void** const slot = slot_of(name);
	return slot != nullptr && *slot != nullptr;
}

} // namespace

// dyld refused a missing name at launch; a stub finds out at its first call.
TEST(LazyLibsystem, EveryNameIsInLibSystem) {
	for (const lazy_row* r = lesh_lazy_table; r->name != nullptr; ++r)
		EXPECT_NE(::dlsym(RTLD_NEXT, r->name), nullptr) << r->name;
}

TEST(LazyLibsystem, TheFirstCallKeepsEveryArgumentAndErrno) {
	empty("snprintf");
	empty("atan2");
	empty("lseek");
	char out[64];
	errno = 77;
	std::snprintf(out, sizeof out, "%d %s %.3f %c", 42, "word", 2.5, 'z');
	EXPECT_EQ(errno, 77);
	EXPECT_STREQ(out, "42 word 2.500 z");
	EXPECT_TRUE(filled("snprintf"));

	volatile double y = 1.0, x = 1.0;
	EXPECT_DOUBLE_EQ(std::atan2(y, x), std::acos(-1.0) / 4);
	EXPECT_EQ(errno, 77);

	// And the error the call itself sets is the call's.
	EXPECT_EQ(::lseek(-1, 0, SEEK_CUR), -1);
	EXPECT_EQ(errno, EBADF);

	// `errno` is a call too, and filling its slot must not ask for it.
	empty("__error");
	EXPECT_EQ(errno, EBADF);
}

// What a forked child calls before its exec is filled in the parent.
TEST(LazyLibsystem, ForkFillsWhatTheChildCalls) {
	constexpr const char* kChild[] = {"_exit",     "chdir",       "close",     "dup2", "execve",
	                                  "fcntl",     "getpid",      "getppid",   "kill", "open",
	                                  "setpgid",   "sigaction", "sigprocmask", "tcsetpgrp", "write"};
	for (const char* name : kChild)
		empty(name);
	empty("fork");
	const pid_t child = ::fork();
	if (child == 0)
		::_exit(7);
	for (const char* name : kChild)
		EXPECT_TRUE(filled(name)) << name;
	int status = 0;
	ASSERT_EQ(::waitpid(child, &status, 0), child);
	EXPECT_EQ(WEXITSTATUS(status), 7);
}

// What a signal handler calls is filled before one can be installed.
TEST(LazyLibsystem, HandlersFindTheirCallsFilled) {
	constexpr const char* kSigpipe[] = {"_exit", "pthread_sigmask", "raise"};
	for (const char* name : kSigpipe)
		empty(name);
	empty("sigaction");
	struct sigaction now {};
	ASSERT_EQ(::sigaction(SIGPIPE, nullptr, &now), 0);
	for (const char* name : kSigpipe)
		EXPECT_TRUE(filled(name)) << name;

	constexpr const char* kPrompt[] = {"getpgrp",   "getpid",    "raise", "sigaction",
	                                   "tcgetpgrp", "tcsetattr", "write"};
	for (const char* first : {"tcgetattr", "pipe"}) {
		for (const char* name : kPrompt)
			empty(name);
		empty(first);
		if (std::string_view{first} == "pipe") {
			int ends[2];
			ASSERT_EQ(::pipe(ends), 0);
			::close(ends[0]);
			::close(ends[1]);
		} else {
			struct termios modes {};
			(void)::tcgetattr(-1, &modes);
		}
		for (const char* name : kPrompt)
			EXPECT_TRUE(filled(name)) << first << ": " << name;
	}
}

// How many of the calls a trap's handler makes a new trap leaves unfilled.
int unfilled_behind_a_trap() {
	constexpr const char* kTrap[] = {"close", "dup2", "fcntl", "open"};
	for (const char* name : kTrap)
		empty(name);
	lesh::runtime::signal_state signals;
	signals.set_trap(SIGUSR1, ":");
	int missing = 0;
	for (const char* name : kTrap)
		missing += filled(name) ? 0 : 1;
	return missing;
}

// A trap's handler takes away what a wait waits for (#472). Its calls are filled once in
// a process, before its first handler (#536), so this one asks in a process of its own.
TEST(LazyLibsystem, ATrapsHandlerFindsItsCallsFilled) {
	GTEST_FLAG_SET(death_test_style, "threadsafe");
	EXPECT_EXIT(::_exit(unfilled_behind_a_trap()), ::testing::ExitedWithCode(0), "");
}

#endif
