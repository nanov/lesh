#pragma once

// Where an installed zsh keeps its functions (#488). lesh brings the common ones
// itself and takes the rest, vcs_info first, from the zsh that is there. Asked
// only when `autoload` found a name nowhere else, so nothing here is hot.

#include "leshtl/string.h"
#include "leshtl/vector.h"

#include <span>
#include <string_view>

namespace lesh::runtime {

// The `share/zsh` folders zsh is installed under: the system's, Homebrew's on
// both kinds of Mac and on Linux, FreeBSD's, MacPorts' and NixOS's.
inline constexpr std::string_view kZshHomes[] = {
	"/usr/share/zsh", "/opt/homebrew/share/zsh", "/usr/local/share/zsh", "/opt/local/share/zsh",
	"/home/linuxbrew/.linuxbrew/share/zsh", "/run/current-system/sw/share/zsh"};

// The file of the function NAME under the first of HOMES that has it, or empty.
// `functions` stands in the home or in a folder named for the version there, and
// holds the files itself or, as Debian and Arch build it, in folders by subject.
// FOLDERS gets what zsh would have in $fpath for it: that one folder, or all the
// subjects', since vcs_info's parts are not all in one.
[[nodiscard]] tl::string find_installed_function(std::span<const std::string_view> homes,
                                                 std::string_view name,
                                                 tl::vector<tl::string>& folders);

// `.../share/zsh/5.9/functions`, `.../share/zsh/functions` and the subjects'
// folders below them; not site-functions.
[[nodiscard]] bool is_zsh_function_folder(std::string_view folder) noexcept;

} // namespace lesh::runtime
