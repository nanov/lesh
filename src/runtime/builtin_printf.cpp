// `printf` (#299), built in.
//
// Before this `printf` resolved to /usr/bin/printf, so every call forked, and
// macOS's printf has no `\e`. bash, zsh, dash and ksh all build it in.
//
// TWO READINGS, chosen by the emulation (zsh_printf): dash's under the sh and
// bash presets, which the conformance corpus measures, and zsh's under the lesh
// and zsh presets, which zsh's own B03print measures. The engine is one loop;
// each place the two part is marked `e.zsh`.
//
// THE DASH READING, BYTE FOR BYTE: the conformance corpus calls printf 143
// times, and dash is the POSIX floor (ADR-0001). The algorithm is dash's
// `printfcmd` (src/bltin/printf.c) read line by line. Measured against dash 0.5
// on macOS:
//
//   - THE FORMAT IS REUSED while arguments remain, but only if a pass consumed
//     one - `printf 'x\n' a b` prints one line.
//   - A MISSING ARGUMENT is "" for %s and %b, 0 for a number, and a NUL BYTE for
//     %c - `printf %c | od -c` shows `\0` in dash and zsh alike.
//   - A NUMBER IS strtoimax(base 0): blanks in front, a sign, `0x`, a leading-0
//     octal, and `'c` / `"c` for the byte value of c. What does not read prints
//     what did, says so, and makes the status 1 - the line still prints.
//   - NO LENGTH MODIFIERS: `%ld` is "invalid directive" in dash, status 2, and
//     stops the command. So does a conversion character it does not know, and
//     a `%` with none at all is "missing format character".
//   - ESCAPES in the format: \\ \a \b \f \n \r \t \v and \NNN (one to three
//     octal digits). An unknown escape prints its backslash. `\c` is NOT an
//     escape in the format - dash prints it as two characters.
//   - %b: the same escapes, plus `\0NNN` (the `0` is a prefix, then up to three
//     digits) and `\c`, which stops ALL output - the rest of this argument, the
//     rest of the format and every argument after it.
//
// THE ZSH READING, zsh 5.9's bin_print as `zsh -f` answers it:
//
//   - A NUMBER IS ARITHMETIC: `%d` of `1+2` is 3, of `123.45` is 123, and one
//     that does not evaluate says zsh's `bad math expression`, prints 0 and makes
//     the status 1. A float conversion tries strtod first, so `Inf` and `NaN` are
//     constants whatever variables of those names hold. `'c` is c's code point.
//   - `%N$` and `*N$` NAME AN ARGUMENT, counted from the pass's first. `*N$`
//     moves the sequential cursor past N; a conversion's `N$` does not. The next
//     pass starts past the furthest argument either reached. A number past the
//     arguments is "argument specifier out of range" and ends the command.
//   - A `*` with no argument left is no width at all, where dash reads 0.
//   - One length modifier, `l`, `L` or `h`, is read and ignored.
//   - `%q` quotes as `${(q)x}` does in zsh; `%n` assigns to its argument the
//     count of bytes this pass has printed.
//   - THE FORMAT'S ESCAPES add `\xHH`, `\u`, `\U` and `\c`, which ends all output.
//     A `%` an escape produces is a byte, not a directive: `\x25s` prints `%s`.
//   - %b reads zsh's echo set (`\0NNN`, `\x`, `\u`; `\101` is itself).
//   - A refused directive is status 1, worded `%z: invalid directive`.
//   - The options are zsh's: only `-v NAME` and `--`; any other word is the
//     format, so `printf -x` prints `-x`.
//
// THE BASH PRESET is dash's reading and what bash adds: `%q`, `%Q`, `%n` and
// `%(format)T`, any C length modifier read and ignored, `\x`, `\u` and `\U`,
// `'c` for a character, and bash's words for an operand that is no number.
//
// WHERE LESH IS NEITHER, deliberately, each with a case in tests/spec_zsh:
//
//   - `\e` and `\E` are ESC, in the format and in %b. dash prints them as they
//     stand; bash takes both and zsh takes `\e`. A shell prompt that cannot say
//     `printf '\e[1A'` is the defect this ticket was opened for.
//   - `-v VAR` assigns the output to VAR instead of writing it (bash, zsh), so
//     `x=$(printf ...)` need not fork. dash has no options at all and rejects it.

#include "runtime/builtins.h"

#include "runtime/arithmetic.h"
#include "runtime/diagnostic.h"
#include "runtime/escape.h"
#include "runtime/modifiers.h"
#include "runtime/nul_values.h"
#include "runtime/output_sink.h"
#include "runtime/print_engine.h"
#include "runtime/shell_state.h"
#include "substrate/args.h"
#include "substrate/grapheme.h"
#include "substrate/numeric.h"
#include "substrate/shell_name.h"

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string_view>

namespace lesh::runtime {

namespace {

constexpr int kUsage = 2;

struct printf_opts {
	std::string_view var{};   // -v VAR
};

constexpr auto kPrintf = args::spec<printf_opts>(
	args::option{'v', args::field<&printf_opts::var>, args::value("VAR")}
		.help("assign the output to VAR instead of writing it"));

// WHERE THE BYTES GO: standard output, the capture buffer of a `$( )` running
// in the shell (#291), or the string `-v` assigns from.
using sink = output_sink;

// ONE RUN OF THE ENGINE: the arguments, consumed left to right, and the status
// their reading earned.
struct engine {
	shell_state& state;
	std::string_view who;
	bool zsh;
	bool bash;
	char** first;          // this pass's first argument: where `N$` counts from
	char** next;           // the sequential cursor
	char** end;
	size_t furthest = 0;   // the highest `N$` this pass named
	int status = 0;
	const tl::string* counted = nullptr;   // this pass's output, for `%n`

