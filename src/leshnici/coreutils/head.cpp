#include "leshnici/coreutils/builtins.h"

#include "leshnici/coreutils/byte_stream.h"
#include "leshnici/coreutils/head_tail.h"
#include "runtime/diagnostic.h"
#include "leshtl/small_string.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "substrate/args.h"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <sys/types.h>
#include <unistd.h>

namespace lesh::leshnici::coreutils {

namespace {

// ONE COUNT, TWO LETTERS, TWO ENDS - and POSIX's default of ten lines.
//
// `-n` and `-c` write the SAME field, so which unit was asked for is whichever
// letter wrote it last: `head -c 5 -n 2` is two lines and `head -n 2 -c 5` is
// five bytes, by the second store overwriting the first rather than by any
// bookkeeping here. That is the `-L`/`-P` property `args` was built for, and it
// is why the default has to name its letter as well as its number - a `head` with
// no options is `-n 10`, not a count with no unit.
//
// THE SIGIL IS THE SECOND AXIS AND IT IS THE ONE #178 ADDED. `head -n +3` and
// `head -n 3` are one request - the `+` names a position from the START of the
// input and `head` already starts there, which is how BSD's `head` reads it too.
// A `-` is the other thing entirely: `head -n -3` is EVERY line but the last
// three, which is a different algorithm at the other end of the file, and
// `head -c -3` is the same request in bytes. #177 refused both rather than guess;
// this is the ticket that decides, and `kCoreutilsCount` is where the decision is
// written down.
//
// `-q` AND `-v` ARE AN ORDINARY MODE GROUP, exactly as `-n` and `-c` are: two
// letters, one field, last one wins, no bookkeeping. `-z` is not a mode - it is
// the byte the line paths look for, carried as data so `memchr` takes it as a
// parameter instead of the code taking a branch.
struct head_opts {
	args::counted count{.value = 10, .letter = 'n'};
	header_mode headers = header_mode::multiple;
	char delimiter = '\n';
};

// `head -5`, `head -5c`, `head -5l` - the obsolete form, which `head` reads with
// a `-` and never with a `+`: `head +5` is a file named `+5`, because `head` has
// one end and needs no sigil to choose between them. See parse_obsolete_count.
[[nodiscard]] bool head_obsolete(char** argv, head_opts& into, args::error& err) noexcept {
	return parse_obsolete_count(argv, /*admits_plus=*/false, into.count, err);
}

constexpr auto kHead = args::spec<head_opts>(
	args::option{'n', args::field<&head_opts::count>, args::value("COUNT")}
		.counting(kCoreutilsCount)
		.help("write the first COUNT lines, or all but the last with -COUNT"),
	args::option{'c', args::field<&head_opts::count>, args::value("COUNT")}
		.counting(kCoreutilsCount)
		.help("write the first COUNT bytes, or all but the last with -COUNT"),
	args::option{'q', "quiet", args::field<&head_opts::headers>, header_mode::never}
		.also_named("silent")
		.help("never write the ==> name <== header"),
	args::option{'v', "verbose", args::field<&head_opts::headers>, header_mode::always}
		.help("always write the ==> name <== header"),
	args::option{'z', "zero-terminated", args::field<&head_opts::delimiter>, '\0'}
		.help("lines end with NUL rather than newline"))
	.leading_numeric<&head_obsolete>();

// THE STORAGE THE ELIDING PATHS REUSE ACROSS OPERANDS.
//
// `head -n -3 a b c` runs the pipe algorithm three times, and the ring it needs is
// the same size every time - so it is built once, in the builtin, and REWOUND
// between operands rather than rebuilt. The strings keep their capacity, which is
// what makes the steady state allocation-free after the first few lines of the
// first operand; a ring rebuilt per operand would allocate N strings per file for
// no reason at all.
//
// Both rings live in one struct because only one of them is ever used in a run -
// the count's letter decides - and the unused one costs an empty vector and an
// empty string.
struct elide_ring {
	// A line of up to 23 bytes lives in its slot with no block at all.
	tl::vector<tl::small_string> lines; // grows to at most N, one slot per line held
	tl::small_string partial;           // the line still being read across blocks
	tl::string bytes;                   // grows to at most N
	std::size_t next = 0;           // where the NEXT completed line goes
	std::size_t held = 0;           // live slots, capped at N
	std::size_t oldest = 0;         // the byte ring's first byte, once it is full
	bool full = false;

