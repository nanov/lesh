#include "leshnici/coreutils/builtins.h"

#include "leshnici/coreutils/byte_stream.h"
#include "runtime/diagnostic.h"
#include "substrate/args.h"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <limits>
#include <string>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

namespace lesh::leshnici::coreutils {

namespace {

// ONE COUNT, TWO LETTERS, TWO ENDS - which is four algorithms, and the field says
// which one (#177).
//
// `-n` and `-c` write the SAME field, so the UNIT is whichever letter wrote it
// last (`tail -c 5 -n 2` is two lines) for the same reason `cd`'s `-L`/`-P` are
// last-one-wins: the second store overwrites the first. `plus` is the other axis,
// and it is the one POSIX actually spells out - `tail -n 5` is the last five
// lines while `tail -n +5` is everything from line five on, which reads the
// OTHER END of the file. Neither axis is a mode variable this file keeps; both
// arrive on the count.
//
// `store_count` refuses `tail -n -5` before this file sees it. coreutils reads it
// as `tail -n 5`, silently, which is exactly the kind of reinterpretation a script
// cannot see going wrong; #178 decides what a minus means.
struct tail_opts {
	args::counted count{.value = 10, .letter = 'n'};
};

constexpr auto kTail = args::spec<tail_opts>(
	args::option{'n', args::field<&tail_opts::count>, args::value("COUNT")}
		.help("write the last COUNT lines, or from line COUNT with +COUNT"),
	args::option{'c', args::field<&tail_opts::count>, args::value("COUNT")}
		.help("write the last COUNT bytes, or from byte COUNT with +COUNT"));

// From wherever the descriptor now is, to the end of it. The tail of three of the
// four algorithms - each of them is only a different way of deciding where to
// start - so it is written once.
[[nodiscard]] bool copy_rest(int fd, const char* name) {
	char* const buffer = io_buffer();
	for (;;) {
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got == 0)
			return true;
		if (got < 0) {
			runtime::report("tail: %s: %s", name, std::strerror(errno));
			return false;
		}
		if (!write_all(buffer, static_cast<std::size_t>(got))) {
			runtime::report("tail: %s", std::strerror(errno));
			return false;
		}
	}
}

// THE SEEKABLE CASE: FIND THE START, THEN COPY FORWARD.
//
// A file's last N lines are a suffix, and a suffix has an offset. Reading the
// whole file to find it - which is what a naive `tail` and every line-based one
// does - is O(file); scanning BACKWARD in 64 KiB blocks counting newlines is
// O(the answer), so `tail -n 10` of a 4 GB log touches one block instead of
// 65,536 of them. That difference is the reason this branch exists at all;
// without it there would be one implementation, the pipe one, and it would be
// correct and unusable.
//
// THE TRAILING NEWLINE IS A TERMINATOR, NOT A LINE. A file ending `...z\n` has
// its last line `z`, so the search wants N newlines BEFORE that final one, which
// is why the scan starts one byte earlier when the last byte is `'\n'`. Getting
// this wrong is the classic off-by-one that makes `tail -n 1` print an empty
// line, and it is why the two cases are spelled out rather than folded.
//
// Returns false having reported; `handled` says whether the descriptor turned
// out to be seekable at all, so the caller can fall through to the ring.
[[nodiscard]] bool tail_seekable(int fd, const char* name, long long count, bool& handled) {
	handled = false;
	const off_t size = ::lseek(fd, 0, SEEK_END);
	if (size < 0)
		return true;  // a pipe or a terminal: not this function's case
	handled = true;
	if (size == 0 || count <= 0)
		return true;

	char* const buffer = io_buffer();
	// Where the search begins: past the final newline, which terminates the last
	// line rather than starting a new one.
	off_t scan_end = size;
	{
		char last = 0;
		if (::pread(fd, &last, 1, size - 1) == 1 && last == '\n')
			--scan_end;
	}

	long long wanted = count; // newlines still to find
	off_t start = 0;          // where the answer begins; 0 if the file is shorter
	off_t position = scan_end;
	while (position > 0 && wanted > 0) {
		const std::size_t block = position >= static_cast<off_t>(kIoBufferSize)
			? kIoBufferSize
			: static_cast<std::size_t>(position);
		position -= static_cast<off_t>(block);
		ssize_t got = 0;
		while (got < static_cast<ssize_t>(block)) {
			const ssize_t chunk = ::pread(fd, buffer + got, block - static_cast<std::size_t>(got),
			                              position + got);
			if (chunk < 0 && errno == EINTR)
				continue;
			if (chunk <= 0) {
				runtime::report("tail: %s: %s", name, std::strerror(errno));
				return false;
			}
			got += chunk;
		}
		// Backwards through the block. `memrchr` is a GNU extension, so the walk is
		// explicit; the block is at most 64 KiB and the loop stops the moment the
		// count is reached, which is the property that matters.
		for (std::size_t i = block; i-- > 0;) {
			if (buffer[i] != '\n')
				continue;
			if (--wanted == 0) {
				start = position + static_cast<off_t>(i) + 1;
				break;
			}
		}
	}

	// Copy from `start` to the real end of the file - `scan_end` was only where
	// the SEARCH began, and the trailing newline is part of the output.
	if (::lseek(fd, start, SEEK_SET) < 0) {
		runtime::report("tail: %s: %s", name, std::strerror(errno));
		return false;
	}
	return copy_rest(fd, name);
}

// `-c N` ON A SEEKABLE DESCRIPTOR: THE START IS ARITHMETIC.
//
// The last N BYTES need no scan at all - there is nothing to count, so the
// backward walk above collapses to one subtraction and one seek, and a file
// shorter than N is the whole file. The seek is what says the descriptor is
// seekable, exactly as it does above; `handled` carries that answer back so the
// caller can fall through to the ring.
[[nodiscard]] bool tail_last_bytes(int fd, const char* name, long long count, bool& handled) {
	handled = false;
	const off_t size = ::lseek(fd, 0, SEEK_END);
	if (size < 0)
		return true;  // a pipe or a terminal: not this function's case
	handled = true;
	if (count <= 0)
		return true;
	// COMPARED AS long long, NOT AS off_t. `tail -c 99999999999999999999` is
	// refused by the parse, but a count that merely exceeds off_t's range on a
	// 32-bit build is not, and casting it down to make the comparison is where
	// that would silently become a small number.
	const off_t start =
		static_cast<long long>(size) > count ? size - static_cast<off_t>(count) : 0;
	if (::lseek(fd, start, SEEK_SET) < 0) {
		runtime::report("tail: %s: %s", name, std::strerror(errno));
		return false;
	}
	return copy_rest(fd, name);
}

// THE PIPE CASE: A RING OF THE LAST N LINES.
//
// A descriptor that cannot seek can only be read once and forward, so the last N
// lines are not findable - they have to be REMEMBERED, and the memory is
// therefore bounded by N and by how long those lines are rather than by the size
// of the stream. `yes | tail -n 3` holds three short strings however long it
// runs.
//
// THE STRINGS ARE REUSED, WHICH IS THE WHOLE POINT. `assign` on a slot that
// already has capacity copies bytes and allocates nothing, so after the first N
// lines the steady state is allocation-free - the property `head` and `cat` get
// by never building a line at all, bought here at the one place the algorithm
// forbids that.
[[nodiscard]] bool tail_ring(int fd, const char* name, long long count) {
	if (count <= 0)
		return true;
	const std::size_t n = static_cast<std::size_t>(count);
	std::vector<std::string> ring(n);
	std::size_t next = 0;    // where the NEXT completed line goes
	std::size_t held = 0;    // how many slots are live, capped at n
	std::string partial;     // the line still being read across block boundaries

	char* const buffer = io_buffer();
	for (;;) {
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got < 0) {
			runtime::report("tail: %s: %s", name, std::strerror(errno));
			return false;
		}
		if (got == 0)
			break;
		const char* cursor = buffer;
		const char* const end = buffer + got;
		while (cursor != end) {
			const char* const newline = static_cast<const char*>(
				std::memchr(cursor, '\n', static_cast<std::size_t>(end - cursor)));
			if (newline == nullptr) {
				partial.append(cursor, static_cast<std::size_t>(end - cursor));
				break;
			}
			const std::size_t span = static_cast<std::size_t>(newline - cursor) + 1;
			if (partial.empty()) {
				ring[next].assign(cursor, span);
			} else {
				partial.append(cursor, span);
				ring[next].assign(partial);
				partial.clear();
			}
			next = (next + 1) % n;
			if (held < n)
				++held;
			cursor = newline + 1;
		}
	}
	// A last line with no newline is still a line, and it is the NEWEST one.
	if (!partial.empty()) {
		ring[next].assign(partial);
		next = (next + 1) % n;
		if (held < n)
			++held;
	}

