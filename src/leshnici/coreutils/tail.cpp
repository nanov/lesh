#include "leshnici/coreutils/builtins.h"

#include "leshnici/coreutils/byte_stream.h"
#include "leshnici/coreutils/head_tail.h"
#include "leshnici/coreutils/quoting.h"
#include "runtime/cooperation.h"
#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "substrate/args.h"
#include "substrate/numeric.h"

#include <array>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

// The buffer-discarding call is `__fpurge` on glibc and musl, `fpurge` on the
// BSDs and macOS, which have no <stdio_ext.h>.
#if __has_include(<stdio_ext.h>)
#include <stdio_ext.h>
#define LESH_TAIL_HAS_STDIO_EXT 1
#else
#define LESH_TAIL_HAS_STDIO_EXT 0
#endif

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
//
// THE FOLLOW HALF (#179) is coreutils' option set over a stat-polling loop:
// `-f` and a bare `--follow` follow the DESCRIPTOR, `--follow=name` the NAME,
// `-F` is `--follow=name --retry`, and the three values below are kept as the
// words that were typed and read after the parse, because each has its own
// coreutils diagnostic and status 1 rather than the grammar's status 2.
enum class follow_mode : std::uint8_t { none, descriptor, name };

constexpr std::array<args::word_choice, 2> kFollowWords{{
	args::word("name", follow_mode::name),
	args::word("descriptor", follow_mode::descriptor),
}};

struct tail_opts {
	args::counted count{.value = 10, .letter = 'n'};
	header_mode headers = header_mode::multiple;
	char delimiter = '\n';
	follow_mode follow = follow_mode::none;
	bool retry = false;
	std::string_view pid;        // --pid=PID
	std::string_view sleep;      // -s N, --sleep-interval=N
	std::string_view unchanged;  // --max-unchanged-stats=N
};

// `tail -5`, `tail +5`, `tail -5c`, `tail +5l` - `tail.c`'s obsolete form, and the
// one place a `+` word is an option rather than a file name. See
// parse_obsolete_count. `tail -5f` is the same word with the follow on (#179).
[[nodiscard]] bool tail_obsolete(char** argv, tail_opts& into, args::error& err) noexcept {
	bool follow = false;
	const bool consumed =
		parse_obsolete_count(argv, /*admits_plus=*/true, into.count, err, &follow);
	if (follow)
		into.follow = follow_mode::descriptor;
	return consumed;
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
		.help("lines end with NUL rather than newline"),
	args::option{'f', args::field<&tail_opts::follow>, follow_mode::descriptor}
		.help("keep writing what is appended to each file"),
	args::option{'\0', "follow", args::field<&tail_opts::follow>,
	             args::from_words(kFollowWords, "HOW"), follow_mode::descriptor}
		.help("follow by name or by descriptor; bare --follow is the descriptor"),
	args::option{'F', args::field<&tail_opts::follow>, follow_mode::name}
		.also(args::field<&tail_opts::retry>)
		.help("--follow=name --retry"),
	args::option{'\0', "retry", args::field<&tail_opts::retry>}
		.help("keep trying to open a file that cannot be opened"),
	args::option{'\0', "pid", args::field<&tail_opts::pid>, args::value("PID")}
		.help("with -f, stop once process PID is gone"),
	args::option{'s', "sleep-interval", args::field<&tail_opts::sleep>, args::value("N")}
		.help("with -f, wait N seconds between looks (default 1.0)"),
	args::option{'\0', "max-unchanged-stats", args::field<&tail_opts::unchanged>,
	             args::value("N")}
		.help("with --follow=name, reopen a file unchanged for N looks (default 5)"))
	.leading_numeric<&tail_obsolete>();

// From wherever the descriptor now is, to the end of it. The tail of three of the
// four algorithms - each of them is only a different way of deciding where to
// start - so it is written once, in `byte_stream.h`, where `head`'s eliding paths
// reach it too.
//
// `broken_pipe` THROUGHOUT THE INITIAL PASS: null for a plain `tail`, which
// reports a failed write here as it always has; given by `tail -f`, which answers
// a write that found no reader itself, the way its follow loop does (#179).
[[nodiscard]] bool copy_rest(int fd, const char* name, bool* broken_pipe) {
	return copy_to_end(fd, "tail", name, broken_pipe);
}

