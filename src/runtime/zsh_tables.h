#pragma once

// ZSH'S NAMED DIRECTORIES (#444): `hash -d name=dir`, read as `~name` and
// written back as `~name` by `%~`, `dirs`, `print -D` and `${(D)x}`.
//
// AND ITS USER MATH FUNCTIONS: `functions -M name`, called as `name(args)` in
// arithmetic. The evaluator learns that there are any from one mode bit
// (arith_calls), so an expression in a shell without one asks nothing.
//
// BEHIND ONE POINTER of shell_state's that stays null until the first entry is
// made, so a shell that uses neither pays one null test where a `~name` is
// read or a path is shortened, and nothing at startup.
//
// A LAYER SAVES THE WHOLE TABLE at its first write in it (shell_state's
// layer_frame): the tables are small and seldom written, so a copy is simpler
// than a record per name and costs a `$( )` that writes none of it nothing.

#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"
#include "runtime/prompt_escapes.h"
#include "runtime/zsh_modules.h"

#include <cstdint>
#include <string_view>

namespace lesh::runtime {

// Where an entry came from. zsh's interactive shell also remembers the
// parameters and the users a `~name` found, so that `%~` says `~name`
// afterwards. A parameter's entry is read through the parameter each time, so
// no assignment has to tell the table anything.
enum class directory_source : uint8_t { given, parameter, user };

struct named_directory {
	tl::small_string name;
	tl::small_string path;
	directory_source source = directory_source::given;
};

// `functions -M[s] name min max shell_function`. `max` -1 is no limit, and an
// empty `shell_function` is the name itself. `string` hands the function the
// text between the parentheses as its one argument.
struct math_function {
	tl::small_string name;
	tl::small_string shell_function;
	int min = 0;
	int max = -1;
	bool string = false;
	uint8_t native = 0;  // a function of zsh/mathfunc: its place there, plus one
};

// How a call ended: `left` when the shell is leaving from inside it - `exit`,
// errexit, an interrupt - so the expression has no value and no report.
enum class math_call_end : uint8_t { ok, no_shell_function, left };

// `zstyle` (#372): a style's values under each pattern, the most specific first
// and those of one weight in the order they were set.
struct style_values {
	tl::small_string pattern;
	uint64_t weight = 0;
	bool eval = false;  // `-e`: code that sets `reply`
	tl::vector<tl::small_string> values;
};
struct zsh_style {
	tl::small_string name;
	tl::vector<style_values> patterns;
};

struct zsh_tables {
	LESH_TL_CLASS_HEAP
	// Sorted by name, which is also the order `hash -d` lists.
	tl::vector<named_directory> directories;
	// Newest first, zsh's order for the listing. A handful at most, so a
	// lookup reads them all.
	tl::vector<math_function> math;
	static constexpr std::size_t kSystemModule = find_zsh_module("zsh/system");
	static constexpr std::size_t kMathModule = find_zsh_module("zsh/mathfunc");
	static constexpr std::uint64_t kSystemMath = math_features(kSystemModule);
	[[nodiscard]] bool has_math() const noexcept {
		return !math.empty() || modules.on[kMathModule] != 0 ||
		       (modules.on[kSystemModule] & kSystemMath) != 0;
	}
	// `zmodload`'s (#347): what is on, and the autoloads of what lesh has not.
	module_state modules;
	tl::vector<module_autoload> autoloads;
	tl::vector<zsh_style> styles;  // sorted by name
	tl::vector<int> locks;         // `zsystem flock`'s descriptors
	prompt_attributes shown;       // on where the last `print -P` ended
	std::array<uint16_t, 3> random_seed{};  // rand48()'s, all zero before the first
};

// What a path is written under after a `~`: $HOME with no name, or a named
// directory with its name.
struct directory_base {
	std::string_view path;
	std::string_view name;
};

// Whether `path` is `base` or something below it, zsh's dircmp. A base of `/`,
// a relative one or one with a slash at its end covers nothing.
[[nodiscard]] constexpr bool under_directory(std::string_view path,
                                             std::string_view base) noexcept {
	return base.size() > 1 && base.front() == '/' && base.back() != '/' &&
	       path.starts_with(base) && (path.size() == base.size() || path[base.size()] == '/');
}

} // namespace lesh::runtime
