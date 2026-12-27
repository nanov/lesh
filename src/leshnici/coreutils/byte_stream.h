#pragma once

// THE BYTE PLUMBING `cat`, `head` AND `tail` SHARE (#165).
//
// Three utilities that copy bytes from a descriptor to standard output need the
// same four things: one fixed buffer big enough that the syscall count stops
// mattering, a write that survives a partial one, an open that reports the way
// the shell reports, and the rule that says a missing operand and a bare `-` both
// mean standard input. Written once here rather than three times, because three
// copies of one loop is how one of them comes to drop the tail of a pipe.
//
// THE PERFORMANCE RULE THIS FILE EXISTS TO KEEP: no `std::string` per line, and
// no `std::getline`. `cat`, `head` and `tail` all walk a fixed buffer looking for
// `'\n'` and hand whole spans on; the only bounded exception is `tail`'s ring
// over a pipe, which cannot know where the last N lines start without
// remembering them. 64 KiB is the buffer, `static thread_local` rather than a
// stack array: a builtin runs on the shell's own stack and 64 KiB of it is not
// this code's to take.
//
// WHY `std::fwrite` AND NOT `write(2)`. The shell's other builtins write through
// stdio (or, inside an in-process `$( )`, into its capture - output.h), the executor flushes around every builtin call, and
// `drop_unwritable_output` reads `ferror(stdout)` afterwards to turn a failed
// write into a non-zero status. A utility here that wrote to fd 1 directly would
// be outside all three: its output could overtake an `echo` in the same command
// list, and a full disk would be a silent success. Whole-span `fwrite` of a
// 64 KiB block is one memcpy more than the syscall and keeps every one of those
// properties.
//
// Header-only for the reason `runtime/option_word.h` is: CMakeLists.txt lists
// sources explicitly and there is nothing here that wants a translation unit.

#include "leshnici/coreutils/output.h"
#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/signals.h"

#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string_view>
#include <sys/types.h>
#include <unistd.h>

namespace lesh::leshnici::coreutils {

// 64 KiB, the size at which the read syscall stops being the cost.
inline constexpr std::size_t kIoBufferSize = 64 * 1024;

[[nodiscard]] inline char* io_buffer() noexcept {
	static thread_local char buffer[kIoBufferSize];
	return buffer;
}

// The whole span, or a report to the caller that it did not go. `fwrite` is
// all-or-nothing per element and these are byte elements, so a short return IS
// the error; `ferror(stdout)` carries the reason on to the executor. Inside a
// `$( )` the shell runs in itself it is the capture's string (output.h, #433).
[[nodiscard]] inline bool write_all(const char* data, std::size_t size) {
	return out_write(data, size);
}

// A SIGPIPE THAT NO WRITE OF OURS CAUSED (#233): `kill -PIPE` while a utility
// runs. Its default action is the shell's death, held off only because the
// handler cannot tell it from a write's - so it is dealt here, the next time the
// utility comes up for air. A caught SIGPIPE with standard output in error is
// the utility's own dead reader, which the seam answers; one with standard
// output intact is not. A `volatile` load per call until then.
inline void answer_stray_sigpipe() noexcept {
	if (runtime::g_pipe_caught != 0 && std::ferror(stdout) == 0)
		runtime::die_of_sigpipe();
}

// `read(2)` that retries an interruption. Returns -1 on a real error, 0 at EOF.
//
// The raw descriptor rather than stdio, and deliberately: the shell's own stdin
// is drained and re-offered as a descriptor (#67), the `read` builtin already
// reads it that way, and a second buffered reader over the same fd would steal
// bytes from whatever runs next.
//
// Every read is where a stray SIGPIPE is answered, so a utility streaming a slow
// pipe for hours still dies of `kill -PIPE` at its next block. A hang-up is the
// end of the input: the session is leaving (#460). So is a signal that ended the
// utility (#470, `runtime::utility_ended`): the external would be dead, so
// nothing is said, `open_operand` opens no more and `out_write` writes no more.
// One that lands before the read has begun ends it too (#472, `read_unless`).
[[nodiscard]] inline ssize_t read_some(int fd, char* into, std::size_t size) noexcept {
	// What is kept of the input is more than the shell may hold (#493). Said here
	// too, as the shell says nothing for a stage in a child; but not when it is
	// the shell that keeps it, whose substitution fails.
	if (tl::memory_limit::passed()) [[unlikely]] {
		if (output_capture() != nullptr)
			return 0;
		errno = ENOMEM;
		return -1;
	}
	const auto over = [] { return runtime::hung_up() || runtime::utility_ended(); };
	// Looked at once the wait is set up: a key any earlier would cut nothing.
	bool asked = false;
	const auto stop_wanted = [&] { return runtime::g_key_stop != 0 && !asked; };
	for (;;) {
		const ssize_t got =
			runtime::read_unless(fd, into, size, [&] { return over() || stop_wanted(); });
		const int error = errno;
		answer_stray_sigpipe();
		if (got >= 0 || error != EINTR)
			return got;
		if (stop_wanted()) {
			asked = true;
			runtime::stop_reader();  // and a job reads on (#484)
		}
		if (over())
			return 0;
	}
}

// A WRITE TO STANDARD OUTPUT THAT FAILED. EPIPE is the reader gone, and is the
// extension seam's to answer (`runtime::note_broken_pipe`): noted with the words
// GNU's utility uses for a failed write, and nothing said here. Anything else is
// reported as it always was. False either way, for the `return`.
//
// GNU's words differ by utility: cat's `write_error` says `write error`, head's
// and tail's `xwrite_stdout` says `error writing 'standard output'`.
[[nodiscard]] inline bool write_failed(std::string_view utility) {
	if (runtime::utility_ended())
		return false;
	if (errno == EPIPE)
		runtime::note_broken_pipe(utility == "cat" ? "write error"
		                                           : "error writing 'standard output'");
	else
		runtime::report("%.*s: %s", static_cast<int>(utility.size()), utility.data(),
		                std::strerror(errno));
	return false;
}

// FROM WHEREVER THE DESCRIPTOR IS TO THE END OF IT. Three of `tail`'s four
// algorithms and two of `head`'s are only different ways of deciding where to
// START; this is the half they then share, written once for the reason the header
// comment gives.
[[nodiscard]] inline bool copy_to_end(int fd, std::string_view utility, const char* name) {
	char* const buffer = io_buffer();
	for (;;) {
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got == 0)
			return true;
		const int width = static_cast<int>(utility.size());
		if (got < 0) {
			runtime::report("%.*s: %s: %s", width, utility.data(), name, std::strerror(errno));
			return false;
		}
		if (!write_all(buffer, static_cast<std::size_t>(got)))
			return write_failed(utility);
	}
}

