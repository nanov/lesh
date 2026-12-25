#pragma once

// Whether a NUL ever came into a value (#471): `$'\0'`, `$(find -print0)`,
// `read -d x`. False in nearly every shell, so the one place that must look for
// NULs in a command's words, build_argv, tests this first.

#include "substrate/collate.h"

#include <cstring>
#include <cstring>
#include <string_view>

namespace lesh::runtime {

inline bool nul_in_values = false;

[[nodiscard]] inline bool holds_nul(std::string_view text) noexcept {
	if (text.size() < 16) {  // most values: sooner looked at than memchr is called
		for (const char c : text)
			if (c == '\0')
				return true;
		return false;
	}
	return std::memchr(text.data(), '\0', text.size()) != nullptr;
}
// For what a builtin reads from outside before it stores it.
inline void note_value(std::string_view text) noexcept {
	if (!nul_in_values && holds_nul(text)) [[unlikely]]
		nul_in_values = true;
}

// The locale's order of two NUL-terminated values. strcoll stops at a NUL, so
// what follows an equal piece is compared after it, and the value that ends
// first comes first, as in zsh.
[[nodiscard]] inline int collate_values(std::string_view a, std::string_view b,
                                        ::locale_t locale) noexcept {
	for (;;) {
		const int c = ::strcoll_l(a.data(), b.data(), locale);
		if (c != 0)
			return c;
		const size_t end_a = a.find('\0');
		const size_t end_b = b.find('\0');
		if (end_a == std::string_view::npos || end_b == std::string_view::npos)
			return (end_a != std::string_view::npos) - (end_b != std::string_view::npos);
		a.remove_prefix(end_a + 1);
		b.remove_prefix(end_b + 1);
	}
}

} // namespace lesh::runtime
