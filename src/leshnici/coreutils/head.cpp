#include "leshnici/coreutils/builtins.h"

#include "leshnici/coreutils/byte_stream.h"
#include "runtime/diagnostic.h"
#include "substrate/args.h"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <unistd.h>

namespace lesh::leshnici::coreutils {

namespace {

// ONE COUNT, TWO LETTERS, and POSIX's default of ten lines.
//
// `-n` and `-c` write the SAME field, so which unit was asked for is whichever
// letter wrote it last: `head -c 5 -n 2` is two lines and `head -n 2 -c 5` is
// five bytes, by the second store overwriting the first rather than by any
// bookkeeping here. That is the `-L`/`-P` property `args` was built for, and it
// is why the default has to name its letter as well as its number - a `head` with
// no options is `-n 10`, not a count with no unit.
//
// `store_count` range-checks the argument against the field for free, so
// `head -n abc` and `head -n 99999999999999999999` are both
// `invalid argument to option -n` through the one wording every utility in the
// tree uses - and so is `head -n -3`, which coreutils reads as "all but the last
// three": a second algorithm, refused rather than guessed (#178).
//
// `head -n +3` AND `head -c +3` ARE ACCEPTED AND MEAN `3`. The `+` sigil names a
// position from the START of the input, and `head` already starts there, so the
// two spellings are one request; BSD's `head` accepts it the same way. Only
// `tail` has two ends for the sigil to choose between, and only `tail` reads it.
struct head_opts {
	args::counted count{.value = 10, .letter = 'n'};
};

constexpr auto kHead = args::spec<head_opts>(
	args::option{'n', args::field<&head_opts::count>, args::value("COUNT")}
		.help("write the first COUNT lines instead of the first ten"),
	args::option{'c', args::field<&head_opts::count>, args::value("COUNT")}
		.help("write the first COUNT bytes instead of any count of lines"));

// The first `count` lines of one descriptor.
//
// NO LINE IS EVER MATERIALISED. The buffer is scanned with `memchr` for the
// newline that ENDS the count, and everything before it is handed to `fwrite` in
// one span - so a 400 MB file whose first ten lines are wanted costs one read, a
// memchr walk over at most those ten lines, and one write.
//
// A FINAL LINE WITH NO NEWLINE STILL COUNTS. `printf 'a'` is one line to every
// `head` that exists, so EOF ends the last line as surely as `'\n'` does; the
// loop simply stops writing when the descriptor does.
[[nodiscard]] bool head_stream(int fd, const char* name, long long count) {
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
			const char* const newline =
				static_cast<const char*>(std::memchr(cursor, '\n', static_cast<std::size_t>(end - cursor)));
			if (newline == nullptr) {
				cursor = end;  // the rest of this block is a line still in progress
				break;
			}
			cursor = newline + 1;
			--remaining;
		}
		if (!write_all(buffer, static_cast<std::size_t>(cursor - buffer))) {
			runtime::report("head: %s", std::strerror(errno));
			return false;
		}
		if (remaining == 0)
			return true;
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
// nothing else can see.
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
		if (!write_all(buffer, static_cast<std::size_t>(got))) {
			runtime::report("head: %s", std::strerror(errno));
			return false;
		}
		remaining -= got;
	}
	return true;
}

// Which of the two the count asked for. The unit is the LETTER that wrote the
// count, and `plus` is not read here: see the spec's comment for why `+3` and `3`
// are one request at this end of the file.
[[nodiscard]] bool head_operand(int fd, const char* name, const args::counted& count) {
	return count.letter == 'c' ? head_bytes(fd, name, count.value)
	                           : head_stream(fd, name, count.value);
}

} // namespace

// `head [-c count] [-n count] [file...]`.
//
// THE HEADER RULE IS POSIX'S AND IS ABOUT THE OPERAND COUNT, not about whether
// the operand is a file: `head a b` writes `==> a <==` before each block and
// `head a` writes none, so a script that reads one file gets bytes and nothing
// else. `tail` beside this file keeps the identical rule from the identical
// helper, which is the point of the helper.
//
// A SHORT READ ON ONE OPERAND DOES NOT STOP THE REST, exactly as in `cat`: the
// status becomes 1 and the next operand is still written.
runtime::builtin_result builtin_head(runtime::shell_state&, char** argv) {
	const auto parsed = args::parse(kHead, argv);
	if (parsed.err)
		return {runtime::report_option_error("head", parsed.err)};

	char** const operands = parsed.rest;
	int count = 0;
	for (char** a = operands; *a != nullptr; ++a)
		++count;

	int status = 0;
	if (count == 0) {
		if (!head_operand(STDIN_FILENO, "-", parsed.opts.count))
			status = 1;
		return {status};
	}
	// The blank line before a header separates it from the block ABOVE, so it is
	// owed to whether anything was written rather than to the operand's index: an
	// operand that would not open printed nothing, and a leading blank line after
	// its diagnostic would be a separator with nothing on the other side.
	bool wrote_a_block = false;
	for (int i = 0; i < count; ++i) {
		const int fd = open_operand("head", operands[i]);
		if (fd < 0) {
			status = 1;
			continue;
		}
		if (count > 1) {
			print_file_header(operands[i], !wrote_a_block);
			wrote_a_block = true;
		}
		if (!head_operand(fd, operands[i], parsed.opts.count))
			status = 1;
		close_operand(fd);
	}
	return {status};
}

} // namespace lesh::leshnici::coreutils