// A write to standard output that failed: reported, or - EPIPE with a caller
// that asked - only flagged. False either way, for the `return`.
[[nodiscard]] bool write_failed(bool* broken_pipe) {
	if (broken_pipe != nullptr && errno == EPIPE)
		*broken_pipe = true;
	else
		runtime::report("tail: %s", std::strerror(errno));
	return false;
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
                                 bool& handled, bool* broken_pipe) {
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
	return copy_rest(fd, name, broken_pipe);
}

// `-c N` ON A SEEKABLE DESCRIPTOR: THE START IS ARITHMETIC.
//
// The last N BYTES need no scan at all - there is nothing to count, so the
// backward walk above collapses to one subtraction and one seek, and a file
// shorter than N is the whole file. The seek is what says the descriptor is
// seekable, exactly as it does above; `handled` carries that answer back so the
// caller can fall through to the ring.
[[nodiscard]] bool tail_last_bytes(int fd, const char* name, long long count, bool& handled,
                                   bool* broken_pipe) {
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
	return copy_rest(fd, name, broken_pipe);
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
[[nodiscard]] bool tail_ring(int fd, const char* name, long long count, char delimiter,
                             bool* broken_pipe) {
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
		if (!write_all(line.data(), line.size()))
			return write_failed(broken_pipe);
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
[[nodiscard]] bool tail_byte_ring(int fd, const char* name, long long count, bool* broken_pipe) {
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
	return wrote || write_failed(broken_pipe);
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

[[nodiscard]] bool tail_from_byte(int fd, const char* name, long long start, bool* broken_pipe) {
	return skip_bytes(fd, name, start - 1) && copy_rest(fd, name, broken_pipe);
}

[[nodiscard]] bool tail_from_line(int fd, const char* name, long long start, char delimiter,
                                  bool* broken_pipe) {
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
		if (!write_all(cursor, static_cast<std::size_t>(end - cursor)))
			return write_failed(broken_pipe);
	}
}

// The four algorithms, and the two bits of the count that choose between them.
//
// `sigil::minus` IS NOT A FIFTH. coreutils reads `tail -n -5` as `tail -n 5`, so
// the minus is folded into the plain case here rather than at the parse - which
// keeps the fold visible to a reader of this file, and keeps the spelling
// available to `head`, where the same sigil really is a different algorithm.
[[nodiscard]] bool tail_stream(int fd, const char* name, const tail_opts& opts,
                               bool* broken_pipe = nullptr) {
	const args::counted& count = opts.count;
	if (count.spelled == args::sigil::plus)
		return count.letter == 'c'
			? tail_from_byte(fd, name, count.value, broken_pipe)
			: tail_from_line(fd, name, count.value, opts.delimiter, broken_pipe);
	bool handled = false;
	if (count.letter == 'c') {
		if (!tail_last_bytes(fd, name, count.value, handled, broken_pipe))
			return false;
		return handled || tail_byte_ring(fd, name, count.value, broken_pipe);
	}
	if (!tail_seekable(fd, name, count.value, opts.delimiter, handled, broken_pipe))
		return false;
	return handled || tail_ring(fd, name, count.value, opts.delimiter, broken_pipe);
}

// ===========================================================================
// FOLLOWING (#179)
// ===========================================================================
//
// coreutils' `tail_forever` on its stat-polling path, which is the path it takes
// itself wherever inotify is unavailable: look at every file, write what each
// has grown by, and when nothing has, wait `-s` seconds and look again. The
// kqueue/inotify backend is #217; nothing here would change for it but the wait.
//
// THE WAIT IS THE SHELL'S, NOT THIS FILE'S. A builtin runs on the thread that is
// also the line editor, so the interval goes through the cooperation seam: a
// script or `lesh -c` sleeps in `poll` exactly as an external `tail` would, and
// an interactive host parks the execution fiber and keeps the loop turning.
// Either way a caught SIGINT ends the wait early and the loop answers 130 - the
// `read` builtin's model, from `runtime::cooperation::await_deadline`.

// One followed operand: coreutils' `File_spec`, cut to what polling needs.
struct followed {
	const char* name = nullptr;  // the operand, `-` for standard input
	int fd = -1;
	off_t size = 0;              // what has been written of it so far
	struct timespec mtime {};
	mode_t mode = 0;
	dev_t dev = 0;
	ino_t ino = 0;
	int errnum = 0;              // the last open/stat error, -1 for "untailable"
	bool ignore = false;         // given up on: never looked at again
	bool tailable = true;
	unsigned long long unchanged = 0;  // consecutive looks that found nothing
};

struct follow_plan {
	follow_mode mode = follow_mode::descriptor;
	bool retry = false;
	bool headers = false;
	int interval_ms = 1000;
	pid_t pid = 0;
	unsigned long long max_unchanged = 5;
};

[[nodiscard]] bool names_stdin(const char* name) noexcept {
	return name == nullptr || std::string_view{name} == "-";
}

// coreutils' `quoteaf` (always quoted) and `quotef` (quoted when it must be),
// over the same quoting `ls` wears. The C locale's quotes, because this shell
// never calls `setlocale` - the divergence quoting.h already records.
[[nodiscard]] std::string quoted(const char* name, bool always) {
	std::string out;
	if (!quote_name(name, always ? quote_style::shell_escape_always : quote_style::shell_escape,
	                {}, out))
		out = name;
	return out;
}

[[nodiscard]] struct timespec mtime_of(const struct stat& st) noexcept {
#if defined(__APPLE__)
	return st.st_mtimespec;
#else
	return st.st_mtim;
#endif
}

[[nodiscard]] bool same_time(const struct timespec& a, const struct timespec& b) noexcept {
	return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

// tail.c's IS_TAILABLE_FILE_TYPE: what can grow.
[[nodiscard]] bool tailable_type(mode_t mode) noexcept {
	return S_ISREG(mode) || S_ISFIFO(mode) || S_ISSOCK(mode) || S_ISCHR(mode);
}

// Something to read on a descriptor that is not a regular file, asked without
// blocking. Never `O_NONBLOCK` on a descriptor this file did not open: standard
// input may be the terminal the shell itself reads, and that flag lives on the
// shared file description.
[[nodiscard]] bool readable_now(int fd) noexcept {
	struct pollfd one {};
	one.fd = fd;
	one.events = POLLIN;
	return ::poll(&one, 1, 0) > 0 && (one.revents & (POLLIN | POLLHUP)) != 0;
}

void close_followed(followed& f) noexcept {
	if (f.fd >= 0 && f.fd != STDIN_FILENO)
		::close(f.fd);
	f.fd = -1;
}

void record_open(followed& f, int fd, off_t size, const struct stat& st) noexcept {
	f.fd = fd;
	f.size = size;
	f.mtime = mtime_of(st);
	f.mode = st.st_mode;
	f.dev = st.st_dev;
	f.ino = st.st_ino;
	f.unchanged = 0;
	f.ignore = false;
}

// IS THE WRITER STILL THERE. coreutils' `kill(pid, 0)`, which answers "exists"
// for a ZOMBIE - and here that is not a corner: the builtin runs inside the
// shell, so `sleep 1 & tail -f --pid=$! log` names the shell's OWN child, and
// lesh leaves a finished background job a zombie until `wait` asks for it. An
// external tail never meets this because its parent shell is the one that
// reaps. So an exited child is asked about with `WNOWAIT`, which looks without
// reaping: a `wait $!` afterwards still gets the status.
[[nodiscard]] bool process_alive(pid_t pid) noexcept {
	if (::kill(pid, 0) != 0 && errno != EPERM)
		return false;
	siginfo_t info {};
	if (::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
	    info.si_pid == pid)
		return false;
	return true;
}

// IS ANYONE STILL READING. coreutils' `check_output_alive`, asked of standard
// output only when it is a pipe or a FIFO (tail.c's `monitor_output`), so a
// terminal or a regular file is never touched. A zero-timeout `poll` reads
// nothing and writes nothing. The event asked for is iopoll.c's POLLRDBAND
// rather than 0: measured on macOS, a pipe whose reader has closed answers
// POLLHUP to POLLRDBAND, POLLIN or POLLOUT, and answers NOTHING to an empty
// event mask - and a live pipe answers 0 to POLLRDBAND, full or not. A NAMED
// FIFO answers nothing either way on macOS; there the next failed write is still
// what ends the follow.
[[nodiscard]] bool output_is_monitored() noexcept {
	struct stat out {};
	return ::fstat(STDOUT_FILENO, &out) == 0 && S_ISFIFO(out.st_mode);
}

[[nodiscard]] bool reader_gone() noexcept {
	struct pollfd one {};
	one.fd = STDOUT_FILENO;
	one.events = POLLRDBAND;
	return ::poll(&one, 1, 0) > 0 && (one.revents & (POLLHUP | POLLERR)) != 0;
}

// A BROKEN PIPE ENDS THE FOLLOW THE WAY IT ENDS AN EXTERNAL TAIL, SEEN FROM THE
// SHELL: status 141, and the shell carries on. An external tail dies of the
// signal and its parent reads 128+SIGPIPE; this one runs inside the shell, so
// the signal would take the shell with it - `( tail -f q; echo $? ) | head -1`
// never reached its `echo`. bash, zsh, dash and fish with GNU tail all print
// 141 there. The status is the whole of what is kept, so nothing is raised.
//
// IGNORED IS THE ONE DISPOSITION THAT CHANGES IT, because SIG_IGN is the one an
// exec'd tail inherits: it then sees EPIPE, and coreutils' `die_pipe` exits 1
// without a word. A `trap 'cmd' PIPE` is a handler, which exec resets to the
// default, so the external tail is still killed - 141, and the trap does not run.
//
// ASKED OF THE SHELL, NOT THE KERNEL. Which ignore an exec'd tail would inherit
// is `become_command`'s decision, and this answers by the same predicate: a
// user's `trap '' PIPE` or an ignore given on entry reaches it, the interactive
// host's own ignore does not. A forked stage that runs this builtin never execs,
// so it still HOLDS the host's SIG_IGN - asking `sigaction` answered 1 there,
// where bash with gtail answers 141.
[[nodiscard]] int broken_pipe_status(const runtime::shell_state& state) noexcept {
	return state.signals().ignore_reaches_command(SIGPIPE) ? 1 : 128 + SIGPIPE;
}

// What stdio still holds for a pipe nobody reads, thrown away, and the error
// with it - or the executor's flush after the builtin would write it again, this
// time with SIGPIPE delivered, and `drop_unwritable_output` would add an
// `I/O error` no external tail ever prints.
void discard_unwritten_output() noexcept {
#if LESH_TAIL_HAS_STDIO_EXT
	__fpurge(stdout);
#else
	(void)::fpurge(stdout);
#endif
	std::clearerr(stdout);
}

// SIGPIPE HELD OFF FOR ONE LOOK'S WRITES. With the default disposition the
// kernel sends the signal on the failing `write` itself, before EPIPE is ever
// returned, so the status above could not be reached without it. Blocked for the
// calling thread only - a fiber is on this thread, and the scope never spans the
// wait, where another one may run.
//
// THE SIGNAL THIS WRITE CAUSED IS TAKEN BACK before the mask is restored, or the
// restore would deliver it. ONLY that one: a SIGPIPE already pending when the
// look began (a `kill -PIPE`, or one the caller had blocked) is not this tail's
// to swallow, and is left to be delivered as it would have been. `sigwait` and
// not `sigtimedwait`, which macOS lacks - it cannot block, because it is only
// called with the signal pending.
class sigpipe_held {
public:
	sigpipe_held() noexcept {
		sigemptyset(&_pipe);
		sigaddset(&_pipe, SIGPIPE);
		(void)::pthread_sigmask(SIG_BLOCK, &_pipe, &_before);
		_already_pending = pending();
	}
	~sigpipe_held() {
		if (_broke && !_already_pending && pending()) {
			int taken = 0;
			(void)::sigwait(&_pipe, &taken);
		}
		(void)::pthread_sigmask(SIG_SETMASK, &_before, nullptr);
	}
	sigpipe_held(const sigpipe_held&) = delete;
	sigpipe_held& operator=(const sigpipe_held&) = delete;

	// A write in this scope failed with EPIPE: the signal it raised is ours.
	void broke() noexcept { _broke = true; }

private:
	[[nodiscard]] static bool pending() noexcept {
		sigset_t now;
		sigemptyset(&now);
		return ::sigpending(&now) == 0 && sigismember(&now, SIGPIPE) == 1;
	}

	sigset_t _pipe;
	sigset_t _before;
	bool _already_pending = false;
	bool _broke = false;
};

// HOW THE BROKEN PIPE WAS FOUND, which decides GNU's words when there are any:
// a failed `fwrite` is tail.c's `xwrite_stdout`, a failed `fflush` its
// `write_error`. The interval poll finds it without a write, and is silent.
enum class pipe_found : std::uint8_t { by_write, by_flush };

// A WRITE THAT FOUND NO READER ENDS THE FOLLOW, in the initial pass or in a
// look: see broken_pipe_status. 141 says nothing, because an external tail dies
// of the signal before it could. Status 1 is the exec'd tail that inherited the
// ignore and saw EPIPE, and it speaks, ONCE, in gtail 9.12's words:
//
//   failed fwrite: `tail: error writing 'standard output': Broken pipe`
//   failed fflush: `tail: write error: Broken pipe`
//
// gtail on macOS follows the first with a second line, `write error: Broken
// pipe`, from `close_stdout` re-flushing what stdio kept back - the very line
// tail.c's `clearerr` is there to prevent. That line is not copied. What stdio
// kept is discarded instead, so the executor's own flush finds nothing to add an
// `I/O error` about either.
[[nodiscard]] int end_broken_pipe(const runtime::shell_state& state, sigpipe_held& held,
                                  pipe_found how) {
	held.broke();
	const int status = broken_pipe_status(state);
	if (status == 1)
		runtime::report(how == pipe_found::by_flush
		                    ? "tail: write error: %s"
		                    : "tail: error writing 'standard output': %s",
		                std::strerror(EPIPE));
	discard_unwritten_output();
	return status;
}

// tail.c's `recheck`: open the NAME again and decide what it is now. The
// messages and their spacing are coreutils 9.12's, measured against gtail.
void recheck(followed& f, const follow_plan& plan) {
	const bool from_stdin = names_stdin(f.name);
	const char* const pretty = header_name(f.name);
	const int fd = from_stdin ? STDIN_FILENO
	                          : ::open(f.name, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	const int open_errno = errno;
	const bool was_tailable = f.tailable;
	const int previous = f.errnum;
	f.tailable = fd >= 0;

	struct stat st {};
	bool ok = true;
	if (fd < 0 || ::fstat(fd, &st) != 0) {
		ok = false;
		f.errnum = fd < 0 ? open_errno : errno;
		if (!f.tailable) {
			if (was_tailable)
				runtime::report("tail: %s has become inaccessible: %s",
				                quoted(pretty, true).c_str(), std::strerror(f.errnum));
		} else if (previous != f.errnum) {
			runtime::report("tail: %s: %s", quoted(pretty, false).c_str(),
			                std::strerror(f.errnum));
		}
	} else if (!tailable_type(st.st_mode)) {
		ok = false;
		f.errnum = -1;
		f.tailable = false;
		f.ignore = !(plan.retry && plan.mode == follow_mode::name);
		if (was_tailable || previous != f.errnum)
			runtime::report("tail: %s has been replaced with an untailable file%s",
			                quoted(pretty, true).c_str(),
			                f.ignore ? "; giving up on this name" : "");
	} else {
		f.errnum = 0;
	}

	bool fresh = false;
	if (!ok) {
		if (fd >= 0 && !from_stdin)
			::close(fd);
		close_followed(f);
	} else if (previous != 0 && previous != ENOENT) {
		fresh = true;
		close_followed(f);
		runtime::report("tail: %s has become accessible", quoted(pretty, true).c_str());
	} else if (f.fd < 0) {
		// A NEW FILE even if the inode is the old one: it was missing a look ago,
		// so a name renamed away and back is written again from its start.
		fresh = true;
		runtime::report("tail: %s has appeared;  following new file",
		                quoted(pretty, true).c_str());
	} else if (f.ino != st.st_ino || f.dev != st.st_dev) {
		// Log rotation: the name is another file now, and that one is followed.
		fresh = true;
		runtime::report("tail: %s has been replaced;  following new file",
		                quoted(pretty, true).c_str());
		close_followed(f);
	} else if (!from_stdin) {
		::close(fd);  // nothing changed; the descriptor already held is the file
	}

	if (fresh) {
		record_open(f, fd, 0, st);
		if (S_ISREG(st.st_mode))
			(void)::lseek(fd, 0, SEEK_SET);
	}
}

// What `dump_remainder` answers for a write that found no reader: nothing is
// reported here, because whether anything is is end_broken_pipe's to decide.
inline constexpr long long kBrokenPipe = -2;

// What a file has grown by, written. Answers the byte count, -1 having
// reported a read or write failure - both of which end the follow, as they end
// coreutils' - or kBrokenPipe.
[[nodiscard]] long long dump_remainder(followed& f) {
	long long total = 0;
	char* const buffer = io_buffer();
	for (;;) {
		if (!S_ISREG(f.mode) && !readable_now(f.fd))
			return total;
		const ssize_t got = read_some(f.fd, buffer, kIoBufferSize);
		if (got == 0)
			return total;
		if (got < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				return total;
			runtime::report("tail: %s: %s", header_name(f.name), std::strerror(errno));
			return -1;
		}
		if (!write_all(buffer, static_cast<std::size_t>(got))) {
			if (errno == EPIPE)
				return kBrokenPipe;
			runtime::report("tail: %s", std::strerror(errno));
			return -1;
		}
		total += got;
	}
}

[[nodiscard]] bool any_live(const std::vector<followed>& files, const follow_plan& plan) noexcept {
	// A name being retried may come back at any look, so it never runs out.
	if (plan.retry && plan.mode == follow_mode::name)
		return true;
	for (const followed& f : files)
		if (f.fd >= 0 || (!f.ignore && plan.retry))
			return true;
	return false;
}

// The loop. `status` is what the initial pass earned, and is the answer when the
// writer is gone (`--pid`); coreutils' "no files remaining" is a failure of its
// own, and an interrupt is 130.
[[nodiscard]] int follow_files(runtime::shell_state& state, std::vector<followed>& files,
                               const follow_plan& plan, int status, bool& wrote_a_block) {
	std::size_t last = files.size() - 1;  // the file whose bytes were written last
	bool writer_dead = false;
	const bool monitor_output = output_is_monitored();
	for (;;) {
		// THE INTERRUPT IS ASKED AT THE TOP, not only after a wait: a file that
		// grows faster than it is read never lets the loop reach the wait, and
		// Ctrl-C must still end it. The flag is LEFT SET - the command boundary
		// is where the trap or the interactive default runs.
		if (state.signals().pending(SIGINT))
			return 128 + SIGINT;

		// This look's writes, from the first byte to the flush; reset before the
		// wait, which the hold must never span.
		std::optional<sigpipe_held> held{std::in_place};

		bool any_input = false;
		for (std::size_t i = 0; i < files.size(); ++i) {
			followed& f = files[i];
			if (f.ignore)
				continue;
			if (f.fd < 0) {
				recheck(f, plan);
				continue;
			}
			struct stat st {};
			if (::fstat(f.fd, &st) != 0) {
				f.errnum = errno;
				runtime::report("tail: %s: %s", quoted(header_name(f.name), false).c_str(),
				                std::strerror(f.errnum));
				close_followed(f);
				continue;
			}
			// A regular file's size and time say whether it grew; anything else
			// says so by having bytes to read.
			const bool unchanged = S_ISREG(st.st_mode)
				? f.mode == st.st_mode && f.size == st.st_size && same_time(f.mtime, mtime_of(st))
				: f.mode == st.st_mode && !readable_now(f.fd);
			if (unchanged) {
				if (plan.max_unchanged <= f.unchanged++ && plan.mode == follow_mode::name) {
					recheck(f, plan);
					f.unchanged = 0;
				}
				continue;
			}
			f.mtime = mtime_of(st);
			f.mode = st.st_mode;
			f.unchanged = 0;
			if (S_ISREG(st.st_mode) && st.st_size < f.size) {
				// Assume it was truncated to nothing: everything there now is new.
				runtime::report("tail: %s: file truncated",
				                quoted(header_name(f.name), false).c_str());
				(void)::lseek(f.fd, 0, SEEK_SET);
				f.size = 0;
			}
			if (i != last) {
				if (plan.headers) {
					print_file_header(header_name(f.name), !wrote_a_block);
					wrote_a_block = true;
				}
				last = i;
			}
			const long long bytes = dump_remainder(f);
			if (bytes == kBrokenPipe)
				return end_broken_pipe(state, *held, pipe_found::by_write);
			if (bytes < 0) {
				// Reported already; a reader gone as well must not outlive the hold.
				if (std::fflush(stdout) != 0 && errno == EPIPE) {
					held->broke();
					discard_unwritten_output();
				}
				return 1;
			}
			any_input = any_input || bytes != 0;
			f.size += static_cast<off_t>(bytes);
		}

		if (!any_live(files, plan)) {
			runtime::report("tail: no files remaining");
			return 1;
		}
		// FLUSHED EVERY LOOK: the executor flushes around a builtin, and this one
		// does not return.
		if (std::fflush(stdout) != 0) {
			if (errno == EPIPE)
				return end_broken_pipe(state, *held, pipe_found::by_flush);
			runtime::report("tail: %s", std::strerror(errno));
			return 1;
		}
		held.reset();
		// THE READER GONE IS A BROKEN PIPE, ended the way a failed write ends it:
		// tail.c's `die_pipe`, seen from the shell - see broken_pipe_status. Asked
		// every look, as tail.c asks it, so a follow whose file never grows still
		// notices `head` has gone.
		if (monitor_output && reader_gone())
			return broken_pipe_status(state);
		if (any_input)
			continue;
		// ONCE THE WRITER IS GONE THE FILES ARE READ ONE MORE TIME, which is
		// coreutils' answer to the race between its last write and this check.
		if (writer_dead)
			return status;
		writer_dead = plan.pid != 0 && !process_alive(plan.pid);
		if (!writer_dead)
			state.cooperation().await_deadline(plan.interval_ms);
	}
}

// The option values `args` keeps as words, read the way tail.c reads them. Each
// answers false having reported, and the builtin then exits 1.
[[nodiscard]] bool read_interval(std::string_view text, int& ms) {
	const std::string word{text};
	char* end = nullptr;
	const double seconds = word.empty() ? -1 : std::strtod(word.c_str(), &end);
	if (word.empty() || end == nullptr || *end != '\0' || !(seconds >= 0)) {
		runtime::report("tail: invalid number of seconds: %s", quoted(word.c_str(), true).c_str());
		return false;
	}
	const double millis = std::ceil(seconds * 1000.0);
	ms = millis >= static_cast<double>(std::numeric_limits<int>::max())
		? std::numeric_limits<int>::max()
		: static_cast<int>(millis);
	return true;
}

// `tail -f`, `-F`, `--follow[=HOW]`: the initial pass `tail` always makes, with
// every descriptor kept, and then the loop.
[[nodiscard]] int tail_and_follow(runtime::shell_state& state, char** operands, int count,
                                  const tail_opts& opts, const follow_plan& plan) {
	// coreutils refuses before it writes anything: a name is what is reopened.
	if (plan.mode == follow_mode::name) {
		bool hyphen = count == 0;
		for (int i = 0; i < count; ++i)
			hyphen = hyphen || names_stdin(operands[i]);
		if (hyphen) {
			runtime::report("tail: cannot follow '-' by name");
			return 1;
		}
	}

	static const char kStdinWord[] = "-";
	std::vector<followed> files(static_cast<std::size_t>(count == 0 ? 1 : count));
	for (std::size_t i = 0; i < files.size(); ++i)
		files[i].name = count == 0 ? kStdinWord : operands[i];

	bool found_hyphen = false;
	for (const followed& f : files)
		found_hyphen = found_hyphen || names_stdin(f.name);
	if (found_hyphen && ::isatty(STDIN_FILENO)) {
		struct stat in {};
		const bool blocking_stdin = plan.pid == 0 && plan.mode == follow_mode::descriptor &&
		                            files.size() == 1 && ::fstat(STDIN_FILENO, &in) == 0 &&
		                            !S_ISREG(in.st_mode);
		if (!blocking_stdin)
			runtime::report("tail: warning: following standard input indefinitely is ineffective");
	}

	int status = 0;
	bool wrote_a_block = false;
	// THE INITIAL PASS IS HELD LIKE A LOOK. `tail -f big | head -1` meets its
	// dead reader here, long before the loop, and an unguarded write there killed
	// the shell running the builtin - `( tail -f big; echo $? ) | head -1` never
	// reached its `echo`. Flushed inside the hold, for the same reason a look is.
	std::optional<sigpipe_held> held{std::in_place};
	bool broke = false;
	for (followed& f : files) {
		if (broke)
			break;
		const int fd = open_operand("tail", f.name);
		if (fd < 0) {
			f.errnum = errno;
			f.tailable = false;
			f.ignore = !plan.retry;
			status = 1;
			continue;
		}
		f.fd = fd;
		if (plan.headers) {
			print_file_header(header_name(f.name), !wrote_a_block);
			wrote_a_block = true;
		}
		bool ok = tail_stream(fd, f.name, opts, &broke);
		if (broke) {
			close_followed(f);
			break;
		}
		struct stat st {};
		if (::fstat(fd, &st) != 0) {
			f.errnum = errno;
			runtime::report("tail: %s: %s", header_name(f.name), std::strerror(errno));
			ok = false;
		} else if (!tailable_type(st.st_mode)) {
			f.errnum = -1;
			runtime::report("tail: %s: cannot follow end of this type of file%s",
			                quoted(header_name(f.name), false).c_str(),
			                plan.retry && plan.mode == follow_mode::name
			                    ? ""
			                    : "; giving up on this name");
			ok = false;
		}
		if (!ok) {
			status = 1;
			f.ignore = !(plan.retry && plan.mode == follow_mode::name);
			close_followed(f);
			continue;
		}
		// `tail -n 0 -f` wrote nothing and must still start at the END: what
		// follows is what is appended, never what was there.
		if (S_ISREG(st.st_mode) && opts.count.spelled != args::sigil::plus &&
		    opts.count.value <= 0)
			(void)::lseek(fd, 0, SEEK_END);
		const off_t at = S_ISREG(st.st_mode) ? ::lseek(fd, 0, SEEK_CUR) : 0;
		record_open(f, fd, at < 0 ? 0 : at, st);
	}
	int answer = status;
	bool ended = false;
	if (broke) {
		answer = end_broken_pipe(state, *held, pipe_found::by_write);
		ended = true;
	} else if (std::fflush(stdout) != 0) {
		if (errno == EPIPE) {
			answer = end_broken_pipe(state, *held, pipe_found::by_flush);
		} else {
			runtime::report("tail: %s", std::strerror(errno));
			answer = 1;
		}
		ended = true;
	}
	held.reset();

	// POSIX: with no operand and standard input a pipe, `-f` is ignored - and
	// coreutils extends that to every `-` operand that is a pipe or a FIFO.
	std::size_t viable = 0;
	for (followed& f : files) {
		if (names_stdin(f.name) && !f.ignore && f.fd >= 0 && S_ISFIFO(f.mode)) {
			f.fd = -1;
			f.ignore = true;
		} else {
			++viable;
		}
	}
	if (!ended && viable != 0)
		answer = follow_files(state, files, plan, status, wrote_a_block);
	std::fflush(stdout);
	for (followed& f : files)
		close_followed(f);
	return answer;
}

} // namespace

// `tail [-fFqvz] [-c count] [-n count] [--follow[=HOW]] [--retry] [--pid=PID]
// [-s N] [--max-unchanged-stats=N] [file...]`, where a count may be `+count` or
// `-count` or carry a multiplier suffix, and where `tail -5` and `tail +5cf` are
// still the spellings fingers know. The header rule and the
// keep-going-after-a-bad-operand rule are `head`'s, from the same helper, for the
// same reason.
runtime::builtin_result builtin_tail(runtime::shell_state& state, char** argv) {
	const auto parsed = args::parse(kTail, argv);
	if (parsed.err)
		return {runtime::report_option_error("tail", parsed.err)};
	const tail_opts& opts = parsed.opts;

	// THE FOLLOW VALUES, in tail.c's order and with its words and its status 1.
	follow_plan plan;
	if (opts.sleep.data() != nullptr && !read_interval(opts.sleep, plan.interval_ms))
		return {1};
	if (opts.pid.data() != nullptr) {
		const numeric_result pid = parse_integer(opts.pid, numeric_site::follow_pid);
		if (pid.status != numeric_parse::ok) {
			runtime::report("tail: invalid PID: %s",
			                quoted(std::string{opts.pid}.c_str(), true).c_str());
			return {1};
		}
		plan.pid = static_cast<pid_t>(pid.value);
	}
	if (opts.unchanged.data() != nullptr) {
		const numeric_result stats =
			parse_integer(opts.unchanged, numeric_site::follow_unchanged_stats);
		if (stats.status != numeric_parse::ok) {
			runtime::report("tail: invalid maximum number of unchanged stats between opens: %s",
			                quoted(std::string{opts.unchanged}.c_str(), true).c_str());
			return {1};
		}
		plan.max_unchanged = static_cast<unsigned long long>(stats.value);
	}
	const bool following = opts.follow != follow_mode::none;
	if (opts.retry) {
		if (!following)
			runtime::report("tail: warning: --retry ignored; --retry is useful only when following");
		else if (opts.follow == follow_mode::descriptor)
			runtime::report("tail: warning: --retry only effective for the initial open");
	}
	if (plan.pid != 0 && !following)
		runtime::report("tail: warning: PID ignored; --pid=PID is useful only when following");

	char** const operands = parsed.rest;
	int count = 0;
	for (char** a = operands; *a != nullptr; ++a)
		++count;

	const bool headers = wants_headers(opts.headers, count);
	if (following) {
		plan.mode = opts.follow;
		plan.retry = opts.retry;
		plan.headers = headers;
		return {tail_and_follow(state, operands, count, opts, plan)};
	}

	int status = 0;
	if (count == 0) {
		if (headers)
			print_file_header(header_name(nullptr), true);
		if (!tail_stream(STDIN_FILENO, "-", opts))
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
		if (!tail_stream(fd, operands[i], opts))
			status = 1;
		close_operand(fd);
	}
	return {status};
}

// What `help tail` writes (#148): the usage of the table the parse above reads.
void usage_tail(const args::sink& out) {
	args::write_usage(out, "tail", kTail);
}

} // namespace lesh::leshnici::coreutils
