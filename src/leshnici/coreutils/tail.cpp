#include "leshnici/coreutils/builtins.h"

#include "leshnici/coreutils/byte_stream.h"
#include "leshnici/coreutils/head_tail.h"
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
// last-one-wins: the second store overwrites the first. The SIGIL is the other
// axis, and it is the one POSIX actually spells out - `tail -n 5` is the last five
// lines while `tail -n +5` is everything from line five on, which reads the
// OTHER END of the file. Neither axis is a mode variable this file keeps; both
// arrive on the count.
//
// A MINUS IS DATA HERE TOO, AND IT CHANGES NOTHING (#178). #177 refused
// `tail -n -5` rather than guess; coreutils accepts it and reads it as `tail -n
// 5`, because a tail has only one end that a bare count can mean. So the sigil
// arrives as `sigil::minus` and this file folds it into the plain case - which is
// a deliberate one-line answer rather than a silent one, and is why `head`'s
// `-5` is a whole second algorithm while `tail`'s is not.
//
// `-q`, `-v` and `-z` are `head`'s, from the same header, for the same reasons.
struct tail_opts {
	args::counted count{.value = 10, .letter = 'n'};
	header_mode headers = header_mode::multiple;
	char delimiter = '\n';
};

// `tail -5`, `tail +5`, `tail -5c`, `tail +5l` - `tail.c`'s obsolete form, and the
// one place a `+` word is an option rather than a file name. See
// parse_obsolete_count.
[[nodiscard]] bool tail_obsolete(char** argv, tail_opts& into, args::error& err) noexcept {
	return parse_obsolete_count(argv, /*admits_plus=*/true, into.count, err);
}

constexpr auto kTail = args::spec<tail_opts>(
	args::option{'n', args::field<&tail_opts::count>, args::value("COUNT")}
		.counting(kCoreutilsCount)
		.help("write the last COUNT lines, or from line COUNT with +COUNT"),
	args::option{'c', args::field<&tail_opts::count>, args::value("COUNT")}
		.counting(kCoreutilsCount)
		.help("write the last COUNT bytes, or from byte COUNT with +COUNT"),
	args::option{'q', "quiet", args::field<&tail_opts::headers>, header_mode::never}
		.also_named("silent")
		.help("never write the ==> name <== header"),
	args::option{'v', "verbose", args::field<&tail_opts::headers>, header_mode::always}
		.help("always write the ==> name <== header"),
	args::option{'z', "zero-terminated", args::field<&tail_opts::delimiter>, '\0'}
		.help("lines end with NUL rather than newline"))
	.leading_numeric<&tail_obsolete>();

// From wherever the descriptor now is, to the end of it. The tail of three of the
// four algorithms - each of them is only a different way of deciding where to
// start - so it is written once, in `byte_stream.h`, where `head`'s eliding paths
// reach it too.
[[nodiscard]] bool copy_rest(int fd, const char* name) {
	return copy_to_end(fd, "tail", name);
}

// THE SEEKABLE CASE: FIND THE START, THEN COPY FORWARD.
//
// A file's last N lines are a suffix, and a suffix has an offset. Reading the
// whole file to find it - which is what a naive `tail` and every line-based one
// does - is O(file); scanning BACKWARD in 64 KiB blocks counting delimiters is
// O(the answer), so `tail -n 10` of a 4 GB log touches one block instead of
// 65,536 of them. That difference is the reason this branch exists at all;
// without it there would be one implementation, the pipe one, and it would be
// correct and unusable. The scan itself is `find_last_lines` in `head_tail.h`,
// because `head -n -N` asks the very same question from the other side (#178).
//
// Returns false having reported; `handled` says whether the descriptor turned
// out to be seekable at all, so the caller can fall through to the ring.
[[nodiscard]] bool tail_seekable(int fd, const char* name, long long count, char delimiter,
                                 bool& handled) {
	off_t here = 0;
	off_t end = 0;
	handled = stream_extent(fd, here, end);
	if (!handled)
		return true;  // a pipe or a terminal: not this function's case
	if (end <= here || count <= 0)
		return true;

	off_t start = here;
	if (!find_last_lines(fd, "tail", name, count, delimiter, here, end, start))
		return false;
	// Copy from `start` to the real end of the file - the trailing delimiter the
	// search stepped over is part of the output.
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
	off_t here = 0;
	off_t end = 0;
	handled = stream_extent(fd, here, end);
	if (!handled)
		return true;  // a pipe or a terminal: not this function's case
	if (count <= 0)
		return true;
	// COMPARED AS long long, NOT AS off_t. `tail -c 99999999999999999999` is
	// refused by the parse, but a count that merely exceeds off_t's range on a
	// 32-bit build is not, and casting it down to make the comparison is where
	// that would silently become a small number.
	const off_t start =
		static_cast<long long>(end - here) > count ? end - static_cast<off_t>(count) : here;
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
[[nodiscard]] bool tail_ring(int fd, const char* name, long long count, char delimiter) {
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
				std::memchr(cursor, delimiter, static_cast<std::size_t>(end - cursor)));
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

[[nodiscard]] bool tail_from_line(int fd, const char* name, long long start, char delimiter) {
	long long skip = start > 1 ? start - 1 : 0;  // the delimiters that END the lines before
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
			const char* const newline = static_cast<const char*>(
				std::memchr(cursor, delimiter, static_cast<std::size_t>(end - cursor)));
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
//
// `sigil::minus` IS NOT A FIFTH. coreutils reads `tail -n -5` as `tail -n 5`, so
// the minus is folded into the plain case here rather than at the parse - which
// keeps the fold visible to a reader of this file, and keeps the spelling
// available to `head`, where the same sigil really is a different algorithm.
[[nodiscard]] bool tail_stream(int fd, const char* name, const tail_opts& opts) {
	const args::counted& count = opts.count;
	if (count.spelled == args::sigil::plus)
		return count.letter == 'c' ? tail_from_byte(fd, name, count.value)
		                           : tail_from_line(fd, name, count.value, opts.delimiter);
	bool handled = false;
	if (count.letter == 'c') {
		if (!tail_last_bytes(fd, name, count.value, handled))
			return false;
		return handled || tail_byte_ring(fd, name, count.value);
	}
	if (!tail_seekable(fd, name, count.value, opts.delimiter, handled))
		return false;
	return handled || tail_ring(fd, name, count.value, opts.delimiter);
}

} // namespace

// `tail [-qvz] [-c count] [-n count] [file...]`, where a count may be `+count` or
// `-count` or carry a multiplier suffix, and where `tail -5` and `tail +5c` are
// still the spellings fingers know. The header rule and the
// keep-going-after-a-bad-operand rule are `head`'s, from the same helper, for the
// same reason.
runtime::builtin_result builtin_tail(runtime::shell_state&, char** argv) {
	const auto parsed = args::parse(kTail, argv);
	if (parsed.err)
		return {runtime::report_option_error("tail", parsed.err)};

	char** const operands = parsed.rest;
	int count = 0;
	for (char** a = operands; *a != nullptr; ++a)
		++count;

	const bool headers = wants_headers(parsed.opts.headers, count);
	int status = 0;
	if (count == 0) {
		if (headers)
			print_file_header(header_name(nullptr), true);
		if (!tail_stream(STDIN_FILENO, "-", parsed.opts))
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
		if (headers) {
			print_file_header(header_name(operands[i]), !wrote_a_block);
			wrote_a_block = true;
		}
		if (!tail_stream(fd, operands[i], parsed.opts))
			status = 1;
		close_operand(fd);
	}
	return {status};
}

} // namespace lesh::leshnici::coreutils
