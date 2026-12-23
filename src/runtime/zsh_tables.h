#pragma once

// ZSH'S NAMED DIRECTORIES (#444): `hash -d name=dir`, read as `~name` and
// written back as `~name` by `%~`, `dirs`, `print -D` and `${(D)x}`.
//
// BEHIND ONE POINTER of shell_state's that stays null until the first entry is
// made, so a shell that names no directory pays one null test where a `~name`
// is read or a path is shortened, and nothing at startup.
//
// A LAYER SAVES THE WHOLE TABLE at its first write in it (shell_state's
// layer_frame): the table is small and seldom written, so a copy is simpler
// than a record per name and costs a `$( )` that writes none of it nothing.

#include "leshtl/heap.h"
#include "leshtl/small_string.h"
#include "leshtl/vector.h"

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

struct zsh_tables {
	LESH_TL_CLASS_HEAP
	// Sorted by name, which is also the order `hash -d` lists.
	tl::vector<named_directory> directories;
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
