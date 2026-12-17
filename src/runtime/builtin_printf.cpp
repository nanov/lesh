// `printf` (#299), built in.
//
// Before this `printf` resolved to /usr/bin/printf, so every call forked, and
// macOS's printf has no `\e`. bash, zsh, dash and ksh all build it in.
//
// THE REFERENCE IS DASH, BYTE FOR BYTE: the conformance corpus calls printf 143
// times, and dash is the POSIX floor (ADR-0001). The algorithm below is dash's
// `printfcmd` (src/bltin/printf.c) read line by line, and each place it is less
// than obvious says what dash does there. Measured against dash 0.5 on macOS:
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
// WHERE LESH IS NOT DASH, deliberately, each with a case in tests/spec_zsh:
//
//   - `\e` and `\E` are ESC, in the format and in %b. dash prints them as they
//     stand; bash takes both and zsh takes `\e`. A shell prompt that cannot say
//     `printf '\e[1A'` is the defect this ticket was opened for.
//   - `-v VAR` assigns the output to VAR instead of writing it (bash, zsh), so
//     `x=$(printf ...)` need not fork. dash has no options at all and rejects it.
//
// `%q` (bash, zsh) is a follow-up, and `%2$s` positional arguments are refused
// as dash refuses them.

#include "runtime/builtins.h"

#include "runtime/diagnostic.h"
#include "runtime/shell_state.h"
#include "substrate/args.h"
#include "substrate/char_utils.h"
#include "substrate/numeric.h"

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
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

// A diagnostic among the output: standard output first, so a terminal shows the
// two in the order they were made.
__attribute__((format(printf, 1, 2)))
void complain(const char* fmt, ...) {
	std::fflush(stdout);
	std::va_list args;
	va_start(args, fmt);
	vreport(fmt, args);
	va_end(args);
}

bool is_variable_name(std::string_view text) {
	if (text.empty() ||
	    !string_utils::is_valid_var_name_first_char(static_cast<unsigned char>(text[0])))
		return false;
	for (const char c : text.substr(1))
		if (!string_utils::is_valid_var_name_non_first_char(static_cast<unsigned char>(c)))
			return false;
	return true;
}

// WHERE THE BYTES GO: standard output, through the same stdio buffer `echo`
// writes, or the string `-v` assigns from.
class sink {
public:
	explicit sink(std::string* into) noexcept : _into(into) {}

	void put(char c) {
		if (_into != nullptr)
			_into->push_back(c);
		else
			std::fputc(c, stdout);
	}
	void put(std::string_view text) {
		if (_into != nullptr)
			_into->append(text);
		else
			std::fwrite(text.data(), 1, text.size(), stdout);
	}

	// One conversion, formatted by the C library as dash's `PF` macro formats it.
	// `spec` is a single conversion specification and `stars` the values of its
	// `*`s, `count` of them.
	//
	// FALSE WHEN THE C LIBRARY REFUSED THE CONVERSION - a width past INT_MAX
	// (`%*s 2147483648`) is EOVERFLOW - which dash reports and stops at, status
	// 2. A failed WRITE is not that: it leaves the stream's error flag set, and
	// the executor reports it as `printf: I/O error` the way it does `echo`'s.
	template <class T>
	[[nodiscard]] bool format(const char* spec, const int* stars, int count, T value) {
		if (_into == nullptr)
			return emit(stdout, spec, stars, count, value) >= 0 || std::ferror(stdout) != 0;
		return append_formatted(*_into, spec, stars, count, value);
	}