	const std::size_t first = (next + n - held) % n;
	for (std::size_t i = 0; i < held; ++i) {
		const std::string& line = ring[(first + i) % n];
		if (!write_all(line.data(), line.size())) {
			runtime::report("tail: %s", std::strerror(errno));
			return false;
		}
	}
	return true;
}

// THE PIPE CASE FOR `-c N`: A RING OF THE LAST N BYTES.
//
// The line ring's argument, one level down: a descriptor that cannot seek has to
// REMEMBER the answer, and the memory is bounded by N. What is different is that
// bytes have no boundaries, so there is nothing to build - the ring is one buffer
// of at most N bytes with an index at the oldest of them, and a block arriving is
// two `memcpy`s at worst.
//
// IT GROWS INTO N RATHER THAN RESERVING IT. `tail -c 1000000000` of a two-line
// pipe must not ask the allocator for a gigabyte, so the buffer is appended to
// until it reaches N and only then starts wrapping - which makes the high-water
// mark min(N, what the stream actually held), and makes `full` the flag that says
// which of the two the output is.
//
// A BLOCK AT LEAST N BYTES LONG IS THE WHOLE ANSWER on its own, and the branch for
// it is not an optimisation: without it the wrap arithmetic below would have to
// handle a span longer than the ring, which is the one input that would make it
// wrong rather than merely slow.
[[nodiscard]] bool tail_byte_ring(int fd, const char* name, long long count) {
	if (count <= 0)
		return true;
	// A count wider than an index is a count no stream on this machine can reach.
	//
	// COMPARED IN THE UNSIGNED DOMAIN, and that is not pedantry: `size_t(-1)` cast
	// to `long long` is implementation-defined and lands on -1 where size_t is the
	// wider type, so the signed spelling of this clamp makes EVERY count look like
	// the big one - the ring then never fills and `tail -c 3` prints the whole
	// pipe. Caught by the first probe of the pipe path.
	constexpr unsigned long long kWidestIndex = static_cast<std::size_t>(-1);
	const std::size_t n = static_cast<unsigned long long>(count) > kWidestIndex
		? static_cast<std::size_t>(-1)
		: static_cast<std::size_t>(count);
	std::string ring;
	std::size_t oldest = 0;  // where the ring's first byte is, once it is full
	bool full = false;

	char* const buffer = io_buffer();
	for (;;) {
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got < 0) {
			runtime::report("tail: %s: %s", name, std::strerror(errno));
			return false;
		}
		if (got == 0)
			break;
		const char* from = buffer;
		std::size_t left = static_cast<std::size_t>(got);
		if (left >= n) {
			ring.assign(from + (left - n), n);
			oldest = 0;
			full = true;
			continue;
		}
		if (!full) {
			const std::size_t room = n - ring.size();
			const std::size_t take = left < room ? left : room;
			ring.append(from, take);
			from += take;
			left -= take;
			full = ring.size() == n;
			if (left == 0)
				continue;
		}
		// `left` is below n here, so the write wraps at most once.
		const std::size_t to_the_end = n - oldest;
		const std::size_t first = to_the_end < left ? to_the_end : left;
		std::memcpy(ring.data() + oldest, from, first);
		if (left > first)
			std::memcpy(ring.data(), from + first, left - first);
		oldest = (oldest + left) % n;
	}

	// A ring that never filled is in order already; a full one begins at `oldest`
	// and wraps once.
	const bool wrote = full ? write_all(ring.data() + oldest, n - oldest) &&
	                              write_all(ring.data(), oldest)
	                        : write_all(ring.data(), ring.size());
	if (!wrote) {
		runtime::report("tail: %s", std::strerror(errno));
		return false;
	}
	return true;
}

