#pragma once

// A DESCRIPTOR THE SHELL KEEPS FOR ITSELF goes at 10 or above, close-on-exec.
// `exec 3>file`, `cmd 4>&-` and `{ ... } 5>log` name small descriptors, and
// one the shell holds across commands - a watch, a saved tty - must be out of
// their way: a script's `exec 4>&-` would close it, and a redirection's save
// and restore would put it back without its close-on-exec flag, so every
// command after it inherits it. The floor bash and zsh keep their own
// descriptors above, and the one `main.cpp` keeps the saved tty above.

#include <fcntl.h>
#include <unistd.h>

namespace lesh {

// `fd` moved to 10 or above, close-on-exec, the original closed. When no
// descriptor there is free the original is kept as it was and returned.
[[nodiscard]] inline int move_high(int fd) noexcept {
	if (fd < 0 || fd >= 10)
		return fd;
	const int high = ::fcntl(fd, F_DUPFD_CLOEXEC, 10);
	if (high < 0)
		return fd;
	::close(fd);
	return high;
}

} // namespace lesh
