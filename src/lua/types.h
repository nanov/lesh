#pragma once

// The LuaLS definitions of `lesh.*` before their name lists are filled in
// (#287): src/lua/types.lua, embedded as text by embed_bytecode.cpp and expanded
// by src/ui/lua_types.cpp when `leshper lua types` runs.

#include <string_view>

namespace lesh::lua {

extern const std::string_view kTypesSource;

} // namespace lesh::lua