	template <class T>
	[[nodiscard]] static bool append_formatted(std::string& to, const char* spec, const int* stars,
	                                           int count, T value) {
		const int n = write_into(nullptr, 0, spec, stars, count, value);
		if (n <= 0)
			return n == 0;
		const size_t at = to.size();
		to.resize(at + static_cast<size_t>(n) + 1);
		(void)write_into(to.data() + at, static_cast<size_t>(n) + 1, spec, stars, count, value);
		to.resize(at + static_cast<size_t>(n));
		return true;
	}

private:
	template <class T>
	static int emit(std::FILE* out, const char* spec, const int* stars, int count, T value) {
		switch (count) {
			case 0: return std::fprintf(out, spec, value);
			case 1: return std::fprintf(out, spec, stars[0], value);
			default: return std::fprintf(out, spec, stars[0], stars[1], value);
		}
	}
	template <class T>
	static int write_into(char* to, size_t room, const char* spec, const int* stars, int count,
	                      T value) {
		switch (count) {
			case 0: return std::snprintf(to, room, spec, value);
			case 1: return std::snprintf(to, room, spec, stars[0], value);
			default: return std::snprintf(to, room, spec, stars[0], stars[1], value);
		}
	}

	std::string* _into;
};

// The arguments, consumed left to right, and the status their reading earned.
struct operands {
	char** next;
	int status = 0;

	const char* take() noexcept { return *next != nullptr ? *next++ : nullptr; }
};

// dash's `check_conversion`. `rest` is where the number stopped; a number that
// read completely but did not fit is the C library's ERANGE, worded by it.
void check_conversion(operands& ops, const char* text, const char* rest, bool out_of_range) {
	if (*rest != '\0') {
		complain(rest == text ? "printf: %s: expected numeric value"
		                      : "printf: %s: not completely converted",
		         text);
		ops.status = 1;
	} else if (out_of_range) {
		complain("printf: %s: %s", text, std::strerror(ERANGE));
		ops.status = 1;
	}
}

bool quoted_character(const char* text) noexcept { return *text == '\'' || *text == '"'; }

// %d and %i, and every `*`: strtoimax, clamped to intmax_t on overflow.
intmax_t take_signed(operands& ops) {
	const char* text = ops.take();
	if (text == nullptr)
		return 0;
	if (quoted_character(text))
		return static_cast<unsigned char>(text[1]);
	const c_integer n = scan_c_integer(text, numeric_site::printf_argument);
	const uint64_t limit = numeric_limit(policy_for(numeric_site::printf_argument), n.negative);
	const bool out_of_range = n.overflowed || n.magnitude > limit;
	intmax_t value = 0;
	if (out_of_range)
		value = n.negative ? INTMAX_MIN : INTMAX_MAX;
	else if (n.consumed != 0)
		value = static_cast<intmax_t>(n.negative ? uint64_t{0} - n.magnitude : n.magnitude);
	check_conversion(ops, text, text + n.consumed, out_of_range);
	return value;
}

// %o %u %x %X: strtoumax, where a minus NEGATES IN THE UNSIGNED DOMAIN - `%u -1`
// is 18446744073709551615 in dash, zsh and C - and only a magnitude past 2^64-1
// is out of range.
uintmax_t take_unsigned(operands& ops) {
	const char* text = ops.take();
	if (text == nullptr)
		return 0;
	if (quoted_character(text))
		return static_cast<unsigned char>(text[1]);
	const c_integer n = scan_c_integer(text, numeric_site::printf_argument);
	uintmax_t value = 0;
	if (n.overflowed)
		value = UINTMAX_MAX;
	else
		value = n.negative ? uintmax_t{0} - n.magnitude : n.magnitude;
	check_conversion(ops, text, text + n.consumed, n.overflowed);
	return value;
}

// %a %e %f %g and their capitals: strtod, as dash reads them. A floating-point
// operand is not an integer site, so numeric.h has no row for it; strtod is the
// reader dash uses, and its ERANGE (`1e400`) is reported as dash reports it.
double take_double(operands& ops) {
	const char* text = ops.take();
	if (text == nullptr)
		return 0;
	if (quoted_character(text))
		return static_cast<unsigned char>(text[1]);
	char* rest = nullptr;
	errno = 0;
	const double value = std::strtod(text, &rest);
	check_conversion(ops, text, rest, errno == ERANGE);
	return value;
}

int take_char(operands& ops) {
	const char* text = ops.take();
	return text != nullptr ? static_cast<unsigned char>(*text) : 0;
}

