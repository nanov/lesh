#pragma once

// The Lua half of the `lesh` table (#276, ADR-0013): `lesh.opt`, `lesh.var`,
// `lesh.env` and `lesh.alias`, written over `lesh.api` (api.h). The source is
// src/lua/prelude.lua, compiled to LuaJIT bytecode at build time
// (embed_bytecode.cpp); bindings.cpp loads it on the first touch of any of the
// five.

#include <string_view>

namespace lesh::lua {

extern const std::string_view kPrelude;

} // namespace lesh::lua
