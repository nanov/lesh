#pragma once

#include "leshtl/small_string.h"

#include <string_view>

namespace lesh::ui {

// `/usr/bin/git` STANDS FOR ANOTHER on macOS: the one of the developer tools in use.
// It stays the same file when they change, and without any it opens a dialog. So the
// other one is taken, or none: `there` says whether a file may be read and is there.
template <class There>
void behind_the_shim([[maybe_unused]] tl::small_string& git, [[maybe_unused]] There there) {
#ifdef __APPLE__
	if (git != "/usr/bin/git")
		return;
	git.clear();
	for (const std::string_view one : {"/var/db/xcode_select_link/usr/bin/git",
	                                   "/Applications/Xcode.app/Contents/Developer/usr/bin/git",
	                                   "/Library/Developer/CommandLineTools/usr/bin/git"}) {
		tl::small_string real{one};
		if (there(real)) {
			git = std::move(real);
			return;
		}
	}
#endif
}

} // namespace lesh::ui