	void rewind() noexcept {
		partial.clear();
		bytes.clear();
		next = 0;
		held = 0;
		oldest = 0;
		full = false;
	}
};

// The first `count` lines of one descriptor.
//
// NO LINE IS EVER MATERIALISED. The buffer is scanned with `memchr` for the
// delimiter that ENDS the count, and everything before it is handed to `fwrite` in
// one span - so a 400 MB file whose first ten lines are wanted costs one read, a
// memchr walk over at most those ten lines, and one write.
//
// A FINAL LINE WITH NO DELIMITER STILL COUNTS. `printf 'a'` is one line to every
// `head` that exists, so EOF ends the last line as surely as `'\n'` does; the
// loop simply stops writing when the descriptor does.
[[nodiscard]] bool head_stream(int fd, const char* name, long long count, char delimiter) {
	if (count <= 0)
		return true;
	char* const buffer = io_buffer();
	long long remaining = count;
	for (;;) {
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got == 0)
			return true;
		if (got < 0) {
			runtime::report("head: %s: %s", name, std::strerror(errno));
			return false;
		}
		const char* const end = buffer + got;
		const char* cursor = buffer;
		while (remaining != 0 && cursor != end) {
			const char* const found = static_cast<const char*>(
				std::memchr(cursor, delimiter, static_cast<std::size_t>(end - cursor)));
			if (found == nullptr) {
				cursor = end;  // the rest of this block is a line still in progress
				break;
			}
			cursor = found + 1;
			--remaining;
		}
		if (!write_all(buffer, static_cast<std::size_t>(cursor - buffer)))
			return write_failed("head");
		if (remaining == 0) {
			// THE OVER-READ GOES BACK where it can. A line count only learns where
			// line N ends by reading past it, so unlike `head_bytes` it cannot ask
			// for just what it wants; a descriptor that seeks is handed the rest of
			// the block back, which is POSIX's rule for a utility that stops before
			// end of file and what keeps `{ head -n 1; cat; } < file` whole. A pipe
			// refuses the seek, and there the bytes are gone as they are for GNU's.
			if (cursor != end)
				(void)::lseek(fd, -static_cast<off_t>(end - cursor), SEEK_CUR);
			return true;
		}
	}
}

// The first `count` bytes of one descriptor (#177).
//
// NO SCAN AT ALL, which is why this is not `head_stream` with a different
// predicate: a byte count knows where it ends before it has read anything, so the
// whole loop is a `read`, a `fwrite` and a subtraction. Folding it into the line
// loop would put a branch inside the memchr walk to save four lines of code.
//
// IT ASKS FOR ONLY WHAT IT WANTS. `read_some` is given `remaining` rather than the
// whole buffer, so `head -c 3` leaves byte four onward in the descriptor - which
// matters exactly once and matters a lot: `{ head -c 3; cat; } < file` is a shell
// idiom, and a 64 KiB read would swallow the rest of the file into a buffer
// nothing else can see. The eliding paths below lean on the same property, which
// is why they express "everything up to the cutoff" as a call to this.
[[nodiscard]] bool head_bytes(int fd, const char* name, long long count) {
	if (count <= 0)
		return true;
	char* const buffer = io_buffer();
	long long remaining = count;
	while (remaining > 0) {
		const std::size_t want = remaining < static_cast<long long>(kIoBufferSize)
			? static_cast<std::size_t>(remaining)
			: kIoBufferSize;
		const ssize_t got = read_some(fd, buffer, want);
		if (got == 0)
			return true;
		if (got < 0) {
			runtime::report("head: %s: %s", name, std::strerror(errno));
			return false;
		}
		if (!write_all(buffer, static_cast<std::size_t>(got)))
			return write_failed("head");
		remaining -= got;
	}
	return true;
}

// ---------------------------------------------------------------------------
// `head -c -N` and `head -n -N`: all but the last N (#178)
// ---------------------------------------------------------------------------
//
// THE SAME QUESTION AS `tail`, ASKED FROM THE OTHER SIDE. `tail` wants the offset
// where the last N begin so it can write from there; `head -N` wants the same
// offset so it can STOP there. Which is why the seekable paths below are two
// subtractions and a call to `head_bytes`, and why the line one borrows
// `find_last_lines` from `head_tail.h` rather than growing a backward scan of its
// own.
//
// AND A PIPE CANNOT BE ASKED AT ALL. A descriptor that cannot seek is read once
// and forward, so "all but the last N" is not knowable when the Nth-from-last
// arrives - it becomes knowable only when something DISPLACES it. So the pipe
// paths hold a ring of the last N and release each item the moment an (N+1)-th
// pushes it out, which is coreutils' `elide_tail_lines_pipe` shape and bounds the
// memory by N and by how long those lines are rather than by the stream.

// `head -c -N` where the descriptor can seek: the cutoff is arithmetic.
//
// There is nothing to scan and nothing to remember - the answer is "everything
// from here to N bytes before the end" - so the whole algorithm is a size, a
// subtraction, and the ordinary byte copy. `handled` says whether the descriptor
// turned out to be seekable at all, so the caller can fall through to the ring.
[[nodiscard]] bool elide_bytes_seekable(int fd, const char* name, long long count,
                                        bool& handled) {
	off_t here = 0;
	off_t end = 0;
	handled = stream_extent(fd, here, end);
	if (!handled)
		return true;  // a pipe or a terminal: not this function's case
	const long long remaining = end > here ? static_cast<long long>(end - here) : 0;
	return remaining <= count || head_bytes(fd, name, remaining - count);
}

// `head -n -N` where the descriptor can seek: find the cutoff, then copy up to it.
//
// `find_last_lines` answers `here` when the range holds fewer than N lines, and
// that is exactly the right answer here: all but the last N of a file with fewer
// than N lines is nothing at all, and it falls out of the same number `tail` reads
// as "the whole file".
[[nodiscard]] bool elide_lines_seekable(int fd, const char* name, long long count,
                                        char delimiter, bool& handled) {
	off_t here = 0;
	off_t end = 0;
	handled = stream_extent(fd, here, end);
	if (!handled)
		return true;
	off_t cut = here;
	if (!find_last_lines(fd, "head", name, count, delimiter, here, end, cut))
		return false;
	return cut <= here || head_bytes(fd, name, static_cast<long long>(cut - here));
}

// `head -c -N` over a pipe: a ring of the last N bytes, released as displaced.
//
// IT GROWS INTO N RATHER THAN RESERVING IT, for `tail -c`'s reason: `head -c
// -1000000000` of a two-line pipe must not ask the allocator for a gigabyte, so
// the ring fills before it starts wrapping and the high-water mark is
// min(N, what the stream held).
//
// A BLOCK AT LEAST N BYTES LONG IS THE WHOLE ANSWER on its own, and the branch for
// it is not an optimisation: without it the wrap arithmetic below would have to
// handle a span longer than the ring, which is the one input that would make it
// wrong rather than merely slow.
//
// THE EMIT COMES BEFORE THE OVERWRITE and lands on the same bytes - which is the
// whole trick of a released ring, and the reason the two `memcpy`s are not merged
// with the two `write_all`s.
[[nodiscard]] bool elide_bytes_pipe(int fd, const char* name, long long count, elide_ring& ring) {
	// A count wider than an index is a count no stream on this machine can reach.
	// COMPARED IN THE UNSIGNED DOMAIN, for `tail_byte_ring`'s reason: the signed
	// spelling makes every count look like the big one.
	constexpr unsigned long long kWidestIndex = static_cast<std::size_t>(-1);
	const std::size_t n = static_cast<unsigned long long>(count) > kWidestIndex
		? static_cast<std::size_t>(-1)
		: static_cast<std::size_t>(count);

	char* const buffer = io_buffer();
	for (;;) {
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got < 0) {
			runtime::report("head: %s: %s", name, std::strerror(errno));
			return false;
		}
		if (got == 0)
			return true;
		const char* from = buffer;
		std::size_t left = static_cast<std::size_t>(got);
		if (!ring.full) {
			const std::size_t room = n - ring.bytes.size();
			const std::size_t take = left < room ? left : room;
			ring.bytes.append(from, take);
			from += take;
			left -= take;
			ring.full = ring.bytes.size() == n;
			if (left == 0)
				continue;
		}
		if (left >= n) {
			// Everything the ring holds is displaced, and so is all but the last n
			// bytes of this block.
			if (!write_all(ring.bytes.data() + ring.oldest, n - ring.oldest) ||
			    !write_all(ring.bytes.data(), ring.oldest) || !write_all(from, left - n))
				return write_failed("head");
			ring.bytes.assign(std::string_view{from + (left - n), n});
			ring.oldest = 0;
			continue;
		}
		// `left` is below n here, so the displaced run wraps at most once.
		const std::size_t to_the_end = n - ring.oldest;
		const std::size_t first = to_the_end < left ? to_the_end : left;
		if (!write_all(ring.bytes.data() + ring.oldest, first) ||
		    !write_all(ring.bytes.data(), left - first))
			return write_failed("head");
		std::memcpy(ring.bytes.data() + ring.oldest, from, first);
		if (left > first)
			std::memcpy(ring.bytes.data(), from + first, left - first);
		ring.oldest = (ring.oldest + left) % n;
	}
}

