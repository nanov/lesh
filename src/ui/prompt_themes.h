#pragma once

// `leshper prompt` (#514): the prompt themes as a list, and one drawn for the
// current folder. The shell it is asked in keeps its prompt: a shipped theme is
// rendered by an engine made for the call, and a user's file runs in a Lua state
// made for it, as in `leshper lua check`.

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "lua/locations.h"

#include <string_view>

namespace lesh::runtime {
class shell_state;
}
namespace lesh::ui::prompt {
class engine;
}

namespace lesh::ui {

// A line per theme, the shipped ones first and `*` at the one that `live` shows.
void list_prompt_themes(const runtime::shell_state& live, std::string_view config,
                        tl::small_string& out);

// The left prompt of `name` into `out`, with a newline. False with the reason in
// `error`. `install` adds the modules that are not the engine's own.
bool show_prompt_theme(const runtime::shell_state& live, const lua::locations& where,
                       void (*install)(prompt::engine&), std::string_view name,
                       tl::small_string& out, tl::small_string& error);

} // namespace lesh::ui
