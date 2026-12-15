#pragma once

// WHAT `head` AND `tail` SHARE AND `cat` DOES NOT (#178).
//
// `byte_stream.h` beside this holds the plumbing all THREE utilities need - the
// buffer, the write, the open, the header. What is here is the half only these
// two have: one argument grammar, one header rule, and one backward search for
// where a file's last N lines begin.
//
// WHY A HEADER AND NOT A THIRD TRANSLATION UNIT. Everything below is either a
// constant a spec table names at compile time or a loop over one descriptor, and
// CMakeLists.txt lists sources explicitly - the same argument `byte_stream.h` and
// `runtime/option_word.h` already make. Two copies of the obsolete-option parser
// is how `tail +5` and `head -5` come to disagree about what a `b` means.

#include "leshnici/coreutils/byte_stream.h"
#include "runtime/diagnostic.h"
#include "substrate/args.h"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <string_view>
#include <sys/types.h>
#include <unistd.h>

namespace lesh::leshnici::coreutils {

// ---------------------------------------------------------------------------
// The argument grammar both tables declare
// ---------------------------------------------------------------------------

// coreutils' `xnumtoumax(..., "bkKmMGTPEZYRQ0")`, which is the exact set `head.c`
// and `tail.c` pass, carried over as the string rather than as a translation so
// the two stay comparable by eye. `b` is 512, `k`/`K` are 1024 and `kB` is 1000;
// the trailing `0` is coreutils' flag for that second suffix, not a letter of its
// own. See `args::count_spec`.
//
// `minus_is_data` is the other half of this ticket: `head -n -5` and `tail -n -5`
// are both legal and mean DIFFERENT things, so the sign reaches the utility
// instead of being refused at the parse.
inline constexpr args::count_spec kCoreutilsCount{
	.minus_is_data = true,
	.suffixes = "bkKmMGTPEZYRQ0",
};

// WHEN A `==> name <==` IS OWED. POSIX says "when more than one operand", and
// coreutils' `-q`/`-v` are the two overrides; three states rather than two bools
// so the letters are an ordinary `args` mode group and last-one-wins is free.
enum class header_mode : std::uint8_t {
	multiple, // POSIX: a header per operand exactly when there is more than one
	always,   // -v / --verbose
	never,    // -q / --quiet / --silent
};

[[nodiscard]] inline bool wants_headers(header_mode mode, int operands) noexcept {
	return mode == header_mode::always ||
	       (mode == header_mode::multiple && operands > 1);
}

// WHAT THE HEADER CALLS STANDARD INPUT. coreutils prints `==> standard input <==`
// rather than `==> - <==`, and only `-v` ever makes it visible - which is why the
// rule arrives with this ticket rather than with #177. A nul name is the
// no-operand case, which is standard input by the same rule `open_operand` uses.
[[nodiscard]] inline const char* header_name(const char* operand) noexcept {
	return operand == nullptr || std::string_view{operand} == "-" ? "standard input" : operand;
}

// ---------------------------------------------------------------------------
// The obsolete leading-numeric operand
// ---------------------------------------------------------------------------

// `tail -5`, `tail +5c`, `head -5l` - `tail.c`'s `parse_obsolete_option`, which
// is still what a finger types thirty years after POSIX wrote `-n`.
//
// THE GRAMMAR IS ONE WORD: a sigil, digits, and at most one unit letter.
//
//     b   bytes, in 512-byte blocks - the count is multiplied by 512
//     c   bytes
//     l   lines
//     (nothing)  lines
//
// `+` IS ADMITTED ONLY BY `tail`, and that is not tidiness: `head +5` is a file
// named `+5` on every system, because `head` has one end and needs no sigil to
// choose between them. coreutils says the same by giving `head.c` an obsolete
// parser that reads only `-`.
//
// AND THE `f` SUFFIX IS TAIL'S (#179). `tail -5f` is `tail -n 5 -f` and
// `tail +5cf` is `tail -c +5 -f`: `tail.c` reads one optional `f` after the unit
// letter. A caller that cannot follow passes no `follow` out-parameter, and the
// word then declines exactly as before - `head -5f` is the illegal option `-f`.
//
// coreutils' OWN GATE IS CARRIED WITH IT: the obsolete form is honoured only when
// at most one operand follows, and only when that operand is not itself an option
// word. `tail -5 a b` is an illegal option in coreutils, not a two-file tail, and
// a shell that quietly accepted it would be teaching a script a spelling no other
// tail takes. `--` is the documented escape and is admitted with or without a
// file after it.
[[nodiscard]] inline bool obsolete_operand_follows(char** argv) noexcept {
	int argc = 0;
	for (char** a = argv; *a != nullptr; ++a)
		++argc;
	if (argc == 2)
		return true;
	if (argc == 3 && !(argv[2][0] == '-' && argv[2][1] != '\0'))
		return true;
	return argc >= 3 && argc <= 4 && std::string_view{argv[2]} == "--";
}

// Reads argv[1], which the parser has already established matches `^[-+][0-9]`.
// Returns false to DECLINE - the word is then an ordinary one and the grammar
// reports on it - and true having either written `into` or set `err`.
[[nodiscard]] inline bool parse_obsolete_count(char** argv, bool admits_plus, args::counted& into,
                                               args::error& err, bool* follow = nullptr) noexcept {
	if (!obsolete_operand_follows(argv))
		return false;
	const char* const word = argv[1];
	if (word[0] == '+' && !admits_plus)
		return false;

	std::size_t at = 1;
	const std::size_t digits_begin = at;
	while (word[at] >= '0' && word[at] <= '9')
		++at;
	const std::size_t digits = at - digits_begin;

	char letter = 'n';
	bool blocks = false; // `b`: 512-byte units, which args reads as the `b` suffix
	switch (word[at]) {
	case 'b': letter = 'c'; blocks = true; ++at; break;
	case 'c': letter = 'c'; ++at; break;
	case 'l': letter = 'n'; ++at; break;
	default: break;
	}
	const bool follows = follow != nullptr && word[at] == 'f';
	if (follows)
		++at;
	if (word[at] != '\0')
		return false; // not an obsolete option at all: let the grammar have it

	// THE DIGITS GO THROUGH `args` LIKE EVERY OTHER COUNT, and the `b` goes with
	// them as the multiplier suffix it already is - which is exactly what coreutils
	// does, and why `tail -5b` and `tail -c 5b` cannot come to disagree about what
	// 512 means. The sigil is this word's own: a `-` here is the ORDINARY count
	// coreutils has always read and never #178's data-minus, so the text handed
	// over starts at the first digit and the spec below admits no sign.
	const std::size_t text = digits + (blocks ? 1u : 0u);
	const args::count_spec how{.minus_is_data = false, .suffixes = blocks ? "b" : nullptr};
	args::counted parsed;
	if (!args::read_count({word + digits_begin, text}, how, parsed)) {
		err = args::error{args::error_kind::invalid_number, letter};
		return true;
	}
	into.value = parsed.value;
	into.letter = letter;
	into.spelled = word[0] == '+' ? args::sigil::plus : args::sigil::none;
	if (follows)
		*follow = true;
	return true;
}

// ---------------------------------------------------------------------------
// Where a file's last N lines begin
// ---------------------------------------------------------------------------

// BACKWARD, IN BLOCKS, BECAUSE THE ANSWER IS A SUFFIX AND A SUFFIX HAS AN OFFSET.
// `tail -n 10` of a 4 GB log touches one block instead of 65,536 of them, and
// `head -n -10` of the same file needs the identical offset to decide where to
// STOP - which is why this is one function and not two nearly-identical loops.
//
// THE TRAILING DELIMITER IS A TERMINATOR, NOT A LINE. A file ending `...z\n` has
// its last line `z`, so the search wants N delimiters BEFORE that final one, which
// is why the scan starts one byte earlier when the last byte is the delimiter.
// Getting this wrong is the classic off-by-one that makes `tail -n 1` print an
// empty line.
//
// FEWER THAN N DELIMITERS ANSWERS `begin`, and both callers want that: `tail` then
// writes the whole range, and `head -n -N` then writes none of it, from the same
// number. `count` must be at least 1; zero is the caller's own case at both ends.
//
// Returns false having reported. Nothing here moves the descriptor - it is all
// `pread` - so a caller may search and then copy forward from where it was.
[[nodiscard]] inline bool find_last_lines(int fd, std::string_view utility, const char* name,
                                          long long count, char delimiter, off_t begin, off_t end,
                                          off_t& start) {
	start = begin;
	if (end <= begin)
		return true;

	off_t scan_end = end;
	{
		char last = 0;
		if (::pread(fd, &last, 1, scan_end - 1) == 1 && last == delimiter)
			--scan_end;
	}

	char* const buffer = io_buffer();
	long long wanted = count; // delimiters still to find
	off_t position = scan_end;
	while (position > begin && wanted > 0) {
		const off_t span = position - begin;
		const std::size_t block = span >= static_cast<off_t>(kIoBufferSize)
			? kIoBufferSize
			: static_cast<std::size_t>(span);
		position -= static_cast<off_t>(block);
		ssize_t got = 0;
		while (got < static_cast<ssize_t>(block)) {
			const ssize_t chunk =
				::pread(fd, buffer + got, block - static_cast<std::size_t>(got), position + got);
			if (chunk < 0 && errno == EINTR)
				continue;
			if (chunk <= 0) {
				runtime::report("%.*s: %s: %s", static_cast<int>(utility.size()), utility.data(),
				                name, std::strerror(errno));
				return false;
			}
			got += chunk;
		}
		// Backwards through the block. `memrchr` is a GNU extension, so the walk is
		// explicit; the block is at most 64 KiB and the loop stops the moment the
		// count is reached, which is the property that matters.
		for (std::size_t i = block; i-- > 0;) {
			if (buffer[i] != delimiter)
				continue;
			if (--wanted == 0) {
				start = position + static_cast<off_t>(i) + 1;
				break;
			}
		}
	}
	return true;
}

// WHERE THE DESCRIPTOR IS AND HOW FAR IT GOES, without moving it.
//
// The current position is half the answer and is not optional: `{ head -c 2;
// head -n -1; } < f` asks the second `head` about what is LEFT, and a size taken
// from the front of the file would answer about a different file. A descriptor
// that cannot seek says so by failing the first call, which is the same test the
// pipe paths already make.
[[nodiscard]] inline bool stream_extent(int fd, off_t& here, off_t& end) noexcept {
	here = ::lseek(fd, 0, SEEK_CUR);
	if (here < 0)
		return false;
	end = ::lseek(fd, 0, SEEK_END);
	if (end < 0)
		return false;
	return ::lseek(fd, here, SEEK_SET) >= 0;
}

} // namespace lesh::leshnici::coreutils
