#include "leshnici/leshnici.h"

#include "leshnici/coreutils/builtins.h"
#include "leshnici/functions/functions.h"
#include "leshnici/jump/z.h"
#include "runtime/builtins.h"
#include "runtime/shell_state.h"

#include <array>
#include <span>

namespace lesh::leshnici {

namespace {

// THE EXTENSION TABLE. `constexpr` with static storage duration, which is what
// makes handing the shell a borrowed view of it correct: there is no owner to
// free and no lifetime to outlive, so ADR-0007's rule is answered by there being
// nothing to answer.
//
// ONE LIST, NOT TWO. The runtime's core set is a registry plus a handler table
// cross-checked by a `static_assert` (#35), because there the two carry
// different facts - a kind, a home, a `command -v` spelling. Here every row
// answers the same way: regular, implemented in this library, reported by name.
// A second table would be a second thing to keep in step for no fact it could
// hold, so the name and the function are one row and `coreutils/builtins.h` is
// the human-readable index.
//
// ORDER IS ALPHABETICAL AND MEANS NOTHING ELSE. Lookup is a linear scan over
// thirteen rows, which is cheaper than any structure that would make the order
// matter; when this list is long enough for that to be false it wants a sorted
// table and a binary search, not a rearrangement.
constexpr std::array<runtime::extension_builtin, 16> kExtensionBuiltins = {{
	// The coreutils and grep are READERS (#433): they change nothing in the shell,
	// so one may stream as a pipeline's first stage without a fork.
	{.name = "cat", .fn = &coreutils::builtin_cat, .usage = &coreutils::usage_cat, .reader = true,
	 .waits = &coreutils::cat_waits},
	{.name = "clipcopy", .fn = &only_a_function, .usage = &usage_clipcopy, .own_function = true,
	 .declines = &program_comes_first},
	{.name = "clippaste", .fn = &only_a_function, .usage = &usage_clippaste, .own_function = true,
	 .declines = &program_comes_first},
	{.name = "copyfile", .fn = &only_a_function, .usage = &usage_copyfile, .own_function = true,
	 .declines = &program_comes_first},
	{.name = "copypath", .fn = &only_a_function, .usage = &usage_copypath, .own_function = true,
	 .declines = &program_comes_first},
	{.name = "extract", .fn = &only_a_function, .usage = &usage_extract, .own_function = true,
	 .declines = &program_comes_first},
	// 2: both greps' status for trouble. The one row that may be left to the
	// binary in PATH (#436).
	{.name = "grep", .fn = &coreutils::builtin_grep, .usage = &coreutils::usage_grep,
	 .write_failure = 2, .reader = true, .declines = &coreutils::grep_declines},
	{.name = "head", .fn = &coreutils::builtin_head, .usage = &coreutils::usage_head, .reader = true,
	 .waits = &coreutils::head_waits},
	// 2: GNU ls's LS_FAILURE for a write that failed (#233), where the other
	// three exit 1.
	{.name = "ls", .fn = &coreutils::builtin_ls, .usage = &coreutils::usage_ls, .write_failure = 2,
	 .reader = true},
	{.name = "tail", .fn = &coreutils::builtin_tail, .usage = &coreutils::usage_tail, .reader = true,
	 .waits = &coreutils::tail_waits},
	{.name = "take", .fn = &only_a_function, .usage = &usage_take, .own_function = true,
	 .declines = &program_comes_first},
	// zoxide's jump (#251). Not a coreutils clone, but an interactive builtin
	// with the same visibility rule, so the same table.
	{"z", &builtin_z, &usage_z},
	{"zi", &builtin_zi, &usage_zi},
	// LAST, and here only while the git pack is on (#519): what its aliases call,
	// under the names oh-my-zsh users know.
	{.name = "git_current_branch", .fn = &only_a_function, .usage = &usage_git_current_branch,
	 .own_function = true},
	{.name = "git_develop_branch", .fn = &only_a_function, .usage = &usage_git_develop_branch,
	 .own_function = true},
	{.name = "git_main_branch", .fn = &only_a_function, .usage = &usage_git_main_branch,
	 .own_function = true},
}};
constexpr std::size_t kPackFunctions = 3;

} // namespace

namespace coreutils {

runtime::waits_for operands_wait(char** operands) noexcept {
	if (*operands == nullptr)
		return runtime::waits_for::standard_input;
	for (; *operands != nullptr; ++operands)
		if (const std::string_view name{*operands};
		    name == "-" || name == "/dev/tty" || name == "/dev/stdin")
			return runtime::waits_for::standard_input;
	return runtime::waits_for::nothing;
}

} // namespace coreutils

void install_builtins(runtime::shell_state& state) {
	// The refusal is `set_extension_builtins`': it knows `kBuiltinRegistry` and
	// this side does not, which is the whole reason the check lives there. It has
	// already reported by the time it answers false, so there is nothing to add -
	// and nothing to abort, either. A shell that could not install the extension
	// set is a POSIX shell, which is a working shell.
	const std::span<const runtime::extension_builtin> all{kExtensionBuiltins};
	(void)state.set_extension_builtins(all.first(all.size() - kPackFunctions),
	                                   all.last(kPackFunctions));
}

} // namespace lesh::leshnici
