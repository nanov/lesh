#include "leshnici/coreutils/builtins.h"
#include "leshtl/clock.h"

#include "leshnici/coreutils/byte_stream.h"
#include "leshnici/coreutils/head_tail.h"
#include "leshnici/coreutils/quoting.h"
#include "runtime/cooperation.h"
#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "leshtl/nul_terminated.h"
#include "leshtl/small_string.h"
#include "leshtl/string.h"
#include "leshtl/vector.h"
#include "substrate/args.h"
#include "substrate/file_watch.h"
#include "substrate/numeric.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <span>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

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
	bool no_watch = false;       // ---disable-inotify (#217)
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
		.help("with --follow=name, reopen a file unchanged for N looks (default 5)"),
	// coreutils' own hidden switch, kept under its own name although on macOS it
	// turns off kqueue: GNU's test suite spells it, and it is how a test - or a
	// user on a filesystem whose events lie - asks for the polling loop (#217).
	args::option{'\0', "-disable-inotify", args::field<&tail_opts::no_watch>}.hidden())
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
//
// AND IT GROWS INTO N, for `tail_byte_ring`'s reason: a slot is made only for a
// line that arrived, so `tail -n 99999999999` of a three-line pipe holds three
// strings rather than asking the allocator for N empty ones up front.
[[nodiscard]] bool tail_ring(int fd, const char* name, long long count, char delimiter) {
	if (count <= 0)
		return true;
	const std::size_t n = static_cast<std::size_t>(count);
	// A line of up to 23 bytes lives in its slot with no block at all.
	tl::vector<tl::small_string> ring;  // one slot per line held, at most n
	std::size_t next = 0;    // once the ring is full, the oldest slot and the next one written
	tl::small_string partial;  // the line still being read across block boundaries
	const auto keep = [&](const char* data, std::size_t size) {
		if (ring.size() < n) {
			ring.emplace_back(data, size);
			return;
		}
		ring[next].assign(data, size);
		next = (next + 1) % n;
	};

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
				keep(cursor, span);
			} else {
				partial.append(cursor, span);
				keep(partial.data(), partial.size());
				partial.clear();
			}
			cursor = newline + 1;
		}
	}
	// A last line with no newline is still a line, and it is the NEWEST one.
	if (!partial.empty())
		keep(partial.data(), partial.size());

	// A ring that never filled is in order from slot zero, where `next` still is.
	for (std::size_t i = 0; i < ring.size(); ++i) {
		const tl::small_string& line = ring[(next + i) % ring.size()];
		if (!write_all(line.data(), line.size()))
			return write_failed("tail");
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
	tl::string ring;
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
			ring.assign(std::string_view{from + (left - n), n});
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
	return wrote || write_failed("tail");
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
		if (!write_all(cursor, static_cast<std::size_t>(end - cursor)))
			return write_failed("tail");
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
		return count.letter == 'c'
			? tail_from_byte(fd, name, count.value)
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

// ===========================================================================
// FOLLOWING (#179)
// ===========================================================================
//
// coreutils' `tail_forever` on its stat-polling path, which is the path it takes
// itself wherever inotify is unavailable: look at every file, write what each
// has grown by, and when nothing has, wait `-s` seconds and look again.
//
// AND THE WATCH DECIDES WHEN TO LOOK, NEVER WHAT A LOOK IS (#217). Where a
// `file_watch` can be established on every followed file - kqueue on macOS,
// inotify on Linux - the wait is on its descriptor instead of on the interval,
// so a line is written the moment it lands and a quiet file costs no wake at
// all. The look itself is the polling loop's, unchanged: every wake `fstat`s
// every file, which is what keeps the two backends one behaviour, and what
// makes a missed or coalesced event harmless rather than a lost line. See
// `follow_watch` for when the watch is and is not used.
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
	bool watch = true;  // false: `---disable-inotify`, the polling loop throughout
};

[[nodiscard]] bool names_stdin(const char* name) noexcept {
	return name == nullptr || std::string_view{name} == "-";
}

