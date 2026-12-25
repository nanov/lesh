#pragma once

// THE FUNCTIONS LESH BRINGS ITSELF (#418): is-at-least, add-zsh-hook, zmv and
// the like, which a .zshrc autoloads and zsh ships as files. Written for lesh,
// not copied from zsh, in src/runtime/functions. `autoload` looks here for a
// name no directory of $fpath has, so a file of the user's comes first, and
// nothing here is read before that. A name that is not here either comes from
// the functions folder of an installed zsh, which then joins $fpath (find_function_file).

#include <cstddef>
#include <string_view>

namespace lesh::runtime {

struct own_function {
	std::string_view name;
	std::string_view text;  // the function's body
};
extern const own_function kOwnFunctions[];
extern const std::size_t kOwnFunctionCount;

// What `whence -v` names as the file such a function is from.
inline constexpr std::string_view kOwnFunctionFile = "lesh";

// The body of lesh's own `name`, or empty.
[[nodiscard]] inline std::string_view own_function_text(std::string_view name) noexcept {
	if (name == "zcp" || name == "zln")  // zmv, which looks at its name
		name = "zmv";
	for (std::size_t i = 0; i < kOwnFunctionCount; ++i)
		if (kOwnFunctions[i].name == name)
			return kOwnFunctions[i].text;
	return {};
}

} // namespace lesh::runtime
