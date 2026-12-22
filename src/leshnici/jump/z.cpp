#include "leshnici/jump/z.h"

#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "runtime/diagnostic.h"

#include <cstdio>
#include <span>
#include <string_view>

#include <sys/stat.h>

namespace lesh::leshnici {

namespace {

// `cd -- target` through the shell's own `cd`, so PWD, OLDPWD, `-L` and every
// diagnostic are cd's. The visit is not scored here: the host scores one when
// it sees `$PWD` change at its command boundary, as it does for any `cd`.
runtime::builtin_result change_to(runtime::shell_state& state, std::string_view target) {
	char cd[] = "cd";
	char dashes[] = "--";
	tl::small_string operand{target};
	char* argv[] = {cd, dashes, operand.data(), nullptr};
	runtime::builtin_result out;
	if (!runtime::try_run_builtin(state, argv, out, false))
		return {1, runtime::control_flow::normal, 1, runtime::failure_kind::operational};
	return out;
}

runtime::builtin_result failed() {
	return {1, runtime::control_flow::normal, 1, runtime::failure_kind::operational};
}

// For `help z` only: `z` reads its operands by zoxide's branches below, not by
// a parse, because a word may begin with `-`.
struct z_opts {
	bool list = false;   // -l
};

constexpr auto kZ = args::spec<z_opts>(
	args::option{'l', args::field<&z_opts::list>}
		.help("list the directories matching WORD... with their scores, best first"));

[[nodiscard]] bool is_directory(const char* path) noexcept {
	struct ::stat st{};
	return ::stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

} // namespace

void usage_z(const args::sink& out) {
	args::write_usage(out, "z", kZ);
}

runtime::builtin_result builtin_z(runtime::shell_state& state, const runtime::builtin_context& ctx, char** argv) {
	std::size_t count = 0;
	while (argv[count + 1] != nullptr)
		++count;
	char** const args = argv + 1;

	// zoxide's `__zoxide_z`, branch for branch.
	if (count == 0) {
		std::string_view home;
		if (!state.lookup("HOME", home) || home.empty()) {
			runtime::report("z: HOME not set");
			return failed();
		}
		return change_to(state, home);
	}
	const std::string_view first{args[0]};
	if (count == 1 && first == "-") {
		std::string_view previous;
		if (!state.lookup("OLDPWD", previous) || previous.empty()) {
			runtime::report("z: OLDPWD not set");
			return failed();
		}
		return change_to(state, previous);
	}
	// A directory that `cd` would take as it is: relative to here, or absolute.
	// zoxide asks by running `cd` in a subshell, which also follows `CDPATH`;
	// lesh asks `stat`, so a `CDPATH`-only name is a query instead.
	if (count == 1 && first != "-l" && is_directory(args[0]))
		return change_to(state, first);
	if (count == 2 && first == "--")
		return change_to(state, args[1]);

	const bool list = first == "-l";
	tl::vector<std::string_view> words;
	for (std::size_t i = (list || first == "--") ? 1 : 0; i < count; ++i)
		words.emplace_back(args[i]);

	runtime::directory_console* const directories = state.directories();
	if (directories == nullptr) {
		runtime::report("z: no directory store in this shell");
		return failed();
	}
	if (list) {
		tl::small_string out;
		directories->list({words.data(), words.size()}, out);
		(void)ctx.out(out.data(), out.size());
		return {0};
	}

	std::string_view here;
	if (!state.lookup("PWD", here))
		here = {};
	tl::small_string target;
	switch (directories->best({words.data(), words.size()}, here, target)) {
	case runtime::directory_console::outcome::found:
		return change_to(state, target);
	case runtime::directory_console::outcome::no_match:
		runtime::report("z: no match found");
		return failed();
	case runtime::directory_console::outcome::only_excluded:
		runtime::report("z: you are already in the only match");
		return failed();
	}
	return failed();
}

void usage_zi(const args::sink& out) {
	args::write_usage(out, "zi", std::span<const args::option>{});
}

runtime::builtin_result builtin_zi(runtime::shell_state& state, const runtime::builtin_context&, char** argv) {
	// zoxide's `__zoxide_zi`: every operand is a word of the initial query
	// (`zoxide query --interactive -- "$@"`); a leading `--` only separates.
	char** at = argv + 1;
	if (*at != nullptr && std::string_view{*at} == "--")
		++at;
	tl::vector<std::string_view> words;
	for (; *at != nullptr; ++at)
		words.emplace_back(*at);

	runtime::directory_console* const directories = state.directories();
	if (directories == nullptr) {
		runtime::report("zi: no directory store in this shell");
		return failed();
	}
	tl::small_string target;
	switch (directories->pick({words.data(), words.size()}, target)) {
	case runtime::directory_console::pick_outcome::picked:
		return change_to(state, target);
	case runtime::directory_console::pick_outcome::cancelled:
		// Silent, as zoxide's `zi` is when fzf is left without a pick.
		return failed();
	case runtime::directory_console::pick_outcome::no_match:
		runtime::report("zi: no match found");
		return failed();
	case runtime::directory_console::pick_outcome::no_terminal:
		runtime::report("zi: no terminal to pick on");
		return failed();
	}
	return failed();
}

} // namespace lesh::leshnici