// coreutils' `quoteaf` (always quoted) and `quotef` (quoted when it must be),
// over the same quoting `ls` wears. The C locale's quotes, because this shell
// never calls `setlocale` - the divergence quoting.h already records.
[[nodiscard]] tl::small_string quoted(const char* name, bool always) {
	tl::small_string out;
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
//
// ASKED OF THE BUILTIN CONTEXT (#433), not of fd 1: inside a `$( )` the shell
// runs in itself the reader is the shell, which never goes, and fd 1 is not
// the output at all.
[[nodiscard]] bool output_is_monitored() noexcept {
	return g_output != nullptr && g_output->stdout_is_pipe();
}

[[nodiscard]] bool reader_gone() noexcept {
	struct pollfd one {};
	one.fd = STDOUT_FILENO;
	one.events = POLLRDBAND;
	return ::poll(&one, 1, 0) > 0 && (one.revents & (POLLHUP | POLLERR)) != 0;
}

// A BROKEN PIPE ENDS THE FOLLOW THE WAY IT ENDS AN EXTERNAL TAIL, and how is
// not decided here: the extension seam answers every leshnici builtin's dead
// reader in one place (#233, `runtime::note_broken_pipe`). What the follow owes
// it is to NOTE how it found the reader gone and stop - a failed fwrite in
// GNU's `xwrite_stdout` words, a failed flush in `write_error`'s, the interval
// poll with none, because gtail's poll path is silent too.
//
// gtail on macOS follows a failed fwrite with a second line, `write error:
// Broken pipe`, from `close_stdout` re-flushing what stdio kept back - the very
// line tail.c's `clearerr` is there to prevent. That line is not copied: the
// seam discards what stdio kept.
inline constexpr const char* kFlushWords = "write error";

// ---------------------------------------------------------------------------
// THE WATCH (#217)
// ---------------------------------------------------------------------------
//
// WHEN IT IS USED. coreutils turns inotify off, silently, for standard input
// with no name, a file on a remote filesystem, a symlink followed by name, and
// anything that is neither a regular file nor a FIFO; and when a descriptor
// follow could not open a file it was told to retry. lesh keeps those rules
// and is one step stricter: ONLY REGULAR FILES ARE WATCHED. A FIFO, a socket
// or a character device is followed by the polling loop, as it was before -
// kqueue has no vnode event for a pipe at all, and a FIFO whose writer has
// gone reads as end of file on every look, which a readiness wait would turn
// into a spin. Any one file that cannot be watched puts the whole follow on
// the polling loop, because a wait that some file's growth cannot end is a
// wait that delays that file by the length of the deadline.
//
// WHAT IS WATCHED. Every open regular file, for its contents and its identity;
// and with `--follow=name`, each name's DIRECTORY, because a rotation renames
// a new file over the name and the old inode never hears about it.
//
// WHAT THE WAIT IS. The watch's descriptor, standard output when it is a pipe
// (a reader leaving ends the wait - tail.c's `check_output_alive`, without a
// wake per interval), and a deadline only when something is still
// interval-based: `--pid` (every `-s` seconds, as coreutils does), and a name
// follow's periodic re-check, which `--max-unchanged-stats` still forces: a
// name is re-opened after `-s` x N seconds without an event, the time the
// polling loop would have taken to count N quiet looks. A descriptor follow
// with neither waits with no deadline at all.
//
// WHEN THE SET CHANGES - a name re-opened onto a new file, a file given up -
// the watch is rebuilt before the next look, so the look after it sees
// everything the gap could have hidden.
//
// AND WHEN THE KERNEL SAYS NO, the follow goes on polling, as coreutils does:
// silently for a refusal that is about the file (a pipe, a remote filesystem),
// and on Linux with coreutils' two lines for running out of inotify watches or
// instances, which is a machine-wide limit a user may want to know about.
struct follow_watch {
	file_watch watch;
	bool live = false;     // the waits are on `watch`
	bool off = false;      // given up for the rest of the follow: polling
	// The (descriptor, inode) of every followed file when the watch was built;
	// a look that changes either rebuilds it.
	tl::vector<std::pair<int, ino_t>> built_from;
	// --follow=name: a name event or the periodic re-check has asked for the
	// names to be re-opened, and a look has not yet found every file quiet.
	bool names_pending = false;
	std::chrono::steady_clock::time_point next_recheck{};
};

[[nodiscard]] tl::vector<std::pair<int, ino_t>> watched_set(const tl::vector<followed>& files) {
	tl::vector<std::pair<int, ino_t>> set;
	set.reserve(files.size());
	for (const followed& f : files)
		set.emplace_back(f.ignore ? -1 : f.fd, f.ino);
	return set;
}

[[nodiscard]] tl::small_string parent_of(const char* name) {
	const std::string_view path{name};
	const std::size_t slash = path.find_last_of('/');
	if (slash == std::string_view::npos)
		return ".";
	return slash == 0 ? tl::small_string{"/"} : tl::small_string{path.substr(0, slash)};
}

// Ends the watch for the rest of the follow. `errnum` is why, or 0 for a
// refusal that is about the files and is not worth a word.
void give_up_watching(follow_watch& w, [[maybe_unused]] int errnum) {
#if defined(__linux__)
	// tail.c's two messages for a machine-wide inotify limit. Only Linux says
	// them: coreutils never uses kqueue, so on macOS gtail's polling is silent
	// and so is this.
	if (errnum == ENOSPC || errnum == ENOMEM || errnum == EMFILE) {
		runtime::report("tail: inotify resources exhausted");
		runtime::report("tail: inotify cannot be used, reverting to polling");
	}
#endif
	w.watch.close();
	w.live = false;
	w.off = true;
}

// Builds the watch over `files` as they are now, or gives up on it. Answers
// whether the waits may be on it.
bool watch_files(follow_watch& w, const tl::vector<followed>& files, const follow_plan& plan) {
	if (!plan.watch || w.off)
		return false;
	for (const followed& f : files) {
		if (f.ignore)
			continue;
		const bool by_name = plan.mode == follow_mode::name;
		struct stat link {};
		// coreutils' quiet refusals: a descriptor follow still retrying an open,
		// a symlink followed by name, and anything that is not a regular file.
		if ((f.fd < 0 && !by_name) || (f.fd >= 0 && !S_ISREG(f.mode)) ||
		    (by_name && ::lstat(f.name, &link) == 0 && S_ISLNK(link.st_mode))) {
			give_up_watching(w, 0);
			return false;
		}
	}
	if (!w.watch.open()) {
		give_up_watching(w, w.watch.error());
		return false;
	}
	tl::vector<tl::small_string> directories;
	for (const followed& f : files) {
		if (f.ignore)
			continue;
		if (f.fd >= 0 && !w.watch.add_file(f.fd, names_stdin(f.name) ? nullptr : f.name)) {
			give_up_watching(w, w.watch.error());
			return false;
		}
		if (plan.mode != follow_mode::name)
			continue;
		tl::small_string parent = parent_of(f.name);
		if (std::find(directories.begin(), directories.end(), parent) != directories.end())
			continue;
		if (!w.watch.add_directory(parent.c_str())) {
			give_up_watching(w, w.watch.error());
			return false;
		}
		directories.push_back(std::move(parent));
	}
	w.built_from = watched_set(files);
	w.live = true;
	return true;
}

// The periodic re-check's period: N quiet looks of `-s` each, and at least one.
[[nodiscard]] int recheck_ms(const follow_plan& plan) noexcept {
	const unsigned long long looks = std::max<unsigned long long>(plan.max_unchanged, 1);
	const unsigned long long ms = looks * static_cast<unsigned long long>(plan.interval_ms);
	return ms >= static_cast<unsigned long long>(std::numeric_limits<int>::max())
		? std::numeric_limits<int>::max()
		: static_cast<int>(ms);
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

// What a file has grown by, written. Answers the byte count, or -1 having
// reported a read or write failure (or noted a dead reader) - each of which
// ends the follow, as it ends coreutils'.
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
			(void)write_failed("tail");
			return -1;
		}
		total += got;
	}
}

