#include "leshnici/coreutils/builtins.h"

#include "leshnici/coreutils/byte_stream.h"
#include "runtime/diagnostic.h"
#include "substrate/args.h"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace lesh::leshnici::coreutils {

namespace {

// coreutils `cat.c`'s ten letters, and no eleventh (#182).
//
// POSIX SPECIFIES ONLY `-u`. The other nine are what people actually type -
// `cat -n`, `cat -A` on a file with CRLFs, `cat -s` on a log - and #165 shipped
// none of them, so `cat -n` opened a file called `-n` in every other shell's
// muscle memory and was a usage error here. The list is coreutils' whole list
// because a subset would be a second thing to remember: `-A` `-b` `-e` `-E` `-n`
// `-s` `-t` `-T` `-u` `-v`.
//
// THREE OF THEM ARE ALIASES FOR TWO OR THREE OTHERS - `-A` is `-vET`, `-e` is
// `-vE`, `-t` is `-vT` - and each gets its OWN bool field rather than writing
// the fields it stands for. A row binds one field (substrate/args.h), so this is
// what the table can say; the fold below is one `||` per letter and happens once,
// after the parse. Cumulative rather than last-one-wins is also the right
// answer: coreutils' getopt loop only ever turns these on, and `cat -A -n` means
// both.
//
// `-u` IS ACCEPTED AND IGNORED, which is what coreutils does and what POSIX
// permits ("the -u option shall have no effect" is not what it says, but every
// implementation writes through a buffer and flushes at exit). Here the reason is
// stronger than habit: byte_stream.h writes through `stdout` deliberately, so
// that the executor's flush around every builtin call keeps this utility's output
// in order with `echo`'s and `ferror(stdout)` still turns a full disk into a
// non-zero status. A `-u` that dropped to `write(2)` would give up all three to
// honour a letter nobody's script depends on.
struct cat_opts {
	bool number = false;           // -n
	bool number_nonblank = false;  // -b
	bool show_ends = false;        // -E
	bool show_tabs = false;        // -T
	bool show_nonprinting = false; // -v
	bool squeeze_blank = false;    // -s
	bool all = false;              // -A, folded into -v -E -T
	bool ends_alias = false;       // -e, folded into -v -E
	bool tabs_alias = false;       // -t, folded into -v -T
	bool unbuffered = false;       // -u, accepted and ignored
};

constexpr auto kCat = args::spec<cat_opts>(
	args::option{'A', args::field<&cat_opts::all>}
		.help("equivalent to -vET"),
	args::option{'b', args::field<&cat_opts::number_nonblank>}
		.help("number the non-empty output lines, overriding -n"),
	args::option{'e', args::field<&cat_opts::ends_alias>}
		.help("equivalent to -vE"),
	args::option{'E', args::field<&cat_opts::show_ends>}
		.help("write $ at the end of each line"),
	args::option{'n', args::field<&cat_opts::number>}
		.help("number all output lines"),
	args::option{'s', args::field<&cat_opts::squeeze_blank>}
		.help("write no more than one of each run of repeated empty lines"),
	args::option{'t', args::field<&cat_opts::tabs_alias>}
		.help("equivalent to -vT"),
	args::option{'T', args::field<&cat_opts::show_tabs>}
		.help("write tabs as ^I"),
	args::option{'u', args::field<&cat_opts::unbuffered>}
		.help("accepted for POSIX and ignored: the output is stdio's either way"),
	args::option{'v', args::field<&cat_opts::show_nonprinting>}
		.help("write non-printing characters as ^X and M-X"));

// What the formatting loop actually reads, after the aliases are folded and `-b`
// has had its say. Three fields fewer than the parsed struct, and none of them
// an alias, so the loop below never asks "was that -A or -T".
struct cat_format {
	bool number = false;
	bool number_nonblank = false;
	bool show_ends = false;
	bool show_tabs = false;
	bool show_nonprinting = false;
	bool squeeze_blank = false;