const char* take_string(operands& ops) {
	const char* text = ops.take();
	return text != nullptr ? text : "";
}

constexpr bool is_octal(char c) noexcept { return c >= '0' && c <= '7'; }

// ONE ESCAPE, read from just past its backslash: dash's `conv_escape`, plus `\e`
// and `\E`. Returns where reading stopped. An unknown escape is a backslash, and
// what follows it is NOT consumed - so `\q` prints both characters.
const char* read_escape(const char* at, int& value) noexcept {
	switch (*at) {
		case '\\': value = '\\'; break;
		case 'a': value = '\a'; break;
		case 'b': value = '\b'; break;
		case 'e':
		case 'E': value = 033; break;
		case 'f': value = '\f'; break;
		case 'n': value = '\n'; break;
		case 'r': value = '\r'; break;
		case 't': value = '\t'; break;
		case 'v': value = '\v'; break;
		default: {
			if (!is_octal(*at)) {
				value = '\\';
				return at;
			}
			// One to three octal digits. Shifted rather than multiplied, as dash
			// does: at most nine bits, so nothing here can overflow.
			value = 0;
			int digits = 3;
			do
				value = (value << 3) | (*at++ - '0');
			while (is_octal(*at) && --digits != 0);
			return at;
		}
	}
	return at + 1;
}

// %b's argument, its escapes expanded into `out`: dash's `conv_escape_str`.
// True when it met `\c`, which ends the whole command's output.
//
// `\0NNN` takes its `0` as a prefix, so `\0101` is `A`; a `\NNN` without one is
// still octal, which is dash's reading (zsh prints `\101` as it stands).
bool expand_b(const char* text, std::string& out) {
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
		int value = 0;
		// A trailing backslash: `c` was the terminator and `text` is past it, so
		// stepping back lands on the NUL and read_escape answers a backslash.
		text = read_escape(text - 1, value);
		out.push_back(static_cast<char>(value));
	}
}

// The scratch storage, kept between calls so a warm `printf` reuses it. One
// shell runs one builtin at a time and `printf` runs no shell code, so nothing
// can re-enter while these are in use.
struct scratch {
	std::string assigned;   // what -v will assign
	std::string bytes;      // %b's argument, escapes expanded
	std::string placeholder;
	std::string padded;
};
scratch& buffers() {
	static scratch s;
	return s;
}

// %b with its flags, width and precision. The C library cannot format bytes that
// may hold a NUL, so this is dash's trick: format a run of `X`s of the same
// length, then lay the real bytes over the run. The run is the only `X` in the
// result - padding is spaces or zeros - so the first one found is where it is.
[[nodiscard]] bool put_b(sink& out, std::string& spec, const int* stars, int count,
                         std::string_view bytes) {
	if (spec.size() == 2) {   // a bare `%b`: nothing to pad or cut
		out.put(bytes);
		return true;
	}
	scratch& s = buffers();
	s.placeholder.assign(bytes.size(), 'X');
	s.padded.clear();
	spec.back() = 's';
	if (!sink::append_formatted(s.padded, spec.c_str(), stars, count, s.placeholder.c_str()))
		return false;
	const size_t run = s.padded.find('X');
	if (run != std::string::npos) {
		size_t length = 0;
		while (run + length < s.padded.size() && s.padded[run + length] == 'X')
			++length;
		s.padded.replace(run, length, bytes.substr(0, length));
	}
	out.put(s.padded);
	return true;
}

enum class pass {
	done,      // the format ran to its end
	stopped,   // %b met `\c`: the command's output ends here, successfully
	failed,    // a directive dash refuses: status 2, nothing more printed
};