// One completed line into the ring, and whatever it displaces out of it.
[[nodiscard]] bool release_line(elide_ring& ring, std::size_t n, const char* data,
                                std::size_t size) {
	if (ring.held == n) {
		// `next` is the OLDEST slot once the ring is full, so the line about to be
		// overwritten is the one that has just stopped being among the last N.
		const tl::small_string& out = ring.lines[ring.next];
		if (!write_all(out.data(), out.size()))
			return write_failed("head");
	} else if (ring.lines.size() == ring.next) {
		// STILL FILLING, and a slot is made only for a line that arrived: `head -n
		// -99999999999` of a three-line pipe holds three strings, not N empty ones
		// reserved up front - the byte ring's rule, and the reason it has one.
		// While filling `next` is `held`, and a slot an earlier operand made is
		// reused rather than made again.
		ring.lines.emplace_back();
	}
	// `assign` on a slot that already has capacity copies bytes and allocates
	// nothing, which is what makes the steady state allocation-free.
	ring.lines[ring.next].assign(data, size);
	ring.next = (ring.next + 1) % n;
	if (ring.held < n)
		++ring.held;
	return true;
}

// `head -n -N` over a pipe: a ring of the last N lines, released as displaced.
//
// A LAST LINE WITH NO DELIMITER IS STILL A LINE, and it is the NEWEST one - so it
// enters the ring like any other and displaces whatever was oldest, which is what
// makes `printf 'a\nb' | head -n -1` write `a\n`.
[[nodiscard]] bool elide_lines_pipe(int fd, const char* name, long long count, char delimiter,
                                    elide_ring& ring) {
	const std::size_t n = static_cast<std::size_t>(count);

	char* const buffer = io_buffer();
	for (;;) {
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got < 0) {
			runtime::report("head: %s: %s", name, std::strerror(errno));
			return false;
		}
		if (got == 0)
			break;
		const char* cursor = buffer;
		const char* const end = buffer + got;
		while (cursor != end) {
			const char* const found = static_cast<const char*>(
				std::memchr(cursor, delimiter, static_cast<std::size_t>(end - cursor)));
			if (found == nullptr) {
				ring.partial.append(cursor, static_cast<std::size_t>(end - cursor));
				break;
			}
			const std::size_t span = static_cast<std::size_t>(found - cursor) + 1;
			bool ok = false;
			if (ring.partial.empty()) {
				ok = release_line(ring, n, cursor, span);
			} else {
				ring.partial.append(cursor, span);
				ok = release_line(ring, n, ring.partial.data(), ring.partial.size());
				ring.partial.clear();
			}
			if (!ok)
				return false;
			cursor = found + 1;
		}
	}
	return ring.partial.empty() ||
	       release_line(ring, n, ring.partial.data(), ring.partial.size());
}