	// THE FAST PATH'S QUESTION, asked once. `-u` is deliberately not in it: it
	// changes nothing, so `cat -u big.iso` must still be the whole-span copy.
	[[nodiscard]] constexpr bool formats() const noexcept {
		return number || number_nonblank || show_ends || show_tabs || show_nonprinting ||
		       squeeze_blank;
	}
};

[[nodiscard]] constexpr cat_format fold(const cat_opts& o) noexcept {
	cat_format f;
	f.number_nonblank = o.number_nonblank;
	// `-b` OVERRIDES `-n` (coreutils, and every `cat` that has both): numbering
	// happens for every non-empty line under either letter, and the difference is
	// only whether an EMPTY line gets a number too. Carrying `number` as "any
	// numbering at all" makes that one `&& !number_nonblank` down in the loop
	// instead of a second question at every line start.
	f.number = o.number || o.number_nonblank;
	f.show_ends = o.show_ends || o.all || o.ends_alias;
	f.show_tabs = o.show_tabs || o.all || o.tabs_alias;
	f.show_nonprinting = o.show_nonprinting || o.all || o.ends_alias || o.tabs_alias;
	f.squeeze_blank = o.squeeze_blank;
	return f;
}

// Whether a read may wait for somebody: what was read before it is then handed
// on first, as cat(1) does. Without that `cat >file`, a line and Ctrl-C lost the
// line, and `slow | cat | next` came late. A file never waits, and several small
// ones stay one write.
[[nodiscard]] bool may_wait(int fd) noexcept {
	struct stat s;
	return fd == STDIN_FILENO || ::fstat(fd, &s) != 0 || !S_ISREG(s.st_mode);
}

// One descriptor, copied whole. The buffer is the shared 64 KiB one and no line
// is ever looked for: `cat` does not care where the newlines are, so it does not
// look, which is what makes it the fastest of the three.
[[nodiscard]] bool copy_stream(int fd, const char* name) {
	char* const buffer = io_buffer();
	const bool waits = may_wait(fd);
	for (;;) {
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got == 0)
			return true;
		if (got < 0) {
			runtime::report("cat: %s: %s", name, std::strerror(errno));
			return false;
		}
		if (!write_all(buffer, static_cast<std::size_t>(got)) || (waits && !out_flush()))
			return write_failed("cat");
	}
}

// The most one input byte can become, plus the most a line START can prepend.
// Four for `M-^X`, one for `$`, one for the newline, and the counter's field -
// twenty digits is `ULONG_MAX` on a 64-bit machine and the field never grows past
// what its digits need. Checking this much room ONCE per input byte is what lets
// every writer below store without a bounds test of its own.
inline constexpr std::size_t kLineNumberMax = 21; // 20 digits and the tab
inline constexpr std::size_t kMaxStepBytes = kLineNumberMax + 4 + 2;

static_assert(kMaxStepBytes < kIoBufferSize, "a step has to fit in an empty block");

// THE FORMATTING PATH'S OUTPUT SIDE, and the reason it is a second buffer rather
// than the shared one: the input block is still being walked while this is being
// filled, and `-v` makes the output up to four times the input, so the two cannot
// be the same bytes. `static thread_local` for byte_stream.h's reason - a builtin
// runs on the shell's own stack and 64 KiB of it is not this code's to take - and
// it costs nothing until a formatting letter is typed, because the fast path
// never names it.
struct block {
	char* at = nullptr;
	std::size_t used = 0;

	// Everything below stores through `put`, which cannot overflow because
	// `reserve` was called for the whole step before any of them ran.
	void put(char c) noexcept { at[used++] = c; }
	void put(char a, char b) noexcept {
		put(a);
		put(b);
	}

	// Hand the block on whenever the next step could not fit. Returns false
	// HAVING REPORTED, so the caller's only job is to stop.
	[[nodiscard]] bool reserve() {
		if (kIoBufferSize - used >= kMaxStepBytes)
			return true;
		return flush();
	}

	[[nodiscard]] bool flush(bool on = false) {
		if (!write_all(at, used) || (on && !out_flush()))
			return write_failed("cat");
		used = 0;
		return true;
	}
};

[[nodiscard]] char* format_buffer() noexcept {
	static thread_local char buffer[kIoBufferSize];
	return buffer;
}

