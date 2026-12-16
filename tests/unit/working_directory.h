#pragma once

// The process's working directory, for tests that move it (#257).
//
// `cd` in an in-process shell is a chdir of the WHOLE test binary, and every
// later case inherits it. One that leaves the process inside a temp directory
// it then removes makes getcwd fail for everything after it - on Linux outright,
// on macOS through a path that no longer resolves - and the failure shows up in
// whichever unrelated case the filter happens to run next.
//
// Two halves: a guard a case declares, and the listener test_main.cpp installs
// that fails any case which ends somewhere other than where it started.

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <system_error>

namespace lesh::testing {

// Where the process is now, or empty when getcwd fails (a deleted directory).
[[nodiscard]] inline std::string current_directory() {
	std::error_code error;
	const std::filesystem::path here = std::filesystem::current_path(error);
	return error ? std::string{} : here.string();
}

// Puts the working directory back however the scope ends.
class working_directory_guard {
public:
	working_directory_guard() : _saved(std::filesystem::current_path()) {}
	~working_directory_guard() {
		std::error_code ignored;
		std::filesystem::current_path(_saved, ignored);
	}

	working_directory_guard(const working_directory_guard&) = delete;
	working_directory_guard& operator=(const working_directory_guard&) = delete;

	[[nodiscard]] const std::filesystem::path& saved() const noexcept { return _saved; }

private:
	std::filesystem::path _saved;
};

// Records the working directory as each case starts and FAILS the case if it
// ends anywhere else, naming the case and both directories. Then it puts the
// directory back, so one leak is one failure rather than a cascade through
// every case after it.
//
// The failure lands on the case itself: gtest fires OnTestEnd in REVERSE
// listener order, so a listener appended after the default printer runs before
// it, while the case is still the current one, and the printer reports it as
// FAILED rather than OK.
class working_directory_listener : public ::testing::EmptyTestEventListener {
public:
	void OnTestStart(const ::testing::TestInfo&) override { _before = current_directory(); }

	void OnTestEnd(const ::testing::TestInfo& info) override {
		const std::string after = current_directory();
		if (after == _before)
			return;
		ADD_FAILURE() << info.test_suite_name() << "." << info.name()
		              << " changed the working directory and did not restore it: it started in '"
		              << _before << "' and ended in '"
		              << (after.empty() ? std::string{"<a deleted directory>"} : after)
		              << "' (#257; declare a lesh::testing::working_directory_guard)";
		std::error_code ignored;
		std::filesystem::current_path(_before, ignored);
	}

private:
	std::string _before;
};

} // namespace lesh::testing
