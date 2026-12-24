#pragma once

// WHICH PATHS MAY BE LOOKED UP WITHOUT WAITING (#462).
//
// The last frame of an accepted line is coloured in the key's own turn, and "is
// this a command" is a question for a disk. The system's own disk answers in
// microseconds, and the command needs it to start anyway. A network mount whose
// server is gone answers after minutes, or never. This tells them apart without
// touching the second: the kernel's mount table is in memory, and a path is
// walked a component at a time, symbolic links included, stopping at the first
// one a refused filesystem is mounted on.
//
// REFUSED: network filesystems, FUSE, automounter triggers, and on macOS a disk
// under /Volumes that is not the system's, which may be asleep.

#include <cstddef>
#include <string_view>

#include "leshtl/small_string.h"
#include "leshtl/vector.h"

namespace lesh::ui {

class local_paths {
public:
	// Takes the mount table as it is now. Waits for no filesystem.
	void refresh();

	// Whether `stat(path)` asks no refused filesystem. A relative path is under
	// `directory`; without an absolute one it is refused. Looks up the path's
	// own components (`lstat`, `readlink`) and nothing else.
	[[nodiscard]] bool reaches(std::string_view path, std::string_view directory) const noexcept;

	// Whatever is mounted on `mount`, a path with no symbolic link in it, is not
	// to be asked. `refresh`'s own, and how a test has a dead server.
	void refuse(std::string_view mount);

private:
	[[nodiscard]] bool refused(std::string_view path) const noexcept;

	tl::vector<tl::small_string> _refused;
};

} // namespace lesh::ui
