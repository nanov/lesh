#pragma once

// THE COMMANDS THAT ARE SHELL FUNCTIONS (#418): `take`, `extract`,
// `clipcopy`, `clippaste`, `copyfile` and `copypath`, as oh-my-zsh has them,
// written for lesh in src/runtime/functions. Their rows in
// the extension table say `own_function`, so the first call reads the function
// in, and before it there is only the row. A function or an alias of the
// config's comes first, as before any builtin, and so does a program in PATH:
// many people have an `extract` of their own there.

#include "runtime/builtins.h"
#include "runtime/shell_state.h"

#include <span>
#include <string_view>

namespace lesh::leshnici {

// Whether PATH has a program of the command's name.
[[nodiscard]] bool program_comes_first(const runtime::shell_state& state, char** argv,
                                       std::span<const std::string_view> assignments);

// What the rows have for a body, for a caller that runs builtins and nothing
// else: says so and answers 1.
[[nodiscard]] runtime::builtin_result only_a_function(runtime::shell_state& state,
                                                      const runtime::builtin_context& ctx,
                                                      char** argv);
void usage_clipcopy(const args::sink& out);
void usage_clippaste(const args::sink& out);
void usage_copyfile(const args::sink& out);
void usage_copypath(const args::sink& out);
void usage_extract(const args::sink& out);
void usage_take(const args::sink& out);
void usage_git_current_branch(const args::sink& out);
void usage_git_develop_branch(const args::sink& out);
void usage_git_main_branch(const args::sink& out);

} // namespace lesh::leshnici