// ONE PASS OVER THE FORMAT, consuming arguments as its conversions ask.
pass run_format(const char* format, operands& ops, sink& out) {
	std::string spec;   // one conversion: short enough for the string's own buffer
	for (const char* f = format; *f != '\0';) {
		const char ch = *f++;
		if (ch == '\\') {
			int value = 0;
			f = read_escape(f, value);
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

		// Flags, then a width or `*`, then `.` and a precision or `*` - each `*`
		// consuming an argument as it is met, before the conversion is known.
		const char* start = f - 1;
		int stars[2] = {0, 0};
		int count = 0;
		f += std::strspn(f, "#-+ 0");
		if (*f == '*') {
			++f;
			// dash stores the value in an `int`, and so does this.
			stars[count++] = static_cast<int>(take_signed(ops));
		} else {
			f += std::strspn(f, "0123456789");
		}
		if (*f == '.') {
			++f;
			if (*f == '*') {
				++f;
				stars[count++] = static_cast<int>(take_signed(ops));
			} else {
				f += std::strspn(f, "0123456789");
			}
		}
		const char conversion = *f;
		if (conversion == '\0') {
			complain("printf: missing format character");
			return pass::failed;
		}
		++f;
		spec.assign(start, static_cast<size_t>(f - start));

		bool formatted = true;
		switch (conversion) {
			case 'b': {
				scratch& s = buffers();
				s.bytes.clear();
				const bool stop = expand_b(take_string(ops), s.bytes);
				formatted = put_b(out, spec, stars, count, s.bytes);
				if (formatted && stop)
					return pass::stopped;
				break;
			}
			case 'c':
				formatted = out.format(spec.c_str(), stars, count, take_char(ops));
				break;
			case 's':
				formatted = out.format(spec.c_str(), stars, count, take_string(ops));
				break;
			case 'd':
			case 'i':
				// dash's `mklong`: the value is an intmax_t, so the C conversion
				// is `%jd`.
				spec.insert(spec.size() - 1, 1, 'j');
				formatted = out.format(spec.c_str(), stars, count, take_signed(ops));
				break;
			case 'o':
			case 'u':
			case 'x':
			case 'X':
				spec.insert(spec.size() - 1, 1, 'j');
				formatted = out.format(spec.c_str(), stars, count, take_unsigned(ops));
				break;
			case 'a':
			case 'A':
			case 'e':
			case 'E':
			case 'f':
			case 'F':
			case 'g':
			case 'G':
				formatted = out.format(spec.c_str(), stars, count, take_double(ops));
				break;
			default:
				complain("printf: %s: invalid directive", spec.c_str());
				return pass::failed;
		}
		if (!formatted) {
			complain("printf: %s: %s", spec.c_str(), std::strerror(errno));
			return pass::failed;
		}
	}
	return pass::done;
}

} // namespace

builtin_result builtin_printf(shell_state& state, char** argv) {
	const auto parsed = args::parse(kPrintf, argv);
	if (parsed.err)
		return {report_option_error("printf", parsed.err)};
	const char* format = parsed.rest[0];
	if (format == nullptr) {
		report("printf: usage: printf [-v var] format [argument...]");
		return {kUsage};
	}

	// -v names its variable before anything is formatted, as bash checks it: a
	// name no expansion could reach is refused with nothing done.
	const std::string_view var = parsed.opts.var;
	const bool assigning = var.data() != nullptr;
	if (assigning && !is_variable_name(var)) {
		report("printf: %.*s: bad variable name", static_cast<int>(var.size()), var.data());
		return {kUsage};
	}

	std::string& assigned = buffers().assigned;
	assigned.clear();
	sink out{assigning ? &assigned : nullptr};
	operands ops{parsed.rest + 1};
	char** const first = ops.next;
	pass result = pass::done;
	// THE FORMAT IS REUSED while arguments remain - but only if a pass took one,
	// or a format with no conversions and a surplus argument would loop forever.
	do
		result = run_format(format, ops, out);
	while (result == pass::done && ops.next != first && *ops.next != nullptr);

	// A refused directive assigns nothing, as zsh leaves the variable alone; a
	// `\c` assigns what came before it, as bash and zsh both do.
	if (result == pass::failed)
		return {kUsage};
	if (assigning && !state.set(var, assigned)) {
		shell_state::report_readonly("printf", var);
		return {kUsage};
	}
	return {ops.status};
}

} // namespace lesh::runtime
