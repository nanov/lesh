#pragma once

// How a test streams a leshtl string into a gtest message (#350 stage 6b).
//
// gtest prints a value through its conversion to `std::string_view` on its own;
// this is for the explicit `<< text` a failure message writes. Tests keep the
// STL (ADR-0019), so the iostream lives here and not in src/leshtl.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <ostream>
#include <string>
#include <vector>

namespace lesh::tl {

inline std::ostream& operator<<(std::ostream& out, const small_string& text) {
	return out << text.view();
}

// A vector of leshtl strings as the test's own `std::vector<std::string>`, for
// an EXPECT_EQ against a literal list (#350 stage 6c).
inline std::vector<std::string> as_std(const vector<small_string>& from) {
	std::vector<std::string> out;
	for (const small_string& one : from)
		out.emplace_back(one.view());
	return out;
}

} // namespace lesh::tl
