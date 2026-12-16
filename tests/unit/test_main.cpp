// lesh_tests' main: gtest_main's, plus the working-directory listener (#257).

#include "working_directory.h"

#include <gtest/gtest.h>

int main(int argc, char** argv) {
	::testing::InitGoogleTest(&argc, argv);
	// Appended, so it runs BEFORE the default printer at the end of a case: see
	// the note on the class.
	::testing::UnitTest::GetInstance()->listeners().Append(
		new lesh::testing::working_directory_listener);
	return RUN_ALL_TESTS();
}