	const char* take() noexcept { return next != end ? *next++ : nullptr; }
	[[nodiscard]] size_t available() const noexcept { return static_cast<size_t>(end - first); }
};

// A diagnostic among the output: standard output first, so a terminal shows the
// two in the order they were made. `named` puts the builtin's name in front, as
// zsh's zwarnnam does; arithmetic's own complaints carry none.
__attribute__((format(printf, 3, 4)))
void warn(const engine& e, bool named, const char* fmt, ...) {
	std::fflush(stdout);
	std::va_list args;
	va_start(args, fmt);
	if (e.zsh && e.state.opts().on(zsh_opt::opt::zshdiagnostics)) {
		write_zsh_prefix(stderr, named ? e.who : std::string_view{});
		write_visible(stderr, fmt, args);
	} else {
		write_diagnostic_prefix(stderr);
		if (named)
			std::fprintf(stderr, "%.*s: ", static_cast<int>(e.who.size()), e.who.data());
		std::vfprintf(stderr, fmt, args);
		write_alias_chain(stderr);
	}
	va_end(args);
	std::fputc('\n', stderr);
}

// dash's `check_conversion`. `rest` is where the number stopped; a number that
// read completely but did not fit is the C library's ERANGE, worded by it.
void check_conversion(engine& e, const char* text, const char* rest, bool out_of_range) {
	if (e.bash && (*rest != '\0' || rest == text)) {
		warn(e, true, "%s: invalid number", text);
		e.status = 1;
	} else if (*rest != '\0') {
		if (rest == text)
			warn(e, true, "%s: expected numeric value", text);
		else
			warn(e, true, "%s: not completely converted", text);
		e.status = 1;
	} else if (out_of_range) {
		warn(e, true, "%s: %s", text, std::strerror(ERANGE));
		e.status = 1;
	}
}

bool quoted_character(const char* text) noexcept { return *text == '\'' || *text == '"'; }

// `'c`'s value: the byte in dash; in zsh the code point of a well-formed UTF-8
// character, and the first byte of anything else.
uint32_t character_code(const engine& e, const char* text) noexcept {
	const auto lead = static_cast<unsigned char>(text[0]);
	if ((!e.zsh && !e.bash) || lead < 0xc2 || lead > 0xf4)
		return lead;
	const int length = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
	uint32_t code = lead & (0x7f >> length);
	for (int i = 1; i < length; ++i) {
		const auto c = static_cast<unsigned char>(text[i]);
		if ((c & 0xc0) != 0x80)
			return lead;
		code = (code << 6) | (c & 0x3f);
	}
	return code;
}

// zsh's matheval of an operand: an error is zsh's words, a 0 and status 1.
arith_value evaluate_operand(engine& e, const char* text) {
	arithmetic_result r;
	arithmetic_format format{};
	evaluate_into(std::string_view{text}, e.state,
	              static_cast<arith_modes>(e.state.arithmetic_mode() | arith_blank_zero), r, &format);
	if (!r.ok) {
		if (!r.assignment_refused)
			warn(e, false, "%s", r.zsh_error != nullptr ? r.zsh_error : "bad math expression");
		e.status = 1;
		return arith_value{};
	}
	if (r.formatted && format.is_float)
		return arith_value::real(format.real);
	return arith_value{r.value};
}

// zsh's commonest operand, a plain decimal - digits, a leading `-` at most, no
// leading zero - read without the evaluator, which would answer the same.
bool plain_decimal(const char* text, int64_t& value) noexcept {
	const bool negative = *text == '-';
	const std::string_view digits{text + (negative ? 1 : 0)};
	if (digits.empty() || (digits[0] == '0' && digits.size() > 1))
		return false;
	const digit_run run = scan_digits(digits, 10, INT64_MAX);
	if (run.consumed != digits.size() || run.overflowed)
		return false;
	value = negative ? -static_cast<int64_t>(run.value) : static_cast<int64_t>(run.value);
	return true;
}

int64_t zsh_integer(engine& e, const char* text) {
	int64_t value = 0;
	return plain_decimal(text, value) ? value : evaluate_operand(e, text).as_integer();
}

// %d and %i, and every `*`: strtoimax, clamped to intmax_t on overflow.
intmax_t signed_of(engine& e, const char* text) {
	if (text == nullptr)
		return 0;
	if (quoted_character(text))
		return character_code(e, text + 1);
	if (e.zsh)
		return zsh_integer(e, text);
	const c_integer n = scan_c_integer(text, numeric_site::printf_argument);
	const uint64_t limit = numeric_limit(policy_for(numeric_site::printf_argument), n.negative);
	const bool out_of_range = n.overflowed || n.magnitude > limit;
	intmax_t value = 0;
	if (out_of_range)
		value = n.negative ? INTMAX_MIN : INTMAX_MAX;
	else if (n.consumed != 0)
		value = static_cast<intmax_t>(n.negative ? uint64_t{0} - n.magnitude : n.magnitude);
	check_conversion(e, text, text + n.consumed, out_of_range);
	return value;
}

// %o %u %x %X: strtoumax, where a minus NEGATES IN THE UNSIGNED DOMAIN - `%u -1`
// is 18446744073709551615 in dash, zsh and C - and only a magnitude past 2^64-1
// is out of range.
uintmax_t unsigned_of(engine& e, const char* text) {
	if (text == nullptr)
		return 0;
	if (quoted_character(text))
		return character_code(e, text + 1);
	if (e.zsh) {
		// All 64 bits, which an expression's integers do not have (#471).
		const bool hex = text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
		const std::string_view digits{text + (hex ? 2 : 0)};
		const digit_run run = scan_digits(digits, hex ? 16 : 10, UINT64_MAX);
		if (run.consumed != 0 && run.consumed == digits.size() && !run.overflowed &&
		    (hex || digits[0] != '0'))
			return run.value;
		return static_cast<uintmax_t>(zsh_integer(e, text));
	}
	const c_integer n = scan_c_integer(text, numeric_site::printf_argument);
	uintmax_t value = 0;
	if (n.overflowed)
		value = UINTMAX_MAX;
	else
		value = n.negative ? uintmax_t{0} - n.magnitude : n.magnitude;
	check_conversion(e, text, text + n.consumed, n.overflowed);
	return value;
}

// %a %e %f %g and their capitals: strtod, as dash reads them. A floating-point
// operand is not an integer site, so numeric.h has no row for it; strtod is the
// reader dash uses, and its ERANGE (`1e400`) is reported as dash reports it.
// zsh takes strtod's answer when it read the whole operand, and evaluates it
// otherwise.
double double_of(engine& e, const char* text) {
	if (text == nullptr)
		return 0;
	if (quoted_character(text))
		return character_code(e, text + 1);
	char* rest = nullptr;
	errno = 0;
	const double value = std::strtod(text, &rest);
	if (e.zsh)
		return *rest == '\0' ? value : evaluate_operand(e, text).as_double();
	check_conversion(e, text, rest, errno == ERANGE);
	return value;
}

using escape::is_octal;

// `\xHH`, `\uHHHH` or `\UHHHHHHHH`, `text` just past the letter.
void put_hex(sink& out, char letter, const char*& text) {
	if (letter == 'x') {
		out.put(static_cast<char>(escape::read_hex(text, 2)));
		return;
	}
	char bytes[6];
	const int length = escape::encode_utf8(escape::read_hex(text, letter == 'u' ? 4 : 8), bytes);
	out.put(std::string_view{bytes, static_cast<size_t>(length)});
}

// %b's argument, its escapes expanded into `out`: dash's `conv_escape_str`.
// True when it met `\c`, which ends the whole command's output.
//
// `\0NNN` takes its `0` as a prefix, so `\0101` is `A`; a `\NNN` without one is
// still octal, which is dash's reading (zsh prints `\101` as it stands).
//
// bash adds `\xHH`, `\u` and `\U`, and an escaped quote is the quote.
bool expand_b(const char* text, tl::string& out, bool bash) {
	for (;;) {
		const char ch = *text++;
		if (ch == '\0')
			return false;
		if (ch != '\\') {
			out.push_back(ch);
			continue;
		}
		const char c = *text++;
		if (c == 'c')
			return true;
		if (c == '0' && is_octal(*text))
			++text;
		if (bash && (c == '\'' || c == '"' || c == '?')) {
			out.push_back(c);
			continue;
		}
		if (bash && (c == 'x' || c == 'u' || c == 'U') && escape::hex_digit(*text) >= 0) {
			output_sink into{&out};
			put_hex(into, c, text);
			continue;
		}
		int value = 0;
		// A trailing backslash: `c` was the terminator and `text` is past it, so
		// stepping back lands on the NUL and escape::read answers a backslash.
		text = escape::read(text - 1, value);
		out.push_back(static_cast<char>(value));
	}
}

// zsh's `%q`, which is `${(q)x}`: a backslash before each byte the shell reads
// specially - `=` and `~` only where they lead the word - `$'...'` around one
// it cannot show, and `''` for an empty word. A well-formed UTF-8 character is
// shown as it is.
void quote_q(std::string_view w, tl::string& out) {
	if (w.empty()) {
		out.append("''");
		return;
	}
	for (size_t i = 0; i < w.size(); ++i) {
		const auto c = static_cast<unsigned char>(w[i]);
		if (c >= 0x80) {
			size_t length = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3
			                : c >= 0xf0 && c <= 0xf4                 ? 4
			                                                         : 0;
			for (size_t k = 1; k < length; ++k)
				if (i + k >= w.size() || (static_cast<unsigned char>(w[i + k]) & 0xc0) != 0x80)
					length = 0;
			if (length != 0) {
				out.append(w.substr(i, length));
				i += length - 1;
				continue;
			}
		}
		if (c < 0x20 || c >= 0x7f) {
			const char* named = nullptr;
			switch (c) {
				case '\a': named = "\\a"; break;
				case '\b': named = "\\b"; break;
				case '\f': named = "\\f"; break;
				case '\n': named = "\\n"; break;
				case '\r': named = "\\r"; break;
				case '\t': named = "\\t"; break;
				case '\v': named = "\\v"; break;
				default: break;
			}
			char octal[5] = {'\\', static_cast<char>('0' + (c >> 6)),
			                 static_cast<char>('0' + ((c >> 3) & 7)),
			                 static_cast<char>('0' + (c & 7)), '\0'};
			out.append("$'");
			out.append(named != nullptr ? named : octal);
			out.push_back('\'');
			continue;
		}
		const bool special = std::strchr(" \"#$&'()*;<>?[\\]^`{|}", static_cast<int>(c)) != nullptr ||
		                     (i == 0 && (c == '=' || c == '~')) ||
		                     (c == '~' && zsh_opt::shell_flags != nullptr &&
		                      (*zsh_opt::shell_flags & zsh_opt::flag(zsh_opt::opt::extendedglob)) != 0) ||
		                     (c == '!' && zsh_opt::bang_is_special());
		if (special)
			out.push_back('\\');
		out.push_back(static_cast<char>(c));
	}
}

// The scratch storage, kept between calls so a warm `printf` reuses it. One
// shell runs one builtin at a time, so nothing can re-enter while these are in
// use: zsh's arithmetic operands read variables but run no command.
struct scratch {
	tl::string assigned;   // what -v will assign
	tl::string bytes;      // %b's argument, escapes expanded; %q's, quoted
	tl::string placeholder;
	tl::string padded;
	tl::string pass;       // one pass's output, when the format has a %n
	tl::vector<size_t> pass_ends;
};
scratch& buffers() {
	static scratch s;
	return s;
}

// ONE CONVERSION'S C SPEC, built as the format is read: a fixed buffer, since
// a spec is a handful of bytes and this is printf's hot loop. One longer than
// the buffer - a run of flags no format needs - is refused as a directive.
class spec_buffer {
public:
	void assign(char c) noexcept {
		_size = 1;
		_text[0] = c;
		_text[1] = '\0';
	}
	void append(std::string_view text) noexcept {
		if (_size + text.size() >= sizeof(_text)) {
			_overflowed = true;
			return;
		}
		std::memcpy(_text + _size, text.data(), text.size());
		_size += text.size();
		_text[_size] = '\0';
	}
	void push_back(char c) noexcept { append(std::string_view{&c, 1}); }
	void resize(size_t size) noexcept {
		_size = size;
		_text[_size] = '\0';
	}
	[[nodiscard]] char back() const noexcept { return _text[_size - 1]; }
	[[nodiscard]] char* data() noexcept { return _text; }
	[[nodiscard]] size_t size() const noexcept { return _size; }
	[[nodiscard]] const char* c_str() const noexcept { return _text; }
	[[nodiscard]] bool overflowed() const noexcept { return _overflowed; }

private:
	char _text[64];
	size_t _size = 0;
	bool _overflowed = false;
};

// %b with its flags, width and precision. The C library cannot format bytes that
// may hold a NUL, so this is dash's trick: format a run of `X`s of the same
// length, then lay the real bytes over the run. The run is the only `X` in the
// result - padding is spaces or zeros - so the first one found is where it is.
[[nodiscard]] bool put_b(sink& out, spec_buffer& spec, const int* stars, int count,
                         std::string_view bytes) {
	if (spec.size() == 2) {   // a bare `%b`: nothing to pad or cut
		out.put(bytes);
		return true;
	}
	scratch& s = buffers();
	s.placeholder.resize(bytes.size());
	if (!bytes.empty())
		std::memset(s.placeholder.data(), 'X', bytes.size());
	s.padded.clear();
	spec.data()[spec.size() - 1] = 's';
	if (!sink::append_formatted(s.padded, spec.c_str(), stars, count, s.placeholder.c_str()))
		return false;
	const size_t run = s.padded.view().find('X');
	if (run != std::string_view::npos) {
		size_t length = 0;
		while (run + length < s.padded.size() && s.padded[run + length] == 'X')
			++length;
		// The run is the argument's length or a precision's cut of it, so the
		// bytes laid over it are exactly as long.
		std::memcpy(s.padded.data() + run, bytes.data(), length);
	}
	out.put(s.padded);
	return true;
}

enum class pass {
	done,      // the format ran to its end
	stopped,   // `\c` ended the command's output here, successfully
	failed,    // a directive refused: nothing more printed
};

// zsh's `N$`, read from `f` when it is there: the number, `f` moved past the
// `$`. Zero when `f` has none. The number saturates, so an absurd one is simply
// out of range.
size_t argument_number(const char*& f) noexcept {
	const size_t digits = std::strspn(f, "0123456789");
	if (digits == 0 || f[digits] != '$')
		return 0;   // a width, not an argument number: the common case
	const digit_run run = scan_digits(std::string_view{f, digits}, 10, UINT32_MAX);
	f += run.consumed + 1;
	return static_cast<size_t>(run.value);
}

// `*` or `*N$`: the argument a width or precision takes, or null for none -
// which dash reads as 0 and zsh as no width at all. False when `N` is out of
// range, already reported.
bool star_argument(engine& e, const char*& f, const char*& text, bool& present) {
	present = true;
	if (e.zsh) {
		const char* at = f;
		const digit_run run =
			scan_digits(std::string_view{at, std::strspn(at, "0123456789")}, 10, UINT32_MAX);
		if (run.consumed != 0 && at[run.consumed] == '$') {
			f += run.consumed + 1;
			const size_t n = static_cast<size_t>(run.value);
			if (n == 0 || n > e.available()) {
				warn(e, true, "%zu: argument specifier out of range", n);
				return false;
			}
			text = e.first[n - 1];
			e.next = e.first + n;
			if (n > e.furthest)
				e.furthest = n;
			return true;
		}
		if (e.next == e.end) {
			present = false;
			return true;
		}
	}
	text = e.take();
	return true;
}

// `count` copies of `fill`, from a constant run rather than a byte at a time.
void put_fill(sink& out, char fill, size_t count) {
	static constexpr char kSpaces[] = "                                ";
	static constexpr char kZeros[] = "00000000000000000000000000000000";
	const char* run = fill == '0' ? kZeros : kSpaces;
	while (count != 0) {
		const size_t chunk = count < sizeof(kSpaces) - 1 ? count : sizeof(kSpaces) - 1;
		out.put(std::string_view{run, chunk});
		count -= chunk;
	}
}

// A width or a precision of plain digits, small enough to format by hand.
// False, with `at` unmoved, for one this path leaves to the C library.
bool read_small_number(const char*& at, size_t& value) noexcept {
	size_t digits = 0;
	while (at[digits] >= '0' && at[digits] <= '9')
		++digits;
	if (digits > 6)
		return false;
	value = static_cast<size_t>(scan_digits(std::string_view{at, digits}, 10, 999999).value);
	at += digits;
	return true;
}

// THE SIMPLE DIRECTIVES, which are most of the ones scripts write: `s` with a
// `-` flag, a width and a precision, and `d` or `i` with `-` and `0` and a
// width. Byte for byte what the C library prints for them - `-` beats `0`, the
// sign goes before zero padding, a precision cuts `%s` in bytes. `f` is just
// past the `%`; returns past the conversion, or null for anything else, which
// the general path below formats.
const char* put_simple(engine& e, const char* f, sink& out) {
	bool left = false;
	bool zero = false;
	for (;; ++f) {
		if (*f == '-')
			left = true;
		else if (*f == '0')
			zero = true;
		else
			break;
	}
	size_t width = 0;
	if (!read_small_number(f, width) || *f == '$')
		return nullptr;   // a huge width, or zsh's `N$`: the general path
	bool precise = false;
	size_t precision = 0;
	if (*f == '.') {
		++f;
		if (!read_small_number(f, precision))
			return nullptr;
		precise = true;
	}
	const char conversion = *f;
	// `%05s` pads with zeros in the C library dash calls, with blanks in zsh.
	if (conversion == 's' && (!zero || e.zsh)) {
		const char* text = e.take();
		std::string_view bytes = text != nullptr ? e.state.argument(text) : std::string_view{""};
		// zsh counts both in characters: `%4.3s` of `főobar` is ` főo`.
		size_t length = bytes.size();
		if (e.zsh && grapheme::ascii_prefix(bytes) != bytes.size()) [[unlikely]] {
			if (precise)
				bytes = bytes.substr(0, grapheme::advance_characters(bytes, 0, precision));
			length = grapheme::characters(bytes);
		} else if (precise && bytes.size() > precision) {
			bytes = bytes.substr(0, precision);
			length = precision;
		}
		const size_t pad = width > length ? width - length : 0;
		if (!left)
			put_fill(out, ' ', pad);
		out.put(bytes);
		if (left)
			put_fill(out, ' ', pad);
		return f + 1;
	}
	if ((conversion == 'd' || conversion == 'i') && !precise) {
		const intmax_t value = signed_of(e, e.take());
		char digits[24];
		size_t at = sizeof(digits);
		uintmax_t magnitude = value < 0 ? uintmax_t{0} - static_cast<uintmax_t>(value)
		                                : static_cast<uintmax_t>(value);
		do {
			digits[--at] = static_cast<char>('0' + magnitude % 10);
			magnitude /= 10;
		} while (magnitude != 0);
		const std::string_view number{digits + at, sizeof(digits) - at};
		const size_t length = number.size() + (value < 0 ? 1 : 0);
		const size_t pad = width > length ? width - length : 0;
		if (left || !zero) {
			if (!left)
				put_fill(out, ' ', pad);
			if (value < 0)
				out.put('-');
			out.put(number);
			if (left)
				put_fill(out, ' ', pad);
		} else {
			if (value < 0)
				out.put('-');
			put_fill(out, '0', pad);
			out.put(number);
		}
		return f + 1;
	}
	return nullptr;
}

// A conversion this reading does not have.
pass refuse(const engine& e, const spec_buffer& spec, const char* start, const char* end) {
	if (e.zsh)
		warn(e, true, "%.*s: invalid directive", static_cast<int>(end - start), start);
	else if (e.bash)
		warn(e, true, "`%c': invalid format character", end[-1]);
	else
		warn(e, true, "%s: invalid directive", spec.c_str());
	return pass::failed;
}

// bash's `%q`: a backslash before what the shell reads, `$'...'` around a word
// with a byte that does not print, and `''` for an empty one; under `#` single
// quotes instead.
void quote_for_bash(std::string_view word, bool single, tl::string& out) {
	if (modifier::append_ansi_c_quoted(word, out))
		return;
	if (word.empty() || single) {
		out.push_back('\'');
		for (const char c : word)
			if (c == '\'')
				out.append("'\\''");
			else
				out.push_back(c);
		out.push_back('\'');
		return;
	}
	for (size_t i = 0; i < word.size(); ++i) {
		const char c = word[i];
		if (std::strchr(" '\"\\|&;()<>!{}*[]?^$`,", c) != nullptr || (c == '#' && i == 0) ||
		    (c == '~' && (i == 0 || word[i - 1] == '=' || word[i - 1] == ':')))
			out.push_back('\\');
		out.push_back(c);
	}
}

// bash's `%(format)T`: strftime's text for a time in seconds, -1 and 
// argument the time now, -2 the shell's start. An exported $TZ counts.
void put_time(engine& e, std::string_view format, const char* text, tl::string& out) {
	std::time_t when = std::time(nullptr);
	if (text != nullptr) {
		if (const intmax_t asked = signed_of(e, text); asked == -2) {
			std::string_view passed;
			(void)e.state.computed_value("SECONDS", passed);
			when -= static_cast<std::time_t>(scan_digits(passed, 10, INT32_MAX).value);
		} else if (asked != -1) {
			when = static_cast<std::time_t>(asked);
		}
	}
	put_strftime(e.state, format.empty() ? std::string_view{"%X"} : format, when, out);
}

// ONE PASS OVER THE FORMAT, consuming arguments as its conversions ask.
pass run_format(engine& e, const char* format, sink& out) {
	spec_buffer spec;
	// `j` before the conversion letter, for an intmax_t argument.
	const auto widen = [&spec] {
		const char letter = spec.back();
		spec.data()[spec.size() - 1] = 'j';
		spec.push_back(letter);
	};
	for (const char* f = format; *f != '\0';) {
		const char ch = *f++;
		if (ch == '\\') {
			if (e.zsh) {
				switch (*f) {
					case 'c':
						return pass::stopped;
					case 'x':
					case 'u':
					case 'U': {
						const char letter = *f++;
						put_hex(out, letter, f);
						continue;
					}
					default:
						break;
				}
			} else if (e.bash) {
				if (*f == '\'' || *f == '"' || *f == '?') {
					out.put(*f++);
					continue;
				}
				if ((*f == 'x' || *f == 'u' || *f == 'U') && escape::hex_digit(f[1]) >= 0) {
					const char letter = *f++;
					put_hex(out, letter, f);
					continue;
				}
			}
			int value = 0;
			f = escape::read(f, value);
			out.put(static_cast<char>(value));
			continue;
		}
		if (ch != '%') {
			out.put(ch);
			continue;
		}
		if (*f == '%') {
			out.put('%');
			++f;
			continue;
		}
		// A bare `%s`, the commonest directive there is: the argument as it
		// stands, with no spec to build and no trip through the C library.
		if (*f == 's') {
			++f;
			const char* text = e.take();
			if (text != nullptr)
				out.put(e.state.argument(text));
			continue;
		}
		// `%5s`, `%-10s`, `%.3s`, `%05d`, `%-4i`: formatted here, padding and
		// digits by hand, with no spec built and no trip through the C library.
		if (const char* after = put_simple(e, f, out); after != nullptr) {
			f = after;
			continue;
		}

		// zsh's `N$`, then flags, then a width or `*`, then `.` and a precision or
		// `*` - each `*` consuming an argument as it is met, before the conversion
		// is known. The C library's spec is built as it is read, without the
		// `N$`s and without a `*` that has no argument.
		const char* start = f - 1;
		size_t position = 0;
		if (e.zsh && *f >= '0' && *f <= '9') {
			const char* at = f;
			position = argument_number(at);
			if (at != f) {
				if (position == 0) {
					warn(e, true, "%.*s: invalid directive", static_cast<int>(at - start), start);
					return pass::failed;
				}
				f = at;
			}
		}
		spec.assign('%');
		const size_t flags = std::strspn(f, e.zsh || e.bash ? "#-+ 0'" : "#-+ 0");
		spec.append(std::string_view{f, flags});
		f += flags;
		int stars[2] = {0, 0};
		int count = 0;
		const auto width_or_precision = [&]() -> bool {
			if (*f == '*') {
				++f;
				const char* text = nullptr;
				bool present = true;
				if (!star_argument(e, f, text, present))
					return false;
				if (present) {
					// dash stores the value in an `int`, and so does this.
					stars[count++] = static_cast<int>(signed_of(e, text));
					spec.push_back('*');
				}
				return true;
			}
			const size_t digits = std::strspn(f, "0123456789");
			spec.append(std::string_view{f, digits});
			f += digits;
			return true;
		};
		if (!width_or_precision())
			return pass::failed;
		if (*f == '.') {
			++f;
			const size_t before = spec.size();
			spec.push_back('.');
			const bool starred = *f == '*';
			const int stars_before = count;
			if (!width_or_precision())
				return pass::failed;
			if (starred && count == stars_before)
				spec.resize(before);   // zsh: a `.*` with no argument is no precision
		}
		if (e.zsh && (*f == 'l' || *f == 'L' || *f == 'h'))
			++f;
		else if (e.bash)
			f += std::strspn(f, "hlLjtz");
		const char conversion = *f;
		if (conversion == '\0') {
			if (e.zsh)
				warn(e, true, "%s: invalid directive", start);
			else if (e.bash)
				warn(e, true, "`%s': missing format character", start);
			else
				warn(e, true, "missing format character");
			return pass::failed;
		}
		++f;
		spec.push_back(conversion);
		if (spec.overflowed() || spec.size() > 48) {   // room left for widen's `j`
			warn(e, true, "%.*s: invalid directive", static_cast<int>(f - start), start);
			return pass::failed;
		}
		const auto argument = [&e, position]() -> const char* {
			if (position == 0)
				return e.take();
			if (position > e.available())
				return nullptr;
			if (position > e.furthest)
				e.furthest = position;
			return e.first[position - 1];
		};
		if (position > e.available()) {
			warn(e, true, "%zu: argument specifier out of range", position);
			return pass::failed;
		}

		bool formatted = true;
		switch (conversion) {
			case 'b': {
				scratch& s = buffers();
				s.bytes.clear();
				const char* text = argument();
				bool stop = false;
				if (e.zsh) {
					output_sink into{&s.bytes};
					stop = text != nullptr &&
					       !put_decoded_word(e.state, into, text, escape_set::printf_b);
				} else {
					stop = expand_b(text != nullptr ? text : "", s.bytes, e.bash);
				}
				formatted = put_b(out, spec, stars, count, s.bytes);
				if (formatted && stop)
					return pass::stopped;
				break;
			}
			case 'c': {
				const char* text = argument();
				formatted = out.format(spec.c_str(), stars, count,
				                       text != nullptr ? static_cast<int>(static_cast<unsigned char>(*text)) : 0);
				break;
			}
			case 's': {
				const char* text = argument();
				formatted = out.format(spec.c_str(), stars, count, text != nullptr ? text : "");
				break;
			}
			case 'd':
			case 'i':
				// dash's `mklong`: the value is an intmax_t, so the C conversion
				// is `%jd`.
				widen();
				formatted = out.format(spec.c_str(), stars, count, signed_of(e, argument()));
				break;
			case 'o':
			case 'u':
			case 'x':
			case 'X':
				widen();
				formatted = out.format(spec.c_str(), stars, count, unsigned_of(e, argument()));
				break;
			case 'a':
			case 'A':
			case 'e':
			case 'E':
			case 'f':
			case 'F':
			case 'g':
			case 'G':
				formatted = out.format(spec.c_str(), stars, count, double_of(e, argument()));
				break;
			case '(': {
				if (!e.bash)
					return refuse(e, spec, start, f);
				// The format up to the `)` that closes it, then `T`.
				const char* const time_format = f;
				for (int open = 1; *f != '\0'; ++f) {
					open += *f == '(' ? 1 : *f == ')' ? -1 : 0;
					if (open == 0)
						break;
				}
				if (*f != ')' || f[1] != 'T') {
					warn(e, true, "`%s': invalid time format specification", start);
					return pass::failed;
				}
				scratch& s = buffers();
				s.bytes.clear();
				put_time(e, std::string_view{time_format, static_cast<size_t>(f - time_format)},
				         argument(), s.bytes);
				f += 2;
				spec.data()[spec.size() - 1] = 's';
				formatted = out.format(spec.c_str(), stars, count, s.bytes.c_str());
				break;
			}
			case 'Q':
				if (!e.bash)
					return refuse(e, spec, start, f);
				[[fallthrough]];
			case 'q':
				if (e.bash) {
					// `%Q` cuts the argument to the precision and quotes that,
					// `%q` cuts what quoting made.
					const char* const text = argument();
					std::string_view bytes{text != nullptr ? text : ""};
					if (const char* const dot = std::strchr(spec.data(), '.');
					    conversion == 'Q' && dot != nullptr) {
						const size_t most = dot[1] == '*'
						                        ? static_cast<size_t>(std::max(stars[count - 1], 0))
						                        : scan_digits(dot + 1, 10, UINT32_MAX).value;
						if (dot[1] != '*' || stars[count - 1] >= 0)
							bytes = bytes.substr(0, most);
						count -= dot[1] == '*' ? 1 : 0;
						spec.resize(static_cast<size_t>(dot - spec.data()) + 1);
					}
					scratch& s = buffers();
					s.bytes.clear();
					quote_for_bash(bytes, std::strchr(spec.data(), '#') != nullptr, s.bytes);
					spec.data()[spec.size() - 1] = 's';
					formatted = out.format(spec.c_str(), stars, count, s.bytes.c_str());
					break;
				}
				if (e.zsh) {
					scratch& s = buffers();
					s.bytes.clear();
					// A missing argument is nothing, not the `''` of an empty one.
					const char* text = argument();
					if (text != nullptr)
						quote_q(e.state.argument(text), s.bytes);
					spec.data()[spec.size() - 1] = 's';
					formatted = out.format(spec.c_str(), stars, count, s.bytes.c_str());
					break;
				}
				warn(e, true, "%s: invalid directive", spec.c_str());
				return pass::failed;
			case 'n':
				if (e.zsh || e.bash) {
					const char* name = argument();
					if (name == nullptr)
						break;
					if (!shell_name::is(name)) {
						warn(e, false, "not an identifier: %s", name);
						e.status = 1;
						break;
					}
					const size_t written = e.counted != nullptr ? e.counted->size() : 0;
					if (!e.state.set(std::string_view{name}, static_cast<int64_t>(written))) {
						shell_state::report_readonly(e.who, name);
						e.status = 1;
					}
					break;
				}
				warn(e, true, "%s: invalid directive", spec.c_str());
				return pass::failed;
			default:
				return refuse(e, spec, start, f);
		}
		if (!formatted) {
			warn(e, true, "%s: %s", spec.c_str(), std::strerror(errno));
			return pass::failed;
		}
	}
	return pass::done;
}

// A format that holds a `%n`, which makes each pass write into a string first
// so the directive can count it. Not every `n` after a `%`: a `\n` is in
// nearly every format, and would send every pass through the copy.
// By hand rather than strspn, which builds its table on every call: this runs
// once per printf.
bool may_count(const char* format) noexcept {
	for (const char* f = std::strchr(format, '%'); f != nullptr; f = std::strchr(f, '%')) {
		++f;
		for (;; ++f) {
			const char c = *f;
			if ((c < '0' || c > '9') && c != '$' && c != '#' && c != '-' && c != '+' &&
			    c != ' ' && c != '\'' && c != '.' && c != '*' && c != 'l' && c != 'L' && c != 'h')
				break;
		}
		if (*f == 'n')
			return true;
		if (*f == '%')
			++f;
	}
	return false;
}

} // namespace

bool zsh_printf(const shell_state& state) noexcept {
	const emulation shell = state.current_emulation().shell;
	return shell != emulation::sh && shell != emulation::bash;
}

printf_status run_printf(shell_state& state, std::string_view who, bool zsh, const char* format,
               char** args, output_sink& out, const tl::string* measured,
               tl::vector<size_t>* pass_ends) {
	char** end = args;
	while (*end != nullptr)
		++end;
	const bool bash = !zsh && state.current_emulation().shell == emulation::bash;
	engine e{state, who, zsh, bash, args, args, end};
	const bool counting = (zsh || bash) && may_count(format);
	tl::string& pass_text = buffers().pass;
	pass result = pass::done;
	// THE FORMAT IS REUSED while arguments remain - but only if a pass took one,
	// or a format with no conversions and a surplus argument would loop forever.
	for (;;) {
		char** const start = e.next;
		e.first = e.next;
		e.furthest = 0;
		if (counting) {
			pass_text.clear();
			output_sink into{&pass_text};
			e.counted = &pass_text;
			result = run_format(e, format, into);
			out.put(pass_text.view());
		} else {
			result = run_format(e, format, out);
		}
		if (e.first + e.furthest > e.next)
			e.next = e.first + e.furthest;
		if (pass_ends != nullptr && measured != nullptr)
			pass_ends->push_back(measured->size());
		if (result != pass::done || e.next == start || e.next == end)
			break;
	}
	if (result == pass::failed)
		return {zsh || state.current_emulation().shell == emulation::bash ? 1 : kUsage, true};
	return {e.status, false};
}

bool assign_printed(shell_state& state, std::string_view who, std::string_view name,
                    const tl::string& text, const tl::vector<size_t>* pass_ends, bool zsh) {
	if (tl::memory_limit::passed()) [[unlikely]]
		return false;  // the text is not whole, and the boundary reports it
	note_value(text.view());
	if (!shell_name::is(name)) {
		if (state.opts().on(zsh_opt::opt::zshdiagnostics))
			report_zsh({}, "not an identifier: %.*s", static_cast<int>(name.size()), name.data());
		else
			report("%.*s: %.*s: bad variable name", static_cast<int>(who.size()), who.data(),
			       static_cast<int>(name.size()), name.data());
		return false;
	}
	if (zsh && pass_ends != nullptr && pass_ends->size() > 1 && state.is_array(name) &&
	    !state.is_hash(name)) {
		tl::vector<std::string_view> elements;
		size_t from = 0;
		for (const size_t to : *pass_ends) {
			elements.push_back(text.view().substr(from, to - from));
			from = to;
		}
		if (state.set_array(name, std::span<const std::string_view>{elements.data(), elements.size()}))
			return true;
	} else if (state.set(name, text.view())) {
		return true;
	}
	shell_state::report_readonly(who, name);
	return false;
}

builtin_result builtin_printf(shell_state& state, char** argv) {
	const bool zsh = zsh_printf(state);
	std::string_view var;
	char** rest = nullptr;
	if (zsh) {
		// zsh's printf knows `-v NAME` and `--`, each a word of its own; any other
		// word - `-`, `-x`, `-vx` - is the format.
		const engine words{state, "printf", true, false, nullptr, nullptr, nullptr};
		rest = argv + 1;
		while (*rest != nullptr && std::strcmp(*rest, "-v") == 0) {
			if (rest[1] == nullptr) {
				warn(words, true, "argument expected: -v");
				return {1};
			}
			var = rest[1];
			rest += 2;
		}
		if (*rest != nullptr && std::strcmp(*rest, "--") == 0)
			++rest;
		if (*rest == nullptr) {
			warn(words, true, "not enough arguments");
			return {1};
		}
	} else {
		const auto parsed = args::parse(kPrintf, argv);
		if (parsed.err)
			return {report_option_error("printf", parsed.err)};
		if (parsed.rest[0] == nullptr) {
			report("printf: usage: printf [-v var] format [argument...]");
			return {kUsage};
		}
		var = parsed.opts.var;
		rest = parsed.rest;
	}
	const char* format = rest[0];

	// -v names its variable before anything is formatted, as bash checks it: a
	// name no expansion could reach is refused with nothing done.
	const bool assigning = var.data() != nullptr;
	// bash's `printf -v 'a[1]'` and `-v 'h[key]'` (#469).
	const bool element = assigning && var.ends_with(']') &&
	                     state.current_emulation().shell == emulation::bash;
	const bool place = assigning && !element && state.like_zsh() && !shell_name::is(var);
	if (place && !names_parameter({}, var.data()))
		return {1, control_flow::exit_shell, 1, failure_kind::aborts};
	if (assigning && !element && !place && !shell_name::is(var)) {
		report("printf: %.*s: bad variable name", static_cast<int>(var.size()), var.data());
		return {kUsage};
	}

	scratch& s = buffers();
	tl::string& assigned = s.assigned;
	assigned.clear();
	s.pass_ends.clear();
	sink out{assigning ? &assigned : state.captured_output()};
	const printf_status result = run_printf(state, "printf", zsh, format, rest + 1, out,
	                                        assigning ? &assigned : nullptr,
	                                        assigning ? &s.pass_ends : nullptr);

	// A refused directive assigns nothing, as zsh leaves the variable alone; a
	// `\c` assigns what came before it, as bash and zsh both do.
	if (result.refused)
		return {result.status};
	if (place)
		return give_scalar(state, var, assigned.view(), result.status);
	if (element)
		return {assign_reference(state, "printf", var, assigned.view()) != 0 ? 1 : result.status};
	if (assigning && !assign_printed(state, "printf", var, assigned, &s.pass_ends, zsh))
		return {kUsage};
	return {result.status};
}

void put_strftime(const shell_state& state, std::string_view format, std::time_t when, tl::string& out) {
	if (std::string_view zone; state.is_exported("TZ") && state.lookup("TZ", zone))
		(void)::setenv("TZ", tl::small_string{zone}.c_str(), 1);
	else
		(void)::unsetenv("TZ");
	::tzset();
	tm parts{};
	if (::localtime_r(&when, &parts) == nullptr)
		return;
	// A last byte tells an empty answer from a buffer too small.
	tl::string marked{format};
	marked.push_back('.');
	for (size_t room = 128; room <= 65536; room *= 4) {
		out.resize(room);
		if (const size_t length = std::strftime(out.data(), room, marked.c_str(), &parts); length != 0) {
			out.resize(length - 1);
			return;
		}
	}
	out.clear();
}

} // namespace lesh::runtime
