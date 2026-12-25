#pragma once

// Whether a NUL ever came into a value (#471): `$'\0'`, `$(find -print0)`,
// `read -d x`. False in nearly every shell, so the one place that must look for
// NULs in a command's words, build_argv, tests this first.

#include <cstring>
#include <string_view>

namespace lesh::runtime {

inline bool nul_in_values = false;
// zsh's posixstrings: a `$'...'` ends at a NUL, and what is after it is lost.
inline bool strings_end_at_nul = false;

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

} // namespace lesh::runtime