// Which of the algorithms the count asked for: the letter picks the unit and the
// sigil picks the end. `sigil::plus` is not a case of its own - see the spec's
// comment for why `+3` and `3` are one request at this end of the file.
[[nodiscard]] bool head_operand(int fd, const char* name, const head_opts& opts,
                                elide_ring& ring) {
	const long long count = opts.count.value;
	const bool bytes = opts.count.letter == 'c';
	if (opts.count.spelled != args::sigil::minus)
		return bytes ? head_bytes(fd, name, count) : head_stream(fd, name, count, opts.delimiter);

	// All but the last NOTHING is everything, and it has to be said here: a ring of
	// zero slots has no oldest to release and a `% 0` to reach it with.
	if (count <= 0)
		return copy_to_end(fd, "head", name);

	ring.rewind();
	bool handled = false;
	if (bytes) {
		if (!elide_bytes_seekable(fd, name, count, handled))
			return false;
		return handled || elide_bytes_pipe(fd, name, count, ring);
	}
	if (!elide_lines_seekable(fd, name, count, opts.delimiter, handled))
		return false;
	return handled || elide_lines_pipe(fd, name, count, opts.delimiter, ring);
}

} // namespace

runtime::waits_for head_waits(char** argv) {
	const auto parsed = args::parse(kHead, argv);
	return parsed.err ? runtime::waits_for::nothing : operands_wait(parsed.rest);
}

