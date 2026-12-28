#pragma once

// The prompt verbs `lesh.prompt` calls (#260). `lesh_lua` sits below the
// prompt engine and cannot link them, so whoever builds a Lua runtime with a
// prompt - the session, and `leshper lua check`'s scratch world - hands this
// one table over (#316: there were two copies).

#include "lua/callbacks.h"
#include "ui/prompt/abi.h"

namespace lesh::ui {

inline constexpr lua::prompt_abi kLuaPromptVerbs{
	&lesh_prompt_module_register, &lesh_prompt_write, &lesh_prompt_arg, &lesh_prompt_last_status,
	&lesh_prompt_set_surfaces, &lesh_prompt_save_surface, &lesh_prompt_save_module, &lesh_prompt_restore,
	&lesh_prompt_discard, &lesh_prompt_module_name, &lesh_prompt_theme, &lesh_prompt_note_theme,
};

} // namespace lesh::ui
