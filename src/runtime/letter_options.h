#pragma once

// The options of a module's builtin, read as zsh reads them: single letters,
// together or apart, `-s value` or `-svalue`, up to `--`, `-` or an operand.

#include "runtime/diagnostic.h"

#include <array>
#include <string_view>

namespace lesh::runtime {

class letter_options {
public:
	// Moves `at` past the options. False, reported, for a letter in neither list.
	// With `digits`, `-5` is an operand.
	[[nodiscard]] bool read(std::string_view who, char**& at, std::string_view plain,
	                        std::string_view valued, bool digits = false) {
		for (; *at != nullptr && (*at)[0] == '-'; ++at) {
			const char* c = *at + 1;
			if (*c == '\0' || (*c == '-' && c[1] == '\0')) {
				++at;
				return true;
			}
			if (digits && *c >= '0' && *c <= '9')
				return true;
			for (; *c != '\0'; ++c) {
				if (plain.find(*c) != std::string_view::npos) {
					_given[index(*c)] = "";
					continue;
				}
				if (valued.find(*c) == std::string_view::npos) {
					report_zsh(who, "bad option: -%c", *c);
					return false;
				}
				const char letter = *c;
				const char* const value = c[1] != '\0' ? c + 1 : *++at;
				if (value == nullptr) {
					report_zsh(who, "argument expected: -%c", letter);
					return false;
				}
				_given[index(letter)] = value;
				break;
			}
		}
		return true;
	}

	[[nodiscard]] bool has(char letter) const noexcept { return _given[index(letter)] != nullptr; }
	[[nodiscard]] const char* value(char letter) const noexcept { return _given[index(letter)]; }

private:
	static constexpr std::size_t index(char c) noexcept { return static_cast<unsigned char>(c) & 127u; }
	std::array<const char*, 128> _given{};
};

} // namespace lesh::runtime