// `%6lu` and a tab, without `snprintf`. Right-aligned in six columns because that
// is the field coreutils has always written and what every `cat -n | awk` in the
// world cuts on; past 999999 lines the field grows by a column at a time rather
// than truncating, which is coreutils' behaviour too.
//
// Hand-rolled for the reason the rest of this file is: it runs once per output
// line, and `snprintf` would parse a format string every time to produce at most
// twenty-one bytes.
void put_line_number(block& out, unsigned long number) noexcept {
	char digits[20];
	std::size_t count = 0;
	do {
		digits[count++] = static_cast<char>('0' + number % 10);
		number /= 10;
	} while (number != 0);
	for (std::size_t pad = count; pad < 6; ++pad)
		out.put(' ');
	while (count != 0)
		out.put(digits[--count]);
	out.put('\t');
}

// ONE INPUT BYTE, TRANSFORMED. Not a newline - the line terminator is the
// caller's, because `-E` and the numbering hang off it.
//
// `M-` NOTATION IS RECURSIVE ONLY ONE LEVEL DEEP: a byte >= 0x80 is written as
// `M-` followed by what its low seven bits would be written as, so 0x80 is `M-^@`,
// 0xE9 is `M-i` and 0xFF is `M-^?`. This is the one place where a signed `char`
// would be a bug rather than a wart - `ch + 64` on 0x80 as a signed char is
// implementation-defined at best - so the byte arrives here as `unsigned char`
// and stays one until it is stored.
void put_byte(block& out, unsigned char ch, const cat_format& f) noexcept {
	if (ch == '\t') {
		// `-T` converts the tab whether or not `-v` was asked for, and `-v` alone
		// leaves it alone. Two letters, and only one of them is about tabs.
		if (f.show_tabs)
			out.put('^', 'I');
		else
			out.put('\t');
		return;
	}
	if (!f.show_nonprinting) {
		out.put(static_cast<char>(ch));
		return;
	}
	if (ch >= 0x80) {
		out.put('M', '-');
		ch = static_cast<unsigned char>(ch - 0x80);
	}
	if (ch < 0x20)
		out.put('^', static_cast<char>(ch + 0x40));
	else if (ch == 0x7F)
		out.put('^', '?');
	else
		out.put(static_cast<char>(ch));
}

// THE STATE THAT OUTLIVES ONE OPERAND. `cat -n a b` numbers straight through and
// `cat -s a b` squeezes a blank line at the end of `a` together with one at the
// start of `b`, because `cat` concatenates STREAMS: the operands are a detail of
// where the bytes came from, and coreutils carries the same two counters between
// its files for the same reason. A line left unterminated by `a` is likewise
// finished by `b`'s first byte, not by the operand boundary.
struct cat_state {
	unsigned long line_number = 0;
	int blank_run = 0;        // consecutive empty lines ending here, counted to 2
	bool at_line_start = true;
};

// The formatting loop: one pass over the input block, one byte at a time, and no
// line ever materialised. The whole of `-A -b -e -E -n -s -t -T -v` is the six
// bools and the three fields of `cat_state`; there is no second pass and no
// lookahead, because the only question that needs one - "is this line empty?" -
// is answered by whether a newline arrives while `at_line_start` is still true.
//
// WHY THE NUMBER IS WRITTEN AT THE FIRST BYTE OF A LINE AND NOT AT THE LAST
// NEWLINE. `-b` must not number an empty line, and an empty line is not known to
// be empty until its newline arrives - so the prefix waits for content. The blank
// branch below writes its own number, which is the `-n`-but-not-`-b` case, and
// that is the whole of the difference between the two letters.
[[nodiscard]] bool format_stream(int fd, const char* name, const cat_format& f, block& out,
                                 cat_state& st) {
	char* const buffer = io_buffer();
	const bool waits = may_wait(fd);
	for (;;) {
		if (waits && out.used != 0 && !out.flush(true))
			return false;
		const ssize_t got = read_some(fd, buffer, kIoBufferSize);
		if (got == 0)
			return true;
		if (got < 0) {
			runtime::report("cat: %s: %s", name, std::strerror(errno));
			return false;
		}
		const char* const end = buffer + got;
		for (const char* cursor = buffer; cursor != end; ++cursor) {
			if (!out.reserve())
				return false;
			const unsigned char ch = static_cast<unsigned char>(*cursor);
			if (ch != '\n') {
				if (st.at_line_start) {
					if (f.number)
						put_line_number(out, ++st.line_number);
					st.at_line_start = false;
					st.blank_run = 0;
				}
				put_byte(out, ch, f);
				continue;
			}
			if (!st.at_line_start) {
				// The end of a line that had something on it.
				if (f.show_ends)
					out.put('$');
				out.put('\n');
				st.at_line_start = true;
				continue;
			}
			// An empty line. `-s` keeps the first of a run and drops the rest,
			// and a dropped line is dropped WHOLE - it takes its `$`, its newline
			// and its number with it, which is why the counter is only reached
			// past the squeeze.
			// SATURATED AT 2, which is all `-s` asks of it: `yes ''` runs past
			// INT_MAX empty lines in a few seconds, and a signed increment there
			// is undefined behaviour.
			if (st.blank_run < 2)
				++st.blank_run;
			if (f.squeeze_blank && st.blank_run > 1)
				continue;
			if (f.number && !f.number_nonblank)
				put_line_number(out, ++st.line_number);
			if (f.show_ends)
				out.put('$');
			out.put('\n');
		}
	}
}

} // namespace