[[nodiscard]] bool any_live(const tl::vector<followed>& files, const follow_plan& plan) noexcept {
	// A name being retried may come back at any look, so it never runs out.
	if (plan.retry && plan.mode == follow_mode::name)
		return true;
	for (const followed& f : files)
		if (f.fd >= 0 || (!f.ignore && plan.retry))
			return true;
	return false;
}

// A descriptor that never has anything to say.
class silent_pipe {
public:
	silent_pipe() = default;
	~silent_pipe() {
		for (const int end : _ends)
			if (end >= 0)
				::close(end);
	}
	silent_pipe(const silent_pipe&) = delete;
	silent_pipe& operator=(const silent_pipe&) = delete;
	[[nodiscard]] int fd() noexcept {
		if (_ends[0] < 0 && ::pipe(_ends) == 0)
			for (const int end : _ends)
				(void)::fcntl(end, F_SETFD, FD_CLOEXEC);
		return _ends[0];
	}

private:
	int _ends[2] = {-1, -1};
};

// The loop. `status` is what the initial pass earned, and is the answer when the
// writer is gone (`--pid`); coreutils' "no files remaining" is a failure of its
// own, and an interrupt is 130.
[[nodiscard]] int follow_files(runtime::shell_state& state, tl::vector<followed>& files,
                               const follow_plan& plan, int status, bool& wrote_a_block) {
	std::size_t last = files.size() - 1;  // the file whose bytes were written last
	bool writer_dead = false;
	const bool monitor_output = output_is_monitored();
	follow_watch watching;
	silent_pipe quiet;
	const bool by_name = plan.mode == follow_mode::name;
	for (;;) {
		// THE INTERRUPT IS ASKED AT THE TOP, not only after a wait: a file that
		// grows faster than it is read never lets the loop reach the wait, and
		// Ctrl-C must still end it. The flag is LEFT SET - the command boundary
		// is where the trap or the interactive default runs.
		if (runtime::utility_ended())
			return 1;  // the seam answers with the signal (#470)
		// And a `kill -PIPE` that landed during the wait is the default action,
		// dealt here at the latest - `poll` is never restarted, so the wait ends
		// with it (#233).
		answer_stray_sigpipe();

		// THE WATCH, BUILT OR REBUILT BEFORE THE LOOK, never after it: a change
		// that lands between the two is then either in the look or in the queue.
		// And DRAINED before the look for the same reason - what the look is
		// about to see is what the drain consumed.
		if (!watching.off && (!watching.live || watched_set(files) != watching.built_from) &&
		    watch_files(watching, files, plan))
			watching.next_recheck =
				tl::steady_clock::now() + std::chrono::milliseconds(recheck_ms(plan));
		if (watching.live) {
			const unsigned fired = watching.watch.drain();
			const auto now = tl::steady_clock::now();
			if (by_name && ((fired & (watch_identity | watch_entries)) != 0 ||
			                now >= watching.next_recheck))
				watching.names_pending = true;
		}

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
				// POLLING counts quiet looks; WATCHING is told when a name may
				// have moved. Either way only a file found quiet is re-opened, so
				// the last lines written to a file before it was rotated away are
				// read from it first.
				if (watching.live) {
					if (watching.names_pending)
						recheck(f, plan);
				} else if (plan.max_unchanged <= f.unchanged++ && by_name) {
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
			if (bytes < 0)
				return 1;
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
				runtime::note_broken_pipe(kFlushWords);
			else if (!runtime::utility_ended())
				runtime::report("tail: %s", std::strerror(errno));
			return 1;
		}
		// THE READER GONE IS A BROKEN PIPE, ended the way a failed write ends it:
		// tail.c's `die_pipe`. Asked every look, as tail.c asks it, so a follow
		// whose file never grows still notices `head` has gone - and silent,
		// because nothing was written to fail.
		if (monitor_output && reader_gone()) {
			runtime::note_broken_pipe(nullptr);
			return 1;
		}
		if (any_input)
			continue;
		// A look that found every file quiet has re-opened every name.
		if (watching.names_pending) {
			watching.names_pending = false;
			watching.next_recheck =
				tl::steady_clock::now() + std::chrono::milliseconds(recheck_ms(plan));
		}
		// ONCE THE WRITER IS GONE THE FILES ARE READ ONE MORE TIME, which is
		// coreutils' answer to the race between its last write and this check.
		if (writer_dead)
			return status;
		writer_dead = plan.pid != 0 && !process_alive(plan.pid);
		if (writer_dead)
			continue;
		// WHAT ENDS THE WAIT: see `follow_watch`. Polling, the interval; watching,
		// the watch, and a deadline only for `--pid` or a name's re-check.
		std::array<int, runtime::cooperation::kMaxWakeDescriptors> wake{-1, -1};
		std::size_t count = 0;
		int ms = plan.interval_ms;
		if (watching.live) {
			wake[count++] = watching.watch.fd();
			if (plan.pid == 0)
				ms = by_name ? recheck_ms(plan) : -1;
		}
		// AND A SIGNAL THAT ENDS THE UTILITY, wherever it lands (#472): it takes
		// the watch away. Polling, there is a pipe that nobody writes to for it.
		if (count == 0 && runtime::g_caught != 0)
			wake[count++] = quiet.fd();
		if (monitor_output)
			wake[count++] = STDOUT_FILENO;
		const runtime::interruptible_wait wait{wake[0]};
		if (runtime::utility_ended())
			continue;
		runtime::before_blocking();
		state.cooperation().await_deadline(ms, std::span<const int>{wake.data(), count});
	}
}