// `+N`: FORWARD, ON ANYTHING, BECAUSE THE START IS THE END IT COUNTS FROM.
//
// `tail -n +5` and `tail -c +5` name a position measured from the BEGINNING of the
// input, and a position from the beginning is reachable by reading forward - which
// every descriptor can do, and which a pipe can do only. So there is no
// seekable/pipe split here at all and no backward path: one pass skips what comes
// before the answer and copies the rest.
//
// `+N` IS ONE-BASED, and `+0` is `+1`. Line one and byte one have nothing before
// them, so the skip is N-1 and a zero or a one skips nothing - which is what every
// tail there is does with `tail -n +0` rather than treating it as an error.
//
// `+N` PAST THE END WRITES NOTHING AND SUCCEEDS. It is not a failure to ask for
// line 99 of a five-line file: the skip simply runs out of input, and the status
// stays 0. That falls out of the loop rather than being a case in it.

// Skip `bytes` bytes from where the descriptor is, by seeking if it can seek and
// by reading if it cannot. Seeking PAST the end is not an error on either
// platform - the read that follows returns 0 and nothing is written - so the
// overshoot needs no check of its own.
[[nodiscard]] bool skip_bytes(int fd, const char* name, long long bytes) {
	if (bytes <= 0)
		return true;
	// AN off_t IS NOT ALWAYS AS WIDE AS THE COUNT. On a build whose off_t is 32
	// bits the parse can still hand this a position no off_t can name, and casting
	// it down would truncate into a wrong, SMALL offset - the failure that looks
	// like a correct answer. A position wider than off_t is past the end of any
	// file whose own size is an off_t, so SEEK_END is the same answer and says so.
	constexpr long long kWidestOffset =
		static_cast<long long>(std::numeric_limits<off_t>::max());
	const bool past_any_file = bytes > kWidestOffset;
	const off_t where = past_any_file ? 0 : static_cast<off_t>(bytes);
	if (::lseek(fd, where, past_any_file ? SEEK_END : SEEK_CUR) >= 0)
		return true;
	char* const buffer = io_buffer();
	while (bytes > 0) {
		const std::size_t want = bytes < static_cast<long long>(kIoBufferSize)
			? static_cast<std::size_t>(bytes)
			: kIoBufferSize;
		const ssize_t got = read_some(fd, buffer, want);
		if (got == 0)
			return true;  // the input ended inside the skip: there is no answer
		if (got < 0) {
			runtime::report("tail: %s: %s", name, std::strerror(errno));
			return false;
		}
		bytes -= got;
	}
	return true;
}