runtime::waits_for cat_waits(char** argv) {
	const auto parsed = args::parse(kCat, argv);
	return parsed.err ? runtime::waits_for::nothing : operands_wait(parsed.rest);
}

// `cat [-AbeEnstTuv] [file...]`. No operands, or a lone `-`, is standard input.
//
// TWO PATHS, AS IN coreutils. With no formatting letter this is still the
// whole-span copy it was in #165 - one read, one write, no byte ever looked at -
// and that is the path a `cat big.iso | ...` takes. A formatting letter switches
// to the byte loop above, which costs a compare and a branch per byte and buys
// every one of the ten letters. The two share the reading and the reporting and
// nothing else.
//
// EVERY OPERAND IS TRIED. A file that will not open is reported and the status
// becomes 1, but the ones after it are still concatenated - which is what
// coreutils and every historical `cat` do, and the difference from stopping is
// visible the moment a glob picks up a file someone else has just removed.
runtime::builtin_result builtin_cat(runtime::shell_state&, const runtime::builtin_context& ctx,
                                    char** argv) {
	const output_scope output{ctx};
	const auto parsed = args::parse(kCat, argv);
	if (parsed.err)
		return {runtime::report_option_error("cat", parsed.err, /*coreutils=*/true)};
	const cat_format format = fold(parsed.opts);

	// The output block and the two counters live HERE, across every operand, for
	// the reason `cat_state` gives: `cat` concatenates streams. Constructed even
	// on the fast path, which costs a pointer and two words that are never read.
	block out{format.formats() ? format_buffer() : nullptr, 0};
	cat_state st;

	const auto one = [&](int fd, const char* name) {
		return format.formats() ? format_stream(fd, name, format, out, st)
		                        : copy_stream(fd, name);
	};

	int status = 0;
	char** operand = parsed.rest;
	if (*operand == nullptr) {
		if (!one(STDIN_FILENO, "-"))
			status = 1;
	} else {
		// An external cat is dead once its reader is: no operand after that one
		// is opened, so none can add a diagnostic (#233).
		for (; *operand != nullptr && !runtime::broken_pipe_noted(); ++operand) {
			const int fd = open_operand("cat", *operand);
			if (fd < 0) {
				status = 1;
				continue;
			}
			if (!one(fd, *operand))
				status = 1;
			close_operand(fd);
		}
	}
	// The tail of the last block, and the one place the formatting path can still
	// fail after every operand has been read. A failed flush is the same failure a
	// failed write mid-stream is, so it earns the same 1.
	if (format.formats() && out.used != 0 && !out.flush())
		status = 1;
	return {status};
}

// What `help cat` writes (#148): the usage of the table the parse above reads.
void usage_cat(const args::sink& out) {
	args::write_usage(out, "cat", kCat);
}

} // namespace lesh::leshnici::coreutils