// `head [-qvz] [-c count] [-n count] [file...]`, where a count may be `-count` or
// carry a multiplier suffix, and where `head -5` is still the spelling fingers
// know.
//
// THE HEADER RULE IS POSIX'S AND IS ABOUT THE OPERAND COUNT, not about whether
// the operand is a file: `head a b` writes `==> a <==` before each block and
// `head a` writes none, so a script that reads one file gets bytes and nothing
// else. `-q` and `-v` are coreutils' two overrides of exactly that rule, and they
// arrive as one field with three states so this reads one condition rather than
// two booleans. `tail` beside this file keeps the identical rule from the
// identical helper, which is the point of the helper.
//
// A SHORT READ ON ONE OPERAND DOES NOT STOP THE REST, exactly as in `cat`: the
// status becomes 1 and the next operand is still written.
runtime::builtin_result builtin_head(runtime::shell_state&, const runtime::builtin_context& ctx,
                                     char** argv) {
	const output_scope output{ctx};
	const auto parsed = args::parse(kHead, argv);
	if (parsed.err)
		return {runtime::report_option_error("head", parsed.err, /*coreutils=*/true)};

	char** const operands = parsed.rest;
	int count = 0;
	for (char** a = operands; *a != nullptr; ++a)
		++count;

	// ONE RING FOR THE WHOLE RUN - see elide_ring. It is empty and free unless an
	// eliding count over a pipe actually reaches it.
	elide_ring ring;
	const bool headers = wants_headers(parsed.opts.headers, count);

	int status = 0;
	if (count == 0) {
		if (headers)
			print_file_header(header_name(nullptr), true);
		if (!head_operand(STDIN_FILENO, "-", parsed.opts, ring))
			status = 1;
		return {status};
	}
	// The blank line before a header separates it from the block ABOVE, so it is
	// owed to whether anything was written rather than to the operand's index: an
	// operand that would not open printed nothing, and a leading blank line after
	// its diagnostic would be a separator with nothing on the other side.
	bool wrote_a_block = false;
	// Stopped by a dead reader, as the external would be (#233).
	for (int i = 0; i < count && !runtime::broken_pipe_noted(); ++i) {
		const int fd = open_operand("head", operands[i]);
		if (fd < 0) {
			status = 1;
			continue;
		}
		if (headers) {
			print_file_header(header_name(operands[i]), !wrote_a_block);
			wrote_a_block = true;
		}
		if (!head_operand(fd, operands[i], parsed.opts, ring))
			status = 1;
		close_operand(fd);
	}
	return {status};
}

// What `help head` writes (#148): the usage of the table the parse above reads.
void usage_head(const args::sink& out) {
	args::write_usage(out, "head", kHead);
}

} // namespace lesh::leshnici::coreutils
