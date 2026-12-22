#pragma once

// A LUA TABLE INTO A COMMAND SPEC (#407 phase 1, ADR-0026).
//
// `lesh.complete.provider(name, table)` keeps the table and compiles it here
// on the command's first Tab - one walk, in one crossing, into the flat spec
// the completer reads (`spec/command_spec.h`) - and never walks it again. The
// functions it holds stay Lua's: each is referenced, and its position in
// `functions` is the id the spec's value carries for its escape hatch.
//
// THE SHAPE is #308's declarative form, `{ options = ..., args = ... }`:
//
//   options  a list of option labels: `"--quiet"`, `{ "-v", "verbose" }` or
//            `{ "-v", description = "verbose" }`, or `["--force"] = "overwrite"`.
//   args     what every operand is: a list of words in the same forms, a
//            function (the escape hatch: called at Tab as a provider is), or
//            `"files"`, `"dirs"` / `"directories"`, `"commands"`. Absent: the
//            operands pass to the next tier.
//
// The full model's surface - subcommands, option values, positional slots,
// named sources - is NOT decided (#407); this compiles what #308 shipped.

#include "spec/command_spec.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <string_view>

struct lua_State;

namespace lesh::lua {

// The table at `index` as `command`'s spec, or null with `error` saying why.
// Raises nothing; references every function it keeps into `functions`.
[[nodiscard]] tl::unique<spec::command_spec> compile_spec(lua_State* L, int index,
                                                          std::string_view command,
                                                          tl::vector<int>& functions,
                                                          tl::small_string& error);

} // namespace lesh::lua
