// zsh/datetime's `strftime` (#347). $EPOCHSECONDS and $EPOCHREALTIME are
// computed variables (shell_state::lookup_computed), $epochtime a computed array.

#include "runtime/builtins.h"
#include "runtime/diagnostic.h"
#include "runtime/letter_options.h"
#include "runtime/output_sink.h"
#include "runtime/prompt_escapes.h"
#include "runtime/shell_state.h"
#include "substrate/numeric.h"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string_view>

namespace lesh::runtime {

// The C library reads TZ from the process, and a script may have set the
// shell's own.
void use_shell_time_zone(const shell_state& state) {
	std::string_view zone;
	const char* const now = std::getenv("TZ");
	if (!state.lookup("TZ", zone)) {
		if (now != nullptr)
			::unsetenv("TZ");
	} else if (now == nullptr || zone != now) {
		::setenv("TZ", tl::small_string{zone}.c_str(), 1);
	}
	::tzset();
}

namespace {

constexpr std::string_view kWho{"strftime"};

// A whole decimal number; false once reported.
bool read_number(const char* text, const char* no_digits, long long& out) {
	const numeric_result number = parse_integer(text, numeric_site::module_number);
	out = number.value;
	if (number.status == numeric_parse::ok)
		return true;
	const char* first = text + std::strspn(text, " \t\n\v\f\r");
	if (*first == '-' || *first == '+')
		++first;
	if (number.status == numeric_parse::out_of_range)
		report_zsh(kWho, "%s: result too large", text);
	else if (*first < '0' || *first > '9')
		report_zsh(kWho, "%s: %s", text, no_digits);
	else
		report_zsh(kWho, "%s: invalid decimal number", text);
	return false;
}

} // namespace

builtin_result builtin_strftime(shell_state& state, char** argv) {
	char** at = argv + 1;
	letter_options given;
	if (!given.read(kWho, at, "nqr", "s"))
		return {1};
	if (!names_parameter(kWho, given.value('s')))
		return {1};
	int operands = 0;
	while (at[operands] != nullptr)
		++operands;
	if (operands < 1) {
		report_zsh(kWho, "not enough arguments");
		return {1};
	}
	if (operands > 3) {
		report_zsh(kWho, "too many arguments");
		return {1};
	}

	tl::string text;
	if (given.has('r')) {
		if (operands < 2) {
			report_zsh(kWho, "timestring expected");
			return {1};
		}
		use_shell_time_zone(state);
		std::tm tm{};
		tm.tm_mday = 1;
		tm.tm_isdst = -1;
		const char* const rest = ::strptime(at[1], at[0], &tm);
		if (rest == nullptr) {
			if (!given.has('q'))
				report_zsh(kWho, "format not matched");
			return {1};
		}
		if (*rest != '\0' && !given.has('q'))
			report_zsh(kWho, "warning: input string not completely matched");
		const std::time_t seconds = std::mktime(&tm);
		char digits[24];
		text.assign(std::string_view{
			digits, static_cast<std::size_t>(std::to_chars(digits, digits + sizeof digits,
			                                               static_cast<long long>(seconds)).ptr - digits)});
	} else {
		timespec when{};
		if (operands == 1) {
			::clock_gettime(CLOCK_REALTIME, &when);
		} else {
			long long number = 0;
			if (!read_number(at[1], "invalid argument", number))
				return {1};
			when.tv_sec = static_cast<std::time_t>(number);
			if (operands == 3) {
				if (!read_number(at[2], "invalid decimal number", number))
					return {1};
				if (number < 0 || number > 999'999'999) {
					report_zsh(kWho, "%s: invalid nanosecond value", at[2]);
					return {1};
				}
				when.tv_nsec = static_cast<long>(number);
			}
		}
		use_shell_time_zone(state);
		std::tm tm{};
		if (::localtime_r(&when.tv_sec, &tm) == nullptr) {
			report_zsh(kWho, "%s: unable to convert to time", at[1]);
			return {1};
		}
		// A NUL in the format stays one; the C library would stop there.
		std::string_view format = state.argument(at[0]);
		for (size_t nul; (nul = format.find('\0')) != std::string_view::npos;
		     format.remove_prefix(nul + 1)) {
			put_time(tl::small_string{format.substr(0, nul)}.view(), tm, when.tv_nsec, text);
			text.push_back('\0');
		}
		put_time(format, tm, when.tv_nsec, text);
	}

	if (const char* const name = given.value('s'); name != nullptr)
		return give_scalar(state, name, text.view());
	output_sink out{state.captured_output()};
	out.put(text.view());
	if (!given.has('n') || given.has('r'))
		out.put('\n');
	return {0};
}

} // namespace lesh::runtime