// `open(2)` to read. A fifo's open waits for its writer, and a signal that ends
// the utility ends that wait: -1, with `utility_ended` to say why. The name is
// copied, because the handler writes to what it interrupts (open_unless).
[[nodiscard]] inline int open_input(const char* name) noexcept {
	constexpr int kFlags = O_RDONLY | O_CLOEXEC;
	const std::size_t size = std::strlen(name) + 1;
	char path[PATH_MAX];
	if (runtime::g_caught == 0 || size > sizeof path) [[likely]]
		return ::open(name, kFlags);
	std::memcpy(path, name, size);
	bool asked = false;
	const auto stop_wanted = [&] { return runtime::g_key_stop != 0 && !asked; };
	for (;;) {
		const int fd = runtime::open_unless(
			path, kFlags, 0, [&] { return runtime::utility_ended() || stop_wanted(); });
		if (fd >= 0 || errno != EINTR || runtime::utility_ended())
			return fd;
		if (stop_wanted()) {
			asked = true;
			runtime::stop_reader();  // a Ctrl-Z while a fifo had no writer (#484)
			if (runtime::utility_ended())
				return -1;
		}
	}
}

// WHAT AN OPERAND OPENS. POSIX gives `cat`, `head` and `tail` the same two
// rules - no operand means standard input, and a lone `-` means it too - so the
// three of them read one function rather than three copies of one `if`.
//
// Returns -1 having REPORTED, in the shell's own diagnostic voice: an open that
// fails is the one failure these utilities have that is not a usage error, so
// the wording is `head: nosuchfile: No such file or directory` and the status
// the caller answers is 1 rather than 2.
[[nodiscard]] inline int open_operand(std::string_view utility, const char* name) {
	if (name == nullptr || std::string_view{name} == "-")
		return STDIN_FILENO;
	const int fd = open_input(name);
	if (fd < 0 && !runtime::utility_ended())
		runtime::report("%.*s: %s: %s", static_cast<int>(utility.size()), utility.data(),
		                name, std::strerror(errno));
	return fd;
}

// The other half of `open_operand`: standard input is the shell's and must not be
// closed, a file this opened must.
inline void close_operand(int fd) noexcept {
	if (fd >= 0 && fd != STDIN_FILENO)
		::close(fd);
}

// `==> name <==`, POSIX's header for `head` and `tail` with more than one
// operand, with the blank line that separates it from the block before.
inline void print_file_header(const char* name, bool first) {
	(void)out_printf(first ? "==> %s <==\n" : "\n==> %s <==\n", name);
}

} // namespace lesh::leshnici::coreutils
