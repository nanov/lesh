#pragma once

// How a test streams a leshtl string into a gtest message (#350 stage 6b).
//
// gtest prints a value through its conversion to `std::string_view` on its own;
// this is for the explicit `<< text` a failure message writes. Tests keep the
// STL (ADR-0019), so the iostream lives here and not in src/leshtl.

#include "leshtl/small_string.h"

#include <ostream>

namespace lesh::tl {

inline std::ostream& operator<<(std::ostream& out, const small_string& text) {
	return out << text.view();
}

} // namespace lesh::tl
