#pragma once

// A WHOLE FILE, READ WITH read(2) (#350 stage 6c). What `std::ifstream` did for
// the session's rc file and its zoxide import: the same bytes, with no
// iostream, no locale and no `FILE*`.
//
// The descriptor is opened `O_CLOEXEC` and closed before this returns, so
// nothing the caller runs afterwards can inherit it (#302).

#include "leshtl/nul_terminated.h"
#include "leshtl/small_string.h"

#include <cerrno>
#include <cstddef>
#include <fcntl.h>
#include <string_view>
#include <unistd.h>

namespace lesh {

// Appends the file at `path` to `out`. False when it cannot be opened; a read
// error part way stops at what was read, as an istream's did.
[[nodiscard]] inline bool read_file(std::string_view path, tl::small_string& out) {
	const int fd = ::open(tl::nul_terminated{path}.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	char chunk[16384];
	for (;;) {
		const ::ssize_t got = ::read(fd, chunk, sizeof chunk);
		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		out.append(chunk, static_cast<std::size_t>(got));
	}
	::close(fd);
	return true;
}

} // namespace lesh
