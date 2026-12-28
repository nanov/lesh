#include "lua/builtin_input.h"

#include "lua/key_bindings.h"
#include "runtime/builtins.h"
#include "runtime/shell_state.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

// See builtin_input.h.

namespace lesh::lua {

namespace {

// The innermost call's.
builtin_input* g_input = nullptr;

// A first read of a file is for a line, more often than not.
constexpr std::size_t kFirst = 4096;

} // namespace

builtin_input::builtin_input(lesh::runtime::shell_state& state, const key_bindings& hub,
                             bool alone) noexcept
	: _outer(g_input), _state(state), _hub(hub), _alone(alone) {
	g_input = this;
}

builtin_input::~builtin_input() {
	g_input = _outer;
	if (_block == nullptr) [[likely]]
		return;
	release();
	tl::free(_block);
}

builtin_input* builtin_input::here() noexcept {
	return g_input != nullptr && g_input->_hub.current().kind == entry::builtin ? g_input : nullptr;
}

void builtin_input::release_here() noexcept {
	if (builtin_input* const in = here(); in != nullptr)
		in->release();
}

void builtin_input::release() noexcept {
	if (_kind == kind::regular && _at < _end) {
		(void)::lseek(STDIN_FILENO, static_cast<off_t>(_at) - static_cast<off_t>(_end), SEEK_CUR);
		_at = _end = 0;
	}
	// What runs now may put another file there.
	_kind = kind::unknown;
}

void builtin_input::ask() noexcept {
	struct stat st {};
	if (::fstat(STDIN_FILENO, &st) != 0)
		_kind = kind::other;  // closed: the read says so
	else if (S_ISREG(st.st_mode))
		_kind = kind::regular;
	else
		_kind = S_ISCHR(st.st_mode) && ::isatty(STDIN_FILENO) != 0 ? kind::terminal : kind::other;
}

builtin_input::got builtin_input::cut_by(int status) noexcept {
	_cut = true;
	_cut_status = status;
	return got::cut;
}

builtin_input::got builtin_input::fill(std::size_t want, bool ahead) noexcept {
	if (_cut)
		return got::cut;
	if (_block == nullptr)
		_block = static_cast<char*>(tl::alloc_or_die(kBlock));
	if (_kind == kind::unknown)
		ask();
	if (_at == _end) {
		_at = _end = 0;
	} else if (_end == kBlock) {
		_end -= _at;
		std::memmove(_block, _block + _at, _end);
		_at = 0;
	}
	const std::size_t room = kBlock - _end;
	if (_kind == kind::regular)
		want = std::max(want, _read_before || ahead ? kBlock : kFirst);
	else if (ahead && _alone)
		want = kBlock;
	want = std::min(want, room);
	_read_before = true;
	// A question written with no newline is seen before its answer is typed, as
	// C's stdio has it.
	if (_kind == kind::terminal)
		(void)std::fflush(stdout);
	const lua_waiting wait;
	for (;;) {
		ssize_t n = 0;
		lesh::runtime::byte_read ended =
			lesh::runtime::read_some(_state, STDIN_FILENO, _block + _end, want, n);
		if (ended == lesh::runtime::byte_read::byte) {
			if (n > 0) {
				_end += static_cast<std::uint32_t>(n);
				return got::bytes;
			}
			if (n == 0)
				return got::end;
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				return got::error;
			// A descriptor another program left nonblocking: nothing there yet is
			// no error to who asked for a line.
			ended = lesh::runtime::readable_within(_state, STDIN_FILENO, 1e6);
		}
		switch (ended) {
		case lesh::runtime::byte_read::byte:
		case lesh::runtime::byte_read::end:
			break;
		case lesh::runtime::byte_read::interrupted:
			return cut_by(128 + SIGINT);
		case lesh::runtime::byte_read::trapped:
			return cut_by(1);
		case lesh::runtime::byte_read::left:
			return cut_by(_state.last_status());
		}
	}
}

builtin_input::got builtin_input::probe() noexcept {
	if (_at != _end)
		return got::bytes;
	if (_cut)
		return got::cut;
	if (_kind == kind::unknown)
		ask();
	if (_kind != kind::regular) {
		// Its writer's next byte or its end, whichever comes; and then the count,
		// which takes nothing.
		const lua_waiting wait;
		lesh::runtime::byte_read ready;
		while ((ready = lesh::runtime::readable_within(_state, STDIN_FILENO, 1e6)) ==
		       lesh::runtime::byte_read::end) {
		}
		int count = 0;
		if (ready == lesh::runtime::byte_read::byte && ::ioctl(STDIN_FILENO, FIONREAD, &count) == 0)
			return count > 0 ? got::bytes : got::end;
	}
	return fill(1, false);
}

} // namespace lesh::lua
