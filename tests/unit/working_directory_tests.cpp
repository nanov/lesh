// The working-directory listener test_main.cpp installs (#257), driven by hand.

#include "temp_path.h"
#include "working_directory.h"

#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <filesystem>

namespace {

const ::testing::TestInfo& this_case() {
	return *::testing::UnitTest::GetInstance()->current_test_info();
}

} // namespace

TEST(WorkingDirectoryListener, FailsACaseThatEndsInAnotherDirectoryAndPutsItBack) {
	const lesh::testing::working_directory_guard guard;
	const std::string origin = lesh::testing::current_directory();
	lesh::testing::working_directory_listener listener;
	const lesh::testing::temp_path elsewhere;

	listener.OnTestStart(this_case());
	std::filesystem::current_path(elsewhere.dir());
	EXPECT_NONFATAL_FAILURE(listener.OnTestEnd(this_case()),
	                        "FailsACaseThatEndsInAnotherDirectoryAndPutsItBack changed the "
	                        "working directory");
	EXPECT_EQ(lesh::testing::current_directory(), origin);
}

TEST(WorkingDirectoryListener, SaysSoWhenTheCaseEndedInADeletedDirectory) {
	const lesh::testing::working_directory_guard guard;
	lesh::testing::working_directory_listener listener;

	listener.OnTestStart(this_case());
	{
		const lesh::testing::temp_path doomed;
		std::filesystem::current_path(doomed.dir());
	}
	EXPECT_NONFATAL_FAILURE(listener.OnTestEnd(this_case()), "<a deleted directory>");
}

TEST(WorkingDirectoryListener, IsSilentForACaseThatRestoredItsDirectory) {
	lesh::testing::working_directory_listener listener;
	const lesh::testing::temp_path elsewhere;

	listener.OnTestStart(this_case());
	{
		const lesh::testing::working_directory_guard guard;
		std::filesystem::current_path(elsewhere.dir());
	}
	listener.OnTestEnd(this_case());   // a failure here would fail this case
}
