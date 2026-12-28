#pragma once

// The user's prompt themes (#514): `<config>/prompts/NAME.lua`, a file that
// returns what `lesh.prompt.set` takes. `lesh.prompt.preset` runs one (api.cpp),
// `leshper prompt` lists and shows them (ui/prompt_themes.h). The shipped ones are
// the prompt engine's (ui/prompt/themes.h).
//
// The folder is read by a list, an unknown name's error and a Tab, and by nothing
// a start does.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <string_view>

namespace lesh::lua {

// Whether `name` can name a theme: one file name, and not a hidden one.
[[nodiscard]] bool theme_name_ok(std::string_view name) noexcept;

// `<config>/prompts/NAME.lua`; empty without a config folder.
[[nodiscard]] tl::small_string theme_path(std::string_view config, std::string_view name);

// Adds the names in `<config>/prompts`, sorted.
void own_themes(std::string_view config, tl::vector<tl::small_string>& into);

} // namespace lesh::lua