// The option values `args` keeps as words, read the way tail.c reads them. Each
// answers false having reported, and the builtin then exits 1.
[[nodiscard]] bool read_interval(std::string_view text, int& ms) {
	const tl::nul_terminated word{text};
	char* end = nullptr;
	const double seconds = text.empty() ? -1 : std::strtod(word.c_str(), &end);
	if (text.empty() || end == nullptr || *end != '\0' || !(seconds >= 0)) {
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
	tl::vector<followed> files;
	files.resize(static_cast<std::size_t>(count == 0 ? 1 : count));
	for (std::size_t i = 0; i < files.size(); ++i)
		files[i].name = count == 0 ? kStdinWord : operands[i];

	bool found_hyphen = false;
	for (const followed& f : files)
		found_hyphen = found_hyphen || names_stdin(f.name);
	if (found_hyphen && g_output != nullptr && g_output->stdin_is_terminal()) {
		struct stat in {};
		const bool blocking_stdin = plan.pid == 0 && plan.mode == follow_mode::descriptor &&
		                            files.size() == 1 && ::fstat(STDIN_FILENO, &in) == 0 &&
		                            !S_ISREG(in.st_mode);
		if (!blocking_stdin)
			runtime::report("tail: warning: following standard input indefinitely is ineffective");
	}

	int status = 0;
	bool wrote_a_block = false;
	// THE INITIAL PASS ENDS ON A DEAD READER LIKE A LOOK. `tail -f big | head -1`
	// meets it here, long before the loop - `( tail -f big; echo $? ) | head -1`
	// must still reach its `echo`. Flushed before the loop for the reason a look
	// is: a small first chunk is all still in stdio.
	for (followed& f : files) {
		if (runtime::broken_pipe_noted())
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
		bool ok = tail_stream(fd, f.name, opts);
		if (runtime::broken_pipe_noted()) {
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
	bool ended = runtime::broken_pipe_noted();
	if (!ended && std::fflush(stdout) != 0) {
		if (errno == EPIPE)
			runtime::note_broken_pipe(kFlushWords);
		else if (!runtime::utility_ended())
			runtime::report("tail: %s", std::strerror(errno));
		answer = 1;
		ended = true;
	}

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

runtime::waits_for tail_waits(char** argv) {
	const auto parsed = args::parse(kTail, argv);
	if (parsed.err)
		return runtime::waits_for::nothing;
	return parsed.opts.follow != follow_mode::none ? runtime::waits_for::time
	                                               : operands_wait(parsed.rest);
}

// `tail [-fFqvz] [-c count] [-n count] [--follow[=HOW]] [--retry] [--pid=PID]
// [-s N] [--max-unchanged-stats=N] [file...]`, where a count may be `+count` or
// `-count` or carry a multiplier suffix, and where `tail -5` and `tail +5cf` are
// still the spellings fingers know. The header rule and the
// keep-going-after-a-bad-operand rule are `head`'s, from the same helper, for the
// same reason.
runtime::builtin_result builtin_tail(runtime::shell_state& state, const runtime::builtin_context& ctx,
                                     char** argv) {
	const output_scope output{ctx};
	const auto parsed = args::parse(kTail, argv);
	if (parsed.err)
		return {runtime::report_option_error("tail", parsed.err, /*coreutils=*/true)};
	const tail_opts& opts = parsed.opts;

	// THE FOLLOW VALUES, in tail.c's order and with its words and its status 1.
	follow_plan plan;
	if (opts.sleep.data() != nullptr && !read_interval(opts.sleep, plan.interval_ms))
		return {1};
	if (opts.pid.data() != nullptr) {
		const numeric_result pid = parse_integer(opts.pid, numeric_site::follow_pid);
		if (pid.status != numeric_parse::ok) {
			runtime::report("tail: invalid PID: %s",
			                quoted(tl::nul_terminated{opts.pid}.c_str(), true).c_str());
			return {1};
		}
		plan.pid = static_cast<pid_t>(pid.value);
	}
	if (opts.unchanged.data() != nullptr) {
		const numeric_result stats =
			parse_integer(opts.unchanged, numeric_site::follow_unchanged_stats);
		if (stats.status != numeric_parse::ok) {
			runtime::report("tail: invalid maximum number of unchanged stats between opens: %s",
			                quoted(tl::nul_terminated{opts.unchanged}.c_str(), true).c_str());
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
		plan.watch = !opts.no_watch;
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
	// Stopped by a dead reader, as the external would be (#233).
	for (int i = 0; i < count && !runtime::broken_pipe_noted(); ++i) {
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
