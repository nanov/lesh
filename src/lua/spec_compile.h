#pragma once

// A LUA TABLE INTO A COMMAND SPEC (#407, ADR-0026).
//
// `lesh.complete.provider(name, table)` keeps the table and compiles it here
// on the command's first Tab - one walk, in one crossing, into the flat spec
// the completer reads (`spec/command_spec.h`) - and never walks it again. The
// functions it holds stay Lua's: each is referenced, and its position in
// `functions` is the id the spec's value carries for its escape hatch.
//
// THE SHAPE is the owner's decision on #407 (2026-12-22), #308's form grown to
// the whole model. A node - the table itself, or a subcommand's - has:
//
//   options     a list of entries: `"--quiet"`; `{ "-v", "--verbose",
//               "say more", arg = V, repeatable = true, persistent = true,
//               excludes = { "-q" } }` (the leading strings that start with
//               `-` are spellings, the next string the description, or
//               `desc =`); or `["--force"] = "overwrite"`.
//   positional  a list of values, one per operand.
//   args        the value of every operand past them.
//   commands    `{ name = { desc = ..., <a node's fields> } }`, to any depth.
//
// A VALUE V is a list of words (`"x"`, `{ "x", "description" }`, `x = "..."`),
// a source's name (`"file"`, `"dir"`, `"branch"`, ... - `kSourceWords`), a
// function (the escape hatch, called at Tab as a provider is), or `{ type =
// source or list of them, choices = words, placeholder = "N" }`.
//
// Every key is checked: an unknown one is an error, with the path to it
// (`commands.build.options[2]: unknown field 'repeat'`).
//
// ONE SUBTREE AT A TIME (#407 phase 3). A `commands` table of more than
// `kEagerCommands` entries compiles each entry to its name and description
// only, a `node_deferred` node, unless its path is in `expanded` (the names
// from the command down, joined by `\x1f`): the owner adds a path on the first
// Tab that descends into it and compiles again. A mistake inside a deferred
// subtree is reported when a Tab first descends into it.

#include "spec/command_spec.h"
#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

#include <cstddef>
#include <span>
#include <string_view>

struct lua_State;

namespace lesh::lua {

// The table at `index` as `command`'s spec, or null with `error` saying why.
// Raises nothing; references every function it keeps into `functions`.
inline constexpr std::size_t kEagerCommands = 16;

[[nodiscard]] tl::unique<spec::command_spec> compile_spec(
	lua_State* L, int index, std::string_view command, tl::vector<int>& functions,
	tl::small_string& error, std::span<const tl::small_string> expanded = {});

// The `index`th name a value's source is spelled by, or empty past the last: for
// the types file (#287).
[[nodiscard]] std::string_view source_name(std::size_t index) noexcept;

} // namespace lesh::lua
