#pragma once

// `leshper lua types` (#287): the Lua API's definitions for lua-language-server.
//
// ONE SOURCE, src/lua/types.lua, holds the annotations; the names that come in
// lists - options, keys, actions, keymaps, theme slots, events, prompt modules,
// a spec's sources - are filled in here from the tables the API itself reads.
// Filled in when the command runs rather than at build time: the lists live in
// the shell's own registries, and the binary carries 53 KB of text instead of
// 91. Nothing here, that text included, is touched until then.
//
// Only what lesh ships is listed. An action, a keymap or a prompt module of the
// user's own config is typed by the string fallback beside each list, so the
// file does not change with the config.

#include "leshtl/small_string.h"

#include <string_view>

namespace lesh::runtime {
class shell_state;
}
namespace lesh::ui::prompt {
class engine;
}

namespace lesh::ui {

// The definitions, as `lesh.lua` holds them. `install` is the shipped prompt
// modules' installer, or null.
[[nodiscard]] tl::small_string lua_types(void (*install)(prompt::engine&));

// Writes `lesh.lua` and `sound.lua` into `${XDG_DATA_HOME:-~/.local/share}/lesh/types`,
// each only when its content differs, and with `luarc` a `.luarc.json` into
// `config` unless there is one. A line per file into `out`. False with `error`
// set when a file could not be written.
bool install_lua_types(const runtime::shell_state& shell, std::string_view config,
                       void (*install)(prompt::engine&), bool luarc, tl::small_string& out,
                       tl::small_string& error);

} // namespace lesh::ui