[[nodiscard]] bool tail_from_byte(int fd, const char* name, long long start) {
	return skip_bytes(fd, name, start - 1) && copy_rest(fd, name);
}

[[nodiscard]] bool tail_from_line(int fd, const char* name, long long start) {
	long long skip = start > 1 ? start - 1 : 0;  // the newlines that END the lines before
	char* const buffer = io_buffer();
	for (;;) {
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got == 0)
			return true;
		if (got < 0) {
			runtime::report("tail: %s: %s", name, std::strerror(errno));
			return false;
		}
		const char* const end = buffer + got;
		const char* cursor = buffer;
		while (skip > 0 && cursor != end) {
			const char* const newline =
				static_cast<const char*>(std::memchr(cursor, '\n', static_cast<std::size_t>(end - cursor)));
			if (newline == nullptr) {
				cursor = end;  // the whole block is still inside a line being skipped
				break;
			}
			cursor = newline + 1;
			--skip;
		}
		// Zero bytes while the skip is unfinished, and the whole rest of the block
		// once it is - `cursor` is the first byte of line `start` the moment `skip`
		// reaches zero, which is what makes one span serve both.
		if (!write_all(cursor, static_cast<std::size_t>(end - cursor))) {
			runtime::report("tail: %s", std::strerror(errno));
			return false;
		}
	}
}

// The four algorithms, and the two bits of the count that choose between them.
[[nodiscard]] bool tail_stream(int fd, const char* name, const args::counted& count) {
	if (count.plus)
		return count.letter == 'c' ? tail_from_byte(fd, name, count.value)
		                           : tail_from_line(fd, name, count.value);
	bool handled = false;
	if (count.letter == 'c') {
		if (!tail_last_bytes(fd, name, count.value, handled))
			return false;
		return handled || tail_byte_ring(fd, name, count.value);
	}
	if (!tail_seekable(fd, name, count.value, handled))
		return false;
	return handled || tail_ring(fd, name, count.value);
}

} // namespace

// `tail [-c count] [-n count] [file...]`, where a count may be `+count`. The
// header rule and the keep-going-after-a-bad-operand rule are `head`'s, from the
// same helper, for the same reason.
runtime::builtin_result builtin_tail(runtime::shell_state&, char** argv) {
	const auto parsed = args::parse(kTail, argv);
	if (parsed.err)
		return {runtime::report_option_error("tail", parsed.err)};

	char** const operands = parsed.rest;
	int count = 0;
	for (char** a = operands; *a != nullptr; ++a)
		++count;

	int status = 0;
	if (count == 0) {
		if (!tail_stream(STDIN_FILENO, "-", parsed.opts.count))
			status = 1;
		return {status};
	}
	bool wrote_a_block = false;
	for (int i = 0; i < count; ++i) {
		const int fd = open_operand("tail", operands[i]);
		if (fd < 0) {
			status = 1;
			continue;
		}
		if (count > 1) {
			print_file_header(operands[i], !wrote_a_block);
			wrote_a_block = true;
		}
		if (!tail_stream(fd, operands[i], parsed.opts.count))
			status = 1;
		close_operand(fd);
	}
	return {status};
}

} // namespace lesh::leshnici::coreutils
